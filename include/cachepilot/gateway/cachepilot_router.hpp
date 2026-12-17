#pragma once

#include "cachepilot/metrics/metrics_collector.hpp"
#include "cachepilot/prefix/prefix_cache_index.hpp"
#include "cachepilot/registry/node_registry.hpp"
#include "cachepilot/scheduler/scheduling_engine.hpp"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace cachepilot::gateway {

struct DispatchResult {
    bool ok = false;
    double observed_ttft_ms = 0.0;
    std::string error_message;
};

using DispatchFn = std::function<DispatchResult(const registry::NodeInfo&,
                                                const scheduler::SchedulingRequest&)>;

struct RouterConfig {
    std::size_t max_retries = 2;
    bool mark_failed_node_unhealthy = true;
    const prefix::CacheQuery* cache_query = nullptr;
    bool cache_index_available = true;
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
};

class CachePilotRouter {
public:
    CachePilotRouter(registry::NodeRegistry& registry,
                     prefix::PrefixCacheIndex& prefix_index,
                     metrics::MetricsCollector& metrics,
                     scheduler::SchedulingEngine& scheduler,
                     RouterConfig config = {});

    void set_cache_index_available(bool available) noexcept {
        config_.cache_index_available = available;
    }

    RouteResult handle_request(const scheduler::SchedulingRequest& request,
                               const DispatchFn& dispatch_fn,
                               metrics::TimePoint now = metrics::Clock::now());

private:
    registry::NodeRegistry& registry_;
    prefix::PrefixCacheIndex& prefix_index_;
    metrics::MetricsCollector& metrics_;
    scheduler::SchedulingEngine& scheduler_;
    RouterConfig config_;
};

}  // namespace cachepilot::gateway