#pragma once

#include "cachepilot/conductor/conductor_config.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace cachepilot::conductor {

struct HttpQueryResult {
    bool success = false;
    int status = 0;
    std::string body;
    std::string error;
};

bool valid_config(const ConductorConfig& config) noexcept;
HttpQueryResult post_query(const ConductorConfig& config, const std::vector<std::uint8_t>& body);

}  // namespace cachepilot::conductor
