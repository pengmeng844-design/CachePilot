#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cachepilot::registry {

enum class NodeStatus : std::uint8_t {
    Healthy = 0,
    Draining = 1,
    Unhealthy = 2
};

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

struct NodeInfo {
    std::string instance_id;
    std::string model_id;
    std::string endpoint;
    NodeStatus status = NodeStatus::Healthy;
    TimePoint last_heartbeat{};
};

class NodeRegistry {
public:
    explicit NodeRegistry(
        std::chrono::milliseconds heartbeat_ttl = std::chrono::seconds(10));

    std::chrono::milliseconds heartbeat_ttl() const noexcept { return heartbeat_ttl_; }

    // Registers or updates a node and sets its status to Healthy.
    // Returns false if instance_id, model_id, or endpoint is empty.
    bool register_node(NodeInfo node, TimePoint now = Clock::now());

    bool unregister_node(std::string_view instance_id);

    // Refreshes heartbeat timestamp. Unhealthy nodes recover to Healthy;
    // Draining nodes remain Draining.
    bool heartbeat(std::string_view instance_id, TimePoint now = Clock::now());

    bool set_status(std::string_view instance_id, NodeStatus status);

    // Marks expired Healthy nodes as Unhealthy. Returns count of newly expired nodes.
    std::size_t sweep_expired(TimePoint now = Clock::now());

    std::optional<NodeInfo> get_node(std::string_view instance_id) const;

    // Returns all Healthy and non-expired nodes serving `model_id`, sorted by instance_id.
    std::vector<NodeInfo> get_healthy_candidates(std::string_view model_id,
                                                 TimePoint now = Clock::now()) const;

    std::size_t size() const;

private:
    bool is_expired(const NodeInfo& node, TimePoint now) const noexcept;

    std::chrono::milliseconds heartbeat_ttl_;
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, NodeInfo> nodes_;
};

}  // namespace cachepilot::registry