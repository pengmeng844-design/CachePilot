#pragma once

#include "cachepilot/prefix/cache_query.hpp"
#include <nlohmann/json.hpp>
#include <string>

namespace cachepilot::conductor {

inline prefix::CacheQueryResult decode_response(
    const std::string& body, std::size_t token_count) {
    try {
        const auto data = nlohmann::json::from_msgpack(
            body.begin(), body.end());
        const auto& instances = data.at("instances");
        if (!instances.is_object()) {
            return {false, {}, "invalid_instances"};
        }

        std::vector<prefix::InstanceHit> hits;
        for (auto it = instances.begin(); it != instances.end(); ++it) {
            const auto& value = it.value();
            auto read_count = [&](const char* name) -> std::size_t {
                const auto& count = value.at(name);
                if (!count.is_number_unsigned()) {
                    throw std::runtime_error("invalid count");
                }
                const auto number = count.get<std::uint64_t>();
                if (number > token_count) {
                    throw std::runtime_error("count exceeds query");
                }
                return static_cast<std::size_t>(number);
            };

            prefix::TierHitCounts counts;
            counts.device_tokens = read_count("device");
            counts.cpu_local_tokens = read_count("cpu_local");
            counts.cpu_share_tokens = read_count("cpu_share");
            counts.disk_tokens = read_count("disk");
            counts.total_matched_tokens = read_count("longest_matched");

            if (counts.device_tokens > counts.cpu_local_tokens ||
                counts.cpu_local_tokens > counts.cpu_share_tokens ||
                counts.cpu_share_tokens > counts.disk_tokens ||
                counts.total_matched_tokens != counts.disk_tokens) {
                return {false, {}, "invalid_tier_counts"};
            }
            hits.push_back({it.key(), counts});
        }

        return {true, std::move(hits), {}};
    } catch (const std::exception&) {
        return {false, {}, "invalid_response"};
    }
}

}  // namespace cachepilot::conductor
