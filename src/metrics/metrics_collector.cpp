#include "cachepilot/metrics/metrics_collector.hpp"

#include "cachepilot/detail/time.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace cachepilot::metrics {

bool NodeLoadSnapshot::is_stale(std::chrono::milliseconds max_age, TimePoint now) const noexcept {
    return !has_load || detail::older_than(now, load_updated_at, max_age);
}

struct alignas(64) MetricsCollector::Entry {
    explicit Entry(std::size_t window) : capacity(window) {}

    const std::size_t capacity;
    std::mutex mutex;
    NodeLoadSnapshot load;
    std::vector<double> samples;
    std::size_t next = 0;
    TimePoint last_ttft{};

    // All operations on load and samples are serialized by this entry's mutex.
    void add_sample(double ms, TimePoint now) {
        if (!std::isfinite(ms) || ms < 0) return;
        const bool first = samples.empty();
        if (samples.size() < capacity) {
            samples.push_back(ms);
        } else {
            samples[next] = ms;
            next = (next + 1) % capacity;
        }
        if (first || now > last_ttft) last_ttft = now;
    }

    void start(bool reserve_samples) {
        std::lock_guard lock(mutex);
        if (load.inflight_requests == std::numeric_limits<std::size_t>::max()) {
            throw std::overflow_error("inflight count exhausted");
        }
        // Allocate before the side-effecting dispatch, never on its success path.
        if (reserve_samples && samples.capacity() < capacity) samples.reserve(capacity);
        ++load.inflight_requests;
    }

    void finish(double ms = -1.0, TimePoint now = {}) {
        std::lock_guard lock(mutex);
        if (load.inflight_requests != 0) --load.inflight_requests;
        add_sample(ms, now);
    }
};

struct MetricsCollector::Impl {
    struct Slot {
        std::uint64_t generation;
        std::shared_ptr<Entry> entry;
    };

    struct alignas(64) Shard {
        mutable std::shared_mutex mutex;
        std::map<std::string, Slot, std::less<>> slots;
    };

    explicit Impl(std::size_t n) : window(n) {}
    const std::size_t window;
    std::array<Shard, 8> shards{};

    Shard& shard_of(std::string_view id) noexcept {
        return shards[std::hash<std::string_view>{}(id) % shards.size()];
    }

    // Never hold a shard lock while acquiring an entry lock. A detached
    // entry remains usable only by operations that already pinned it.
    std::shared_ptr<Entry> find(std::string_view id, std::uint64_t generation = 0) {
        auto& shard = shard_of(id);
        std::shared_lock lock(shard.mutex);
        const auto it = shard.slots.find(id);
        if (it == shard.slots.end()) return {};
        const auto& slot = it->second;
        if (generation && slot.generation && slot.generation != generation) return {};
        return slot.entry;
    }

    std::shared_ptr<Entry> ensure(std::string_view id, std::uint64_t generation = 0) {
        auto& shard = shard_of(id);
        std::unique_lock lock(shard.mutex);
        auto it = shard.slots.find(id);
        if (it == shard.slots.end()) {
            it = shard.slots.emplace(std::string(id),
                                     Slot{generation, std::make_shared<Entry>(window)}).first;
        }
        auto& slot = it->second;
        if (generation) {
            if (slot.generation > generation) return {};
            if (slot.generation && slot.generation < generation) {
                slot.entry = std::make_shared<Entry>(window);
            }
            slot.generation = generation;
        }
        return slot.entry;
    }
};

MetricsCollector::MetricsCollector(std::size_t window)
    : ttft_window_size_(window), impl_(std::make_unique<Impl>(window)) {
    if (!window || window > 65536) {
        throw std::invalid_argument("TTFT window must be in [1, 65536]");
    }
}

MetricsCollector::~MetricsCollector() = default;

MetricsCollector::DispatchLease::DispatchLease(std::shared_ptr<Entry> entry)
    : entry_(std::move(entry)) {}

MetricsCollector::DispatchLease::~DispatchLease() {
    if (entry_) entry_->finish();
}

void MetricsCollector::DispatchLease::finish(double ms, TimePoint now) {
    if (entry_) {
        entry_->finish(ms, now);
        entry_.reset();
    }
}

void MetricsCollector::update_node_load(std::string_view id, std::size_t depth,
                                         double util, TimePoint now) {
    update_node_load_for_generation(id, 0, depth, util, now);
}

bool MetricsCollector::update_node_load_for_generation(
    std::string_view id, std::uint64_t generation, std::size_t depth,
    double util, TimePoint now) {
    if (id.empty() || !std::isfinite(util)) return false;
    auto entry = impl_->ensure(id, generation);
    if (!entry) return false;
    std::lock_guard lock(entry->mutex);
    auto& load = entry->load;
    if (load.has_load && now < load.load_updated_at) return false;
    load.queue_depth = depth;
    load.gpu_utilization = std::clamp(util, 0.0, 1.0);
    load.has_load = true;
    load.load_updated_at = now;
    return true;
}

void MetricsCollector::record_ttft(std::string_view id, double ms, TimePoint now) {
    if (id.empty() || !std::isfinite(ms) || ms < 0) return;
    auto entry = impl_->ensure(id);
    std::lock_guard lock(entry->mutex);
    entry->add_sample(ms, now);
}

void MetricsCollector::on_request_dispatched(std::string_view id) {
    if (!id.empty()) impl_->ensure(id)->start(false);
}

void MetricsCollector::on_request_finished(std::string_view id) {
    if (auto entry = impl_->find(id)) entry->finish();
}

MetricsCollector::DispatchLease MetricsCollector::begin_dispatch(
    std::string_view id, std::uint64_t generation) {
    if (id.empty()) return {};
    auto entry = impl_->ensure(id, generation);
    if (!entry) return {};
    entry->start(true);
    return DispatchLease(std::move(entry));
}

std::optional<NodeLoadSnapshot> MetricsCollector::get_load(
    std::string_view id, std::uint64_t generation) const {
    auto entry = impl_->find(id, generation);
    if (!entry) return std::nullopt;
    std::lock_guard lock(entry->mutex);
    return entry->load;
}

std::optional<NodeMetricsSnapshot> MetricsCollector::get_metrics(std::string_view id) const {
    auto entry = impl_->find(id);
    if (!entry) return std::nullopt;
    NodeMetricsSnapshot snapshot;
    std::vector<double> samples;
    {
        std::lock_guard lock(entry->mutex);
        const auto& load = entry->load;
        snapshot.queue_depth = load.queue_depth;
        snapshot.inflight_requests = load.inflight_requests;
        snapshot.gpu_utilization = load.gpu_utilization;
        snapshot.has_load = load.has_load;
        snapshot.load_updated_at = load.load_updated_at;
        snapshot.updated_at = load.load_updated_at;
        samples = entry->samples;
        if (!samples.empty() && (!load.has_load || entry->last_ttft > snapshot.updated_at)) {
            snapshot.updated_at = entry->last_ttft;
        }
    }
    const auto n = samples.size();
    snapshot.ttft_sample_count = n;
    if (n) {
        // Non-negative, finite samples. A running mean cannot overflow as a sum can.
        long double mean = 0;
        for (std::size_t i = 0; i < n; ++i) {
            mean += (static_cast<long double>(samples[i]) - mean) / (i + 1);
        }
        snapshot.recent_avg_ttft_ms = static_cast<double>(mean);
        const auto rank = n - n / 20 - 1;
        std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(rank),
                         samples.end());
        snapshot.recent_p95_ttft_ms = samples[rank];
    }
    return snapshot;
}

bool MetricsCollector::is_stale(std::string_view id, std::chrono::milliseconds age,
                                TimePoint now) const {
    const auto load = get_load(id);
    return !load || load->is_stale(age, now);
}

bool MetricsCollector::remove_instance(std::string_view id) {
    auto& shard = impl_->shard_of(id);
    std::unique_lock lock(shard.mutex);
    const auto it = shard.slots.find(id);
    if (it == shard.slots.end()) return false;
    shard.slots.erase(it);
    return true;
}

std::size_t MetricsCollector::size() const {
    std::array<std::shared_lock<std::shared_mutex>, 8> locks;
    std::size_t count = 0;
    for (std::size_t i = 0; i < locks.size(); ++i) {
        const auto& shard = impl_->shards[i];
        locks[i] = std::shared_lock(shard.mutex);
        count += shard.slots.size();
    }
    return count;
}

}  // namespace cachepilot::metrics
