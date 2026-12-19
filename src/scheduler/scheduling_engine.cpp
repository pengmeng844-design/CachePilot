#include "cachepilot/scheduler/scheduling_engine.hpp"

#include "cachepilot/prefix/local_cache_query.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace cachepilot::scheduler {
namespace {

std::size_t pending(const metrics::NodeLoadSnapshot& load) noexcept {
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    if (load.queue_depth > maximum - load.inflight_requests) return maximum;
    return load.queue_depth + load.inflight_requests;
}

void validate_strategy(SchedulingStrategy value) {
    if (value > SchedulingStrategy::CacheSloAdaptive) {
        throw std::invalid_argument("invalid scheduling strategy");
    }
}

void validate_config(const SchedulingConfig& config) {
    validate_strategy(config.strategy);
    if (config.stale_metrics_threshold.count() < 0) {
        throw std::invalid_argument("negative metrics age threshold");
    }
    // Leave headroom for a count, a cost, a weight and the final sums.
    const double ceiling = std::sqrt(std::numeric_limits<double>::max() /
                                     static_cast<double>(std::numeric_limits<std::size_t>::max()) /
                                     64.0);
    for (double value : {config.prefill_ms_per_token, config.cpu_local_load_ms_per_token,
                         config.cpu_share_load_ms_per_token, config.disk_load_ms_per_token,
                         config.est_queue_wait_per_req_ms, config.stale_metrics_penalty_ms,
                         config.alpha_cache, config.beta_queue, config.gamma_load, config.delta_slo}) {
        if (!std::isfinite(value) || value < 0 || value > ceiling) {
            throw std::invalid_argument("invalid scheduling cost or weight");
        }
    }
}

bool valid_hits(const prefix::TierHitCounts& h, std::size_t tokens) noexcept {
    return h.device_tokens <= h.cpu_local_tokens && h.cpu_local_tokens <= h.cpu_share_tokens &&
           h.cpu_share_tokens <= h.disk_tokens && h.disk_tokens == h.total_matched_tokens &&
           h.disk_tokens <= tokens;
}

}  // namespace

std::string_view to_string(SchedulingStrategy strategy) noexcept {
    switch (strategy) {
        case SchedulingStrategy::Random: return "random";
        case SchedulingStrategy::RoundRobin: return "round_robin";
        case SchedulingStrategy::LeastLoaded: return "least_loaded";
        case SchedulingStrategy::CacheSloAdaptive: return "cache_slo_adaptive";
    }
    return "unknown";
}

bool valid_request(const SchedulingRequest& request) noexcept {
    return !request.request_id.empty() && !request.model_id.empty() &&
           (request.prompt_tokens || !request.tokens.empty()) &&
           (!request.prompt_tokens || request.prompt_tokens >= request.tokens.size()) &&
           std::isfinite(request.slo_ttft_ms) && request.slo_ttft_ms > 0;
}

SelectionSession::SelectionSession(const SchedulingRequest& request,
                                   const prefix::CacheQuery& query, TimeSource clock)
    : request_(request), query_(query), clock_(std::move(clock)) {
    if (!clock_) throw std::invalid_argument("missing selection clock");
}

const prefix::CacheQueryResult& SelectionSession::lookup() {
    if (cached_) return *cached_;
    if (request_.tokens.empty()) {
        return cached_.emplace(prefix::CacheQueryResult{true, {}, {}});
    }
    try {
        auto result = query_.query(request_.model_id, request_.tokens);
        if (result.success) {
            auto& hits = result.hits;
            std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
                return a.instance_id < b.instance_id;
            });
            for (std::size_t i = 0; i < hits.size(); ++i) {
                if (hits[i].instance_id.empty() ||
                    (i && hits[i - 1].instance_id == hits[i].instance_id) ||
                    !valid_hits(hits[i].hits, request_.tokens.size())) {
                    return cached_.emplace(prefix::CacheQueryResult{false, {}, "invalid_hits"});
                }
            }
        } else {
            result.hits.clear();
        }
        return cached_.emplace(std::move(result));
    } catch (const std::bad_alloc&) {
        throw;
    } catch (...) {
        return cached_.emplace(prefix::CacheQueryResult{false, {}, "cache_query_exception"});
    }
}

SchedulingEngine::SchedulingEngine(SchedulingConfig config)
    : config_(config), strategy_(config.strategy), rng_(config.random_seed) {
    validate_config(config);
}

void SchedulingEngine::set_strategy(SchedulingStrategy value) {
    validate_strategy(value);
    // Only an enum is published. All costs and weights are immutable.
    strategy_.store(value, std::memory_order_relaxed);
}

SchedulingStrategy SchedulingEngine::strategy() const {
    return strategy_.load(std::memory_order_relaxed);
}

CandidateScore SchedulingEngine::evaluate_cache_slo(
    const SchedulingRequest& request, const prefix::TierHitCounts& hits,
    const metrics::NodeLoadSnapshot& load, metrics::TimePoint now) const {
    CandidateScore score;
    const auto prompt = request.prompt_tokens ? request.prompt_tokens : request.tokens.size();
    const auto matched = hits.total_matched_tokens;
    score.matched_tokens = matched;

    // Both request length and cumulative tier ordering were checked before scoring.
    const double load_ms =
        static_cast<double>(hits.cpu_local_tokens - hits.device_tokens) *
            config_.cpu_local_load_ms_per_token +
        static_cast<double>(hits.cpu_share_tokens - hits.cpu_local_tokens) *
            config_.cpu_share_load_ms_per_token +
        static_cast<double>(hits.disk_tokens - hits.cpu_share_tokens) *
            config_.disk_load_ms_per_token;
    score.cache_benefit_ms = static_cast<double>(matched) * config_.prefill_ms_per_token - load_ms;
    const double recompute_ms = static_cast<double>(prompt - matched) * config_.prefill_ms_per_token;
    const double queue_ms = static_cast<double>(pending(load)) * config_.est_queue_wait_per_req_ms;
    const double stale = load.is_stale(config_.stale_metrics_threshold, now)
                             ? config_.stale_metrics_penalty_ms
                             : 0.0;
    score.queue_penalty_ms = queue_ms + stale;
    score.load_penalty = load.gpu_utilization * 100.0;
    score.estimated_ttft_ms = score.queue_penalty_ms + load_ms + recompute_ms;
    score.slo_risk_penalty = std::max(0.0, score.estimated_ttft_ms - request.slo_ttft_ms);
    score.total_score = config_.alpha_cache * score.cache_benefit_ms -
                        config_.beta_queue * score.queue_penalty_ms -
                        config_.gamma_load * score.load_penalty -
                        config_.delta_slo * score.slo_risk_penalty;
    return score;
}

SchedulingDecision SchedulingEngine::select(
    const SchedulingRequest& request, const std::vector<registry::NodeInfo>& candidates,
    const prefix::PrefixCacheIndex& index, const metrics::MetricsCollector& metrics,
    metrics::TimePoint now) {
    const prefix::LocalCacheQuery query(index);
    return select(request, candidates, query, metrics, now);
}

SchedulingDecision SchedulingEngine::select(
    const SchedulingRequest& request, const std::vector<registry::NodeInfo>& candidates,
    const prefix::CacheQuery& query, const metrics::MetricsCollector& metrics,
    metrics::TimePoint now) {
    SelectionSession session(request, query, [now] { return now; });
    return select(session, candidates, metrics);
}

SchedulingDecision SchedulingEngine::select(
    SelectionSession& session, const std::vector<registry::NodeInfo>& candidates,
    const metrics::MetricsCollector& metrics) {
    const auto start = metrics::Clock::now();
    const auto active = strategy();
    const auto& request = session.request_;
    SchedulingDecision decision;
    decision.request_id = request.request_id;
    decision.strategy_name = to_string(active);
    auto finish = [&](const registry::NodeInfo* chosen, std::string_view error = {}) {
        if (chosen) {
            decision.success = true;
            decision.selected_instance_id = chosen->instance_id;
            decision.selected_endpoint = chosen->endpoint;
        } else {
            decision.fallback_used = true;
            decision.fallback_reason = error;
        }
        decision.decision_latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                           metrics::Clock::now() - start).count();
        return std::move(decision);
    };
    if (!valid_request(request)) return finish(nullptr, "invalid_request");

    const auto eligible = [&](const registry::NodeInfo& node) {
        return node.status == registry::NodeStatus::Healthy &&
               node.model_id == request.model_id && !node.instance_id.empty() &&
               !node.endpoint.empty();
    };
    const auto n = static_cast<std::size_t>(std::count_if(candidates.begin(), candidates.end(),
                                                          eligible));
    if (!n) return finish(nullptr, "no_healthy_candidates");

    if (active == SchedulingStrategy::Random || active == SchedulingStrategy::RoundRobin) {
        std::size_t index;
        if (active == SchedulingStrategy::Random) {
            std::lock_guard lock(rng_mutex_);
            index = std::uniform_int_distribution<std::size_t>(0, n - 1)(rng_);
        } else {
            index = rr_cursor_.fetch_add(1, std::memory_order_relaxed) % n;
        }
        if (n == candidates.size()) return finish(&candidates[index]);
        for (const auto& node : candidates) {
            if (!eligible(node)) continue;
            if (!index) return finish(&node);
            --index;
        }
        return finish(nullptr, "no_healthy_candidates");
    }

    const prefix::CacheQueryResult* cache = nullptr;
    if (active == SchedulingStrategy::CacheSloAdaptive) {
        cache = &session.lookup();
        if (!cache->success) {
            decision.fallback_used = true;
            decision.fallback_reason = "cache_query_failed";
        }
    }
    const auto now = session.clock_();
    if (config_.collect_candidate_scores) decision.candidate_scores.reserve(n);

    const registry::NodeInfo* best = nullptr;
    std::tuple<bool, std::size_t, double> least_key{};
    double best_score = 0;
    for (const auto& node : candidates) {
        if (!eligible(node)) continue;
        const auto load = metrics.get_load(node.instance_id, node.generation)
                              .value_or(metrics::NodeLoadSnapshot{});
        CandidateScore score;
        if (active == SchedulingStrategy::LeastLoaded) {
            const auto count = pending(load);
            const auto key = std::tuple{load.is_stale(config_.stale_metrics_threshold, now),
                                        count, load.gpu_utilization};
            score.queue_penalty_ms = static_cast<double>(count) * config_.est_queue_wait_per_req_ms;
            score.load_penalty = load.gpu_utilization * 100.0;
            score.total_score = -static_cast<double>(count) - load.gpu_utilization;
            if (!best || key < least_key) {
                best = &node;
                least_key = key;
            }
        } else {
            const auto& hits = cache->hits;
            const auto it = std::lower_bound(hits.begin(), hits.end(), node.instance_id,
                                             [](const auto& hit, const auto& id) {
                                                 return hit.instance_id < id;
                                             });
            const auto counts = it != hits.end() && it->instance_id == node.instance_id
                                    ? it->hits
                                    : prefix::TierHitCounts{};
            score = evaluate_cache_slo(request, counts, load, now);
            if (!best || score.total_score > best_score) {
                best = &node;
                best_score = score.total_score;
            }
        }
        if (config_.collect_candidate_scores) {
            score.instance_id = node.instance_id;
            score.endpoint = node.endpoint;
            decision.candidate_scores.push_back(std::move(score));
        }
    }
    return finish(best, "no_healthy_candidates");
}

}  // namespace cachepilot::scheduler
