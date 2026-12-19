#pragma once

#include "cachepilot/prefix/cache_query.hpp"

namespace cachepilot::prefix {

class LocalCacheQuery final : public CacheQuery {
public:
    explicit LocalCacheQuery(const PrefixCacheIndex& index) : index_(index) {}
    LocalCacheQuery(const PrefixCacheIndex&&) = delete;

    CacheQueryResult query(std::string_view model_id,
                           std::span<const std::int32_t> tokens) const override {
        return {true, index_.query(model_id, tokens), {}};
    }

private:
    const PrefixCacheIndex& index_;
};

}  // namespace cachepilot::prefix
