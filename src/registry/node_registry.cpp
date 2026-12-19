#include "cachepilot/registry/node_registry.hpp"

#include "cachepilot/detail/time.hpp"

#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace cachepilot::registry {

NodeRegistry::NodeRegistry(std::chrono::milliseconds heartbeat_ttl)
    : heartbeat_ttl_(heartbeat_ttl) {
    if (heartbeat_ttl_.count() <= 0) {
        throw std::invalid_argument("heartbeat TTL must be positive");
    }
}

std::uint64_t NodeRegistry::next_revision() {
    if (serial_ == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("registry revision exhausted");
    }
    return ++serial_;
}

bool NodeRegistry::is_expired(const NodeInfo& node, TimePoint now) const noexcept {
    return detail::older_than(now, node.last_heartbeat, heartbeat_ttl_);
}

bool NodeRegistry::register_node(NodeInfo node, TimePoint now) {
    if (node.instance_id.empty() || node.model_id.empty() || node.endpoint.empty()) {
        return false;
    }
    std::string key = node.instance_id;
    node.status = NodeStatus::Healthy;
    node.last_heartbeat = now;
    std::unique_lock lock(mutex_);
    const auto prior = nodes_.find(key);
    if (prior != nodes_.end() && now < prior->second.last_heartbeat) return false;
    node.generation = node.revision = next_revision();
    nodes_.insert_or_assign(std::move(key), std::move(node));
    return true;
}

bool NodeRegistry::unregister_node(std::string_view id) {
    std::unique_lock lock(mutex_);
    const auto it = nodes_.find(id);
    if (it == nodes_.end()) return false;
    nodes_.erase(it);
    return true;
}

bool NodeRegistry::unregister_if_current(const NodeInfo& node) {
    std::unique_lock lock(mutex_);
    const auto it = nodes_.find(node.instance_id);
    if (it == nodes_.end() || it->second.generation != node.generation) return false;
    nodes_.erase(it);
    return true;
}

bool NodeRegistry::heartbeat(std::string_view id, TimePoint now) {
    return refresh(id, 0, now);
}

bool NodeRegistry::heartbeat_if_current(const NodeInfo& node, TimePoint now) {
    return node.generation != 0 && refresh(node.instance_id, node.generation, now);
}

bool NodeRegistry::refresh(std::string_view id, std::uint64_t generation, TimePoint now) {
    std::unique_lock lock(mutex_);
    const auto it = nodes_.find(id);
    if (it == nodes_.end()) return false;
    auto& node = it->second;
    if ((generation && generation != node.generation) || now < node.last_heartbeat) {
        return false;
    }
    if (now == node.last_heartbeat) return true;
    node.revision = next_revision();
    node.last_heartbeat = now;
    if (node.status == NodeStatus::Unhealthy) node.status = NodeStatus::Healthy;
    return true;
}

bool NodeRegistry::set_status(std::string_view id, NodeStatus status) {
    if (status != NodeStatus::Healthy && status != NodeStatus::Draining &&
        status != NodeStatus::Unhealthy) {
        return false;
    }
    std::unique_lock lock(mutex_);
    const auto it = nodes_.find(id);
    if (it == nodes_.end()) return false;
    it->second.revision = next_revision();
    it->second.status = status;
    return true;
}

std::size_t NodeRegistry::sweep_expired(TimePoint now) {
    std::unique_lock lock(mutex_);
    std::size_t count = 0;
    for (auto& [id, node] : nodes_) {
        if (node.status == NodeStatus::Healthy && is_expired(node, now)) {
            node.revision = next_revision();
            node.status = NodeStatus::Unhealthy;
            ++count;
        }
    }
    return count;
}

std::optional<NodeInfo> NodeRegistry::get_node(std::string_view id) const {
    std::shared_lock lock(mutex_);
    const auto it = nodes_.find(id);
    if (it == nodes_.end()) return std::nullopt;
    return it->second;
}

std::vector<NodeInfo> NodeRegistry::get_healthy_candidates(std::string_view model,
                                                          TimePoint now) const {
    std::vector<NodeInfo> candidates;
    std::shared_lock lock(mutex_);
    for (const auto& [id, node] : nodes_) {
        if (node.model_id == model && node.status == NodeStatus::Healthy &&
            !is_expired(node, now)) {
            candidates.push_back(node);
        }
    }
    return candidates;
}

bool NodeRegistry::is_dispatchable(const NodeInfo& candidate, TimePoint now) const {
    std::shared_lock lock(mutex_);
    const auto it = nodes_.find(candidate.instance_id);
    if (it == nodes_.end()) return false;
    const auto& current = it->second;
    return current.generation == candidate.generation &&
           current.status == NodeStatus::Healthy && current.model_id == candidate.model_id &&
           current.endpoint == candidate.endpoint && !is_expired(current, now);
}

bool NodeRegistry::mark_failed_if_current(const NodeInfo& attempted) {
    std::unique_lock lock(mutex_);
    const auto it = nodes_.find(attempted.instance_id);
    if (it == nodes_.end()) return false;
    auto& node = it->second;
    if (node.generation != attempted.generation || node.revision != attempted.revision ||
        node.status != NodeStatus::Healthy) {
        return false;
    }
    node.revision = next_revision();
    node.status = NodeStatus::Unhealthy;
    return true;
}

std::size_t NodeRegistry::size() const {
    std::shared_lock lock(mutex_);
    return nodes_.size();
}

}  // namespace cachepilot::registry
