#include "cachepilot/metrics/metrics_collector.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace cachepilot::metrics {

MetricsCollector::MetricsCollector(std::size_t ttft_window_size)
    : ttft_window_size_(ttft_window_size) {
    if (ttft_window_size_ == 0) {
        throw std::invalid_argument("MetricsCollector ttft_window_size must be positive");
    }
}

void MetricsCollector::update_node_load(std::string_view instance_id,
                                        std::size_t queue_depth,
                                        double gpu_utilization,
                                        TimePoint now) {
    if (instance_id.empty()) {
        return;
    }
    const double clamped_util = std::clamp(gpu_utilization, 0.0, 1.0);

    std::unique_lock lock(mutex_);
    auto& entry = entries_[std::string(instance_id)];
    entry.snapshot.queue_depth = queue_depth;
    entry.snapshot.gpu_utilization = clamped_util;
    entry.snapshot.updated_at = now;
}

void MetricsCollector::record_ttft(std::string_view instance_id,
                                   double ttft_ms,
                                   TimePoint now) {
    if (instance_id.empty() || ttft_ms < 0.0) {
        return;
    }

    std::unique_lock lock(mutex_);
    auto& entry = entries_[std::string(instance_id)];
    if (entry.ttft_samples.size() >= ttft_window_size_) {
        entry.ttft_samples.pop_front();
    }
    entry.ttft_samples.push_back(ttft_ms);

    std::vector<double> sorted(entry.ttft_samples.begin(), entry.ttft_samples.end());
    std::sort(sorted.begin(), sorted.end());

    const std::size_t n = sorted.size();
    const double sum = std::accumulate(sorted.begin(), sorted.end(), 0.0);
    const std::size_t p95_idx = std::min(
        n - 1,
        static_cast<std::size_t>(std::ceil(0.95 * static_cast<double>(n))) - 1);

    entry.snapshot.recent_avg_ttft_ms = sum / static_cast<double>(n);
    entry.snapshot.recent_p95_ttft_ms = sorted[p95_idx];
    entry.snapshot.ttft_sample_count = n;
    entry.snapshot.updated_at = now;
}

void MetricsCollector::on_request_dispatched(std::string_view instance_id) {
    if (instance_id.empty()) {
        return;
    }
    std::unique_lock lock(mutex_);
    auto& entry = entries_[std::string(instance_id)];
    ++entry.snapshot.inflight_requests;
}

void MetricsCollector::on_request_finished(std::string_view instance_id) {
    if (instance_id.empty()) {
        return;
    }
    std::unique_lock lock(mutex_);
    auto it = entries_.find(std::string(instance_id));
    if (it != entries_.end() && it->second.snapshot.inflight_requests > 0) {
        --it->second.snapshot.inflight_requests;
    }
}

std::optional<NodeMetricsSnapshot> MetricsCollector::get_metrics(
    std::string_view instance_id) const {
    if (instance_id.empty()) {
        return std::nullopt;
    }
    std::shared_lock lock(mutex_);
    auto it = entries_.find(std::string(instance_id));
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return it->second.snapshot;
}

bool MetricsCollector::is_stale(std::string_view instance_id,
                                std::chrono::milliseconds max_age,
                                TimePoint now) const {
    if (instance_id.empty()) {
        return true;
    }
    std::shared_lock lock(mutex_);
    auto it = entries_.find(std::string(instance_id));
    if (it == entries_.end()) {
        return true;
    }
    const TimePoint updated_at = it->second.snapshot.updated_at;
    if (updated_at == TimePoint{}) {
        return true;
    }
    if (now < updated_at) {
        return false;
    }
    return (now - updated_at) > max_age;
}

bool MetricsCollector::remove_instance(std::string_view instance_id) {
    if (instance_id.empty()) {
        return false;
    }
    std::unique_lock lock(mutex_);
    return entries_.erase(std::string(instance_id)) > 0;
}

std::size_t MetricsCollector::size() const {
    std::shared_lock lock(mutex_);
    return entries_.size();
}

}  // namespace cachepilot::metrics