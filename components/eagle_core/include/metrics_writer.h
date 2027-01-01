#pragma once

#include <cstddef>
#include <cstdint>

// Writes the Prometheus text format, version 0.0.4, into a fixed buffer. Like
// JsonWriter it never allocates: once something does not fit, ok() is false and
// stays false, and the text must not be sent.
//
//   metrics.gauge("eagleeye_stream_clients", "Viewers connected")
//       .label("kind", "lan").value(2);
//
// gives
//
//   # HELP eagleeye_stream_clients Viewers connected
//   # TYPE eagleeye_stream_clients gauge
//   eagleeye_stream_clients{kind="lan"} 2
//
// A metric with several samples repeats .label().value() for each of them.
class MetricsWriter
{
public:
  MetricsWriter(char *buffer, size_t capacity);

  // Names must be literals that are valid metric names: they are not checked.
  MetricsWriter &gauge(const char *name, const char *help);
  MetricsWriter &counter(const char *name, const char *help); // name ends in _total
  MetricsWriter &label(const char *name, const char *value);

  MetricsWriter &value(int64_t value); // for a counter, below 0 is written as 0
  // Microseconds, written as seconds with six decimals: no floating point.
  MetricsWriter &seconds(int64_t microseconds);
  // A tenth of a unit, such as 9.7 frames per second as 97.
  MetricsWriter &tenths(int64_t value);

  bool ok() const { return ok_; }
  size_t length() const { return length_; }

private:
  void put(char value);
  void raw(const char *text);
  void escaped(const char *text, bool quotes);
  void family(const char *name, const char *help, const char *type);
  void start_value();
  void decimal(int64_t value, int64_t scale, int digits);

  char *buffer_;
  size_t capacity_;
  size_t length_ = 0;
  const char *name_ = "";
  bool counter_ = false;
  bool name_written_ = false;
  bool labels_open_ = false;
  bool ok_ = true;
};
