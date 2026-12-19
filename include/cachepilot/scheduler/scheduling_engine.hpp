#pragma once

#include "cachepilot/metrics/metrics_collector.hpp"
#include "cachepilot/prefix/cache_query.hpp"
#include "cachepilot/registry/node_registry.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cachepilot::scheduler {

enum class SchedulingStrategy : std::uint8_t {
    Random = 0,
    RoundRobin = 1,
    LeastLoaded = 2,
    CacheSloAdaptive = 3
};

std::string_view to_string(SchedulingStrategy strategy) noexcept;

struct SchedulingConfig {
    SchedulingStrategy strategy = SchedulingStrategy::CacheSloAdaptive;
    std::uint64_t random_seed = 42;
    double prefill_ms_per_token = 0.08;
    double cpu_local_load_ms_per_token = 0.01;
    double cpu_share_load_ms_per_token = 0.025;
    double disk_load_ms_per_token = 0.12;
    double est_queue_wait_per_req_ms = 25.0;
    std::chrono::milliseconds stale_metrics_threshold = std::chrono::seconds(5);
    double stale_metrics_penalty_ms = 50.0;
    double alpha_cache = 1.0;
    double beta_queue = 1.0;
    double gamma_load = 0.5;
    double delta_slo = 4.0;
    bool collect_candidate_scores = true;
};

struct SchedulingRequest {
    std::string request_id;
    std::string model_id;
    std::size_t prompt_tokens = 0;
    // Borrowed through synchronous selection and dispatch. May cover only
    // the known prefix of a larger prompt, or be empty for length-only routing.
    std::span<const std::int32_t> tokens;
    double slo_ttft_ms = 500.0;
};

bool valid_request(const SchedulingRequest& request) noexcept;

struct CandidateScore {
    std::string instance_id;
    std::string endpoint;
    std::size_t matched_tokens = 0;
    double cache_benefit_ms = 0.0;
    double queue_penalty_ms = 0.0;
    double load_penalty = 0.0;
    double slo_risk_penalty = 0.0;
    double estimated_ttft_ms = 0.0;
    double total_score = 0.0;
};

struct SchedulingDecision {
    std::string request_id;
    std::string strategy_name;
    bool success = false;
    std::string selected_instance_id;
    std::string selected_endpoint;
    bool fallback_used = false;
    std::string fallback_reason;
    std::int64_t decision_latency_us = 0;
    std::vector<CandidateScore> candidate_scores;
};

using TimeSource = std::function<metrics::TimePoint()>;

// One synchronous request, used by one thread. Reuse the same lookup (including
// a failed lookup) across retries, but resample node load and time on each try.
class SelectionSession {
public:
    SelectionSession(const SchedulingRequest& request, const prefix::CacheQuery& query,
                     TimeSource clock);
    SelectionSession(const SchedulingRequest&&, const prefix::CacheQuery&, TimeSource) = delete;
    SelectionSession(const SchedulingRequest&, const prefix::CacheQuery&&, TimeSource) = delete;
    SelectionSession(const SelectionSession&) = delete;
    SelectionSession& operator=(const SelectionSession&) = delete;

private:
    friend class SchedulingEngine;
    const prefix::CacheQueryResult& lookup();

    const SchedulingRequest& request_;
    const prefix::CacheQuery& query_;
    const TimeSource clock_;
    std::optional<prefix::CacheQueryResult> cached_;
};

class SchedulingEngine {
public:
    explicit SchedulingEngine(SchedulingConfig config = {});
    void set_strategy(SchedulingStrategy strategy);
    SchedulingStrategy strategy() const;

    SchedulingDecision select(const SchedulingRequest& request,
                              const std::vector<registry::NodeInfo>& candidates,
                              const prefix::PrefixCacheIndex& prefix_index,
                              const metrics::MetricsCollector& metrics,
                              metrics::TimePoint now = metrics::Clock::now());

    SchedulingDecision select(const SchedulingRequest& request,
                              const std::vector<registry::NodeInfo>& candidates,
                              const prefix::CacheQuery& cache_query,
                              const metrics::MetricsCollector& metrics,
                              metrics::TimePoint now = metrics::Clock::now());

    SchedulingDecision select(SelectionSession& session,
                              const std::vector<registry::NodeInfo>& candidates,
                              const metrics::MetricsCollector& metrics);

private:
    CandidateScore evaluate_cache_slo(const SchedulingRequest& request,
                                      const prefix::TierHitCounts& hits,
                                      const metrics::NodeLoadSnapshot& load,
                                      metrics::TimePoint now) const;

    const SchedulingConfig config_;
    std::atomic<SchedulingStrategy> strategy_;
    std::atomic<std::size_t> rr_cursor_{0};
    std::mutex rng_mutex_;
    std::mt19937_64 rng_;
};

}  // namespace cachepilot::scheduler
