#include <native/Regex.hpp>
#include <native/UriTemplate.hpp>
#include <native/UriTemplateValue.hpp>

#include <gtest/gtest.h>

#include <stdexcept>

using namespace native;

namespace {
using End = UriTemplate::End;

std::string matched(const UriTemplate &uriTemplate, const std::string &path, const End end) {
  size_t length;
  return uriTemplate.match(path, end, length) ? path.substr(0, length) : "<none>";
}
} // namespace

TEST(UriTemplateMatch, Simple) {
  const UriTemplate users("/users/{id}/roles");
  EXPECT_TRUE(users.isSimple());
  EXPECT_FALSE(users.isLiteral());
  UriTemplateValue values;
  EXPECT_TRUE(users.extract(values, "/users/42/roles"));
  EXPECT_EQ(values["id"].getString(), "42");
  EXPECT_EQ(values.getString(), "/users/42/roles");
  EXPECT_FALSE(users.extract(values, "/users//roles"));
  EXPECT_FALSE(users.extract(values, "/users/4/2/roles"));
  EXPECT_FALSE(users.extract(values, "/users/42/role"));

  // The parameter takes the most that lets the rest match, as [^/]+ would
  const UriTemplate file("/files/{name}.json");
  EXPECT_TRUE(file.extract(values, "/files/a.b.json"));
  EXPECT_EQ(values["name"].getString(), "a.b");
  const UriTemplate two("/{a}-{b}");
  EXPECT_TRUE(two.extract(values, "/x-y-z"));
  EXPECT_EQ(values["a"].getString(), "x-y");
  EXPECT_EQ(values["b"].getString(), "z");

  // '.' is still any character
  const UriTemplate dot("/v1.0/status");
  EXPECT_TRUE(dot.isSimple());
  EXPECT_FALSE(dot.isLiteral());
  EXPECT_EQ(matched(dot, "/v1.0/status", End::Whole), "/v1.0/status");
  EXPECT_EQ(matched(dot, "/v1x0/status", End::Whole), "/v1x0/status");

  // Regular expressions and formats use a regular expression
  EXPECT_FALSE(UriTemplate("/a[0-9]+").isSimple());
  EXPECT_FALSE(UriTemplate("/(?:a|b)").isSimple());
  EXPECT_TRUE(UriTemplate("/plain").isLiteral());
}

TEST(UriTemplateMatch, Ends) {
  for (const std::string text : {"/api", "/a.i", "/a[p]i"}) {
    const UriTemplate api(text);
    SCOPED_TRACE(text);
    EXPECT_EQ(matched(api, "/api", End::Whole), "/api");
    EXPECT_EQ(matched(api, "/api/x", End::Whole), "<none>");
    EXPECT_EQ(matched(api, "/api", End::Segments), "/api");
    EXPECT_EQ(matched(api, "/api/x", End::Segments), "/api");
    EXPECT_EQ(matched(api, "/apis", End::Segments), "<none>");
    EXPECT_EQ(matched(api, "/ap", End::Segments), "<none>");
  }
  EXPECT_EQ(matched(UriTemplate("/api"), "/apis", End::Prefix), "/api");
  // A template that ends with '/' matches a segment after it
  EXPECT_EQ(matched(UriTemplate("/api/"), "/api/x", End::Segments), "/api/");
  EXPECT_EQ(matched(UriTemplate("/"), "/anything/else", End::Segments), "/");
  // A parameter at the end with Segments: the whole segment
  EXPECT_EQ(matched(UriTemplate("/u/:id"), "/u/42/roles", End::Segments), "/u/42");
}

// The matcher of simple templates finds what their regular expression finds
TEST(UriTemplateMatch, SameAsRegex) {
  const char *templates[] = {"/users/{id}", "/users/:id/roles", "/f/{name}.json", "/{a}-{b}", "/{a}.{b}/x", "/v1.0/{x}",
                             "/",           "/{a}{b}",          "/x/:y",          "{a}/{b}"};
  const char *paths[] = {"/users/42", "/users/42/roles", "/f/a.b.json", "/x-y-z", "/a.b/x",  "/v1.0/s",
                         "/",         "/v1x0/s/t",       "/ab",         "a/b",    "/users/", "/f/.json",
                         "/-",        "/a.b.c/x",        "/users/4/2",  "//"};
  for (const char *text : templates) {
    const UriTemplate uriTemplate(text);
    ASSERT_TRUE(uriTemplate.isSimple()) << text;
    const std::unique_ptr<Regex> regex = Regex::Create(uriTemplate.getPattern(true, false));
    for (const char *path : paths) {
      SCOPED_TRACE(std::string(text) + " on " + path);
      std::unique_ptr<Smatch> match;
      const std::string pathText(path); // the match refers to it
      const bool regexMatches = regex->match(pathText, match, Regex::ANCHOR_BOTH);
      UriTemplateValue values;
      ASSERT_EQ(uriTemplate.extract(values, path), regexMatches);
      if (regexMatches) {
        for (size_t i = 0; i < uriTemplate.getParams().size(); ++i) {
          EXPECT_EQ(values[uriTemplate.getParams()[i]].getString(), match->str(int(i) + 1));
        }
      }
    }
  }
}

TEST(UriTemplateMatch, Errors) {
  EXPECT_THROW(UriTemplate("/{a}/{a}"), std::invalid_argument);
  EXPECT_THROW(UriTemplate("/{a:NoSuchFormat}"), std::invalid_argument);
  EXPECT_THROW(UriTemplate("/(a|b)"), std::invalid_argument);
  EXPECT_FALSE(UriTemplate::ContainCapturingGroup("/(?:a|b)"));
  EXPECT_FALSE(UriTemplate::ContainCapturingGroup("/\\(a\\)"));
  EXPECT_FALSE(UriTemplate::ContainCapturingGroup("/[(]a[)]"));
  EXPECT_FALSE(UriTemplate::ContainCapturingGroup("/[]()]"));
  EXPECT_TRUE(UriTemplate::ContainCapturingGroup("/[a](b)"));
  // Not a parameter: kept as text
  EXPECT_EQ(UriTemplate("/a{2}").getParams().size(), 0u);
  EXPECT_EQ(UriTemplate("/(?:a)").getParams().size(), 0u);
  EXPECT_EQ(UriTemplate("/:1").getParams().size(), 0u);
}

TEST(UriTemplateMatch, Values) {
  UriTemplateValue root;
  root.addChild("a", "1");
  EXPECT_THROW(root.addChild("a", "2"), std::invalid_argument);
  root.addChild("a", "3", true);
  EXPECT_EQ(root["a"].getString(), "3");
  EXPECT_THROW(root["b"], std::out_of_range);
  EXPECT_EQ(root.find("b"), nullptr);

  root.addChild("b", "4");
  EXPECT_FALSE(root.renameChild("a", "b"));
  EXPECT_FALSE(root.renameChild("x", "y"));
  EXPECT_TRUE(root.renameChild("a", "c"));
  EXPECT_EQ(root["c"].getString(), "3");
  EXPECT_EQ(root["c"].getName(), "c");
  EXPECT_EQ(root.find("a"), nullptr);
  EXPECT_TRUE(root.removeChild("c"));
  EXPECT_FALSE(root.removeChild("c"));

  UriTemplateValue moved(std::move(root));
  EXPECT_EQ(moved["b"].getString(), "4");
}
