#pragma once

#include "cachepilot/prefix/prefix_cache_index.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cachepilot::prefix {

struct CacheQueryResult {
    bool success = false;
    std::vector<InstanceHit> hits;
    std::string error;
};

class CacheQuery {
public:
    virtual ~CacheQuery() = default;

    virtual CacheQueryResult query(
        std::string_view model_id,
        std::span<const std::int32_t> tokens) const = 0;
};

}  // namespace cachepilot::prefix
