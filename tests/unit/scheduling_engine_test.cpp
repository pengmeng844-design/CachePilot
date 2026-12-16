#include "cachepilot/scheduler/scheduling_engine.hpp"

#include <gtest/gtest.h>

#include <numeric>
#include <vector>

using cachepilot::metrics::Clock;
using cachepilot::metrics::MetricsCollector;
using cachepilot::prefix::CacheTier;
using cachepilot::prefix::PrefixCacheIndex;
using cachepilot::registry::NodeInfo;
using cachepilot::scheduler::SchedulingConfig;
using cachepilot::scheduler::SchedulingEngine;
using cachepilot::scheduler::SchedulingRequest;
using cachepilot::scheduler::SchedulingStrategy;

namespace {

std::vector<NodeInfo> make_candidates() {
    const auto now = Clock::now();
    return {
        {"node-a", "qwen-7b", "127.0.0.1:8001", {}, now},
        {"node-b", "qwen-7b", "127.0.0.1:8002", {}, now},
        {"node-c", "qwen-7b", "127.0.0.1:8003", {}, now},
    };
}

std::vector<std::int32_t> make_tokens(std::size_t count) {
    std::vector<std::int32_t> tokens(count);
    std::iota(tokens.begin(), tokens.end(), 1);
    return tokens;
}

}  // namespace

TEST(SchedulingEngineTest, ReturnsFallbackWhenNoCandidates) {
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    SchedulingEngine engine;

    const auto tokens = make_tokens(32);
    const SchedulingRequest req{"req-1", "qwen-7b", 32, tokens, 200.0};
    const auto decision = engine.select(req, {}, index, metrics);

    EXPECT_FALSE(decision.success);
    EXPECT_TRUE(decision.fallback_used);
    EXPECT_EQ(decision.fallback_reason, "no_healthy_candidates");
}

TEST(SchedulingEngineTest, RoundRobinCyclesThroughCandidates) {
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    SchedulingConfig cfg;
    cfg.strategy = SchedulingStrategy::RoundRobin;
    SchedulingEngine engine(cfg);

    const auto candidates = make_candidates();
    const auto tokens = make_tokens(16);
    const SchedulingRequest req{"req-rr", "qwen-7b", 16, tokens, 200.0};

    EXPECT_EQ(engine.select(req, candidates, index, metrics).selected_instance_id, "node-a");
    EXPECT_EQ(engine.select(req, candidates, index, metrics).selected_instance_id, "node-b");
    EXPECT_EQ(engine.select(req, candidates, index, metrics).selected_instance_id, "node-c");
    EXPECT_EQ(engine.select(req, candidates, index, metrics).selected_instance_id, "node-a");
}

TEST(SchedulingEngineTest, LeastLoadedPicksLowestPending) {
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    const auto now = Clock::now();
    metrics.update_node_load("node-a", 3, 0.7, now);
    metrics.update_node_load("node-b", 1, 0.4, now);
    metrics.update_node_load("node-c", 0, 0.1, now);

    SchedulingConfig cfg;
    cfg.strategy = SchedulingStrategy::LeastLoaded;
    SchedulingEngine engine(cfg);

    const auto candidates = make_candidates();
    const auto tokens = make_tokens(16);
    const SchedulingRequest req{"req-ll", "qwen-7b", 16, tokens, 200.0};

    const auto decision = engine.select(req, candidates, index, metrics, now);
    EXPECT_TRUE(decision.success);
    EXPECT_EQ(decision.selected_instance_id, "node-c");
}

TEST(SchedulingEngineTest, CacheSloAdaptivePrefersCachedNodeWhenIdle) {
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    const auto now = Clock::now();
    const auto tokens = make_tokens(32);

    index.insert("qwen-7b", "node-b", CacheTier::Device, tokens);
    metrics.update_node_load("node-a", 0, 0.1, now);
    metrics.update_node_load("node-b", 0, 0.1, now);
    metrics.update_node_load("node-c", 0, 0.1, now);

    SchedulingEngine engine;
    const SchedulingRequest req{"req-cache", "qwen-7b", 32, tokens, 200.0};
    const auto decision = engine.select(req, make_candidates(), index, metrics, now);

    EXPECT_TRUE(decision.success);
    EXPECT_EQ(decision.selected_instance_id, "node-b");
    ASSERT_EQ(decision.candidate_scores.size(), 3U);
    EXPECT_EQ(decision.candidate_scores[1].matched_tokens, 32U);
}

TEST(SchedulingEngineTest, CacheSloAdaptiveAvoidsHotOverloadedNodeToProtectSlo) {
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    const auto now = Clock::now();
    const auto tokens = make_tokens(32);

    // node-a has 100% Device cache hit, but 20 queued requests (~500ms > 200ms SLO)
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);
    metrics.update_node_load("node-a", 20, 0.95, now);

    // node-b has 0 cache hit, but completely idle (~2.56ms recompute << 200ms SLO)
    metrics.update_node_load("node-b", 0, 0.10, now);
    metrics.update_node_load("node-c", 5, 0.50, now);

    SchedulingEngine engine;
    const SchedulingRequest req{"req-slo", "qwen-7b", 32, tokens, 200.0};
    const auto decision = engine.select(req, make_candidates(), index, metrics, now);

    EXPECT_TRUE(decision.success);
    EXPECT_EQ(decision.selected_instance_id, "node-b");
}

TEST(SchedulingEngineTest, TierCostAwarenessPrefersDeviceOverSlowDisk) {
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    const auto now = Clock::now();
    const auto tokens = make_tokens(32);

    index.insert("qwen-7b", "node-a", CacheTier::Disk, tokens);
    index.insert("qwen-7b", "node-b", CacheTier::Device, tokens);
    metrics.update_node_load("node-a", 0, 0.1, now);
    metrics.update_node_load("node-b", 0, 0.1, now);
    metrics.update_node_load("node-c", 0, 0.1, now);

    SchedulingEngine engine;
    const SchedulingRequest req{"req-tier", "qwen-7b", 32, tokens, 200.0};
    const auto decision = engine.select(req, make_candidates(), index, metrics, now);

    EXPECT_TRUE(decision.success);
    EXPECT_EQ(decision.selected_instance_id, "node-b");
}