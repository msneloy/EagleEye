#include "device_health.h"
#include "metrics_writer.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using testing::HasSubstr;
using testing::Not;

namespace
{
std::string render(const device_health_t &health)
{
  std::vector<char> text(8192);
  MetricsWriter metrics(text.data(), text.size());
  write_health_metrics(metrics, health);
  EXPECT_TRUE(metrics.ok());
  EXPECT_EQ(metrics.length(), strlen(text.data()));
  return text.data();
}

TEST(MetricsWriter, WritesTheFormatExactly)
{
  char text[512];
  MetricsWriter metrics(text, sizeof(text));
  metrics.gauge("a_bytes", "How much.").value(-5);
  metrics.counter("b_total", "How many.").label("kind", "x").value(7).label("kind", "y").label("other", "z").value(8);
  metrics.gauge("c_seconds", "How long.").seconds(1234567);
  metrics.gauge("d", "How often.").tenths(97);
  ASSERT_TRUE(metrics.ok());
  EXPECT_STREQ(text, "# HELP a_bytes How much.\n"
                     "# TYPE a_bytes gauge\n"
                     "a_bytes -5\n"
                     "# HELP b_total How many.\n"
                     "# TYPE b_total counter\n"
                     "b_total{kind=\"x\"} 7\n"
                     "b_total{kind=\"y\",other=\"z\"} 8\n"
                     "# HELP c_seconds How long.\n"
                     "# TYPE c_seconds gauge\n"
                     "c_seconds 1.234567\n"
                     "# HELP d How often.\n"
                     "# TYPE d gauge\n"
                     "d 9.7\n");
  EXPECT_EQ(metrics.length(), strlen(text));
}

TEST(MetricsWriter, EscapesLabelValuesAndHelp)
{
  char text[256];
  MetricsWriter metrics(text, sizeof(text));
  metrics.gauge("a", "quote \" slash \\ line\nend").label("l", "quote \" slash \\ line\nend").value(1);
  EXPECT_STREQ(text, "# HELP a quote \" slash \\\\ line\\nend\n"
                     "# TYPE a gauge\n"
                     "a{l=\"quote \\\" slash \\\\ line\\nend\"} 1\n");
}

TEST(MetricsWriter, WritesAMissingLabelValueAsEmpty)
{
  char text[128];
  MetricsWriter metrics(text, sizeof(text));
  metrics.gauge("a", "b").label("l", nullptr).value(1);
  EXPECT_THAT(text, HasSubstr("a{l=\"\"} 1\n"));
}

TEST(MetricsWriter, NeverWritesANegativeCounter)
{
  char text[512];
  MetricsWriter metrics(text, sizeof(text));
  metrics.counter("a_total", "b").value(-1).label("unit", "s").seconds(-2500000).label("unit", "t").tenths(-3);
  metrics.gauge("c", "d").value(-1).label("unit", "s").seconds(-2500000).label("unit", "min").tenths(INT64_MIN);
  EXPECT_THAT(text, HasSubstr("a_total 0\na_total{unit=\"s\"} 0.000000\na_total{unit=\"t\"} 0.0\n"));
  EXPECT_THAT(text, HasSubstr("c -1\nc{unit=\"s\"} -2.500000\nc{unit=\"min\"} -922337203685477580.8\n"));
}

// Whatever the size: no byte outside the buffer, and no half text that passes
// for a whole one.
TEST(MetricsWriter, SaysSoWhenTheBufferIsFull)
{
  const std::string whole = render(device_health_t{});
  for (size_t capacity = 0; capacity <= whole.size() + 1; ++capacity)
  {
    std::vector<char> text(capacity + 1, '#');
    MetricsWriter metrics(text.data(), capacity);
    write_health_metrics(metrics, device_health_t{});
    EXPECT_EQ(metrics.ok(), capacity == whole.size() + 1) << capacity;
    EXPECT_EQ(text[capacity], '#') << capacity;
    if (capacity > 0)
    {
      EXPECT_EQ(strlen(text.data()), metrics.length());
    }
  }
  MetricsWriter none(nullptr, 100);
  EXPECT_FALSE(none.ok());
}

device_health_t example()
{
  device_health_t health;
  health.version = "1.2-3-gabc";
  health.partition = "ota_1";
  health.boot_reason = "power_on";
  health.ota_state = "valid";
  health.uptime_us = 90061000001;
  health.cpu_idle_us[0] = 45000000000;
  health.cpu_idle_us[1] = 30000000000;
  health.temperature_c = 53;
  health.wifi_connected = true;
  health.rssi_dbm = -61;
  health.wifi_reconnects = 2;
  health.heap_free = 81234;
  health.heap_largest_block = 47104;
  health.heap_min_free = 43636;
  health.psram_free = 3400000;
  health.camera_ready = true;
  health.fps_x10 = 149;
  health.frames_captured = 900000;
  health.frames_dropped = 4;
  health.capture_errors = 3;
  health.clients_console = 1;
  health.clients_lan = 2;
  health.sd_mounted = true;
  health.sd_total = 7948206080;
  health.sd_free = 84000000;
  health.clips_recorded = 1500;
  health.clips_deleted = 1400;
  health.encrypt_failures = 1;
  health.write_failures = 5;
  return health;
}

TEST(HealthMetrics, ShowEveryNumber)
{
  const std::string text = render(example());
  for (const char *line : {
           "eagleeye_build_info{version=\"1.2-3-gabc\",partition=\"ota_1\"} 1",
           "eagleeye_boot_info{reason=\"power_on\"} 1",
           "eagleeye_ota_info{state=\"valid\"} 1",
           "eagleeye_uptime_seconds 90061.000001",
           "eagleeye_cpu_idle_seconds_total{core=\"0\"} 45000.000000",
           "eagleeye_cpu_idle_seconds_total{core=\"1\"} 30000.000000",
           "eagleeye_chip_temperature_celsius 53",
           "eagleeye_wifi_rssi_dbm -61",
           "eagleeye_wifi_reconnects_total 2",
           "eagleeye_heap_free_bytes 81234",
           "eagleeye_heap_largest_free_block_bytes 47104",
           "eagleeye_heap_min_free_bytes 43636",
           "eagleeye_psram_free_bytes 3400000",
           "eagleeye_camera_ready 1",
           "eagleeye_camera_frame_rate 14.9",
           "eagleeye_camera_frames_captured_total 900000",
           "eagleeye_camera_frames_dropped_total 4",
           "eagleeye_camera_capture_errors_total 3",
           "eagleeye_stream_clients{kind=\"console\"} 1",
           "eagleeye_stream_clients{kind=\"lan\"} 2",
           "eagleeye_stream_clients{kind=\"playback\"} 0",
           "eagleeye_sd_mounted 1",
           "eagleeye_sd_size_bytes 7948206080",
           "eagleeye_sd_free_bytes 84000000",
           "eagleeye_clips_recorded_total 1500",
           "eagleeye_clips_deleted_total 1400",
           "eagleeye_recording_failures_total{stage=\"encrypt\"} 1",
           "eagleeye_recording_failures_total{stage=\"write\"} 5",
       })
    EXPECT_THAT(text, HasSubstr("\n" + std::string(line) + "\n"));
}

TEST(HealthMetrics, LeaveOutWhatIsNotKnown)
{
  const std::string text = render(device_health_t{});
  EXPECT_THAT(text, Not(HasSubstr("eagleeye_wifi_rssi_dbm")));
  EXPECT_THAT(text, Not(HasSubstr("eagleeye_sd_size_bytes")));
  EXPECT_THAT(text, Not(HasSubstr("eagleeye_sd_free_bytes")));
  EXPECT_THAT(text, HasSubstr("\neagleeye_sd_mounted 0\n"));
}

// Names are checked for real by promtool in CI; these are this project's rules.
TEST(HealthMetrics, FollowTheNamingRules)
{
  std::istringstream lines(render(example()));
  std::map<std::string, std::string> types;
  std::string line;
  while (std::getline(lines, line))
  {
    std::istringstream words(line);
    std::string hash, what, name, type;
    if (line[0] == '#')
    {
      words >> hash >> what >> name >> type;
      EXPECT_EQ(name.rfind("eagleeye_", 0), 0U) << name;
      if (what != "TYPE") continue;
      EXPECT_TRUE(types.emplace(name, type).second) << name << " appears twice";
      EXPECT_EQ(type == "counter", name.size() > 6 && name.substr(name.size() - 6) == "_total") << name;
    }
    else
    {
      name = line.substr(0, line.find_first_of("{ "));
      EXPECT_EQ(types.count(name), 1U) << name << " has no HELP and TYPE";
    }
  }
}

// What a real board sends must fit, with every number as long as it can be.
TEST(HealthMetrics, FitTheFirmwareBufferAtTheirLongest)
{
  device_health_t health = example();
  static const std::string long_text(32, '"'); // each one is escaped to two
  health.version = health.partition = health.boot_reason = health.ota_state = long_text.c_str();
  health.uptime_us = health.cpu_idle_us[0] = health.cpu_idle_us[1] = INT64_MAX;
  health.temperature_c = health.rssi_dbm = INT32_MIN;
  health.sd_total = health.sd_free = INT64_MAX;
  for (uint32_t *value : {&health.wifi_reconnects, &health.heap_free, &health.heap_largest_block, &health.heap_min_free,
                          &health.psram_free, &health.fps_x10, &health.frames_captured, &health.frames_dropped,
                          &health.capture_errors, &health.clients_console, &health.clients_lan,
                          &health.clients_playback, &health.clips_recorded, &health.clips_deleted,
                          &health.encrypt_failures, &health.write_failures})
    *value = UINT32_MAX;
  render(health);
}
}
