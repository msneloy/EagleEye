#include "metrics_writer.h"

#include <cinttypes>
#include <cstdio>

MetricsWriter::MetricsWriter(char *buffer, size_t capacity) : buffer_(buffer), capacity_(capacity)
{
  if (buffer_ == nullptr || capacity_ == 0) ok_ = false;
  else buffer_[0] = '\0';
}

void MetricsWriter::put(char value)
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

void MetricsWriter::raw(const char *text)
{
  for (; *text != '\0'; ++text) put(*text);
}

// The format escapes a backslash and a line feed everywhere, and a quote only
// inside a label value.
void MetricsWriter::escaped(const char *text, bool quotes)
{
  for (; *text != '\0'; ++text)
  {
    if (*text == '\n') raw("\\n");
    else
    {
      if (*text == '\\' || (quotes && *text == '"')) put('\\');
      put(*text);
    }
  }
}

void MetricsWriter::family(const char *name, const char *help, const char *type)
{
  name_ = name;
  raw("# HELP ");
  raw(name);
  put(' ');
  escaped(help, false);
  raw("\n# TYPE ");
  raw(name);
  put(' ');
  raw(type);
  put('\n');
}

MetricsWriter &MetricsWriter::gauge(const char *name, const char *help)
{
  counter_ = false;
  family(name, help, "gauge");
  return *this;
}

MetricsWriter &MetricsWriter::counter(const char *name, const char *help)
{
  counter_ = true;
  family(name, help, "counter");
  return *this;
}

MetricsWriter &MetricsWriter::label(const char *name, const char *value)
{
  if (!name_written_) raw(name_);
  put(labels_open_ ? ',' : '{');
  name_written_ = labels_open_ = true;
  raw(name);
  raw("=\"");
  escaped(value == nullptr ? "" : value, true);
  put('"');
  return *this;
}

void MetricsWriter::start_value()
{
  if (!name_written_) raw(name_);
  if (labels_open_) put('}');
  put(' ');
  name_written_ = labels_open_ = false;
}

void MetricsWriter::decimal(int64_t value, int64_t scale, int digits)
{
  start_value();
  if (counter_ && value < 0) value = 0;
  char text[32];
  if (digits == 0) snprintf(text, sizeof(text), "%" PRId64 "\n", value);
  else
  {
    // The magnitude in unsigned arithmetic: -INT64_MIN does not fit an int64_t.
    const uint64_t magnitude = value < 0 ? 0 - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
    const uint64_t divisor = static_cast<uint64_t>(scale);
    snprintf(text, sizeof(text), "%s%" PRIu64 ".%0*" PRIu64 "\n", value < 0 ? "-" : "", magnitude / divisor,
             digits, magnitude % divisor);
  }
  raw(text);
}

MetricsWriter &MetricsWriter::value(int64_t value)
{
  decimal(value, 1, 0);
  return *this;
}

MetricsWriter &MetricsWriter::seconds(int64_t microseconds)
{
  decimal(microseconds, 1000000, 6);
  return *this;
}

MetricsWriter &MetricsWriter::tenths(int64_t value)
{
  decimal(value, 10, 1);
  return *this;
}
