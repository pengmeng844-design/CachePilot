#include "cachepilot/gateway/cachepilot_router.hpp"

#include <algorithm>
#include <unordered_set>

namespace cachepilot::gateway {

CachePilotRouter::CachePilotRouter(registry::NodeRegistry& registry,
                                   prefix::PrefixCacheIndex& prefix_index,
                                   metrics::MetricsCollector& metrics,
                                   scheduler::SchedulingEngine& scheduler,
                                   RouterConfig config)
    : registry_(registry),
      prefix_index_(prefix_index),
      metrics_(metrics),
      scheduler_(scheduler),
      config_(config) {}

RouteResult CachePilotRouter::handle_request(const scheduler::SchedulingRequest& request,
                                             const DispatchFn& dispatch_fn,
                                             metrics::TimePoint now) {
    RouteResult result;
    if (request.request_id.empty() || request.model_id.empty() || !dispatch_fn) {
        result.ok = false;
        result.fallback_used = true;
        result.fallback_reason = "invalid_request";
        return result;
    }

    const auto all_candidates = registry_.get_healthy_candidates(request.model_id, now);
    if (all_candidates.empty()) {
        result.ok = false;
        result.fallback_used = true;
        result.fallback_reason = "no_healthy_candidates";
        return result;
    }

    const prefix::PrefixCacheIndex empty_index(prefix_index_.block_size());
    const prefix::PrefixCacheIndex& active_index =
        config_.cache_index_available ? prefix_index_ : empty_index;
    if (!config_.cache_index_available) {
        result.fallback_used = true;
        result.fallback_reason = "cache_index_unavailable";
    }

    std::unordered_set<std::string> excluded_ids;
    const std::size_t max_attempts = 1 + config_.max_retries;

    for (std::size_t attempt = 0; attempt < max_attempts; ++attempt) {
        std::vector<registry::NodeInfo> remaining;
        remaining.reserve(all_candidates.size());
        for (const auto& node : all_candidates) {
            if (!excluded_ids.contains(node.instance_id)) {
                remaining.push_back(node);
            }
        }
        if (remaining.empty()) {
            break;
        }

        auto decision = config_.cache_index_available && config_.cache_query
            ? scheduler_.select(request, remaining, *config_.cache_query,
                                metrics_, now)
            : scheduler_.select(request, remaining, active_index, metrics_, now);
        result.decision_trace.push_back(decision);
        if (!decision.success) {
            break;
        }

        const auto target_it = std::find_if(
            remaining.begin(), remaining.end(), [&](const registry::NodeInfo& n) {
                return n.instance_id == decision.selected_instance_id;
            });
        if (target_it == remaining.end()) {
            break;
        }

        const registry::NodeInfo target = *target_it;
        ++result.attempts;

        metrics_.on_request_dispatched(target.instance_id);
        const DispatchResult disp = dispatch_fn(target, request);
        metrics_.on_request_finished(target.instance_id);

        if (disp.ok) {
            metrics_.record_ttft(target.instance_id, disp.observed_ttft_ms, now);
            result.ok = true;
            result.final_instance_id = target.instance_id;
            result.final_endpoint = target.endpoint;
            result.observed_ttft_ms = disp.observed_ttft_ms;
            return result;
        }

        excluded_ids.insert(target.instance_id);
        if (config_.mark_failed_node_unhealthy) {
            registry_.set_status(target.instance_id, registry::NodeStatus::Unhealthy);
        }
        result.fallback_used = true;
        result.fallback_reason = "node_dispatch_failed_rerouted";
    }

    result.ok = false;
    result.fallback_used = true;
    result.fallback_reason = "all_attempts_failed";
    return result;
}

}  // namespace cachepilot::gateway