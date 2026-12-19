#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace cachepilot::registry {

enum class NodeStatus : std::uint8_t { Healthy = 0, Draining = 1, Unhealthy = 2 };

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

struct NodeInfo {
    std::string instance_id;
    std::string model_id;
    std::string endpoint;
    NodeStatus status = NodeStatus::Healthy;
    TimePoint last_heartbeat{};
    // Registry-issued tokens. A registration always starts a new generation.
    // A later health report or status transition invalidates earlier failures.
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;
};

class NodeRegistry {
public:
    explicit NodeRegistry(
        std::chrono::milliseconds heartbeat_ttl = std::chrono::seconds(10));

    std::chrono::milliseconds heartbeat_ttl() const noexcept { return heartbeat_ttl_; }

    bool register_node(NodeInfo node, TimePoint now = Clock::now());
    bool unregister_node(std::string_view instance_id);
    bool unregister_if_current(const NodeInfo& node);
    bool heartbeat(std::string_view instance_id, TimePoint now = Clock::now());
    bool heartbeat_if_current(const NodeInfo& node, TimePoint now = Clock::now());
    bool set_status(std::string_view instance_id, NodeStatus status);
    std::size_t sweep_expired(TimePoint now = Clock::now());

    std::optional<NodeInfo> get_node(std::string_view instance_id) const;
    std::vector<NodeInfo> get_healthy_candidates(std::string_view model_id,
                                                 TimePoint now = Clock::now()) const;
    std::size_t size() const;

    // A successful check authorizes that dispatch at the check instant.
    // Callbacks and network I/O must execute after releasing the registry lock.
    bool is_dispatchable(const NodeInfo& candidate, TimePoint now = Clock::now()) const;
    bool mark_failed_if_current(const NodeInfo& attempted);

private:
    bool is_expired(const NodeInfo& node, TimePoint now) const noexcept;
    bool refresh(std::string_view id, std::uint64_t generation, TimePoint now);
    std::uint64_t next_revision();

    const std::chrono::milliseconds heartbeat_ttl_;
    mutable std::shared_mutex mutex_;
    std::map<std::string, NodeInfo, std::less<>> nodes_;
    std::uint64_t serial_ = 0;
};

}  // namespace cachepilot::registry
