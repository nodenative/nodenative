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
  for (NanoDuration d : {NanoDuration(1), NanoDuration(999), NanoDuration(123456789), NanoDuration(86399999999999),
                         NanoDuration(INT64_MAX), NanoDuration(-INT64_MAX), NanoDuration(std::chrono::months(7)) + 1ns}) {
    EXPECT_EQ(parseDuration(formatDuration(d)), d) << formatDuration(d);
  }
}
