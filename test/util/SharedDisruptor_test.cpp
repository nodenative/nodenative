#include "../TestPlatform.hpp"

#include <gtest/gtest.h>
#include <native/util/Disruptor.hpp>
#include <native/util/MappedFile.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace native::util;

namespace {

/// A file for the memory of a ring, removed after the test
std::string memoryPath(const char *name) {
  std::string path = testing::TempDir();
  if (!path.ends_with('/')) {
    path += '/';
  }
  return path + "nnring-" + std::to_string(nntest::processId()) + "-" + name;
}

std::vector<uint64_t> readAll(DisruptorReader &reader) {
  std::vector<uint64_t> values;
  reader.poll([&](const Frame &frame) {
    EXPECT_EQ(frame.type, 3u);
    EXPECT_EQ(frame.size, 8u);
    values.push_back(frame.as<uint64_t>());
  });
  return values;
}

} // namespace

// A process that runs again makes new files: the mapped one is no longer at its path, even with the same content
TEST(MappedFile, AtPath) {
  const std::string path = memoryPath("atpath");
  MappedFile created = MappedFile::create(path + ".new", 4096);
  created.rename(path);
  MappedFile opened = MappedFile::open(path);
  EXPECT_TRUE(created.atPath());
  EXPECT_TRUE(opened.atPath());
  std::filesystem::copy_file(path, path + ".copy");
  std::filesystem::rename(path + ".copy", path);
  EXPECT_FALSE(opened.atPath()) << "a copy is another file";
  MappedFile again = MappedFile::open(path);
  EXPECT_TRUE(again.atPath());
  std::filesystem::remove(path);
  EXPECT_FALSE(again.atPath());
  EXPECT_FALSE(MappedFile().atPath());
}

TEST(SharedDisruptor, Reader) {
  Disruptor ring("book", 8, 8);
  auto feed = ring.addPublisher("feed");
  MappedFile memory = MappedFile::create(memoryPath("reader"), ring.memoryBytes());
  ring.start(memory.data()); // no subscriber: publishers never wait
  EXPECT_TRUE(ring.shared());
  EXPECT_FALSE(ring.usesSpsc());

  MappedFile mapped = MappedFile::open(memory.path());
  DisruptorReader oldest(mapped.data(), ring.slots(), ring.slotSize(), ring.stride());
  for (uint64_t i = 0; i < 3; ++i) {
    feed.publish(3, i);
  }
  DisruptorReader latest(mapped.data(), ring.slots(), ring.slotSize(), ring.stride(), DisruptorReader::From::Latest);
  EXPECT_EQ(readAll(oldest), (std::vector<uint64_t>{0, 1, 2}));
  EXPECT_TRUE(readAll(latest).empty());
  feed.publish(3, uint64_t(3));
  EXPECT_EQ(readAll(oldest), (std::vector<uint64_t>{3}));
  EXPECT_EQ(readAll(latest), (std::vector<uint64_t>{3}));
  EXPECT_EQ(oldest.claimed(), 4u);

  // 20 frames in a ring of 8: a reader that didn't read loses the oldest, and goes half a ring behind
  for (uint64_t i = 4; i < 24; ++i) {
    feed.publish(3, i);
  }
  EXPECT_EQ(readAll(oldest), (std::vector<uint64_t>{20, 21, 22, 23}));
  EXPECT_EQ(oldest.lost(), 16u);
  EXPECT_EQ(oldest.position(), 24u);
  DisruptorReader late(mapped.data(), ring.slots(), ring.slotSize(), ring.stride());
  EXPECT_EQ(readAll(late), (std::vector<uint64_t>{16, 17, 18, 19, 20, 21, 22, 23})) << "the whole ring";
  EXPECT_EQ(late.lost(), 0u);
}

TEST(SharedDisruptor, SubscribersAndPublishers) {
  // A subscriber in the process still holds the publishers back; a reader of the memory doesn't
  Disruptor ring("book", 4, 8);
  auto feed = ring.addPublisher("feed");
  auto other = ring.addPublisher("other");
  auto strategy = ring.addSubscriber("strategy");
  MappedFile memory = MappedFile::create(memoryPath("gating"), ring.memoryBytes());
  ring.start(memory.data());
  EXPECT_TRUE(ring.usesCas());
  EXPECT_EQ(ring.stride() % CacheLineSize, 0u);
  DisruptorReader reader(memory.data(), ring.slots(), ring.slotSize(), ring.stride());
  for (uint64_t i = 0; i < 4; ++i) {
    EXPECT_TRUE((i % 2 == 0 ? feed : other).tryPublish(3, i));
  }
  EXPECT_FALSE(feed.tryPublish(3, uint64_t(4))) << "full: strategy didn't read";
  EXPECT_EQ(readAll(reader), (std::vector<uint64_t>{0, 1, 2, 3}));
  EXPECT_EQ(strategy.poll([](const Frame &) {}), 4u);
  EXPECT_TRUE(other.tryPublish(3, uint64_t(4)));
  EXPECT_EQ(readAll(reader), (std::vector<uint64_t>{4}));

  Disruptor misaligned("x", 4, 8);
  misaligned.addPublisher("feed");
  EXPECT_THROW(misaligned.start(static_cast<std::byte *>(memory.data()) + 8), std::logic_error);
}

// A publisher in another process: the reader never sees a frame half written, and counts what it lost
TEST(SharedDisruptor, OtherProcess) {
#ifdef _WIN32
  GTEST_SKIP() << "no fork() on Windows";
#else
  constexpr uint64_t Frames = 300000, Words = 6;
  Disruptor ring("book", 64, Words * 8);
  auto feed = ring.addPublisher("feed");
  MappedFile memory = MappedFile::create(memoryPath("process"), ring.memoryBytes());
  ring.start(memory.data());
  DisruptorReader reader(memory.data(), ring.slots(), ring.slotSize(), ring.stride());

  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    uint64_t words[Words];
    for (uint64_t i = 1; i <= Frames; ++i) {
      std::fill(words, words + Words, i);
      feed.publish(3, words, sizeof(words));
    }
    ::_exit(0);
  }
  uint64_t read = 0, torn = 0, backwards = 0, last = 0;
  bool done = false;
  while (!done) {
    int status = 0;
    const bool exited = ::waitpid(child, &status, WNOHANG) == child;
    reader.poll([&](const Frame &frame) {
      const auto *words = static_cast<const uint64_t *>(frame.data);
      for (uint64_t k = 1; k < Words; ++k) {
        torn += words[k] != words[0];
      }
      backwards += words[0] <= last;
      last = words[0];
      ++read;
    });
    done = exited && reader.position() == reader.claimed();
  }
  EXPECT_EQ(torn, 0u);
  EXPECT_EQ(backwards, 0u);
  EXPECT_EQ(last, Frames);
  EXPECT_EQ(read + reader.lost(), Frames) << "each frame read or counted lost";
#endif
}
