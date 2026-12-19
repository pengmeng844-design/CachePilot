#include "cachepilot/conductor/conductor_cache_query.hpp"

#include "cachepilot/conductor/http_transport.hpp"
#include "cachepilot/conductor/query_codec.hpp"
#include "cachepilot/conductor/response_codec.hpp"

#include <new>
#include <stdexcept>
#include <utility>

namespace cachepilot::conductor {

ConductorCacheQuery::ConductorCacheQuery(ConductorConfig config)
    : config_(std::move(config)) {
    if (!valid_config(config_)) throw std::invalid_argument("invalid Conductor configuration");
}

prefix::CacheQueryResult ConductorCacheQuery::query(
    std::string_view model_id, std::span<const std::int32_t> tokens) const {
    try {
        auto response = post_query(config_, encode_query(model_id, tokens, config_.block_size));
        if (!response.success) return {false, {}, std::move(response.error)};
        return decode_response(response.body, tokens.size());
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::invalid_argument&) {
        return {false, {}, "invalid_query"};
    } catch (...) {
        return {false, {}, "conductor_query_failed"};
    }
}

}  // namespace cachepilot::conductor
