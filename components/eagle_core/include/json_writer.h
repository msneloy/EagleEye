#pragma once

#include <cstddef>
#include <cstdint>

// Builds one JSON document in a caller-supplied buffer. It never writes past
// the end: if the document does not fit, ok() turns false and the caller sends
// an error instead of truncated JSON.
class JsonWriter
{
public:
  JsonWriter(char *buffer, size_t capacity);

  JsonWriter &begin_object(const char *key = nullptr);
  JsonWriter &end_object();
  JsonWriter &begin_array(const char *key = nullptr);
  JsonWriter &end_array();

  JsonWriter &string(const char *key, const char *value); // escaped; nullptr is null
  JsonWriter &integer(const char *key, int64_t value);
  // A tenth of a unit: 97 is written as 9.7.
  JsonWriter &tenths(const char *key, int64_t value);
  JsonWriter &boolean(const char *key, bool value);
  JsonWriter &null(const char *key);
  // value when present, null when not.
  JsonWriter &optional(const char *key, bool present, int64_t value);

  bool ok() const { return ok_; }
  size_t length() const { return length_; }

private:
  void put(char value);
  void raw(const char *text);
  void quoted(const char *text);
  void start_value(const char *key);

  char *buffer_;
  size_t capacity_;
  size_t length_ = 0;
  bool ok_ = true;
  bool need_comma_ = false;
};
