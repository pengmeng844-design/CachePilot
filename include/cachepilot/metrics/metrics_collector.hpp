#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace cachepilot::metrics {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

struct NodeLoadSnapshot {
    std::size_t queue_depth = 0;
    std::size_t inflight_requests = 0;
    double gpu_utilization = 0.0;
    bool has_load = false;
    TimePoint load_updated_at{};

    bool is_stale(std::chrono::milliseconds max_age, TimePoint now) const noexcept;
};

struct NodeMetricsSnapshot {
    std::size_t queue_depth = 0;
    std::size_t inflight_requests = 0;
    double gpu_utilization = 0.0;
    double recent_avg_ttft_ms = 0.0;
    double recent_p95_ttft_ms = 0.0;
    std::size_t ttft_sample_count = 0;
    TimePoint updated_at{};
    bool has_load = false;
    TimePoint load_updated_at{};
};

class MetricsCollector {
    struct Entry;
    struct Impl;

public:
    // Keeps the exact entry alive across removal and instance ID reuse.
    // A moved-from or completed lease is inert.
    class DispatchLease {
    public:
        DispatchLease() = default;
        DispatchLease(const DispatchLease&) = delete;
        DispatchLease& operator=(const DispatchLease&) = delete;
        DispatchLease(DispatchLease&&) noexcept = default;
        DispatchLease& operator=(DispatchLease&&) = delete;
        ~DispatchLease();

        explicit operator bool() const noexcept { return static_cast<bool>(entry_); }
        void finish(double ttft_ms, TimePoint now = Clock::now());

    private:
        friend class MetricsCollector;
        explicit DispatchLease(std::shared_ptr<Entry> entry);
        std::shared_ptr<Entry> entry_;
    };

    explicit MetricsCollector(std::size_t ttft_window_size = 64);
    ~MetricsCollector();
    MetricsCollector(const MetricsCollector&) = delete;
    MetricsCollector& operator=(const MetricsCollector&) = delete;

    std::size_t ttft_window_size() const noexcept { return ttft_window_size_; }

    void update_node_load(std::string_view instance_id, std::size_t queue_depth,
                          double gpu_utilization, TimePoint now = Clock::now());
    bool update_node_load_for_generation(std::string_view instance_id,
                                         std::uint64_t generation, std::size_t queue_depth,
                                         double gpu_utilization, TimePoint now = Clock::now());

    void record_ttft(std::string_view instance_id, double ttft_ms,
                     TimePoint now = Clock::now());

    // Use begin_dispatch for callers that can overlap unregister/re-register.
    void on_request_dispatched(std::string_view instance_id);
    void on_request_finished(std::string_view instance_id);
    [[nodiscard]] DispatchLease begin_dispatch(std::string_view instance_id,
                                                std::uint64_t generation = 0);

    std::optional<NodeMetricsSnapshot> get_metrics(std::string_view instance_id) const;
    std::optional<NodeLoadSnapshot> get_load(std::string_view instance_id,
                                             std::uint64_t generation = 0) const;
    bool is_stale(std::string_view instance_id, std::chrono::milliseconds max_age,
                  TimePoint now = Clock::now()) const;

    bool remove_instance(std::string_view instance_id);
    std::size_t size() const;

private:
    const std::size_t ttft_window_size_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cachepilot::metrics
