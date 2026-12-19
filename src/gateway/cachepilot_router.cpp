#include "cachepilot/gateway/cachepilot_router.hpp"

#include "cachepilot/prefix/local_cache_query.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace cachepilot::gateway {
namespace {

class NoCache final : public prefix::CacheQuery {
public:
    prefix::CacheQueryResult query(std::string_view,
                                   std::span<const std::int32_t>) const override {
        return {true, {}, {}};
    }
};

constexpr std::size_t kRetryCeiling = 31;
constexpr std::size_t kReselectionCeiling = 32;

}  // namespace

CachePilotRouter::CachePilotRouter(registry::NodeRegistry& registry,
                                   prefix::PrefixCacheIndex& prefix_index,
                                   metrics::MetricsCollector& metrics,
                                   scheduler::SchedulingEngine& scheduler, RouterConfig config)
    : registry_(registry), prefix_index_(prefix_index), metrics_(metrics), scheduler_(scheduler),
      config_(std::move(config)), available_(config_.cache_index_available) {
    if (!config_.clock) throw std::invalid_argument("missing router clock");
    if (config_.owned_cache_query && config_.cache_query &&
        config_.owned_cache_query.get() != config_.cache_query) {
        throw std::invalid_argument("conflicting cache query providers");
    }
}

RouteResult CachePilotRouter::handle_request(const scheduler::SchedulingRequest& request,
                                              const DispatchFn& dispatch) {
    return route(request, dispatch, config_.clock);
}

RouteResult CachePilotRouter::handle_request(const scheduler::SchedulingRequest& request,
                                              const DispatchFn& dispatch, metrics::TimePoint now) {
    return route(request, dispatch, [now] { return now; });
}

RouteResult CachePilotRouter::route(const scheduler::SchedulingRequest& request,
                                    const DispatchFn& dispatch, const scheduler::TimeSource& clock) {
    RouteResult result;
    auto fallback = [&](std::string_view reason) {
        result.fallback_used = true;
        result.fallback_reason = reason;
    };
    if (!scheduler::valid_request(request) || !dispatch) {
        fallback("invalid_request");
        return result;
    }

    // One relaxed load controls this request. It does not publish or revoke
    // provider objects. They have independent, immutable lifetimes.
    const bool available = available_.load(std::memory_order_relaxed);
    const prefix::LocalCacheQuery local(prefix_index_);
    const NoCache disabled;
    const auto* query = config_.owned_cache_query ? config_.owned_cache_query.get()
                                                   : config_.cache_query;
    if (!query) query = &local;
    if (!available) {
        query = &disabled;
        fallback("cache_index_unavailable");
    }
    scheduler::SelectionSession session(request, *query, clock);
    std::vector<std::string> failed_ids;
    auto retries = std::min(config_.max_retries, kRetryCeiling);
    auto refreshes = std::min(config_.max_reselections, kReselectionCeiling);

    for (;;) {
        auto candidates = registry_.get_healthy_candidates(request.model_id, clock());
        if (!failed_ids.empty()) {
            std::erase_if(candidates, [&](const auto& node) {
                return std::find(failed_ids.begin(), failed_ids.end(), node.instance_id) !=
                       failed_ids.end();
            });
        }
        if (candidates.empty()) {
            fallback(result.attempts ? "all_attempts_failed" : "no_healthy_candidates");
            return result;
        }

        auto decision = scheduler_.select(session, candidates, metrics_);
        if (!decision.success) {
            fallback(decision.fallback_reason);
            if (config_.collect_decision_trace) result.decision_trace.push_back(std::move(decision));
            return result;
        }
        if (decision.fallback_used && !result.fallback_used) fallback(decision.fallback_reason);
        const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const auto& node) {
            return node.instance_id == decision.selected_instance_id &&
                   node.endpoint == decision.selected_endpoint;
        });
        if (config_.collect_decision_trace) result.decision_trace.push_back(std::move(decision));
        if (it == candidates.end()) {
            fallback("invalid_selection");
            return result;
        }

        // The query may have blocked. Do not hold any registry, cache, metrics
        // or scheduler lock across an external query or dispatch.
        auto& target = *it;
        auto lease = registry_.is_dispatchable(target, clock())
                         ? metrics_.begin_dispatch(target.instance_id, target.generation)
                         : metrics::MetricsCollector::DispatchLease{};
        if (!lease || !registry_.is_dispatchable(target, clock())) {
            if (!refreshes) {
                fallback("candidate_churn");
                return result;
            }
            --refreshes;
            fallback("candidate_changed");
            continue;
        }

        ++result.attempts;
        DispatchResult sent;
        try {
            sent = dispatch(target, request);
        } catch (...) {
            sent.retryable = config_.retry_dispatch_exceptions;
        }
        if (sent.ok) {
            // An invalid measurement must never turn a committed dispatch into a retry.
            result.ttft_valid = std::isfinite(sent.observed_ttft_ms) && sent.observed_ttft_ms >= 0;
            lease.finish(sent.observed_ttft_ms, clock());
            result.ok = true;
            result.final_instance_id = std::move(target.instance_id);
            result.final_endpoint = std::move(target.endpoint);
            if (result.ttft_valid) result.observed_ttft_ms = sent.observed_ttft_ms;
            return result;
        }
        if (sent.node_failure && config_.mark_failed_node_unhealthy) {
            registry_.mark_failed_if_current(target);
        }
        if (!sent.retryable) {
            fallback("dispatch_not_retryable");
            return result;
        }
        if (!retries) {
            fallback("all_attempts_failed");
            return result;
        }
        --retries;
        failed_ids.push_back(std::move(target.instance_id));
        fallback("node_dispatch_failed_rerouted");
        // Destruction of the lease returns this exact attempt's in-flight
        // count before we perform the next candidate lookup.
    }
}

}  // namespace cachepilot::gateway
