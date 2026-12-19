#include "cachepilot/gateway/cachepilot_router.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <latch>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace cachepilot;
using gateway::CachePilotRouter;
using gateway::DispatchResult;
using gateway::RouterConfig;
using metrics::Clock;
using metrics::MetricsCollector;
using prefix::CacheTier;
using prefix::PrefixCacheIndex;
using registry::NodeInfo;
using registry::NodeRegistry;
using registry::NodeStatus;
using scheduler::SchedulingEngine;
using scheduler::SchedulingRequest;
using scheduler::SchedulingStrategy;

std::uint64_t constant_hash(std::string_view, std::span<const std::int32_t>) noexcept {
    return 0x1122334455667788ULL;
}

std::vector<std::int32_t> sequence(std::size_t n) {
    std::vector<std::int32_t> values(n);
    std::iota(values.begin(), values.end(), 1);
    return values;
}

TEST(StressPrefix, ConcurrentReadersWritersObserveOnlyCompletePaths) {
    constexpr int writers = 4;
    constexpr int readers = 4;
    constexpr int rounds = 160;
    const auto tokens = sequence(256);
    PrefixCacheIndex index(16, {}, constant_hash);
    std::latch start(writers + readers + 1);
    std::latch seeded(writers);
    std::latch observed(readers);
    std::atomic<int> errors{0};
    std::atomic<int> reads{0};
    std::vector<std::jthread> group;
    for (int w = 0; w < writers; ++w) {
        group.emplace_back([&, id = "worker-" + std::to_string(w)] {
            start.arrive_and_wait();
            index.insert("m", id, CacheTier::Device, tokens);
            seeded.count_down();
            observed.wait();
            for (int i = 0; i < rounds; ++i) {
                if (i % 2 == 0) {
                    if (index.evict("m", id, CacheTier::Device, tokens) != 16) ++errors;
                } else {
                    index.clear_instance(id);
                }
                if (index.insert("m", id, CacheTier::Device, tokens) != 16) ++errors;
            }
        });
    }
    for (int r = 0; r < readers; ++r) {
        group.emplace_back([&] {
            start.arrive_and_wait();
            seeded.wait();
            if (index.query("m", tokens).size() != writers) ++errors;
            observed.count_down();
            for (int i = 0; i < rounds * 2; ++i) {
                const auto hits = index.query("m", tokens);
                if (hits.size() > writers) ++errors;
                std::string previous;
                for (const auto& hit : hits) {
                    const auto& h = hit.hits;
                    if (previous >= hit.instance_id || h.device_tokens != tokens.size() ||
                        h.cpu_local_tokens != tokens.size() || h.cpu_share_tokens != tokens.size() ||
                        h.disk_tokens != tokens.size() || h.total_matched_tokens != tokens.size()) {
                        ++errors;
                    }
                    previous = hit.instance_id;
                }
                if (index.indexed_block_count() > 16) ++errors;
                ++reads;
            }
        });
    }
    start.arrive_and_wait();
    group.clear();
    EXPECT_EQ(reads.load(), readers * rounds * 2);
    EXPECT_EQ(errors.load(), 0);
    EXPECT_EQ(index.query("m", tokens).size(), writers);
    EXPECT_EQ(index.indexed_block_count(), 16U);
}

TEST(StressPrefix, WritersShareAnInstanceWithoutLosingTierBits) {
    PrefixCacheIndex index(4);
    const auto tokens = sequence(128);
    std::latch start(5);
    std::vector<std::jthread> workers;
    for (unsigned i = 0; i < 4; ++i) {
        workers.emplace_back([&, tier = static_cast<CacheTier>(i)] {
            start.arrive_and_wait();
            for (int j = 0; j < 80; ++j) {
                index.evict("m", "one", tier, tokens);
                index.insert("m", "one", tier, tokens);
            }
        });
    }
    start.arrive_and_wait();
    workers.clear();
    for (unsigned i = 0; i < 4; ++i) {
        EXPECT_EQ(index.evict("m", "one", static_cast<CacheTier>(i), tokens), 32U);
    }
    EXPECT_EQ(index.indexed_block_count(), 0U);
}

TEST(StressPrefix, EveryHashCollidesAndBranchLookupRemainsLogarithmic) {
    constexpr int branches = 2048;
    PrefixCacheIndex index(1, {}, constant_hash);
    for (int i = 1; i <= branches; ++i) {
        const std::array<std::int32_t, 3> path{42, i, 7};
        index.insert("m", "a", CacheTier::Device, path);
    }
    const std::array<std::int32_t, 3> other{42, branches, 7};
    index.insert("other", "b", CacheTier::Disk, other);
    EXPECT_EQ(index.indexed_block_count(), 1U + 2U * branches + 3U);
    prefix::PrefixQueryStats stats;
    for (int i = 1; i <= branches; ++i) {
        const std::array<std::int32_t, 3> path{42, i, 7};
        auto hit = index.query_with_stats("m", path, stats);
        ASSERT_EQ(hit.size(), 1U);
        EXPECT_EQ(hit[0].instance_id, "a");
        EXPECT_EQ(hit[0].hits.device_tokens, 3U);
        EXPECT_EQ(stats.blocks_examined, 3U);
        EXPECT_LE(stats.block_key_comparisons, 4U * std::bit_width(2048U) + 8U);
    }
    const std::array<std::int32_t, 3> missing{42, branches + 1, 7};
    auto short_hit = index.query_with_stats("m", missing, stats);
    ASSERT_EQ(short_hit.size(), 1U);
    EXPECT_EQ(short_hit[0].hits.total_matched_tokens, 1U);
    EXPECT_EQ(stats.blocks_examined, 2U);
    auto isolated = index.query("other", other);
    ASSERT_EQ(isolated.size(), 1U);
    EXPECT_EQ(isolated[0].instance_id, "b");
    EXPECT_EQ(isolated[0].hits.device_tokens, 0U);
    index.clear_instance("a");
    EXPECT_EQ(index.indexed_block_count(), 3U);
    EXPECT_TRUE(index.query("m", other).empty());
}

TEST(StressPrefix, MillionTokensLinearWorkEarlyExitAndIterativeDestruction) {
    constexpr std::size_t n = 1U << 20;
    constexpr std::size_t block = 16;
    auto tokens = sequence(n);
    PrefixCacheIndex index(block, {}, constant_hash);
    ASSERT_EQ(index.insert("m", "a", CacheTier::Device, tokens), n / block);
    prefix::PrefixQueryStats full;
    prefix::PrefixQueryStats half;
    auto hit = index.query_with_stats("m", tokens, full);
    auto partial = index.query_with_stats("m", std::span(tokens).first(n / 2), half);
    ASSERT_EQ(hit.size(), 1U);
    ASSERT_EQ(partial.size(), 1U);
    EXPECT_EQ(hit[0].hits.total_matched_tokens, n);
    EXPECT_EQ(partial[0].hits.total_matched_tokens, n / 2);
    EXPECT_EQ(full.blocks_examined, 2 * half.blocks_examined);
    EXPECT_EQ(full.holder_probes, n / block);
    EXPECT_LE(full.block_key_comparisons, 3 * n / block);
    EXPECT_LE(full.block_key_comparisons, 2 * half.block_key_comparisons + 2);
    tokens[block] = -1;
    hit = index.query_with_stats("m", tokens, full);
    ASSERT_EQ(hit.size(), 1U);
    EXPECT_EQ(hit[0].hits.total_matched_tokens, block);
    EXPECT_EQ(full.blocks_examined, 2U);
    tokens.push_back(0);
    EXPECT_THROW(index.insert("m", "a", CacheTier::Device, tokens), std::length_error);
    EXPECT_THROW(index.query("m", tokens), std::length_error);
    EXPECT_EQ(index.indexed_block_count(), n / block);
    // Deliberately leave the whole chain alive until ~PrefixCacheIndex().
}

class PausedQuery final : public prefix::CacheQuery {
public:
    mutable std::latch entered{1};
    mutable std::latch release{1};
    mutable std::atomic<int> calls{0};

    prefix::CacheQueryResult query(std::string_view,
                                   std::span<const std::int32_t> tokens) const override {
        ++calls;
        entered.count_down();
        release.wait();
        const auto n = tokens.size();
        return {true, {{"a", {n, n, n, n, n}}}, {}};
    }
};

TEST(StressRouting, OfflineDuringLookupReselectsWithoutSpendingDispatchRetry) {
    NodeRegistry registry(30s);
    ASSERT_TRUE(registry.register_node({"a", "m", "old"}));
    PrefixCacheIndex index;
    MetricsCollector metrics;
    SchedulingEngine scheduler;
    auto paused = std::make_shared<PausedQuery>();
    RouterConfig config;
    config.owned_cache_query = paused;
    config.max_retries = 0;
    CachePilotRouter router(registry, index, metrics, scheduler, config);
    const auto tokens = sequence(32);
    const SchedulingRequest request{"r", "m", 32, tokens, 180};
    gateway::RouteResult result;
    std::string endpoint;
    std::jthread worker([&] {
        result = router.handle_request(request, [&](const auto& node, const auto&) {
            endpoint = node.endpoint;
            return DispatchResult{true, 3, {}};
        });
    });
    paused->entered.wait();
    const bool removed = registry.unregister_node("a");
    const bool joined = registry.register_node({"b", "m", "new"});
    paused->release.count_down();
    worker.join();
    EXPECT_TRUE(removed && joined);
    EXPECT_TRUE(result.ok);
    EXPECT_EQ(endpoint, "new");
    EXPECT_EQ(result.attempts, 1U);
    EXPECT_EQ(result.decision_trace.size(), 2U);
    EXPECT_EQ(result.fallback_reason, "candidate_changed");
    EXPECT_EQ(paused->calls.load(), 1);
    EXPECT_FALSE(metrics.get_metrics("a"));
}

TEST(StressRouting, ExpirationDuringLookupAndHeartbeatRecoveryUseLiveTime) {
    const auto t0 = Clock::time_point{};
    NodeRegistry registry(10ms);
    ASSERT_TRUE(registry.register_node({"a", "m", "first"}, t0));
    ASSERT_TRUE(registry.register_node({"b", "m", "second"}, t0));
    PrefixCacheIndex index;
    MetricsCollector metrics;
    SchedulingEngine scheduler;
    auto paused = std::make_shared<PausedQuery>();
    RouterConfig config;
    std::atomic<int> elapsed_ms{0};
    config.clock = [&] { return t0 + std::chrono::milliseconds(elapsed_ms.load()); };
    config.owned_cache_query = paused;
    CachePilotRouter router(registry, index, metrics, scheduler, config);
    const auto tokens = sequence(32);
    const SchedulingRequest request{"r", "m", 32, tokens, 180};
    gateway::RouteResult result;
    std::jthread worker([&] {
        result = router.handle_request(request, [](const auto&, const auto&) {
            return DispatchResult{true, 5, {}};
        });
    });
    paused->entered.wait();
    EXPECT_TRUE(registry.heartbeat("b", t0 + 10ms));
    elapsed_ms.store(11);
    paused->release.count_down();
    worker.join();
    EXPECT_TRUE(result.ok);
    EXPECT_EQ(result.final_instance_id, "b");
    EXPECT_EQ(result.attempts, 1U);
    EXPECT_EQ(registry.sweep_expired(t0 + 11ms), 1U);
    EXPECT_TRUE(registry.heartbeat("a", t0 + 12ms));
    EXPECT_EQ(registry.get_healthy_candidates("m", t0 + 12ms).size(), 2U);
}

TEST(StressRouting, ReplacementSurvivesOldFailureAndRetryFindsNewNode) {
    const auto now = Clock::now();
    NodeRegistry registry(5s);
    ASSERT_TRUE(registry.register_node({"a", "m", "old"}, now));
    ASSERT_TRUE(registry.register_node({"b", "m", "removed"}, now));
    PrefixCacheIndex index;
    MetricsCollector metrics;
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);
    const auto tokens = sequence(32);
    const SchedulingRequest req{"r", "m", 32, tokens, 180};
    const auto result = router.handle_request(req, [&](const NodeInfo& target, const auto&) {
        if (target.instance_id == "a") {
            EXPECT_TRUE(registry.register_node({"a", "m", "replacement"}, now));
            EXPECT_TRUE(registry.unregister_node("b"));
            EXPECT_TRUE(registry.register_node({"c", "m", "fresh"}, now));
            return DispatchResult{false, 0, "old failure"};
        }
        return DispatchResult{true, 7, {}};
    }, now);
    ASSERT_TRUE(result.ok);
    EXPECT_EQ(result.attempts, 2U);
    EXPECT_EQ(result.final_instance_id, "c");
    ASSERT_EQ(result.decision_trace.size(), 2U);
    EXPECT_EQ(result.decision_trace.back().selected_endpoint, "fresh");
    const auto replacement = registry.get_node("a");
    ASSERT_TRUE(replacement);
    EXPECT_EQ(replacement->status, NodeStatus::Healthy);
    EXPECT_EQ(replacement->endpoint, "replacement");
}

TEST(StressMetrics, InflightPlateauAndConcurrentLoadSnapshotsAreConsistent) {
    constexpr int writers = 6;
    constexpr int rounds = 512;
    constexpr int readers = 2;
    MetricsCollector metrics(writers * rounds);
    const auto start_time = Clock::now();
    std::latch start(writers + readers + 1);
    std::latch in_flight(writers);
    std::latch resume(1);
    std::atomic<int> errors{0};
    std::vector<std::jthread> group;
    for (int w = 0; w < writers; ++w) {
        group.emplace_back([&, w] {
            start.arrive_and_wait();
            metrics.on_request_dispatched("one");
            in_flight.count_down();
            resume.wait();
            for (int j = 0; j < rounds; ++j) {
                const auto now = start_time + std::chrono::milliseconds(j);
                const auto depth = static_cast<std::size_t>(w + 1);
                metrics.update_node_load("one", depth, static_cast<double>(depth) / 8, now);
                auto lease = metrics.begin_dispatch("one");
                lease.finish(w + 1.0, now);
            }
            metrics.on_request_finished("one");
        });
    }
    for (int i = 0; i < readers; ++i) {
        group.emplace_back([&] {
            start.arrive_and_wait();
            resume.wait();
            auto latest = Clock::time_point::min();
            for (int j = 0; j < rounds; ++j) {
                const auto s = metrics.get_load("one");
                if (!s || s->inflight_requests > writers * 2) {
                    ++errors;
                    continue;
                }
                if (s->has_load) {
                    if (s->load_updated_at < latest ||
                        s->gpu_utilization != static_cast<double>(s->queue_depth) / 8) ++errors;
                    latest = s->load_updated_at;
                }
                if (j % 64 == 0) {
                    const auto snapshot = metrics.get_metrics("one");
                    if (!snapshot || snapshot->ttft_sample_count > writers * rounds ||
                        snapshot->recent_avg_ttft_ms > writers ||
                        snapshot->recent_p95_ttft_ms > writers) ++errors;
                }
            }
        });
    }
    start.arrive_and_wait();
    in_flight.wait();
    const auto peak = metrics.get_load("one");
    resume.count_down();
    group.clear();
    ASSERT_TRUE(peak);
    EXPECT_EQ(peak->inflight_requests, writers);
    EXPECT_EQ(errors.load(), 0);
    const auto done = metrics.get_metrics("one");
    ASSERT_TRUE(done);
    EXPECT_EQ(done->inflight_requests, 0U);
    EXPECT_EQ(done->ttft_sample_count, writers * rounds);
    EXPECT_DOUBLE_EQ(done->recent_avg_ttft_ms, 3.5);
    EXPECT_DOUBLE_EQ(done->recent_p95_ttft_ms, 6);
    EXPECT_EQ(done->load_updated_at, start_time + std::chrono::milliseconds(rounds - 1));
}

TEST(StressMetrics, DetachedLeaseCannotDecrementOrRecordIntoRecreatedInstance) {
    MetricsCollector metrics;
    std::latch pinned(1);
    std::latch replaced(1);
    std::jthread old([&] {
        auto dispatch = metrics.begin_dispatch("same", 1);
        pinned.count_down();
        replaced.wait();
        dispatch.finish(999);
    });
    pinned.wait();
    EXPECT_TRUE(metrics.remove_instance("same"));
    auto current = metrics.begin_dispatch("same", 2);
    replaced.count_down();
    old.join();
    ASSERT_TRUE(current);
    const auto during = metrics.get_metrics("same");
    ASSERT_TRUE(during);
    EXPECT_EQ(during->inflight_requests, 1U);
    EXPECT_EQ(during->ttft_sample_count, 0U);
    current.finish(17);
    const auto after = metrics.get_metrics("same");
    ASSERT_TRUE(after);
    EXPECT_EQ(after->inflight_requests, 0U);
    EXPECT_EQ(after->ttft_sample_count, 1U);
    EXPECT_DOUBLE_EQ(after->recent_avg_ttft_ms, 17);
    EXPECT_FALSE(metrics.begin_dispatch("same", 1));
}

TEST(StressRouting, ConcurrentRoundRobinHasExactTotals) {
    constexpr int workers = 6;
    constexpr int rounds = 300;
    scheduler::SchedulingConfig settings;
    settings.strategy = SchedulingStrategy::RoundRobin;
    SchedulingEngine scheduler(settings);
    PrefixCacheIndex index;
    MetricsCollector metrics;
    const std::vector<NodeInfo> candidates{{"a", "m", "1"}, {"b", "m", "2"}, {"c", "m", "3"}};
    const auto tokens = sequence(16);
    const SchedulingRequest request{"r", "m", 16, tokens, 180};
    std::array<std::atomic<int>, 3> totals{};
    std::atomic<int> errors{0};
    std::latch start(workers);
    std::vector<std::jthread> group;
    for (int i = 0; i < workers; ++i) {
        group.emplace_back([&] {
            start.arrive_and_wait();
            for (int j = 0; j < rounds; ++j) {
                const auto d = scheduler.select(request, candidates, index, metrics);
                if (!d.success || d.selected_instance_id.size() != 1 ||
                    d.selected_instance_id[0] < 'a' || d.selected_instance_id[0] > 'c') {
                    ++errors;
                } else {
                    ++totals[static_cast<std::size_t>(d.selected_instance_id[0] - 'a')];
                }
            }
        });
    }
    group.clear();
    EXPECT_EQ(errors.load(), 0);
    for (auto& count : totals) EXPECT_EQ(count.load(), workers * rounds / 3);
}

TEST(StressRouting, StrategyAndAvailabilityChangesDoNotLeakInflight) {
    const auto now = Clock::now();
    NodeRegistry registry(30s);
    PrefixCacheIndex index;
    MetricsCollector metrics;
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);
    const auto tokens = sequence(64);
    const SchedulingRequest request{"r", "m", 64, tokens, 180};
    ASSERT_TRUE(registry.register_node({"a", "m", "first"}, now));
    ASSERT_TRUE(registry.register_node({"b", "m", "second"}, now));
    index.insert("m", "b", CacheTier::Device, tokens);
    std::atomic<int> errors{0};
    std::latch start(5);
    std::vector<std::jthread> group;
    group.emplace_back([&] {
        start.arrive_and_wait();
        for (int i = 0; i < 1500; ++i) {
            router.set_cache_index_available(i % 3 != 0);
            scheduler.set_strategy(static_cast<SchedulingStrategy>(i % 4));
            if (i % 8 == 0) std::this_thread::yield();
        }
    });
    for (int i = 0; i < 4; ++i) {
        group.emplace_back([&] {
            start.arrive_and_wait();
            for (int j = 0; j < 150; ++j) {
                const auto result = router.handle_request(request, [](const auto&, const auto&) {
                    return DispatchResult{true, 1, {}};
                }, now);
                if (!result.ok || result.attempts != 1 || result.decision_trace.size() != 1 ||
                    (result.final_instance_id != "a" && result.final_instance_id != "b")) {
                    ++errors;
                    continue;
                }
                if (result.fallback_reason == "cache_index_unavailable") {
                    for (const auto& score : result.decision_trace.front().candidate_scores) {
                        if (score.matched_tokens) ++errors;
                    }
                }
            }
        });
    }
    group.clear();
    EXPECT_EQ(errors.load(), 0);
    for (const auto* id : {"a", "b"}) {
        if (const auto load = metrics.get_load(id)) {
            EXPECT_EQ(load->inflight_requests, 0U);
        }
    }
}

}  // namespace
