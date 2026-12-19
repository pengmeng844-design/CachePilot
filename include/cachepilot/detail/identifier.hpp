#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cachepilot::detail {

// UTF-8 text identifier. Reject C0 controls, DEL, overlong forms, surrogates
// and code points outside the Unicode range.
inline bool valid_identifier(std::string_view s, std::size_t limit) noexcept {
    if (s.empty() || s.size() > limit) return false;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i++]);
        if (c < 0x20 || c == 0x7f) return false;
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        const std::size_t extra = c < 0xe0 ? 1 : (c < 0xf0 ? 2 : 3);
        if (extra > s.size() - i) return false;
        const auto next = static_cast<unsigned char>(s[i]);
        if ((c == 0xe0 && next < 0xa0) || (c == 0xed && next > 0x9f) ||
            (c == 0xf0 && next < 0x90) || (c == 0xf4 && next > 0x8f)) {
            return false;
        }
        for (std::size_t k = 0; k < extra; ++k) {
            if ((static_cast<unsigned char>(s[i++]) & 0xc0U) != 0x80U) return false;
        }
    }
    return true;
}

}  // namespace cachepilot::detail
