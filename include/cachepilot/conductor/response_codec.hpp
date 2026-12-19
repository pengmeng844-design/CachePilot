#pragma once

#include "cachepilot/prefix/cache_query.hpp"

#include <cstddef>
#include <string>

namespace cachepilot::conductor {

prefix::CacheQueryResult decode_response(const std::string& body, std::size_t token_count);

}  // namespace cachepilot::conductor
