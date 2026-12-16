#include "cachepilot/registry/node_registry.hpp"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace cachepilot::registry {

NodeRegistry::NodeRegistry(std::chrono::milliseconds heartbeat_ttl)
    : heartbeat_ttl_(heartbeat_ttl) {
    if (heartbeat_ttl_.count() <= 0) {
        throw std::invalid_argument("NodeRegistry heartbeat_ttl must be positive");
    }
}

bool NodeRegistry::is_expired(const NodeInfo& node, TimePoint now) const noexcept {
    if (now < node.last_heartbeat) {
        return false;
    }
    return (now - node.last_heartbeat) > heartbeat_ttl_;
}

bool NodeRegistry::register_node(NodeInfo node, TimePoint now) {
    if (node.instance_id.empty() || node.model_id.empty() || node.endpoint.empty()) {
        return false;
    }
    node.status = NodeStatus::Healthy;
    node.last_heartbeat = now;

    std::unique_lock lock(mutex_);
    const std::string key = node.instance_id;
    nodes_.insert_or_assign(key, std::move(node));
    return true;
}

bool NodeRegistry::unregister_node(std::string_view instance_id) {
    if (instance_id.empty()) {
        return false;
    }
    std::unique_lock lock(mutex_);
    return nodes_.erase(std::string(instance_id)) > 0;
}

bool NodeRegistry::heartbeat(std::string_view instance_id, TimePoint now) {
    if (instance_id.empty()) {
        return false;
    }
    std::unique_lock lock(mutex_);
    auto it = nodes_.find(std::string(instance_id));
    if (it == nodes_.end()) {
        return false;
    }
    it->second.last_heartbeat = now;
    if (it->second.status == NodeStatus::Unhealthy) {
        it->second.status = NodeStatus::Healthy;
    }
    return true;
}

bool NodeRegistry::set_status(std::string_view instance_id, NodeStatus status) {
    if (instance_id.empty()) {
        return false;
    }
    std::unique_lock lock(mutex_);
    auto it = nodes_.find(std::string(instance_id));
    if (it == nodes_.end()) {
        return false;
    }
    it->second.status = status;
    return true;
}

std::size_t NodeRegistry::sweep_expired(TimePoint now) {
    std::unique_lock lock(mutex_);
    std::size_t expired_count = 0;
    for (auto& [id, node] : nodes_) {
        if (node.status == NodeStatus::Healthy && is_expired(node, now)) {
            node.status = NodeStatus::Unhealthy;
            ++expired_count;
        }
    }
    return expired_count;
}

std::optional<NodeInfo> NodeRegistry::get_node(std::string_view instance_id) const {
    if (instance_id.empty()) {
        return std::nullopt;
    }
    std::shared_lock lock(mutex_);
    auto it = nodes_.find(std::string(instance_id));
    if (it == nodes_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<NodeInfo> NodeRegistry::get_healthy_candidates(std::string_view model_id,
                                                           TimePoint now) const {
    std::vector<NodeInfo> candidates;
    {
        std::shared_lock lock(mutex_);
        for (const auto& [id, node] : nodes_) {
            if (node.model_id == model_id &&
                node.status == NodeStatus::Healthy &&
                !is_expired(node, now)) {
                candidates.push_back(node);
            }
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const NodeInfo& a, const NodeInfo& b) {
        return a.instance_id < b.instance_id;
    });
    return candidates;
}

std::size_t NodeRegistry::size() const {
    std::shared_lock lock(mutex_);
    return nodes_.size();
}

}  // namespace cachepilot::registry