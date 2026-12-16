#include "cachepilot/gateway/cachepilot_router.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using cachepilot::gateway::CachePilotRouter;
using cachepilot::gateway::DispatchResult;
using cachepilot::metrics::Clock;
using cachepilot::metrics::MetricsCollector;
using cachepilot::prefix::CacheTier;
using cachepilot::prefix::PrefixCacheIndex;
using cachepilot::registry::NodeInfo;
using cachepilot::registry::NodeRegistry;
using cachepilot::scheduler::SchedulingConfig;
using cachepilot::scheduler::SchedulingEngine;
using cachepilot::scheduler::SchedulingRequest;
using cachepilot::scheduler::SchedulingStrategy;

namespace {

struct SimStats {
    std::string strategy;
    std::size_t total = 0;
    std::size_t ok = 0;
    std::size_t slo_violations = 0;
    double avg_ttft_ms = 0.0;
    double p95_ttft_ms = 0.0;
    double p99_ttft_ms = 0.0;
    double avg_cache_hit_pct = 0.0;
};

double percentile(std::vector<double> sorted, double q) {
    if (sorted.empty()) return 0.0;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t idx = std::min(
        sorted.size() - 1,
        static_cast<std::size_t>(std::ceil(q * static_cast<double>(sorted.size()))) - 1);
    return sorted[idx];
}

struct WorkloadItem {
    std::string request_id;
    std::vector<std::int32_t> tokens;
    double arrival_ms = 0.0;
    double slo_ttft_ms = 180.0;
};

std::vector<WorkloadItem> build_workload(std::size_t num_requests, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> hot_dist(0.0, 1.0);
    std::vector<WorkloadItem> items;
    items.reserve(num_requests);

    // 512-token shared hot prefix (e.g., system prompt)
    std::vector<std::int32_t> hot_prefix(512);
    std::iota(hot_prefix.begin(), hot_prefix.end(), 1000);

    for (std::size_t i = 0; i < num_requests; ++i) {
        WorkloadItem item;
        item.request_id = "req-" + std::to_string(i);
        item.arrival_ms = static_cast<double>(i) * 16.0;
        item.slo_ttft_ms = 180.0;

        if (hot_dist(rng) < 0.65) {
            // 65% requests share the hot prefix + 64 unique tail tokens
            item.tokens = hot_prefix;
            for (int k = 0; k < 64; ++k) {
                item.tokens.push_back(static_cast<std::int32_t>(100000 + i * 64 + k));
            }
        } else {
            // 35% cold unique prompts (576 tokens)
            item.tokens.resize(576);
            for (std::size_t k = 0; k < 576; ++k) {
                item.tokens[k] = static_cast<std::int32_t>(500000 + i * 1000 + k);
            }
        }
        items.push_back(std::move(item));
    }
    return items;
}

SimStats run_simulation(SchedulingStrategy strategy,
                        const std::vector<WorkloadItem>& workload) {
    const auto t0 = Clock::now();
    NodeRegistry registry(60000ms);
    const std::vector<std::string> node_ids = {"node-0", "node-1", "node-2", "node-3"};
    for (std::size_t i = 0; i < node_ids.size(); ++i) {
        registry.register_node(
            {node_ids[i], "qwen-7b", "127.0.0.1:" + std::to_string(8000 + i)}, t0);
    }

    PrefixCacheIndex index(16);
    // Warm up node-0 with the hot 512-token prefix in Device tier
    std::vector<std::int32_t> hot_prefix(512);
    std::iota(hot_prefix.begin(), hot_prefix.end(), 1000);
    index.insert("qwen-7b", "node-0", CacheTier::Device, hot_prefix);

    MetricsCollector metrics(64);
    SchedulingConfig cfg;
    cfg.strategy = strategy;
    cfg.random_seed = 42;
    SchedulingEngine scheduler(cfg);
    CachePilotRouter router(registry, index, metrics, scheduler);

    std::unordered_map<std::string, double> busy_until_ms;
    for (const auto& id : node_ids) {
        busy_until_ms[id] = 0.0;
    }

    std::vector<double> ttfts;
    ttfts.reserve(workload.size());
    double total_hit_ratio = 0.0;
    std::size_t ok_count = 0;
    std::size_t slo_violations = 0;

    for (const auto& item : workload) {
        const auto sim_now = t0 + std::chrono::milliseconds(static_cast<long long>(item.arrival_ms));
        for (const auto& id : node_ids) {
            const double wait_ms = std::max(0.0, busy_until_ms[id] - item.arrival_ms);
            const auto q_depth = static_cast<std::size_t>(std::ceil(wait_ms / 25.0));
            const double util = std::min(1.0, wait_ms / 250.0);
            metrics.update_node_load(id, q_depth, util, sim_now);
        }

        const SchedulingRequest req{
            item.request_id, "qwen-7b", item.tokens.size(), item.tokens, item.slo_ttft_ms};

        std::size_t matched_tokens = 0;
        const auto res = router.handle_request(
            req,
            [&](const NodeInfo& target, const SchedulingRequest& r) {
                for (const auto& hit : index.query(r.model_id, r.tokens)) {
                    if (hit.instance_id == target.instance_id) {
                        matched_tokens = hit.hits.device_tokens;
                        break;
                    }
                }
                const std::size_t uncached =
                    r.prompt_tokens > matched_tokens ? (r.prompt_tokens - matched_tokens) : 0;
                const double prefill_ms = static_cast<double>(uncached) * 0.08;
                const double wait_ms =
                    std::max(0.0, busy_until_ms[target.instance_id] - item.arrival_ms);
                const double sim_ttft = wait_ms + prefill_ms;
                busy_until_ms[target.instance_id] =
                    std::max(busy_until_ms[target.instance_id], item.arrival_ms) + prefill_ms;
                index.insert(r.model_id, target.instance_id, CacheTier::Device, r.tokens);
                return DispatchResult{true, sim_ttft, ""};
            },
            sim_now);

        if (res.ok) {
            ++ok_count;
            ttfts.push_back(res.observed_ttft_ms);
            if (res.observed_ttft_ms > item.slo_ttft_ms) {
                ++slo_violations;
            }
            total_hit_ratio +=
                static_cast<double>(matched_tokens) / static_cast<double>(item.tokens.size());
        }
    }

    SimStats stats;
    stats.strategy = std::string(cachepilot::scheduler::to_string(strategy));
    stats.total = workload.size();
    stats.ok = ok_count;
    stats.slo_violations = slo_violations;
    stats.avg_ttft_ms =
        ttfts.empty() ? 0.0 : std::accumulate(ttfts.begin(), ttfts.end(), 0.0) / ttfts.size();
    stats.p95_ttft_ms = percentile(ttfts, 0.95);
    stats.p99_ttft_ms = percentile(ttfts, 0.99);
    stats.avg_cache_hit_pct =
        ok_count == 0 ? 0.0 : (total_hit_ratio / static_cast<double>(ok_count)) * 100.0;
    return stats;
}

}  // namespace

int main() {
    const auto workload = build_workload(400, 2026);
    const std::vector<SchedulingStrategy> strategies = {
        SchedulingStrategy::Random,
        SchedulingStrategy::RoundRobin,
        SchedulingStrategy::LeastLoaded,
        SchedulingStrategy::CacheSloAdaptive,
    };

    std::cout << "\nCachePilot Simulation Benchmark (400 requests, SLO TTFT <= 180.0 ms)\n";
    std::cout << "Note: All latency/throughput values below are discrete-event simulated TTFT.\n\n";
    std::cout << std::left << std::setw(20) << "Strategy"
              << std::right << std::setw(8) << "OK"
              << std::setw(12) << "Avg(ms)"
              << std::setw(12) << "P95(ms)"
              << std::setw(12) << "P99(ms)"
              << std::setw(12) << "SLO Viol%"
              << std::setw(12) << "Hit%" << "\n";
    std::cout << std::string(88, '-') << "\n";

    for (const auto s : strategies) {
        const auto st = run_simulation(s, workload);
        const double viol_pct =
            st.ok == 0 ? 0.0 : (static_cast<double>(st.slo_violations) * 100.0 / st.ok);
        std::cout << std::left << std::setw(20) << st.strategy
                  << std::right << std::setw(8) << st.ok
                  << std::fixed << std::setprecision(2)
                  << std::setw(12) << st.avg_ttft_ms
                  << std::setw(12) << st.p95_ttft_ms
                  << std::setw(12) << st.p99_ttft_ms
                  << std::setw(11) << viol_pct << "%"
                  << std::setw(11) << st.avg_cache_hit_pct << "%\n";
    }
    return 0;
}