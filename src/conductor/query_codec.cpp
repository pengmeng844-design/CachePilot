#include "cachepilot/conductor/query_codec.hpp"

#include "cachepilot/conductor/conductor_config.hpp"
#include "cachepilot/detail/identifier.hpp"

#include <limits>
#include <stdexcept>

namespace cachepilot::conductor {
namespace {

using Bytes = std::vector<std::uint8_t>;

void append_be(Bytes& out, std::uint64_t value, unsigned count) {
    for (unsigned i = count; i > 0; --i) {
        out.push_back(static_cast<std::uint8_t>(value >> ((i - 1) * 8)));
    }
}

void positive(Bytes& out, std::uint64_t value) {
    if (value < 128) {
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xff) {
        out.push_back(0xcc);
        append_be(out, value, 1);
    } else if (value <= 0xffff) {
        out.push_back(0xcd);
        append_be(out, value, 2);
    } else if (value <= 0xffffffffULL) {
        out.push_back(0xce);
        append_be(out, value, 4);
    } else {
        out.push_back(0xcf);
        append_be(out, value, 8);
    }
}

void token(Bytes& out, std::int32_t value) {
    if (value >= 0) {
        positive(out, static_cast<std::uint32_t>(value));
    } else if (value >= -32) {
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value >= -128) {
        out.push_back(0xd0);
        append_be(out, static_cast<std::uint32_t>(value), 1);
    } else if (value >= -32768) {
        out.push_back(0xd1);
        append_be(out, static_cast<std::uint32_t>(value), 2);
    } else {
        out.push_back(0xd2);
        append_be(out, static_cast<std::uint32_t>(value), 4);
    }
}

void text(Bytes& out, std::string_view value) {
    if (value.size() < 32) {
        out.push_back(static_cast<std::uint8_t>(0xa0U | value.size()));
    } else if (value.size() <= 255) {
        out.push_back(0xd9);
        append_be(out, value.size(), 1);
    } else {
        out.push_back(0xda);
        append_be(out, value.size(), 2);
    }
    out.insert(out.end(), value.begin(), value.end());
}

}  // namespace

Bytes encode_query(std::string_view model, std::span<const std::int32_t> tokens,
                   std::size_t block_size) {
    if (!detail::valid_identifier(model, kMaxIdBytes) || tokens.empty() ||
        tokens.size() > kMaxQueryTokens || block_size == 0 ||
        block_size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::invalid_argument("invalid Conductor query");
    }

    // Preserve the original sorted key order and minimal integer encodings.
    Bytes out;
    out.reserve(64 + model.size() + 5 * tokens.size());
    out.push_back(0x83);
    text(out, "block_size");
    positive(out, block_size);
    text(out, "model");
    text(out, model);
    text(out, "token_ids");
    if (tokens.size() < 16) {
        out.push_back(static_cast<std::uint8_t>(0x90U | tokens.size()));
    } else {
        out.push_back(0xdc);
        append_be(out, tokens.size(), 2);
    }
    for (auto value : tokens) token(out, value);
    return out;
}

}  // namespace cachepilot::conductor
