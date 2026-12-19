#pragma once

#include <chrono>
#include <cstddef>
#include <string>

namespace cachepilot::conductor {

inline constexpr std::size_t kMaxQueryTokens = 8192;
inline constexpr std::size_t kMaxIdBytes = 256;
inline constexpr std::size_t kMaxInstances = 1024;
inline constexpr std::size_t kMaxRanks = 1024;
inline constexpr std::size_t kMaxResponseBytes = 256 * 1024;
inline constexpr std::size_t kMaxQueryBytes = kMaxQueryTokens * 5 + kMaxIdBytes + 64;

struct ConductorConfig {
    std::string host = "127.0.0.1";
    int port = 8081;
    std::size_t block_size = 16;
    std::chrono::milliseconds connect_timeout{100};
    std::chrono::milliseconds transfer_timeout{300};
    std::size_t max_response_bytes = kMaxResponseBytes;
};

}  // namespace cachepilot::conductor
