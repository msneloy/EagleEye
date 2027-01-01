#include "json_writer.h"

#include <cinttypes>
#include <cstdio>

JsonWriter::JsonWriter(char *buffer, size_t capacity) : buffer_(buffer), capacity_(capacity)
{
  if (buffer_ == nullptr || capacity_ == 0) ok_ = false;
  else buffer_[0] = '\0';
}

void JsonWriter::put(char value)
{
  if (!ok_) return;
  if (length_ + 1 >= capacity_)
  {
    ok_ = false;
    return;
  }
  buffer_[length_++] = value;
  buffer_[length_] = '\0';
}

void JsonWriter::raw(const char *text)
{
  for (; *text != '\0'; ++text) put(*text);
}

void JsonWriter::quoted(const char *text)
{
  put('"');
  for (; *text != '\0'; ++text)
  {
    const unsigned char value = static_cast<unsigned char>(*text);
    if (value == '"' || value == '\\')
    {
      put('\\');
      put(static_cast<char>(value));
    }
    else if (value < 0x20)
    {
      char escaped[7];
      snprintf(escaped, sizeof(escaped), "\\u%04x", value);
      raw(escaped);
    }
    else put(static_cast<char>(value));
  }
  put('"');
}

void JsonWriter::start_value(const char *key)
{
  if (need_comma_) put(',');
  if (key != nullptr)
  {
    quoted(key);
    put(':');
  }
  need_comma_ = true;
}

JsonWriter &JsonWriter::begin_object(const char *key)
{
  start_value(key);
  put('{');
  need_comma_ = false;
  return *this;
}

JsonWriter &JsonWriter::end_object()
{
  put('}');
  need_comma_ = true;
  return *this;
}

JsonWriter &JsonWriter::begin_array(const char *key)
{
  start_value(key);
  put('[');
  need_comma_ = false;
  return *this;
}

JsonWriter &JsonWriter::end_array()
{
  put(']');
  need_comma_ = true;
  return *this;
}

JsonWriter &JsonWriter::string(const char *key, const char *value)
{
  if (value == nullptr) return null(key);
  start_value(key);
  quoted(value);
  return *this;
}

JsonWriter &JsonWriter::integer(const char *key, int64_t value)
{
  start_value(key);
  char text[24];
  snprintf(text, sizeof(text), "%" PRId64, value);
  raw(text);
  return *this;
}

JsonWriter &JsonWriter::tenths(const char *key, int64_t value)
{
  start_value(key);
  const uint64_t magnitude = value < 0 ? 0 - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
  char text[24];
  snprintf(text, sizeof(text), "%s%" PRIu64 ".%" PRIu64, value < 0 ? "-" : "", magnitude / 10, magnitude % 10);
  raw(text);
  return *this;
}

JsonWriter &JsonWriter::boolean(const char *key, bool value)
{
  start_value(key);
  raw(value ? "true" : "false");
  return *this;
}

JsonWriter &JsonWriter::null(const char *key)
{
  start_value(key);
  raw("null");
  return *this;
}

JsonWriter &JsonWriter::optional(const char *key, bool present, int64_t value)
{
  return present ? integer(key, value) : null(key);
}
