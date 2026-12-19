#pragma once

#include <chrono>
#include <ratio>
#include <type_traits>

namespace cachepilot::detail {

// On the Linux steady clock an integral number of ticks makes up one ms.
// Subtract in the unsigned domain after checking order. This also works for
// time_point::min() .. time_point::max() and milliseconds::max().
inline bool older_than(std::chrono::steady_clock::time_point now,
                       std::chrono::steady_clock::time_point stamp,
                       std::chrono::milliseconds age) noexcept {
    using Clock = std::chrono::steady_clock;
    using U = std::make_unsigned_t<Clock::rep>;
    using Scale = std::ratio_divide<std::milli, Clock::period>;
    static_assert(Scale::den == 1 && sizeof(U) >= sizeof(age.count()));
    if (age.count() < 0) return true;
    if (now <= stamp) return false;
    const U ticks = static_cast<U>(now.time_since_epoch().count()) -
                    static_cast<U>(stamp.time_since_epoch().count());
    constexpr U per_ms = Scale::num;
    const auto limit = static_cast<U>(age.count());
    return ticks / per_ms > limit || (ticks / per_ms == limit && ticks % per_ms != 0);
}

}  // namespace cachepilot::detail
