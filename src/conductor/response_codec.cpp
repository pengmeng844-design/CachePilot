#include "cachepilot/conductor/response_codec.hpp"

#include "cachepilot/conductor/conductor_config.hpp"
#include "cachepilot/detail/identifier.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <map>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace cachepilot::conductor {
namespace {

struct Invalid {
    const char* error;
};

using Counts = prefix::TierHitCounts;
using Rank = std::int64_t;

class Reader {
public:
    explicit Reader(std::string_view input, std::size_t limit)
        : input_(input), limit_(limit) {}

    bool empty() const noexcept { return input_.empty(); }

    std::size_t map_size(std::size_t cap) {
        const auto tag = byte();
        std::uint64_t count;
        if ((tag & 0xf0U) == 0x80U) count = tag & 0x0fU;
        else if (tag == 0xde) count = number(2);
        else if (tag == 0xdf) count = number(4);
        else throw Invalid{"map_required"};
        if (count > cap || count > input_.size() / 2) throw Invalid{"map_limit"};
        return static_cast<std::size_t>(count);
    }

    std::string_view text(std::size_t cap) {
        const auto tag = byte();
        std::uint64_t length;
        if ((tag & 0xe0U) == 0xa0U) length = tag & 0x1fU;
        else if (tag == 0xd9) length = number(1);
        else if (tag == 0xda) length = number(2);
        else if (tag == 0xdb) length = number(4);
        else throw Invalid{"text_required"};
        if (length > cap || length > input_.size()) throw Invalid{"text_limit"};
        const auto result = input_.substr(0, static_cast<std::size_t>(length));
        input_.remove_prefix(result.size());
        return result;
    }

    Counts instance() {
        const auto size = map_size(7);
        if (size != 5 && size != 7) throw Invalid{"instance_fields"};
        Fields fields;
        std::map<Rank, std::size_t> dp;
        std::map<Rank, Counts> ranks;
        bool have_dp = false;
        bool have_ranks = false;
        for (std::size_t i = 0; i < size; ++i) {
            const auto name = text(32);
            if (name == "dp") {
                if (have_dp) throw Invalid{"duplicate_dp"};
                have_dp = true;
                const auto n = map_size(kMaxRanks);
                for (std::size_t k = 0; k < n; ++k) {
                    const auto key = rank();
                    if (!dp.emplace(key, count()).second) throw Invalid{"duplicate_rank"};
                }
            } else if (name == "rank_matches") {
                if (have_ranks) throw Invalid{"duplicate_rank_matches"};
                have_ranks = true;
                const auto n = map_size(kMaxRanks);
                for (std::size_t k = 0; k < n; ++k) {
                    const auto key = rank();
                    if (map_size(4) != 4) throw Invalid{"invalid_rank_fields"};
                    Fields rank_fields;
                    for (unsigned j = 0; j < 4; ++j) {
                        const auto field = text(32);
                        rank_fields.put(field, count());
                    }
                    if (!ranks.emplace(key, rank_fields.get(false)).second) {
                        throw Invalid{"duplicate_rank"};
                    }
                }
            } else {
                fields.put(name, count());
            }
        }

        const auto aggregate = fields.get(true);
        if (have_ranks != have_dp || dp.size() != ranks.size()) throw Invalid{"rank_mismatch"};
        if (have_ranks) {
            Counts maximum;
            for (const auto& [id, hit] : ranks) {
                const auto it = dp.find(id);
                if (it == dp.end() || it->second != hit.device_tokens) {
                    throw Invalid{"dp_mismatch"};
                }
                maximum.device_tokens = std::max(maximum.device_tokens, hit.device_tokens);
                maximum.cpu_local_tokens = std::max(maximum.cpu_local_tokens, hit.cpu_local_tokens);
                maximum.cpu_share_tokens = std::max(maximum.cpu_share_tokens, hit.cpu_share_tokens);
                maximum.disk_tokens = std::max(maximum.disk_tokens, hit.disk_tokens);
            }
            maximum.total_matched_tokens = maximum.disk_tokens;
            if (aggregate != maximum) throw Invalid{"aggregate_mismatch"};
        }
        return aggregate;
    }

private:
    struct Fields {
        static constexpr std::array<std::string_view, 5> names{
            "device", "cpu_local", "cpu_share", "disk", "longest_matched"};
        std::array<std::size_t, 5> values{};
        unsigned seen = 0;

        void put(std::string_view key, std::size_t value) {
            const auto it = std::find(names.begin(), names.end(), key);
            if (it == names.end()) throw Invalid{"unknown_field"};
            const auto i = static_cast<unsigned>(it - names.begin());
            if (seen & (1U << i)) throw Invalid{"duplicate_field"};
            seen |= 1U << i;
            values[i] = value;
        }

        Counts get(bool aggregate) const {
            if (seen != (aggregate ? 31U : 15U) || values[0] > values[1] ||
                values[1] > values[2] || values[2] > values[3] ||
                (aggregate && values[3] != values[4])) {
                throw Invalid{"invalid_tier_counts"};
            }
            return {values[0], values[1], values[2], values[3], values[3]};
        }
    };

    std::uint8_t byte() {
        if (input_.empty()) throw Invalid{"truncated_response"};
        const auto value = static_cast<std::uint8_t>(input_.front());
        input_.remove_prefix(1);
        return value;
    }

    std::uint64_t number(unsigned bytes) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bytes; ++i) value = (value << 8) | byte();
        return value;
    }

    std::size_t count() {
        const auto tag = byte();
        std::uint64_t value;
        if (tag <= 0x7f) {
            value = tag;
        } else if (tag >= 0xcc && tag <= 0xcf) {
            value = number(1U << (tag - 0xcc));
        } else if (tag >= 0xd0 && tag <= 0xd3) {
            const unsigned width = 1U << (tag - 0xd0);
            value = number(width);
            if (value >> (width * 8 - 1)) throw Invalid{"negative_count"};
        } else {
            throw Invalid{"integer_required"};
        }
        if (value > limit_) throw Invalid{"count_exceeds_query"};
        return static_cast<std::size_t>(value);
    }

    Rank rank() {
        const auto s = text(20);
        Rank value{};
        const auto end = s.data() + s.size();
        const auto parsed = std::from_chars(s.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end || value < 0) {
            throw Invalid{"invalid_rank"};
        }
        return value;
    }

    std::string_view input_;
    std::size_t limit_;
};

}  // namespace

prefix::CacheQueryResult decode_response(const std::string& body, std::size_t token_count) {
    if (body.empty() || body.size() > kMaxResponseBytes || token_count > kMaxQueryTokens) {
        return {false, {}, "response_limit"};
    }
    try {
        // Fixed-depth grammar. No allocation proportional to an unchecked wire length.
        Reader reader(body, token_count);
        if (reader.map_size(1) != 1 || reader.text(16) != "instances") {
            throw Invalid{"invalid_instances"};
        }
        const auto count = reader.map_size(kMaxInstances);
        std::vector<prefix::InstanceHit> hits;
        hits.reserve(count);
        std::set<std::string_view> ids;
        for (std::size_t i = 0; i < count; ++i) {
            const auto id = reader.text(kMaxIdBytes);
            if (!detail::valid_identifier(id, kMaxIdBytes) || !ids.insert(id).second) {
                throw Invalid{"invalid_instance_id"};
            }
            hits.push_back({std::string(id), reader.instance()});
        }
        if (!reader.empty()) throw Invalid{"trailing_data"};
        return {true, std::move(hits), {}};
    } catch (const Invalid& invalid) {
        return {false, {}, invalid.error};
    }
}

}  // namespace cachepilot::conductor
