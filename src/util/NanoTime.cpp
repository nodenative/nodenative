#include "native/util/NanoTime.hpp"

#include <format>
#include <numeric>
#include <stdexcept>

namespace native::util {

namespace {

struct Unit {
  std::string_view name;
  int64_t nanoseconds;
};

constexpr int64_t Second = 1'000'000'000;

// From the largest: formatDuration() takes the first that fits
constexpr Unit Units[] = {
    {"Y", std::chrono::duration_cast<NanoDuration>(std::chrono::years(1)).count()},
    {"M", std::chrono::duration_cast<NanoDuration>(std::chrono::months(1)).count()},
    {"w", 7 * 86400 * Second},
    {"d", 86400 * Second},
    {"h", 3600 * Second},
    {"m", 60 * Second},
    {"s", Second},
    {"ms", 1'000'000},
    {"us", 1'000},
    {"ns", 1},
};

[[noreturn]] void invalid(std::string_view text, std::string_view why) {
  throw std::invalid_argument("duration " + std::string(text) + ": " + std::string(why));
}

} // namespace

bool combineNanoseconds(int64_t seconds, int64_t nanoseconds, int64_t &out) {
  if (seconds >= 0) {
    if (seconds > (INT64_MAX - nanoseconds) / Second) {
      return false;
    }
    out = seconds * Second + nanoseconds;
    return true;
  }
  // (seconds + 1) * Second + (nanoseconds - Second): seconds * Second alone may be below INT64_MIN
  if (seconds + 1 < INT64_MIN / Second) {
    return false;
  }
  const int64_t high = (seconds + 1) * Second;
  if (high < INT64_MIN + (Second - nanoseconds)) {
    return false;
  }
  out = high + (nanoseconds - Second);
  return true;
}

NanoDuration parseDuration(std::string_view text) {
  std::string_view rest = text;
  const bool negative = !rest.empty() && rest.front() == '-';
  if (negative) {
    rest.remove_prefix(1);
  }
  // Exact in 64 bits, with every compiler (MSVC has no __int128). At most 18 decimals: fraction and scale fit.
  int64_t whole = 0, fraction = 0, scale = 1;
  size_t digits = 0, decimals = 0;
  while (!rest.empty() && rest.front() >= '0' && rest.front() <= '9') {
    const int digit = rest.front() - '0';
    if (whole > (INT64_MAX - digit) / 10) {
      invalid(text, "too large");
    }
    whole = whole * 10 + digit;
    rest.remove_prefix(1);
    ++digits;
  }
  if (!rest.empty() && rest.front() == '.') {
    rest.remove_prefix(1);
    while (!rest.empty() && rest.front() >= '0' && rest.front() <= '9') {
      if (decimals == 18) {
        invalid(text, "finer than a nanosecond");
      }
      fraction = fraction * 10 + (rest.front() - '0');
      scale *= 10;
      rest.remove_prefix(1);
      ++decimals;
    }
    if (decimals == 0) {
      invalid(text, "no digit after the point");
    }
  }
  if (digits + decimals == 0) {
    invalid(text, "expected a number and a unit, e.g. 100ms, 1.5s, 2m, 1d");
  }
  if (rest == "µs") {
    rest = "us";
  }
  const Unit *unit = nullptr;
  for (const Unit &u : Units) {
    if (u.name == rest) {
      unit = &u;
    }
  }
  if (unit == nullptr) {
    if (rest.empty() && whole == 0 && fraction == 0) {
      return NanoDuration::zero();
    }
    invalid(text, rest.empty() ? "no unit: ns, us, ms, s, m, h, d, w, M, Y"
                               : "unknown unit " + std::string(rest) + ": ns, us, ms, s, m, h, d, w, M, Y");
  }
  // fraction / scale of the unit is a whole number of nanoseconds when scale / g divides fraction (g: the greatest
  // common divisor of scale and the unit). It is less than the unit.
  const int64_t g = std::gcd(scale, unit->nanoseconds);
  if (fraction % (scale / g) != 0) {
    invalid(text, "finer than a nanosecond");
  }
  const int64_t part = fraction / (scale / g) * (unit->nanoseconds / g);
  if (whole > (INT64_MAX - part) / unit->nanoseconds) {
    invalid(text, "too large");
  }
  const int64_t value = whole * unit->nanoseconds + part;
  return NanoDuration(negative ? -value : value);
}

std::string formatDuration(NanoDuration duration) {
  if (duration.count() == 0) {
    return "0s";
  }
  // Unsigned: the size of INT64_MIN fits
  uint64_t value = uint64_t(duration.count());
  std::string text;
  if (duration.count() < 0) {
    text = "-";
    value = 0 - value;
  }
  for (const Unit &unit : Units) {
    const auto nanoseconds = uint64_t(unit.nanoseconds);
    if (value < nanoseconds) {
      continue;
    }
    // rest * scale / nanoseconds, the decimals, is a whole number when nanoseconds / g divides rest (g: the greatest
    // common divisor of scale and nanoseconds)
    const uint64_t rest = value % nanoseconds;
    uint64_t scale = 1;
    for (int decimals = 0; decimals <= 9; ++decimals, scale *= 10) {
      const uint64_t g = std::gcd(scale, nanoseconds);
      if (rest % (nanoseconds / g) != 0) {
        continue;
      }
      text += std::to_string(value / nanoseconds);
      if (decimals > 0) {
        const std::string fraction = std::to_string(rest / (nanoseconds / g) * (scale / g));
        text += "." + std::string(size_t(decimals) - fraction.size(), '0') + fraction;
      }
      return text + std::string(unit.name);
    }
  }
  return text + std::to_string(value) + "ns"; // not reached: ns always fits
}

std::string formatTimestamp(NanoTimestamp time) {
  using namespace std::chrono;
  // The day and the time in it without time - floor<days>(time): the first day of the range starts before INT64_MIN
  constexpr int64_t Day = 86400'000'000'000;
  const int64_t nanos = time.time_since_epoch().count();
  int64_t inDayNanos = nanos % Day, dayCount = nanos / Day; // toward 0
  if (inDayNanos < 0) {
    inDayNanos += Day;
    --dayCount;
  }
  const sys_days day{days(dayCount)};
  const NanoDuration inDay(inDayNanos);
  const year_month_day date(day);
  const hh_mm_ss<NanoDuration> clock(inDay);
  std::string text =
      std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}", int(date.year()), unsigned(date.month()), unsigned(date.day()),
                  clock.hours().count(), clock.minutes().count(), clock.seconds().count());
  int64_t fraction = clock.subseconds().count();
  if (fraction != 0) {
    int digits = 9;
    while (fraction % 10 == 0) {
      fraction /= 10;
      --digits;
    }
    text += std::format(".{:0{}}", fraction, digits);
  }
  return text + "Z";
}

NanoTimestamp parseTimestamp(std::string_view text) {
  using namespace std::chrono;
  const auto fail = [&](std::string_view why) -> NanoTimestamp {
    throw std::invalid_argument("time " + std::string(text) + ": " + std::string(why) +
                                ", e.g. 2025-12-20T10:00:00.123456789Z");
  };
  size_t at = 0;
  const auto number = [&](size_t digits) {
    int64_t value = 0;
    for (size_t i = 0; i < digits; ++i, ++at) {
      if (at >= text.size() || text[at] < '0' || text[at] > '9') {
        fail("not a time");
      }
      value = value * 10 + (text[at] - '0');
    }
    return value;
  };
  const auto expect = [&](char c) {
    if (at >= text.size() || text[at] != c) {
      fail("not a time");
    }
    ++at;
  };
  const int64_t y = number(4);
  expect('-');
  const int64_t mo = number(2);
  expect('-');
  const int64_t d = number(2);
  const year_month_day date{year(int(y)), month(unsigned(mo)), day(unsigned(d))};
  if (!date.ok()) {
    fail("no such date");
  }
  int64_t h = 0, mi = 0, s = 0, nanos = 0;
  if (at < text.size() && (text[at] == 'T' || text[at] == ' ')) {
    ++at;
    h = number(2);
    expect(':');
    mi = number(2);
    if (at < text.size() && text[at] == ':') {
      ++at;
      s = number(2);
      if (at < text.size() && text[at] == '.') {
        ++at;
        int digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
          if (++digits > 9) {
            fail("finer than a nanosecond");
          }
          nanos = nanos * 10 + (text[at++] - '0');
        }
        if (digits == 0) {
          fail("no digit after the point");
        }
        for (; digits < 9; ++digits) {
          nanos *= 10;
        }
      }
    }
    if (h > 23 || mi > 59 || s > 59) {
      fail("no such time of day");
    }
  }
  if (at < text.size() && text[at] == 'Z') {
    ++at;
  }
  if (at != text.size()) {
    fail("not a time");
  }
  // Years 0000 to 9999: the seconds fit
  const int64_t seconds = int64_t(sys_days(date).time_since_epoch().count()) * 86400 + h * 3600 + mi * 60 + s;
  int64_t value = 0;
  if (!combineNanoseconds(seconds, nanos, value)) {
    fail("beyond the range of NanoTimestamp");
  }
  return NanoTimestamp(NanoDuration(value));
}

} // namespace native::util
