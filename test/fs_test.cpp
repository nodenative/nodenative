#include "native/native.hpp"
#include "gtest/gtest.h"

#include <filesystem>

TEST(FsTest, stringToFlags) {
  EXPECT_EQ(native::fs::stringToFlags("r"), UV_FS_O_RDONLY);
  EXPECT_EQ(native::fs::stringToFlags("rs"), UV_FS_O_RDONLY | UV_FS_O_SYNC);
  EXPECT_EQ(native::fs::stringToFlags("sr"), UV_FS_O_RDONLY | UV_FS_O_SYNC);
  EXPECT_EQ(native::fs::stringToFlags("rw"), UV_FS_O_RDWR);
  EXPECT_EQ(native::fs::stringToFlags("r+"), UV_FS_O_RDWR);
  EXPECT_EQ(native::fs::stringToFlags("rs+"), UV_FS_O_RDWR | UV_FS_O_SYNC);
  EXPECT_EQ(native::fs::stringToFlags("sr+"), UV_FS_O_RDWR | UV_FS_O_SYNC);
  EXPECT_EQ(native::fs::stringToFlags("w"), UV_FS_O_TRUNC | UV_FS_O_CREAT | UV_FS_O_WRONLY);
  EXPECT_EQ(native::fs::stringToFlags("wx"), UV_FS_O_TRUNC | UV_FS_O_CREAT | UV_FS_O_WRONLY | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("xw"), UV_FS_O_TRUNC | UV_FS_O_CREAT | UV_FS_O_WRONLY | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("w+"), UV_FS_O_TRUNC | UV_FS_O_CREAT | UV_FS_O_RDWR | UV_FS_O_RDWR);
  EXPECT_EQ(native::fs::stringToFlags("wx+"),
            UV_FS_O_TRUNC | UV_FS_O_CREAT | UV_FS_O_RDWR | UV_FS_O_RDWR | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("xw+"),
            UV_FS_O_TRUNC | UV_FS_O_CREAT | UV_FS_O_RDWR | UV_FS_O_RDWR | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("a"), UV_FS_O_APPEND | UV_FS_O_CREAT | UV_FS_O_WRONLY);
  EXPECT_EQ(native::fs::stringToFlags("ax"), UV_FS_O_APPEND | UV_FS_O_CREAT | UV_FS_O_WRONLY | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("xa"), UV_FS_O_APPEND | UV_FS_O_CREAT | UV_FS_O_WRONLY | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("a+"), UV_FS_O_APPEND | UV_FS_O_CREAT | UV_FS_O_RDWR);
  EXPECT_EQ(native::fs::stringToFlags("ax+"), UV_FS_O_APPEND | UV_FS_O_CREAT | UV_FS_O_RDWR | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("xa+"), UV_FS_O_APPEND | UV_FS_O_CREAT | UV_FS_O_RDWR | UV_FS_O_EXCL);
  EXPECT_EQ(native::fs::stringToFlags("z"), 0);
}

TEST(FsTest, asyncReadWrite) {
  std::shared_ptr<native::Loop> loop = native::Loop::Create();
  bool finished = false;
  [](std::shared_ptr<native::Loop> loop, bool &finished) -> native::Future<void> {
    namespace fs = native::fs;
    const std::string dir =
        co_await fs::mkdtemp(std::filesystem::temp_directory_path().generic_string() + "/nodenative-XXXXXX");
    const std::string path = dir + "/file";
    const std::string text(100000, 'x');

    const fs::file_handle out = co_await fs::open(path, fs::create | fs::write_only | fs::truncate);
    const int written = co_await fs::write(out, text + "end");
    EXPECT_EQ(written, 100003);
    co_await fs::close(out);

    std::shared_ptr<std::string> content = co_await fs::readFile(path);
    EXPECT_TRUE(*content == text + "end");
    EXPECT_EQ((co_await fs::stat(path))->size, 100003u);

    const fs::file_handle in = co_await fs::open(path, "r");
    content = co_await fs::read(in, 1000, 100000);
    EXPECT_EQ(*content, "end"); // only what was read
    content = co_await fs::read(in, 1000, 100003);
    EXPECT_EQ(*content, "");
    co_await fs::close(in);
    co_await fs::unlink(path);
    co_await fs::rmdir(dir);

    int code = 0;
    try {
      co_await fs::open(path);
    } catch (const native::FutureError &e) {
      code = e.error.code();
    }
    EXPECT_EQ(code, UV_ENOENT);
    finished = true;
  }(loop, finished).error([](const native::FutureError &e) { ADD_FAILURE() << e.message(); });
  loop->run();
  EXPECT_TRUE(finished);
}
