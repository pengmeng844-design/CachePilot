#include "cachepilot/gateway/cachepilot_router.hpp"

#include <algorithm>
#include <charconv>
#include <string_view>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <list>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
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

constexpr std::size_t kRequestCount = 500;
constexpr std::size_t kPrefixGroupCount = 8;
constexpr std::size_t kPrefixTokens = 1792;
constexpr std::size_t kTailTokens = 256;
constexpr std::size_t kPromptTokens = kPrefixTokens + kTailTokens;
struct Scenario {
    std::size_t capacity = 2;
    double arrival = 32.0;
    bool skewed = false;
};
constexpr double kSloMs = 180.0;
constexpr double kPrefillMsPerToken = 0.08;
constexpr char kModelId[] = "qwen-7b";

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

struct WorkloadItem {
    std::string request_id;
    std::vector<std::int32_t> tokens;
    int prefix_group = -1;
    double arrival_ms = 0.0;
    double slo_ttft_ms = kSloMs;
};

struct NodeLru {
    std::list<int> most_recent_first;
    std::unordered_map<int, std::list<int>::iterator> positions;
};

using PendingCache =
    std::multimap<double, std::pair<std::string, int>>;

template <typename Callback>
void release_completed_cache(
    PendingCache& pending_cache,
    double now_ms,
    Callback on_ready) {
    while (!pending_cache.empty() &&
           pending_cache.begin()->first <= now_ms) {
        const auto event = pending_cache.begin()->second;
        pending_cache.erase(pending_cache.begin());
        on_ready(event.first, event.second);
    }
}

double percentile(std::vector<double> values, double q) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const auto index = static_cast<std::size_t>(
        std::ceil(q * static_cast<double>(values.size()))) - 1;
    return values[std::min(index, values.size() - 1)];
}

std::vector<std::vector<std::int32_t>> make_prefix_groups() {
    std::vector<std::vector<std::int32_t>> groups(kPrefixGroupCount);
    for (std::size_t group = 0; group < kPrefixGroupCount; ++group) {
        auto& prefix = groups[group];
        prefix.resize(kPrefixTokens);
        const auto first_token =
            static_cast<std::int32_t>(1000 + group * 10000);
        std::iota(prefix.begin(), prefix.end(), first_token);
    }
    return groups;
}

std::vector<WorkloadItem> build_workload(
    const std::vector<std::vector<std::int32_t>>& prefixes,
    std::uint64_t seed, const Scenario& scenario) {
    std::mt19937_64 rng(seed);

    auto choose_group = scenario.skewed
        ? std::discrete_distribution<int>{35, 20, 13, 10, 8, 6, 5, 3}
        : std::discrete_distribution<int>{1, 1, 1, 1, 1, 1, 1, 1};
    std::uniform_real_distribution<double> hot_or_cold(0.0, 1.0);

    std::vector<WorkloadItem> workload;
    workload.reserve(kRequestCount);

    for (std::size_t i = 0; i < kRequestCount; ++i) {
        WorkloadItem item;
        item.request_id = "req-" + std::to_string(i);
        item.arrival_ms = static_cast<double>(i) * scenario.arrival;

        if (hot_or_cold(rng) < 0.80) {
            item.prefix_group = choose_group(rng);
            item.tokens =
                prefixes[static_cast<std::size_t>(item.prefix_group)];
            item.tokens.reserve(kPromptTokens);

            for (std::size_t k = 0; k < kTailTokens; ++k) {
                item.tokens.push_back(static_cast<std::int32_t>(
                    2000000 + i * kTailTokens + k));
            }
        } else {
            item.tokens.resize(kPromptTokens);
            const auto first_token =
                static_cast<std::int32_t>(3000000 + i * kPromptTokens);
            std::iota(
                item.tokens.begin(),
                item.tokens.end(),
                first_token);
        }

        workload.push_back(std::move(item));
    }

    return workload;
}

void touch_lru(NodeLru& lru, int group) {
    const auto found = lru.positions.find(group);
    if (found == lru.positions.end()) return;

    lru.most_recent_first.splice(
        lru.most_recent_first.begin(),
        lru.most_recent_first,
        found->second);
    found->second = lru.most_recent_first.begin();
}

void remember_prefix(
    NodeLru& lru,
    int group,
    const std::string& node_id,
    const std::vector<std::vector<std::int32_t>>& prefixes,
    PrefixCacheIndex& index, const Scenario& scenario = {}) {
    if (lru.positions.contains(group)) {
        touch_lru(lru, group);
        return;
    }

    if (lru.most_recent_first.size() >= scenario.capacity) {
        const int evicted_group = lru.most_recent_first.back();
        index.evict(
            kModelId,
            node_id,
            CacheTier::Device,
            prefixes[static_cast<std::size_t>(evicted_group)]);
        lru.positions.erase(evicted_group);
        lru.most_recent_first.pop_back();
    }

    index.insert(
        kModelId,
        node_id,
        CacheTier::Device,
        prefixes[static_cast<std::size_t>(group)]);
    lru.most_recent_first.push_front(group);
    lru.positions[group] = lru.most_recent_first.begin();
}

// 使用与正式模拟相同的事件处理函数，检查缓存生效时间。
bool test_cache_timing() {
    const auto prefixes = make_prefix_groups();
    PrefixCacheIndex index(16);
    NodeLru lru;
    PendingCache pending_cache;

    pending_cache.emplace(
        100.0,
        std::make_pair(std::string("node-0"), 0));

    const auto apply_cache = [&](const std::string& node_id, int group) {
        remember_prefix(lru, group, node_id, prefixes, index);
    };

    release_completed_cache(pending_cache, 99.0, apply_cache);
    if (!index.query(kModelId, prefixes[0]).empty()) {
        std::cerr << "Cache became visible before completion\n";
        return false;
    }

    release_completed_cache(pending_cache, 100.0, apply_cache);
    for (const auto& hit : index.query(kModelId, prefixes[0])) {
        if (hit.instance_id == "node-0" &&
            hit.hits.device_tokens >= kPrefixTokens) {
            return true;
        }
    }

    std::cerr << "Cache was not visible after completion\n";
    return false;
}

SimStats run_simulation(
    SchedulingStrategy strategy,
    const std::vector<WorkloadItem>& workload,
    const std::vector<std::vector<std::int32_t>>& prefixes, const Scenario& scenario) {
    const auto start = Clock::now();
    NodeRegistry registry(60000ms);
    const std::vector<std::string> node_ids = {
        "node-0", "node-1", "node-2", "node-3"
    };

    for (std::size_t i = 0; i < node_ids.size(); ++i) {
        registry.register_node(
            {node_ids[i],
             kModelId,
             "127.0.0.1:" + std::to_string(8000 + i)},
            start);
    }

    PrefixCacheIndex index(16);
    MetricsCollector metrics(64);

    SchedulingConfig config;
    config.strategy = strategy;
    config.random_seed = 42;
    config.prefill_ms_per_token = kPrefillMsPerToken;

    SchedulingEngine scheduler(config);
    CachePilotRouter router(registry, index, metrics, scheduler);

    std::unordered_map<std::string, double> busy_until_ms;
    std::unordered_map<std::string, NodeLru> node_lrus;
    PendingCache pending_cache;

    for (const auto& id : node_ids) {
        busy_until_ms[id] = 0.0;
        node_lrus.emplace(id, NodeLru{});
    }

    std::vector<double> ttfts;
    ttfts.reserve(workload.size());

    double total_hit_ratio = 0.0;
    std::size_t ok_count = 0;
    std::size_t slo_violations = 0;

    for (const auto& item : workload) {
        release_completed_cache(
            pending_cache,
            item.arrival_ms,
            [&](const std::string& node_id, int group) {
                remember_prefix(
                    node_lrus.at(node_id),
                    group,
                    node_id,
                    prefixes,
                    index, scenario);
            });

        const auto now = start + std::chrono::milliseconds(
            static_cast<long long>(item.arrival_ms));

        for (const auto& id : node_ids) {
            const double wait_ms =
                std::max(0.0, busy_until_ms[id] - item.arrival_ms);
            const auto queue_depth =
                static_cast<std::size_t>(
                    std::ceil(wait_ms / 25.0));
            const double utilization =
                std::min(1.0, wait_ms / 250.0);

            metrics.update_node_load(
                id, queue_depth, utilization, now);
        }

        const SchedulingRequest request{
            item.request_id,
            kModelId,
            item.tokens.size(),
            item.tokens,
            item.slo_ttft_ms
        };

        std::size_t matched_tokens = 0;
        std::string selected_node;

        const auto result = router.handle_request(
            request,
            [&](const NodeInfo& target,
                const SchedulingRequest& routed) {
                selected_node = target.instance_id;

                for (const auto& hit :
                     index.query(routed.model_id, routed.tokens)) {
                    if (hit.instance_id == target.instance_id) {
                        matched_tokens =
                            hit.hits.device_tokens;
                        break;
                    }
                }

                const std::size_t uncached =
                    routed.prompt_tokens > matched_tokens
                        ? routed.prompt_tokens - matched_tokens
                        : 0;

                const double prefill_ms =
                    static_cast<double>(uncached) *
                    kPrefillMsPerToken;

                const double queue_wait_ms = std::max(
                    0.0,
                    busy_until_ms[target.instance_id] -
                        item.arrival_ms);

                const double simulated_ttft_ms =
                    queue_wait_ms + prefill_ms;

                busy_until_ms[target.instance_id] =
                    std::max(
                        busy_until_ms[target.instance_id],
                        item.arrival_ms) + prefill_ms;

                if (item.prefix_group >= 0 &&
                    matched_tokens < kPrefixTokens) {
                    pending_cache.emplace(
                        busy_until_ms[target.instance_id],
                        std::make_pair(
                            target.instance_id,
                            item.prefix_group));
                }

                return DispatchResult{
                    true, simulated_ttft_ms, ""};
            },
            now);

        if (!result.ok) continue;

        ++ok_count;
        ttfts.push_back(result.observed_ttft_ms);

        if (result.observed_ttft_ms > item.slo_ttft_ms) {
            ++slo_violations;
        }

        total_hit_ratio +=
            static_cast<double>(matched_tokens) /
            static_cast<double>(item.tokens.size());

        if (item.prefix_group >= 0 &&
            !selected_node.empty() &&
            matched_tokens >= kPrefixTokens) {
            touch_lru(
                node_lrus.at(selected_node),
                item.prefix_group);
        }
    }

    SimStats stats;
    stats.strategy =
        std::string(cachepilot::scheduler::to_string(strategy));
    stats.total = workload.size();
    stats.ok = ok_count;
    stats.slo_violations = slo_violations;

    stats.avg_ttft_ms = ttfts.empty()
        ? 0.0
        : std::accumulate(ttfts.begin(), ttfts.end(), 0.0) /
              static_cast<double>(ttfts.size());

    stats.p95_ttft_ms = percentile(ttfts, 0.95);
    stats.p99_ttft_ms = percentile(ttfts, 0.99);

    stats.avg_cache_hit_pct = ok_count == 0
        ? 0.0
        : (total_hit_ratio /
           static_cast<double>(ok_count)) * 100.0;

    return stats;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") {
        if (!test_cache_timing()) return 1;
        std::cout << "Cache timing test passed\n";
        return 0;
    }

    if (argc > 3) {
        std::cerr << "Usage: cachepilot_bench [seed [scenario]|--self-test]\n";
        return 1;
    }

    std::uint64_t seed = 2026;
    if (argc >= 2) {
        const std::string_view raw(argv[1]);
        const auto end = raw.data() + raw.size();
        const auto parsed = std::from_chars(raw.data(), end, seed);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            std::cerr << "Invalid seed: " << argv[1] << "\n";
            return 1;
        }
    }

    const auto prefixes = make_prefix_groups();
    Scenario scenario;
    if (argc == 3) {
        const std::string_view name(argv[2]);
        if (name == "arrival_16ms") scenario = {2, 16.0, true};
        else if (name == "arrival_32ms_uniform_capacity8") scenario.capacity = 8;
        else if (name != "arrival_32ms_uniform_capacity2") {
            std::cerr << "Unknown scenario\n";
            return 1;
        }
    }
    const auto workload = build_workload(prefixes, seed, scenario);

    const std::vector<SchedulingStrategy> strategies = {
        SchedulingStrategy::Random,
        SchedulingStrategy::RoundRobin,
        SchedulingStrategy::LeastLoaded,
        SchedulingStrategy::CacheSloAdaptive,
    };

    std::cout
        << "\nCachePilot High-Pressure Simulation Benchmark ("
        << kRequestCount << " requests, "
        << kPromptTokens << " tokens, "
        << kPrefixGroupCount << (scenario.skewed ? " skewed" : "") << " prefix groups)\n";

    std::cout
        << "Workload seed: " << seed << "\n";

    std::cout
        << "SLO TTFT <= " << kSloMs
        << " ms; arrival interval "
        << scenario.arrival
        << " ms; LRU capacity "
        << scenario.capacity
        << " prefix groups per node.\n";

    std::cout
        << "All latency values are discrete-event simulated, "
           "not real model measurements.\n\n";

    std::cout << std::left << std::setw(20) << "Strategy"
              << std::right << std::setw(8) << "OK"
              << std::setw(12) << "Avg(ms)"
              << std::setw(12) << "P95(ms)"
              << std::setw(12) << "P99(ms)"
              << std::setw(12) << "SLO Viol%"
              << std::setw(12) << "Hit%" << "\n";

    std::cout << std::string(88, '-') << "\n";

    for (const auto strategy : strategies) {
        const auto stats =
            run_simulation(strategy, workload, prefixes, scenario);

        const double violation_pct = stats.ok == 0
            ? 0.0
            : static_cast<double>(stats.slo_violations) *
                  100.0 / static_cast<double>(stats.ok);

        std::cout << std::left << std::setw(20)
                  << stats.strategy
                  << std::right << std::setw(8)
                  << stats.ok
                  << std::fixed << std::setprecision(2)
                  << std::setw(12)
                  << stats.avg_ttft_ms
                  << std::setw(12)
                  << stats.p95_ttft_ms
                  << std::setw(12)
                  << stats.p99_ttft_ms
                  << std::setw(11)
                  << violation_pct << "%"
                  << std::setw(11)
                  << stats.avg_cache_hit_pct << "%\n";
    }

    return 0;
}