#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace cachepilot::conductor {

inline std::vector<std::uint8_t> encode_query(
    std::string_view model_id,
    std::span<const std::int32_t> tokens,
    std::size_t block_size) {
    nlohmann::json request = {
        {"model", std::string(model_id)},
        {"block_size", block_size},
        {"token_ids", std::vector<std::int32_t>(tokens.begin(), tokens.end())}
    };

    return nlohmann::json::to_msgpack(request);
}

}  // namespace cachepilot::conductor
