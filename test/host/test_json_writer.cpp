#include "json_writer.h"

#include <gtest/gtest.h>

#include <climits>
#include <cstring>
#include <vector>

namespace
{
TEST(JsonWriter, WritesNestedDocuments)
{
  char text[256];
  JsonWriter json(text, sizeof(text));
  json.begin_object().integer("a", -5).boolean("b", true).null("c").begin_array("d");
  json.begin_object().string("e", "f").end_object().begin_object().end_object().string(nullptr, "g").end_array();
  json.optional("h", false, 1).optional("i", true, 2).string("j", nullptr).end_object();
  ASSERT_TRUE(json.ok());
  EXPECT_STREQ(text, R"({"a":-5,"b":true,"c":null,"d":[{"e":"f"},{},"g"],"h":null,"i":2,"j":null})");
  EXPECT_EQ(json.length(), strlen(text));
}

TEST(JsonWriter, EscapesWhatWouldBreakOut)
{
  char text[128];
  JsonWriter json(text, sizeof(text));
  json.begin_object().string("model", "a\"b\\c\n\x01").end_object();
  EXPECT_STREQ(text, R"({"model":"a\"b\\c\u000a\u0001"})");
}

TEST(JsonWriter, HoldsTheLargestNumbers)
{
  char text[64];
  JsonWriter json(text, sizeof(text));
  json.begin_array().integer(nullptr, INT64_MIN).integer(nullptr, INT64_MAX).end_array();
  EXPECT_STREQ(text, "[-9223372036854775808,9223372036854775807]");
}

TEST(JsonWriter, ReportsOverflowAtEverySizeAndNeverWritesPastTheEnd)
{
  constexpr char DOCUMENT[] = R"({"key":"value"})";
  for (size_t capacity = 1; capacity <= sizeof(DOCUMENT); ++capacity)
  {
    std::vector<char> text(capacity); // exact size: the sanitizer sees any overrun
    JsonWriter json(text.data(), text.size());
    json.begin_object().string("key", "value").end_object();
    EXPECT_EQ(json.ok(), capacity == sizeof(DOCUMENT)) << capacity;
    EXPECT_LT(strnlen(text.data(), capacity), capacity) << "always terminated";
  }
  EXPECT_FALSE(JsonWriter(nullptr, 10).ok());
}
}
