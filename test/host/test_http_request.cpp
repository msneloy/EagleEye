#include "http_request.h"

#include <gtest/gtest.h>

#include <string>

namespace
{
// "admin:correct horse" in base64, from the base64 tool, not from our encoder.
constexpr char GOOD[] = "Basic YWRtaW46Y29ycmVjdCBob3JzZQ==";

TEST(BasicAuth, AcceptsTheRightLogin)
{
  EXPECT_TRUE(basic_auth_matches(GOOD, "admin", "correct horse"));
}

TEST(BasicAuth, HandlesEveryBase64PaddingLength)
{
  EXPECT_TRUE(basic_auth_matches("Basic YTpi", "a", "b"));         // no padding
  EXPECT_TRUE(basic_auth_matches("Basic YTpiYw==", "a", "bc"));    // two
  EXPECT_TRUE(basic_auth_matches("Basic YTpiY2Q=", "a", "bcd"));   // one
  EXPECT_TRUE(basic_auth_matches("Basic YTrDqQ==", "a", "\xc3\xa9")); // bytes above 127
}

class BadHeader : public ::testing::TestWithParam<const char *> {};
TEST_P(BadHeader, IsRefused)
{
  EXPECT_FALSE(basic_auth_matches(GetParam(), "admin", "correct horse"));
}
INSTANTIATE_TEST_SUITE_P(Values, BadHeader,
    ::testing::Values(nullptr, "", "Basic", "Basic ", "Bearer YWRtaW46Y29ycmVjdCBob3JzZQ==",
                      "YWRtaW46Y29ycmVjdCBob3JzZQ==", "Basic  YWRtaW46Y29ycmVjdCBob3JzZQ==",
                      "Basic YWRtaW46Y29ycmVjdCBob3JzZQ",   // padding cut off
                      "Basic YWRtaW46Y29ycmVjdCBob3JzZQ==x", // something after it
                      "Basic YWRtaW46d3Jvbmc="));            // admin:wrong

TEST(BasicAuth, RefusesAnOversizedHeader)
{
  EXPECT_FALSE(basic_auth_matches((std::string("Basic ") + std::string(100000, 'A')).c_str(), "admin", "correct horse"));
  EXPECT_FALSE(basic_auth_matches((std::string(GOOD) + std::string(5000, '=')).c_str(), "admin", "correct horse"));
}

TEST(BasicAuth, AnUnsetPasswordMatchesNothing)
{
  EXPECT_FALSE(basic_auth_matches("Basic YWRtaW46", "admin", "")); // "admin:"
  EXPECT_FALSE(basic_auth_matches(GOOD, "admin", nullptr));
}

TEST(BasicAuth, RefusesCredentialsLongerThanItsBuffer)
{
  const std::string password(200, 'p');
  EXPECT_FALSE(basic_auth_matches("Basic x", "admin", password.c_str()));
}

TEST(SecureEquals, ComparesWholeStrings)
{
  EXPECT_TRUE(secure_equals("abc123", "abc123"));
  EXPECT_FALSE(secure_equals("abc12", "abc123"));
  EXPECT_FALSE(secure_equals("abc1234", "abc123"));
  EXPECT_FALSE(secure_equals("abc124", "abc123"));
  EXPECT_FALSE(secure_equals("", "abc123"));
  EXPECT_FALSE(secure_equals(nullptr, "abc123"));
}

TEST(SecureEquals, ALengthDifferenceOf256StillCounts)
{
  // Kept in one byte, the length difference would read as zero.
  EXPECT_FALSE(secure_equals((std::string("abc") + std::string(256, 'x')).c_str(), "abc"));
}

TEST(FormValue, DecodesEscapesAndPlus)
{
  char value[32];
  ASSERT_TRUE(form_value("ssid=My+Home%21&password=a%26b%3Dc", "ssid", value, sizeof(value)));
  EXPECT_STREQ(value, "My Home!");
  ASSERT_TRUE(form_value("ssid=My+Home%21&password=a%26b%3Dc", "password", value, sizeof(value)));
  EXPECT_STREQ(value, "a&b=c");
}

TEST(FormValue, MatchesWholeKeysOnly)
{
  char value[8];
  EXPECT_FALSE(form_value("led_level=9", "led", value, sizeof(value)));
  EXPECT_FALSE(form_value("xfps=9", "fps", value, sizeof(value)));
  ASSERT_TRUE(form_value("xfps=9&fps=5", "fps", value, sizeof(value)));
  EXPECT_STREQ(value, "5");
  ASSERT_TRUE(form_value("fps=", "fps", value, sizeof(value)));
  EXPECT_STREQ(value, "");
  EXPECT_FALSE(form_value("fps", "fps", value, sizeof(value)));
  EXPECT_FALSE(form_value("", "fps", value, sizeof(value)));
}

TEST(FormValue, RefusesBadEscapesAndOverflow)
{
  char value[4];
  for (const char *body : {"a=%", "a=%4", "a=%zz", "a=%00", "a=four"}) EXPECT_FALSE(form_value(body, "a", value, sizeof(value))) << body;
  EXPECT_TRUE(form_value("a=tri", "a", value, sizeof(value))) << "exactly fits, with its terminator";
  EXPECT_FALSE(form_value(("a=" + std::string(5000, 'x')).c_str(), "a", value, sizeof(value)));
}

TEST(ParseU32, TakesPlainDecimalWithinLimits)
{
  uint32_t value = 0;
  EXPECT_TRUE(parse_u32("4294967295", 0, UINT32_MAX, value));
  EXPECT_EQ(value, UINT32_MAX);
  EXPECT_TRUE(parse_u32("20", 1, 20, value));
  EXPECT_EQ(value, 20u);
  for (const char *text : {"", "-1", "+1", " 1", "1 ", "0x10", "1e3", "4294967296", "99999999999999999999999"})
    EXPECT_FALSE(parse_u32(text, 0, UINT32_MAX, value)) << text;
  EXPECT_FALSE(parse_u32("0", 1, 20, value));
  EXPECT_FALSE(parse_u32("21", 1, 20, value));
  EXPECT_FALSE(parse_u32(nullptr, 0, 1, value));
  EXPECT_EQ(value, 20u) << "refused input must not change the output";
}

TEST(FetchSite, OtherWebSitesMayNotChangeThings)
{
  EXPECT_TRUE(fetch_site_allowed(nullptr)); // curl, the upload script
  EXPECT_TRUE(fetch_site_allowed("same-origin"));
  EXPECT_TRUE(fetch_site_allowed("none")); // typed into the address bar
  EXPECT_FALSE(fetch_site_allowed("cross-site"));
  EXPECT_FALSE(fetch_site_allowed("same-site"));
  EXPECT_FALSE(fetch_site_allowed("anything else"));
}
}
