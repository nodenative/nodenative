#include "native/util/NanoTime.hpp"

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

using Wide = __int128;

[[noreturn]] void invalid(std::string_view text, std::string_view why) {
  throw std::invalid_argument("duration " + std::string(text) + ": " + std::string(why));
}

} // namespace

NanoDuration parseDuration(std::string_view text) {
  std::string_view rest = text;
  const bool negative = !rest.empty() && rest.front() == '-';
  if (negative) {
    rest.remove_prefix(1);
  }
  Wide whole = 0, fraction = 0, scale = 1;
  size_t digits = 0, decimals = 0;
  while (!rest.empty() && rest.front() >= '0' && rest.front() <= '9') {
    whole = whole * 10 + (rest.front() - '0');
    if (whole > INT64_MAX) {
      invalid(text, "too large");
    }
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
  const Wide scaled = fraction * unit->nanoseconds;
  if (scaled % scale != 0) {
    invalid(text, "finer than a nanosecond");
  }
  const Wide value = whole * unit->nanoseconds + scaled / scale;
  if (value > INT64_MAX) {
    invalid(text, "too large");
  }
  return NanoDuration(int64_t(negative ? -value : value));
}

std::string formatDuration(NanoDuration duration) {
  Wide value = duration.count();
  if (value == 0) {
    return "0s";
  }
  std::string text;
  if (value < 0) {
    text = "-";
    value = -value;
  }
  for (const Unit &unit : Units) {
    if (value < unit.nanoseconds) {
      continue;
    }
    Wide scale = 1;
    for (int decimals = 0; decimals <= 9; ++decimals, scale *= 10) {
      if (value * scale % unit.nanoseconds != 0) {
        continue;
      }
      text += std::to_string(int64_t(value / unit.nanoseconds));
      if (decimals > 0) {
        const std::string fraction = std::to_string(int64_t(value % unit.nanoseconds * scale / unit.nanoseconds));
        text += "." + std::string(size_t(decimals) - fraction.size(), '0') + fraction;
      }
      return text + std::string(unit.name);
    }
  }
  return text + std::to_string(int64_t(value)) + "ns"; // not reached: ns always fits
}

} // namespace native::util
