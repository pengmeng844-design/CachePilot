#include "cachepilot/gateway/cachepilot_router.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <numeric>
#include <vector>

using namespace std::chrono_literals;
using cachepilot::gateway::CachePilotRouter;
using cachepilot::gateway::DispatchResult;
using cachepilot::gateway::RouterConfig;
using cachepilot::metrics::Clock;
using cachepilot::metrics::MetricsCollector;
using cachepilot::prefix::CacheTier;
using cachepilot::prefix::PrefixCacheIndex;
using cachepilot::registry::NodeInfo;
using cachepilot::registry::NodeRegistry;
using cachepilot::registry::NodeStatus;
using cachepilot::scheduler::SchedulingEngine;
using cachepilot::scheduler::SchedulingRequest;

namespace {

std::vector<std::int32_t> make_tokens(std::size_t n) {
    std::vector<std::int32_t> t(n);
    std::iota(t.begin(), t.end(), 1);
    return t;
}

}  // namespace

TEST(CachePilotRouterTest, RejectsInvalidRequest) {
    NodeRegistry registry(5000ms);
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const auto tokens = make_tokens(16);
    const SchedulingRequest bad_req{"", "qwen-7b", 16, tokens, 200.0};
    const auto res = router.handle_request(
        bad_req, [](const NodeInfo&, const SchedulingRequest&) {
            return DispatchResult{true, 10.0, ""};
        });

    EXPECT_FALSE(res.ok);
    EXPECT_TRUE(res.fallback_used);
    EXPECT_EQ(res.fallback_reason, "invalid_request");
}

TEST(CachePilotRouterTest, FailsGracefullyWhenNoHealthyNodes) {
    NodeRegistry registry(5000ms);
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const auto tokens = make_tokens(16);
    const SchedulingRequest req{"req-empty", "qwen-7b", 16, tokens, 200.0};
    const auto res = router.handle_request(
        req, [](const NodeInfo&, const SchedulingRequest&) {
            return DispatchResult{true, 10.0, ""};
        });

    EXPECT_FALSE(res.ok);
    EXPECT_TRUE(res.fallback_used);
    EXPECT_EQ(res.fallback_reason, "no_healthy_candidates");
}

TEST(CachePilotRouterTest, EndToEndHappyPathUpdatesMetricsAndInflight) {
    const auto t0 = Clock::now();
    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node({"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    metrics.update_node_load("node-a", 0, 0.1, t0);
    metrics.update_node_load("node-b", 0, 0.1, t0);

    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    std::size_t inflight_during_call = 0;
    const SchedulingRequest req{"req-ok", "qwen-7b", 32, tokens, 200.0};
    const auto res = router.handle_request(
        req,
        [&](const NodeInfo& target, const SchedulingRequest&) {
            const auto snap = metrics.get_metrics(target.instance_id);
            if (snap.has_value()) {
                inflight_during_call = snap->inflight_requests;
            }
            return DispatchResult{true, 42.5, ""};
        },
        t0);

    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.final_instance_id, "node-a");
    EXPECT_EQ(res.attempts, 1U);
    EXPECT_FALSE(res.fallback_used);
    EXPECT_EQ(inflight_during_call, 1U);
    EXPECT_DOUBLE_EQ(res.observed_ttft_ms, 42.5);

    const auto after = metrics.get_metrics("node-a");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->inflight_requests, 0U);
    EXPECT_DOUBLE_EQ(after->recent_avg_ttft_ms, 42.5);
}

TEST(CachePilotRouterTest, ReroutesOnPrimaryFailureAndMarksNodeUnhealthy) {
    const auto t0 = Clock::now();
    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node({"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const SchedulingRequest req{"req-failover", "qwen-7b", 32, tokens, 200.0};
    const auto res = router.handle_request(
        req,
        [](const NodeInfo& target, const SchedulingRequest&) {
            if (target.instance_id == "node-a") {
                return DispatchResult{false, 0.0, "connection refused"};
            }
            return DispatchResult{true, 65.0, ""};
        },
        t0);

    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.final_instance_id, "node-b");
    EXPECT_EQ(res.attempts, 2U);
    EXPECT_TRUE(res.fallback_used);
    EXPECT_EQ(res.decision_trace.size(), 2U);

    const auto node_a = registry.get_node("node-a");
    ASSERT_TRUE(node_a.has_value());
    EXPECT_EQ(node_a->status, NodeStatus::Unhealthy);
}

TEST(CachePilotRouterTest, DegradesGracefullyWhenCacheIndexUnavailable) {
    const auto t0 = Clock::now();
    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node({"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    metrics.update_node_load("node-a", 3, 0.7, t0);
    metrics.update_node_load("node-b", 0, 0.1, t0);

    SchedulingEngine scheduler;
    RouterConfig cfg;
    cfg.cache_index_available = false;
    CachePilotRouter router(registry, index, metrics, scheduler, cfg);

    const SchedulingRequest req{"req-degrade", "qwen-7b", 32, tokens, 500.0};
    const auto res = router.handle_request(
        req,
        [](const NodeInfo&, const SchedulingRequest&) {
            return DispatchResult{true, 30.0, ""};
        },
        t0);

    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.fallback_used);
    EXPECT_EQ(res.fallback_reason, "cache_index_unavailable");
    EXPECT_EQ(res.final_instance_id, "node-b");
}