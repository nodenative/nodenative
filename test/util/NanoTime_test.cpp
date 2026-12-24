#include <gtest/gtest.h>
#include <native/util/NanoTime.hpp>

#include <stdexcept>

using namespace native::util;
using namespace std::chrono_literals;

TEST(NanoTime, Types) {
  EXPECT_EQ(sizeof(NanoDuration), sizeof(int64_t));
  EXPECT_EQ(sizeof(NanoTimestamp), sizeof(int64_t));
  EXPECT_GT(nanoNow().time_since_epoch(), NanoDuration::zero());
}

TEST(NanoTime, Parse) {
  EXPECT_EQ(parseDuration("1s"), 1s);
  EXPECT_EQ(parseDuration("1.5s"), 1500ms);
  EXPECT_EQ(parseDuration("100ms"), 100ms);
  EXPECT_EQ(parseDuration("250us"), 250us);
  EXPECT_EQ(parseDuration("250µs"), 250us);
  EXPECT_EQ(parseDuration("7ns"), 7ns);
  EXPECT_EQ(parseDuration("1m"), 1min) << "m is a minute";
  EXPECT_EQ(parseDuration("2h"), 2h);
  EXPECT_EQ(parseDuration("1d"), 24h);
  EXPECT_EQ(parseDuration("1w"), 7 * 24h);
  EXPECT_EQ(parseDuration("1M"), std::chrono::months(1)) << "M is a month: 30.436875 days";
  EXPECT_EQ(parseDuration("1Y"), std::chrono::years(1)) << "365.2425 days";
  EXPECT_EQ(parseDuration("0.5d"), 12h);
  EXPECT_EQ(parseDuration(".5s"), 500ms);
  EXPECT_EQ(parseDuration("-1.25s"), -1250ms);
  EXPECT_EQ(parseDuration("0"), 0ns) << "0 needs no unit";
  EXPECT_EQ(parseDuration("1.000000001s"), 1s + 1ns);
  EXPECT_EQ(parseDuration("292Y"), std::chrono::years(292));

  for (const char *wrong : {"", "s", "1", "10", "1x", "1 s", "1.s", "1.0000000001s", "0.5ns", "300Y", "--1s", "1sm"}) {
    EXPECT_THROW(parseDuration(wrong), std::invalid_argument) << wrong;
  }
  try {
    parseDuration("1.0000000001s");
  } catch (const std::invalid_argument &e) {
    EXPECT_STREQ(e.what(), "duration 1.0000000001s: finer than a nanosecond");
  }
}

TEST(NanoTime, Format) {
  EXPECT_EQ(formatDuration(0ns), "0s");
  EXPECT_EQ(formatDuration(1s), "1s");
  EXPECT_EQ(formatDuration(1500ms), "1.5s");
  EXPECT_EQ(formatDuration(100ms), "100ms");
  EXPECT_EQ(formatDuration(90s), "1.5m");
  EXPECT_EQ(formatDuration(61s), "61s") << "1.01666... minutes is not exact";
  EXPECT_EQ(formatDuration(36h), "1.5d");
  EXPECT_EQ(formatDuration(14 * 24h), "2w");
  EXPECT_EQ(formatDuration(30 * 24h), "30d");
  EXPECT_EQ(formatDuration(std::chrono::years(1)), "1Y");
  EXPECT_EQ(formatDuration(std::chrono::months(3)), "3M");
  EXPECT_EQ(formatDuration(1s + 1ns), "1.000000001s");
  EXPECT_EQ(formatDuration(-250us), "-250us");
  EXPECT_EQ(formatDuration(1050ns), "1.05us");

  // Each text reads back to the same duration
  for (NanoDuration d :
       {NanoDuration(1), NanoDuration(999), NanoDuration(123456789), NanoDuration(86399999999999),
        NanoDuration(INT64_MAX), NanoDuration(-INT64_MAX), NanoDuration(std::chrono::months(7)) + 1ns}) {
    EXPECT_EQ(parseDuration(formatDuration(d)), d) << formatDuration(d);
  }
  // The limits, in 64-bit arithmetic
  EXPECT_EQ(parseDuration("9223372036854775807ns"), NanoDuration(INT64_MAX));
  EXPECT_EQ(parseDuration("-9223372036.854775807s"), NanoDuration(-INT64_MAX));
  EXPECT_THROW(parseDuration("9223372036854775808ns"), std::invalid_argument);
  EXPECT_THROW(parseDuration("9223372036.854775808s"), std::invalid_argument);
  EXPECT_THROW(parseDuration("292.3Y"), std::invalid_argument);
  EXPECT_EQ(parseDuration("292.27Y"), NanoDuration(9223150361040000000));
  EXPECT_EQ(formatDuration(NanoDuration(INT64_MIN)), "-9223372036.854775808s");
}

TEST(NanoTime, CombineNanoseconds) {
  int64_t out = 0;
  EXPECT_TRUE(combineNanoseconds(9223372036, 854775807, out));
  EXPECT_EQ(out, INT64_MAX);
  EXPECT_FALSE(combineNanoseconds(9223372036, 854775808, out));
  EXPECT_FALSE(combineNanoseconds(9223372037, 0, out));
  // Below INT64_MIN as seconds alone, not with the nanoseconds
  EXPECT_TRUE(combineNanoseconds(-9223372037, 145224192, out));
  EXPECT_EQ(out, INT64_MIN);
  EXPECT_FALSE(combineNanoseconds(-9223372037, 145224191, out));
  EXPECT_FALSE(combineNanoseconds(-9223372038, 999999999, out));
  EXPECT_TRUE(combineNanoseconds(-1, 999999999, out));
  EXPECT_EQ(out, -1);
  EXPECT_TRUE(combineNanoseconds(0, 0, out));
  EXPECT_EQ(out, 0);
}

TEST(NanoTime, Timestamps) {
  using namespace std::chrono;
  const NanoTimestamp t = sys_days(2025y / 12 / 20) + 10h + 1min + 2s + 123456789ns;
  EXPECT_EQ(formatTimestamp(t), "2025-12-20T10:01:02.123456789Z");
  EXPECT_EQ(formatTimestamp(sys_days(2025y / 12 / 20) + 500ms), "2025-12-20T00:00:00.5Z");
  EXPECT_EQ(formatTimestamp(NanoTimestamp{}), "1970-01-01T00:00:00Z");
  EXPECT_EQ(formatTimestamp(NanoTimestamp{} - 1ns), "1969-12-31T23:59:59.999999999Z");
  for (NanoTimestamp time : {t, NanoTimestamp{}, NanoTimestamp{} - 1ns, NanoTimestamp(NanoDuration(INT64_MAX)),
                             NanoTimestamp(NanoDuration(INT64_MIN + 1)), NanoTimestamp(NanoDuration(INT64_MIN))}) {
    EXPECT_EQ(parseTimestamp(formatTimestamp(time)), time) << formatTimestamp(time);
  }
  EXPECT_EQ(parseTimestamp("2025-12-20 10:01:02.123456789"), t);
  EXPECT_EQ(parseTimestamp("2025-12-20"), sys_days(2025y / 12 / 20));
  EXPECT_EQ(parseTimestamp("2025-12-20T10:01"), sys_days(2025y / 12 / 20) + 10h + 1min);
  for (const char *wrong : {"", "2025-12-32", "2025-02-29", "2025-12-20T24:00", "2025-12-20T10", "2025-12-20T10:00:00.",
                            "2025-12-20T10:00:00.1234567891", "2025-12-20Z1", "3000-01-01", "20251220",
                            "1677-09-21T00:12:43.145224191Z", "2262-04-11T23:47:16.854775808Z"}) {
    EXPECT_THROW(parseTimestamp(wrong), std::invalid_argument) << wrong;
  }
}
