#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace cachepilot::metrics {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

struct NodeMetricsSnapshot {
    std::size_t queue_depth = 0;
    std::size_t inflight_requests = 0;
    double gpu_utilization = 0.0;
    double recent_avg_ttft_ms = 0.0;
    double recent_p95_ttft_ms = 0.0;
    std::size_t ttft_sample_count = 0;
    TimePoint updated_at{};
};

class MetricsCollector {
public:
    explicit MetricsCollector(std::size_t ttft_window_size = 64);

    std::size_t ttft_window_size() const noexcept { return ttft_window_size_; }

    // Updates reported queue depth and GPU utilization (clamped to [0.0, 1.0]).
    void update_node_load(std::string_view instance_id,
                          std::size_t queue_depth,
                          double gpu_utilization,
                          TimePoint now = Clock::now());

    // Appends a TTFT observation (ms) to the sliding window and updates avg/p95.
    void record_ttft(std::string_view instance_id,
                     double ttft_ms,
                     TimePoint now = Clock::now());

    void on_request_dispatched(std::string_view instance_id);
    void on_request_finished(std::string_view instance_id);

    std::optional<NodeMetricsSnapshot> get_metrics(std::string_view instance_id) const;

    bool is_stale(std::string_view instance_id,
                  std::chrono::milliseconds max_age,
                  TimePoint now = Clock::now()) const;

    bool remove_instance(std::string_view instance_id);
    std::size_t size() const;

private:
    struct InstanceEntry {
        NodeMetricsSnapshot snapshot;
        std::deque<double> ttft_samples;
    };

    std::size_t ttft_window_size_;
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, InstanceEntry> entries_;
};

}  // namespace cachepilot::metrics