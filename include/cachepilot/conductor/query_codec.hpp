#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace cachepilot::conductor {

// Encodes the default tenant, base model and no cache salt. token_ids is
// encoded as a signed int32-compatible MessagePack array.
std::vector<std::uint8_t> encode_query(std::string_view model_id,
                                       std::span<const std::int32_t> tokens,
                                       std::size_t block_size);

}  // namespace cachepilot::conductor
