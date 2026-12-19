#pragma once

#include "cachepilot/conductor/conductor_config.hpp"
#include "cachepilot/prefix/cache_query.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace cachepilot::conductor {

class ConductorCacheQuery final : public prefix::CacheQuery {
public:
    explicit ConductorCacheQuery(ConductorConfig config);

    prefix::CacheQueryResult query(std::string_view model_id,
                                   std::span<const std::int32_t> tokens) const override;

private:
    const ConductorConfig config_;
};

}  // namespace cachepilot::conductor
