#include "cachepilot/gateway/cachepilot_router.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <numeric>
#include <stdexcept>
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
    std::vector<std::int32_t> tokens(n);
    std::iota(tokens.begin(), tokens.end(), 1);
    return tokens;
}

}  // namespace

TEST(CachePilotRouterTest, RejectsInvalidRequest) {
    NodeRegistry registry(5000ms);
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const auto tokens = make_tokens(16);
    const SchedulingRequest request{
        "", "qwen-7b", 16, tokens, 200.0};

    const auto result = router.handle_request(
        request,
        [](const NodeInfo&, const SchedulingRequest&) {
            return DispatchResult{true, 10.0, ""};
        });

    EXPECT_FALSE(result.ok);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.fallback_reason, "invalid_request");
}

TEST(CachePilotRouterTest, FailsGracefullyWhenNoHealthyNodes) {
    NodeRegistry registry(5000ms);
    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const auto tokens = make_tokens(16);
    const SchedulingRequest request{
        "req-empty", "qwen-7b", 16, tokens, 200.0};

    const auto result = router.handle_request(
        request,
        [](const NodeInfo&, const SchedulingRequest&) {
            return DispatchResult{true, 10.0, ""};
        });

    EXPECT_FALSE(result.ok);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.fallback_reason, "no_healthy_candidates");
}

TEST(CachePilotRouterTest, EndToEndHappyPathUpdatesMetricsAndInflight) {
    const auto t0 = Clock::now();

    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node(
        {"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node(
        {"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    metrics.update_node_load("node-a", 0, 0.1, t0);
    metrics.update_node_load("node-b", 0, 0.1, t0);

    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    std::size_t inflight_during_call = 0;
    const SchedulingRequest request{
        "req-ok", "qwen-7b", 32, tokens, 200.0};

    const auto result = router.handle_request(
        request,
        [&](const NodeInfo& target, const SchedulingRequest&) {
            const auto snapshot = metrics.get_metrics(target.instance_id);
            if (snapshot.has_value()) {
                inflight_during_call = snapshot->inflight_requests;
            }
            return DispatchResult{true, 42.5, ""};
        },
        t0);

    EXPECT_TRUE(result.ok);
    EXPECT_EQ(result.final_instance_id, "node-a");
    EXPECT_EQ(result.attempts, 1U);
    EXPECT_FALSE(result.fallback_used);
    EXPECT_EQ(inflight_during_call, 1U);
    EXPECT_DOUBLE_EQ(result.observed_ttft_ms, 42.5);

    const auto after = metrics.get_metrics("node-a");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->inflight_requests, 0U);
    EXPECT_DOUBLE_EQ(after->recent_avg_ttft_ms, 42.5);
}

TEST(CachePilotRouterTest, ReroutesOnPrimaryFailureAndMarksNodeUnhealthy) {
    const auto t0 = Clock::now();

    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node(
        {"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node(
        {"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const SchedulingRequest request{
        "req-failover", "qwen-7b", 32, tokens, 200.0};

    const auto result = router.handle_request(
        request,
        [](const NodeInfo& target, const SchedulingRequest&) {
            if (target.instance_id == "node-a") {
                return DispatchResult{
                    false, 0.0, "connection refused"};
            }
            return DispatchResult{true, 65.0, ""};
        },
        t0);

    EXPECT_TRUE(result.ok);
    EXPECT_EQ(result.final_instance_id, "node-b");
    EXPECT_EQ(result.attempts, 2U);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.decision_trace.size(), 2U);

    const auto node_a = registry.get_node("node-a");
    ASSERT_TRUE(node_a.has_value());
    EXPECT_EQ(node_a->status, NodeStatus::Unhealthy);
}

TEST(CachePilotRouterTest, DegradesGracefullyWhenCacheIndexUnavailable) {
    const auto t0 = Clock::now();

    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node(
        {"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node(
        {"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    metrics.update_node_load("node-a", 3, 0.7, t0);
    metrics.update_node_load("node-b", 0, 0.1, t0);

    SchedulingEngine scheduler;

    RouterConfig config;
    config.cache_index_available = false;

    CachePilotRouter router(
        registry, index, metrics, scheduler, config);

    const SchedulingRequest request{
        "req-degrade", "qwen-7b", 32, tokens, 500.0};

    const auto result = router.handle_request(
        request,
        [](const NodeInfo&, const SchedulingRequest&) {
            return DispatchResult{true, 30.0, ""};
        },
        t0);

    EXPECT_TRUE(result.ok);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.fallback_reason, "cache_index_unavailable");
    EXPECT_EQ(result.final_instance_id, "node-b");
}

TEST(CachePilotRouterTest, DispatchExceptionDoesNotLeakInflightAndReroutes) {
    const auto t0 = Clock::now();

    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node(
        {"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node(
        {"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const SchedulingRequest request{
        "req-throw", "qwen-7b", 32, tokens, 200.0};

    const auto result = router.handle_request(
        request,
        [&](const NodeInfo& node,
            const SchedulingRequest&) -> DispatchResult {
            const auto during = metrics.get_metrics(node.instance_id);
            EXPECT_TRUE(during.has_value());
            if (during.has_value()) {
                EXPECT_EQ(during->inflight_requests, 1U);
            }

            if (node.instance_id == "node-a") {
                throw std::runtime_error("connection failed");
            }

            // 在重试 node-b 前，node-a 的在途计数应已经归还。
            const auto failed_node = metrics.get_metrics("node-a");
            EXPECT_TRUE(failed_node.has_value());
            if (failed_node.has_value()) {
                EXPECT_EQ(failed_node->inflight_requests, 0U);
            }

            return {true, 40.0, ""};
        },
        t0);

    EXPECT_TRUE(result.ok);
    EXPECT_EQ(result.final_instance_id, "node-b");
    EXPECT_EQ(result.attempts, 2U);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(
        result.fallback_reason, "node_dispatch_failed_rerouted");
    EXPECT_EQ(result.decision_trace.size(), 2U);

    const auto first = metrics.get_metrics("node-a");
    const auto second = metrics.get_metrics("node-b");

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());

    EXPECT_EQ(first->inflight_requests, 0U);
    EXPECT_EQ(second->inflight_requests, 0U);

    // 失败的派发不应写入 TTFT 样本。
    EXPECT_EQ(first->ttft_sample_count, 0U);
    EXPECT_EQ(second->ttft_sample_count, 1U);
    EXPECT_DOUBLE_EQ(second->recent_avg_ttft_ms, 40.0);

    const auto node_a = registry.get_node("node-a");
    ASSERT_TRUE(node_a.has_value());
    EXPECT_EQ(node_a->status, NodeStatus::Unhealthy);
}

TEST(CachePilotRouterTest, UnknownExceptionsFailGracefullyWithoutInflightLeaks) {
    const auto t0 = Clock::now();

    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node(
        {"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node(
        {"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));

    PrefixCacheIndex index(16);
    const auto tokens = make_tokens(32);

    MetricsCollector metrics(16);
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler);

    const SchedulingRequest request{
        "req-unknown-throw", "qwen-7b", 32, tokens, 200.0};

    const auto result = router.handle_request(
        request,
        [](const NodeInfo&, const SchedulingRequest&) -> DispatchResult {
            // 验证 catch (...) 能处理非 std::exception 异常。
            throw 42;
        },
        t0);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.attempts, 2U);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.fallback_reason, "all_attempts_failed");
    EXPECT_EQ(result.decision_trace.size(), 2U);

    const auto first = metrics.get_metrics("node-a");
    const auto second = metrics.get_metrics("node-b");

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());

    EXPECT_EQ(first->inflight_requests, 0U);
    EXPECT_EQ(second->inflight_requests, 0U);
    EXPECT_EQ(first->ttft_sample_count, 0U);
    EXPECT_EQ(second->ttft_sample_count, 0U);
}
namespace {

class FixedCacheQuery final : public cachepilot::prefix::CacheQuery {
public:
    cachepilot::prefix::CacheQueryResult response;

    cachepilot::prefix::CacheQueryResult query(
        std::string_view,
        std::span<const std::int32_t>) const override {
        return response;
    }
};

}  // namespace

TEST(CachePilotRouterTest, UsesInjectedCacheQueryAndReportsQueryFailure) {
    const auto now = Clock::now();

    NodeRegistry registry(5000ms);
    ASSERT_TRUE(registry.register_node(
        {"cached", "qwen-7b", "127.0.0.1:8001"}, now));
    ASSERT_TRUE(registry.register_node(
        {"idle", "qwen-7b", "127.0.0.1:8002"}, now));
    ASSERT_TRUE(registry.register_node(
        {"unhealthy", "qwen-7b", "127.0.0.1:8003"}, now));
    registry.set_status("unhealthy", NodeStatus::Unhealthy);

    PrefixCacheIndex index(16);
    MetricsCollector metrics(16);
    metrics.update_node_load("cached", 0, 0.01, now);
    metrics.update_node_load("idle", 0, 0.0, now);
    metrics.update_node_load("unhealthy", 0, 0.0, now);

    cachepilot::prefix::TierHitCounts counts;
    counts.device_tokens = 32;
    counts.cpu_local_tokens = 32;
    counts.cpu_share_tokens = 32;
    counts.disk_tokens = 32;
    counts.total_matched_tokens = 32;

    FixedCacheQuery query;
    RouterConfig config;
    config.cache_query = &query;
    SchedulingEngine scheduler;
    CachePilotRouter router(registry, index, metrics, scheduler, config);

    const auto tokens = make_tokens(32);
    const SchedulingRequest request{
        "req-conductor", "qwen-7b", tokens.size(), tokens, 500.0};

    const auto dispatch = [](const NodeInfo&, const SchedulingRequest&) {
        return DispatchResult{true, 30.0, ""};
    };

    query.response = {true, {{"cached", counts}, {"unhealthy", counts}}, {}};
    const auto hit = router.handle_request(request, dispatch, now);
    ASSERT_TRUE(hit.ok);
    EXPECT_EQ(hit.final_instance_id, "cached");
    EXPECT_FALSE(hit.fallback_used);

    query.response = {true, {}, {}};
    const auto empty = router.handle_request(request, dispatch, now);
    ASSERT_TRUE(empty.ok);
    EXPECT_EQ(empty.final_instance_id, "idle");
    EXPECT_FALSE(empty.fallback_used);
    EXPECT_TRUE(empty.fallback_reason.empty());

    query.response = {false, {}, "http_request_failed"};
    const auto failed = router.handle_request(request, dispatch, now);
    ASSERT_TRUE(failed.ok);
    EXPECT_EQ(failed.final_instance_id, "idle");
    EXPECT_TRUE(failed.fallback_used);
    EXPECT_EQ(failed.fallback_reason, "cache_query_failed");
}