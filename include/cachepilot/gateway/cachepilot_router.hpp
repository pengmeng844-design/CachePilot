#pragma once

#include "cachepilot/metrics/metrics_collector.hpp"
#include "cachepilot/prefix/prefix_cache_index.hpp"
#include "cachepilot/registry/node_registry.hpp"
#include "cachepilot/scheduler/scheduling_engine.hpp"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace cachepilot::gateway {

struct DispatchResult {
    bool ok = false;
    double observed_ttft_ms = 0.0;
    std::string error_message;
    // Set false if a remote side effect may already have committed.
    bool retryable = true;
    bool node_failure = true;
};

using DispatchFn = std::function<DispatchResult(const registry::NodeInfo&,
                                                const scheduler::SchedulingRequest&)>;

struct RouterConfig {
    std::size_t max_retries = 2;
    bool mark_failed_node_unhealthy = true;
    // Compatibility path. The caller must keep this object alive and ensure
    // its query implementation supports concurrent calls.
    const prefix::CacheQuery* cache_query = nullptr;
    bool cache_index_available = true;
    std::shared_ptr<const prefix::CacheQuery> owned_cache_query{};
    scheduler::TimeSource clock = [] { return metrics::Clock::now(); };
    bool retry_dispatch_exceptions = true;
    std::size_t max_reselections = 8;
    bool collect_decision_trace = true;
};

struct RouteResult {
    bool ok = false;
    std::string final_instance_id;
    std::string final_endpoint;
    std::size_t attempts = 0;
    bool fallback_used = false;
    std::string fallback_reason;
    double observed_ttft_ms = 0.0;
    std::vector<scheduler::SchedulingDecision> decision_trace;
    bool ttft_valid = false;
};

class CachePilotRouter {
public:
    // All four services outlive the router and all calls using it.
    CachePilotRouter(registry::NodeRegistry& registry, prefix::PrefixCacheIndex& prefix_index,
                     metrics::MetricsCollector& metrics, scheduler::SchedulingEngine& scheduler,
                     RouterConfig config = {});

    void set_cache_index_available(bool available) noexcept {
        available_.store(available, std::memory_order_relaxed);
    }

    // The two-argument form samples the live clock again before every dispatch.
    RouteResult handle_request(const scheduler::SchedulingRequest& request,
                               const DispatchFn& dispatch_fn);
    // A caller-provided time point freezes virtual time for this request.
    RouteResult handle_request(const scheduler::SchedulingRequest& request,
                               const DispatchFn& dispatch_fn, metrics::TimePoint now);

private:
    RouteResult route(const scheduler::SchedulingRequest& request,
                      const DispatchFn& dispatch, const scheduler::TimeSource& clock);

    registry::NodeRegistry& registry_;
    prefix::PrefixCacheIndex& prefix_index_;
    metrics::MetricsCollector& metrics_;
    scheduler::SchedulingEngine& scheduler_;
    const RouterConfig config_;
    std::atomic<bool> available_;
};

}  // namespace cachepilot::gateway
