#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace native::util {

/// A duration in nanoseconds: std::chrono::nanoseconds, a signed 64-bit count of nanoseconds (about ±292 years)
using NanoDuration = std::chrono::nanoseconds;
/// A time of the system clock (UTC since 1970-01-01, without leap seconds) in nanoseconds: the same 8 bytes as an
/// int64_t, so a plain field of a record. It can be printed with std::format("{}", t).
using NanoTimestamp = std::chrono::sys_time<NanoDuration>;

static_assert(sizeof(NanoDuration) == sizeof(int64_t) && alignof(NanoDuration) == alignof(int64_t));
static_assert(sizeof(NanoTimestamp) == sizeof(int64_t) && alignof(NanoTimestamp) == alignof(int64_t));
static_assert(std::is_trivially_copyable_v<NanoTimestamp> && std::is_standard_layout_v<NanoTimestamp>);

/// The time of the system clock (its precision is 1 µs on macOS)
inline NanoTimestamp nanoNow() {
  return std::chrono::time_point_cast<NanoDuration>(std::chrono::system_clock::now());
}

/// seconds * 10^9 + nanoseconds into out (0 <= nanoseconds < 10^9): false beyond int64, where the sum alone counts
/// (-9223372037 seconds and 145224192 nanoseconds fit). Exact in 64 bits, with every compiler (MSVC has no __int128).
bool combineNanoseconds(int64_t seconds, int64_t nanoseconds, int64_t &out);

/// Reads a duration of the config: a number, with a fraction or not, and a unit, e.g. 100ms, 1.5s, 2m, -1h.
///   ns, us (or µs), ms, s, m (minute), h, d, w (week), M (month), Y (year)
/// A month and a year are the averages of the Gregorian calendar, as std::chrono::months and years: 30.436875 and
/// 365.2425 days. 0 needs no unit. Throws std::invalid_argument for another text, a duration finer than a nanosecond
/// (1.0000000001s) or beyond the range of NanoDuration.
NanoDuration parseDuration(std::string_view text);

/// The text parseDuration() reads back to the same duration, in the largest unit that shows it exactly with at most 9
/// decimals: 1.5s, 100ms, 1.5m (90 seconds), 61s, 1Y, 0s.
std::string formatDuration(NanoDuration duration);

/// ISO 8601 in UTC, with the decimals the time needs (none, up to 9): 2025-12-20T10:00:00Z, 2025-12-20T10:00:00.5Z,
/// 2025-12-20T10:00:00.123456789Z. parseTimestamp() reads it back.
std::string formatTimestamp(NanoTimestamp time);

/// Reads a time in UTC: 2025-12-20, 2025-12-20T10:00, 2025-12-20T10:00:00.123456789Z, with a space instead of the T
/// and with or without the Z. Throws std::invalid_argument for another text, a date that doesn't exist, or a time
/// beyond the range of NanoTimestamp (years 1678 to 2261).
NanoTimestamp parseTimestamp(std::string_view text);

} // namespace native::util
