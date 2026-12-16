#include "cachepilot/metrics/metrics_collector.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>

using namespace std::chrono_literals;
using cachepilot::metrics::Clock;
using cachepilot::metrics::MetricsCollector;

TEST(MetricsCollectorTest, ZeroWindowSizeThrows) {
    EXPECT_THROW(MetricsCollector(0), std::invalid_argument);
}

TEST(MetricsCollectorTest, UpdatesLoadAndClampsUtilization) {
    MetricsCollector collector(8);
    const auto t0 = Clock::now();

    collector.update_node_load("node-a", 4, 1.5, t0);
    auto snap = collector.get_metrics("node-a");
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->queue_depth, 4U);
    EXPECT_DOUBLE_EQ(snap->gpu_utilization, 1.0);

    collector.update_node_load("node-a", 1, -0.2, t0 + 100ms);
    snap = collector.get_metrics("node-a");
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->queue_depth, 1U);
    EXPECT_DOUBLE_EQ(snap->gpu_utilization, 0.0);
}

TEST(MetricsCollectorTest, TracksInflightRequestsWithoutUnderflow) {
    MetricsCollector collector(8);

    collector.on_request_dispatched("node-a");
    collector.on_request_dispatched("node-a");
    auto snap = collector.get_metrics("node-a");
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->inflight_requests, 2U);

    collector.on_request_finished("node-a");
    collector.on_request_finished("node-a");
    collector.on_request_finished("node-a");  // must not underflow
    snap = collector.get_metrics("node-a");
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->inflight_requests, 0U);
}

TEST(MetricsCollectorTest, SlidingWindowComputesAvgAndP95) {
    MetricsCollector collector(5);
    const auto t0 = Clock::now();

    for (double v : {10.0, 20.0, 30.0, 40.0, 50.0, 100.0}) {
        collector.record_ttft("node-a", v, t0);
    }

    // Oldest 10.0 evicted -> window holds [20, 30, 40, 50, 100]
    const auto snap = collector.get_metrics("node-a");
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->ttft_sample_count, 5U);
    EXPECT_DOUBLE_EQ(snap->recent_avg_ttft_ms, 48.0);
    EXPECT_DOUBLE_EQ(snap->recent_p95_ttft_ms, 100.0);
}

TEST(MetricsCollectorTest, StalenessDetectionWorks) {
    MetricsCollector collector(8);
    const auto t0 = Clock::now();

    EXPECT_TRUE(collector.is_stale("unknown-node", 3000ms, t0));

    collector.on_request_dispatched("node-a");
    EXPECT_TRUE(collector.is_stale("node-a", 3000ms, t0));

    collector.update_node_load("node-a", 0, 0.2, t0);
    EXPECT_FALSE(collector.is_stale("node-a", 3000ms, t0 + 2000ms));
    EXPECT_TRUE(collector.is_stale("node-a", 3000ms, t0 + 4000ms));
}

TEST(MetricsCollectorTest, RemoveInstanceCleansUp) {
    MetricsCollector collector(8);
    collector.update_node_load("node-a", 2, 0.5, Clock::now());

    EXPECT_TRUE(collector.remove_instance("node-a"));
    EXPECT_FALSE(collector.remove_instance("node-a"));
    EXPECT_FALSE(collector.get_metrics("node-a").has_value());
    EXPECT_EQ(collector.size(), 0U);
}