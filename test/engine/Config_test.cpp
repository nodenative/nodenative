#include <gtest/gtest.h>
#include <native/engine/Config.hpp>

using namespace native::engine;

TEST(EngineConfig, Values) {
  ConfigValue node = ConfigValue::map();
  node.setLocation("a.yaml:2:3");
  node.set("name", "book");
  node.set("thread", 1).setLocation("a.yaml:3:11");
  ConfigValue &limits = node.set("limits", ConfigValue::list());
  limits.push(10);
  limits.push(2.5);

  EXPECT_EQ(node.kind(), ConfigValue::Kind::Map);
  EXPECT_EQ(node.keys(), (std::vector<std::string>{"name", "thread", "limits"})) << "in the order of the config";
  EXPECT_EQ(node["name"].asString(), "book");
  EXPECT_EQ(node["thread"].asUnsigned(7), 1u);
  EXPECT_EQ(node["limits"].size(), 2u);
  EXPECT_EQ(node["limits"][0].asDouble(), 10.0) << "an integer is a number";
  EXPECT_EQ(node["limits"][1].asDouble(), 2.5);
  EXPECT_TRUE(node["limits"][2].isNull());
  EXPECT_TRUE(node["missing"].isNull());
  EXPECT_TRUE(node["missing"]["deeper"].isNull()) << "a null value reads as an empty map";
  EXPECT_FALSE(node.has("missing"));
  EXPECT_TRUE(node.has("name"));

  node.set("name", "risk");
  EXPECT_EQ(node["name"].asString(), "risk");
  EXPECT_EQ(node.size(), 3u) << "set replaces";
}

// A relative path is relative to the folder of the config file, an absolute one stays. The separator is '/'
TEST(EngineConfig, Paths) {
  const auto path = [](const char *file, const char *location) {
    ConfigValue value(file);
    value.setLocation(location);
    return configPath(value);
  };
  EXPECT_EQ(path("venues.csv", "conf/a.yaml:2:3"), "conf/venues.csv");
  EXPECT_EQ(path("data/venues.csv", "conf/a.yaml:2:3"), "conf/data/venues.csv");
  EXPECT_EQ(path("venues.csv", "a.yaml:2:3"), "venues.csv");
  EXPECT_EQ(path("venues.csv", ""), "venues.csv");
  EXPECT_EQ(path("", "conf/a.yaml:2:3"), "");
  EXPECT_EQ(path("/data/venues.csv", "/etc/a.yaml:2:3"), "/data/venues.csv");
#ifdef _WIN32
  EXPECT_EQ(path("C:/data/venues.csv", "conf/a.yaml:2:3"), "C:/data/venues.csv");
  EXPECT_EQ(path("C:\\data\\venues.csv", "conf/a.yaml:2:3"), "C:/data/venues.csv");
  EXPECT_EQ(path("venues.csv", "C:\\conf\\a.yaml:2:3"), "C:/conf/venues.csv");
  EXPECT_EQ(path("/data/venues.csv", "C:/conf/a.yaml:2:3"), "C:/data/venues.csv") << "on the drive of the config";
#endif
}

TEST(EngineConfig, Errors) {
  ConfigValue node = ConfigValue::map();
  node.setLocation("a.yaml:2:3");
  node.set("thread", -1).setLocation("a.yaml:3:11");
  node.set("name", "book").setLocation("a.yaml:4:9");

  const auto errorOf = [](auto &&f) -> std::string {
    try {
      f();
    } catch (const ConfigError &e) {
      return e.what();
    }
    return "no error";
  };
  EXPECT_EQ(errorOf([&] { node.at("type"); }), "a.yaml:2:3: missing type");
  EXPECT_EQ(errorOf([&] { node["thread"].asUnsigned(7); }), "a.yaml:3:11: expected an integer from 0 to 7, found -1");
  EXPECT_EQ(errorOf([&] { node["name"].asInt(); }), "a.yaml:4:9: expected an integer, found a text");
  EXPECT_EQ(errorOf([&] { node["name"]["x"]; }), "a.yaml:4:9: expected a map, found a text");
  EXPECT_EQ(errorOf([&] { node[size_t(0)]; }), "a.yaml:2:3: expected a list, found a map");
  EXPECT_EQ(errorOf([&] { ConfigValue().asBool(); }), "expected a boolean, found null") << "no location";
}

TEST(EngineConfig, Duration) {
  using namespace std::chrono_literals;
  ConfigValue map = ConfigValue::map();
  map.set("interval", "1.5s");
  map.set("zero", 0);
  map.set("bad", "1x").setLocation("a.yaml:4:8");
  map.set("number", 100).setLocation("a.yaml:5:11");
  EXPECT_EQ(map["interval"].asDuration(), 1500ms);
  EXPECT_EQ(map["zero"].asDuration(), 0ns);
  try {
    map["bad"].asDuration();
    FAIL();
  } catch (const ConfigError &e) {
    EXPECT_STREQ(e.what(), "a.yaml:4:8: duration 1x: unknown unit x: ns, us, ms, s, m, h, d, w, M, Y");
  }
  EXPECT_THROW(map["number"].asDuration(), ConfigError) << "a number needs a unit";
}
