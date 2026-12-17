#pragma once

#include <cstddef>
#include <string>

namespace cachepilot::conductor {

struct ConductorConfig {
    std::string host = "127.0.0.1";
    int port = 8081;
    std::size_t block_size = 16;
};

}  // namespace cachepilot::conductor
