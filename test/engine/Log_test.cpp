#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/Log.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace native;
using namespace native::engine;

TEST(EngineLog, Options) {
  ConfigValue logging = ConfigValue::map();
  logging.set("level", "warning");
  ConfigValue &levels = logging.set("levels", ConfigValue::map());
  levels.set("book", "debug");
  logging.set("file", "logs/engine.log");
  logging.set("maxFileSize", 1000000);
  logging.set("maxFiles", 3);
  logging.set("backendCpu", 2);
  const log::Options options = logOptions(logging);
  EXPECT_EQ(options.level, log::Level::Warning);
  ASSERT_EQ(options.levels.size(), 1u);
  EXPECT_EQ(options.levels[0].first, "book");
  EXPECT_EQ(options.levels[0].second, log::Level::Debug);
  EXPECT_EQ(options.file, "logs/engine.log");
  EXPECT_EQ(options.maxFileSize, 1000000u);
  EXPECT_EQ(options.maxFiles, 3u);
  EXPECT_EQ(options.backendCpu, 2);
  EXPECT_EQ(logOptions(ConfigValue()).level, log::Level::Info) << "no logging section: the defaults";
  EXPECT_EQ(log::levelText(log::Level::Notice), "notice");

  const auto errorOf = [](const ConfigValue &value) -> std::string {
    try {
      logOptions(value);
    } catch (const ConfigError &e) {
      return e.what();
    }
    return "no error";
  };
  ConfigValue unknown = ConfigValue::map();
  unknown.set("lvl", "info").setLocation("a.yaml:3:3");
  EXPECT_EQ(errorOf(unknown), "a.yaml:3:3: unknown key lvl in logging");
  ConfigValue wrongLevel = ConfigValue::map();
  wrongLevel.set("level", "verbose").setLocation("a.yaml:4:10");
  EXPECT_EQ(errorOf(wrongLevel),
            "a.yaml:4:10: unknown log level verbose: trace, debug, info, notice, warning, error, critical or off");
}

TEST(EngineLog, File) {
  const std::filesystem::path file =
      std::filesystem::temp_directory_path() / ("nn_log_test_" + std::to_string(nntest::processId()) + ".log");
  log::Options options;
  options.file = file.string();
  options.levels = {{"log.quiet", log::Level::Warning}};
  log::setup(options);
  log::Logger *logger = log::logger("log.file");
  log::Logger *quiet = log::logger("log.quiet");
  log::setup(log::Options{}); // the loggers created next write to standard output again

  NN_LOG_INFO(logger, "{} levels for {}", 64, std::string("AAPL"));
  NN_LOG_DEBUG(logger, "below the level");
  NN_LOG_INFO(quiet, "below its own level");
  NN_LOG_WARNING(quiet, "warned");
  log::flush(logger);
  log::flush(quiet);

  std::stringstream text;
  text << std::ifstream(file).rdbuf();
  EXPECT_NE(text.str().find("INFO     log.file     64 levels for AAPL"), std::string::npos) << text.str();
  EXPECT_NE(text.str().find("WARNING  log.quiet    warned"), std::string::npos) << text.str();
  EXPECT_EQ(text.str().find("below"), std::string::npos) << text.str();
  std::filesystem::remove(file);
}
