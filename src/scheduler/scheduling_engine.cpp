#include "cachepilot/scheduler/scheduling_engine.hpp"
#include "cachepilot/prefix/local_cache_query.hpp"

#include <algorithm>
#include <unordered_map>

namespace cachepilot::scheduler {

std::string_view to_string(SchedulingStrategy strategy) noexcept {
    switch (strategy) {
        case SchedulingStrategy::Random:
            return "random";
        case SchedulingStrategy::RoundRobin:
            return "round_robin";
        case SchedulingStrategy::LeastLoaded:
            return "least_loaded";
        case SchedulingStrategy::CacheSloAdaptive:
            return "cache_slo_adaptive";
    }
    return "unknown";
}

SchedulingEngine::SchedulingEngine(SchedulingConfig config)
    : config_(config), rng_(config.random_seed) {}

void SchedulingEngine::set_strategy(SchedulingStrategy strategy) {
    std::lock_guard lock(state_mutex_);
    config_.strategy = strategy;
}

SchedulingStrategy SchedulingEngine::strategy() const {
    std::lock_guard lock(state_mutex_);
    return config_.strategy;
}

CandidateScore SchedulingEngine::evaluate_cache_slo(
    const SchedulingRequest& request,
    const registry::NodeInfo& node,
    const prefix::TierHitCounts& hits,
    const metrics::MetricsCollector& metrics,
    metrics::TimePoint now) const {
    CandidateScore score;
    score.instance_id = node.instance_id;
    score.endpoint = node.endpoint;

    const std::size_t effective_prompt_tokens =
        request.prompt_tokens > 0 ? request.prompt_tokens : request.tokens.size();
    const std::size_t matched = std::min(hits.total_matched_tokens, effective_prompt_tokens);
    score.matched_tokens = matched;

    const std::size_t dev_tokens = std::min(hits.device_tokens, matched);
    const std::size_t cpu_local_only =
        hits.cpu_local_tokens > dev_tokens
            ? std::min(hits.cpu_local_tokens, matched) - dev_tokens
            : 0;
    const std::size_t cpu_share_only =
        hits.cpu_share_tokens > hits.cpu_local_tokens
            ? std::min(hits.cpu_share_tokens, matched) - std::min(hits.cpu_local_tokens, matched)
            : 0;
    const std::size_t disk_only =
        hits.disk_tokens > hits.cpu_share_tokens
            ? matched - std::min(hits.cpu_share_tokens, matched)
            : 0;

    const double load_ms =
        static_cast<double>(cpu_local_only) * config_.cpu_local_load_ms_per_token +
        static_cast<double>(cpu_share_only) * config_.cpu_share_load_ms_per_token +
        static_cast<double>(disk_only) * config_.disk_load_ms_per_token;

    const double saved_prefill_ms =
        static_cast<double>(matched) * config_.prefill_ms_per_token;
    score.cache_benefit_ms = saved_prefill_ms - load_ms;

    const std::size_t uncached_tokens =
        effective_prompt_tokens > matched ? (effective_prompt_tokens - matched) : 0;
    const double recompute_ms =
        static_cast<double>(uncached_tokens) * config_.prefill_ms_per_token;

    const auto snap = metrics.get_metrics(node.instance_id);
    std::size_t pending_reqs = 0;
    double gpu_util = 0.0;
    double stale_penalty = 0.0;

    if (snap.has_value()) {
        pending_reqs = snap->queue_depth + snap->inflight_requests;
        gpu_util = snap->gpu_utilization;
        if (metrics.is_stale(node.instance_id, config_.stale_metrics_threshold, now)) {
            stale_penalty = config_.stale_metrics_penalty_ms;
        }
    }

    const double queue_ms =
        static_cast<double>(pending_reqs) * config_.est_queue_wait_per_req_ms;
    score.queue_penalty_ms = queue_ms + stale_penalty;
    score.load_penalty = gpu_util * 100.0;
    score.estimated_ttft_ms = queue_ms + load_ms + recompute_ms;

    if (request.slo_ttft_ms > 0.0 && score.estimated_ttft_ms > request.slo_ttft_ms) {
        score.slo_risk_penalty = score.estimated_ttft_ms - request.slo_ttft_ms;
    }

    score.total_score =
        config_.alpha_cache * score.cache_benefit_ms -
        config_.beta_queue * score.queue_penalty_ms -
        config_.gamma_load * score.load_penalty -
        config_.delta_slo * score.slo_risk_penalty;

    return score;
}

SchedulingDecision SchedulingEngine::select(
    const SchedulingRequest& request,
    const std::vector<registry::NodeInfo>& candidates,
    const prefix::PrefixCacheIndex& prefix_index,
    const metrics::MetricsCollector& metrics,
    metrics::TimePoint now) {
    const prefix::LocalCacheQuery cache_query(prefix_index);
    return select(request, candidates, cache_query, metrics, now);
}

SchedulingDecision SchedulingEngine::select(
    const SchedulingRequest& request,
    const std::vector<registry::NodeInfo>& candidates,
    const prefix::CacheQuery& cache_query,
    const metrics::MetricsCollector& metrics,
    metrics::TimePoint now) {
    const auto start = metrics::Clock::now();

    SchedulingStrategy active_strategy;
    std::size_t chosen_idx = 0;
    {
        std::lock_guard lock(state_mutex_);
        active_strategy = config_.strategy;
        if (!candidates.empty()) {
            if (active_strategy == SchedulingStrategy::Random) {
                std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
                chosen_idx = dist(rng_);
            } else if (active_strategy == SchedulingStrategy::RoundRobin) {
                chosen_idx = rr_cursor_ % candidates.size();
                rr_cursor_ = (rr_cursor_ + 1) % candidates.size();
            }
        }
    }

    SchedulingDecision decision;
    decision.request_id = request.request_id;
    decision.strategy_name = std::string(to_string(active_strategy));

    if (candidates.empty()) {
        decision.success = false;
        decision.fallback_used = true;
        decision.fallback_reason = "no_healthy_candidates";
        decision.decision_latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                           metrics::Clock::now() - start)
                                           .count();
        return decision;
    }

    if (active_strategy == SchedulingStrategy::Random ||
        active_strategy == SchedulingStrategy::RoundRobin) {
        const auto& chosen = candidates[chosen_idx];
        decision.success = true;
        decision.selected_instance_id = chosen.instance_id;
        decision.selected_endpoint = chosen.endpoint;
        decision.decision_latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                           metrics::Clock::now() - start)
                                           .count();
        return decision;
    }

    if (active_strategy == SchedulingStrategy::LeastLoaded) {
        std::size_t best_idx = 0;
        std::size_t best_pending = 0;
        double best_util = 0.0;

        for (std::size_t i = 0; i < candidates.size(); ++i) {
            const auto snap = metrics.get_metrics(candidates[i].instance_id);
            const std::size_t pending =
                snap.has_value() ? (snap->queue_depth + snap->inflight_requests) : 0;
            const double util = snap.has_value() ? snap->gpu_utilization : 0.0;

            CandidateScore cs;
            cs.instance_id = candidates[i].instance_id;
            cs.endpoint = candidates[i].endpoint;
            cs.queue_penalty_ms = static_cast<double>(pending);
            cs.load_penalty = util * 100.0;
            cs.total_score = -static_cast<double>(pending) - util;
            decision.candidate_scores.push_back(cs);

            if (i == 0 || pending < best_pending ||
                (pending == best_pending && util < best_util)) {
                best_idx = i;
                best_pending = pending;
                best_util = util;
            }
        }

        decision.success = true;
        decision.selected_instance_id = candidates[best_idx].instance_id;
        decision.selected_endpoint = candidates[best_idx].endpoint;
        decision.decision_latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                           metrics::Clock::now() - start)
                                           .count();
        return decision;
    }

    std::unordered_map<std::string, prefix::TierHitCounts> hit_map;
    if (!request.tokens.empty()) {
        const auto query_result = cache_query.query(request.model_id, request.tokens);
        if (query_result.success) {
            for (const auto& hit : query_result.hits) {
                hit_map.emplace(hit.instance_id, hit.hits);
            }
        } else {
            decision.fallback_used = true;
            decision.fallback_reason = "cache_query_failed";
        }
    }

    std::size_t best_idx = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto it = hit_map.find(candidates[i].instance_id);
        const prefix::TierHitCounts hits =
            it != hit_map.end() ? it->second : prefix::TierHitCounts{};

        CandidateScore cs =
            evaluate_cache_slo(request, candidates[i], hits, metrics, now);
        decision.candidate_scores.push_back(cs);

        if (i == 0 || cs.total_score > decision.candidate_scores[best_idx].total_score) {
            best_idx = i;
        }
    }

    decision.success = true;
    decision.selected_instance_id = candidates[best_idx].instance_id;
    decision.selected_endpoint = candidates[best_idx].endpoint;
    decision.decision_latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                       metrics::Clock::now() - start)
                                       .count();
    return decision;
}

}  // namespace cachepilot::scheduler