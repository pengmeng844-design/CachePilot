#pragma once

#include "cachepilot/conductor/conductor_config.hpp"
#include "cachepilot/conductor/http_transport.hpp"
#include "cachepilot/conductor/query_codec.hpp"
#include "cachepilot/conductor/response_codec.hpp"
#include "cachepilot/prefix/cache_query.hpp"

namespace cachepilot::conductor {

class ConductorCacheQuery final : public prefix::CacheQuery {
public:
    explicit ConductorCacheQuery(ConductorConfig config)
        : config_(std::move(config)) {}

    prefix::CacheQueryResult query(
        std::string_view model_id,
        std::span<const std::int32_t> tokens) const override;

private:
    ConductorConfig config_;
};

inline prefix::CacheQueryResult ConductorCacheQuery::query(
    std::string_view model_id,
    std::span<const std::int32_t> tokens) const {
    const auto body = encode_query(model_id, tokens, config_.block_size);
    const auto response = post_query(config_, body);

    if (!response.success) {
        return {false, {}, response.error};
    }
    return decode_response(response.body, tokens.size());
}

}  // namespace cachepilot::conductor
