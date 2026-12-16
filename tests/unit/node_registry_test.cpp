#include "cachepilot/registry/node_registry.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>

using namespace std::chrono_literals;
using cachepilot::registry::Clock;
using cachepilot::registry::NodeInfo;
using cachepilot::registry::NodeRegistry;
using cachepilot::registry::NodeStatus;

TEST(NodeRegistryTest, ZeroOrNegativeTtlThrows) {
    EXPECT_THROW(NodeRegistry(0ms), std::invalid_argument);
    EXPECT_THROW(NodeRegistry(-10ms), std::invalid_argument);
}

TEST(NodeRegistryTest, RejectsEmptyRequiredFields) {
    NodeRegistry registry(5000ms);
    const auto t0 = Clock::now();

    EXPECT_FALSE(registry.register_node({"", "qwen-7b", "127.0.0.1:8001"}, t0));
    EXPECT_FALSE(registry.register_node({"node-a", "", "127.0.0.1:8001"}, t0));
    EXPECT_FALSE(registry.register_node({"node-a", "qwen-7b", ""}, t0));
    EXPECT_EQ(registry.size(), 0U);
}

TEST(NodeRegistryTest, FiltersHealthyCandidatesByModel) {
    NodeRegistry registry(5000ms);
    const auto t0 = Clock::now();

    ASSERT_TRUE(registry.register_node({"node-b", "qwen-7b", "127.0.0.1:8002"}, t0));
    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.register_node({"node-c", "llama-8b", "127.0.0.1:8003"}, t0));

    const auto qwen_nodes = registry.get_healthy_candidates("qwen-7b", t0);
    ASSERT_EQ(qwen_nodes.size(), 2U);
    EXPECT_EQ(qwen_nodes[0].instance_id, "node-a");
    EXPECT_EQ(qwen_nodes[1].instance_id, "node-b");
}

TEST(NodeRegistryTest, HeartbeatTimeoutSweepAndRecovery) {
    NodeRegistry registry(5000ms);
    const auto t0 = Clock::now();

    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    EXPECT_EQ(registry.get_healthy_candidates("qwen-7b", t0 + 4000ms).size(), 1U);

    // Expired at t0 + 6000ms
    EXPECT_TRUE(registry.get_healthy_candidates("qwen-7b", t0 + 6000ms).empty());
    EXPECT_EQ(registry.sweep_expired(t0 + 6000ms), 1U);

    const auto expired_node = registry.get_node("node-a");
    ASSERT_TRUE(expired_node.has_value());
    EXPECT_EQ(expired_node->status, NodeStatus::Unhealthy);

    // Recovers on fresh heartbeat
    EXPECT_TRUE(registry.heartbeat("node-a", t0 + 7000ms));
    const auto recovered = registry.get_node("node-a");
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(recovered->status, NodeStatus::Healthy);
    EXPECT_EQ(registry.get_healthy_candidates("qwen-7b", t0 + 7500ms).size(), 1U);
}

TEST(NodeRegistryTest, DrainingNodeExcludedAndStaysDrainingOnHeartbeat) {
    NodeRegistry registry(5000ms);
    const auto t0 = Clock::now();

    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    ASSERT_TRUE(registry.set_status("node-a", NodeStatus::Draining));

    EXPECT_TRUE(registry.get_healthy_candidates("qwen-7b", t0 + 1000ms).empty());
    EXPECT_TRUE(registry.heartbeat("node-a", t0 + 1500ms));

    const auto node = registry.get_node("node-a");
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->status, NodeStatus::Draining);
}

TEST(NodeRegistryTest, UnregisterRemovesNode) {
    NodeRegistry registry(5000ms);
    const auto t0 = Clock::now();

    ASSERT_TRUE(registry.register_node({"node-a", "qwen-7b", "127.0.0.1:8001"}, t0));
    EXPECT_TRUE(registry.unregister_node("node-a"));
    EXPECT_FALSE(registry.unregister_node("node-a"));
    EXPECT_EQ(registry.size(), 0U);
}