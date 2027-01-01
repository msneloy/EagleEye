#include "mqtt_messages.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <set>
#include <string>

using nlohmann::json;
using testing::HasSubstr;

namespace
{
constexpr mqtt_device_t CAMERA = {"a0b1c2d3e4f5", "Front door \"1\"", "1.2"};

struct message_t
{
  std::string topic;
  json body;
};

message_t discovery(size_t index, const mqtt_device_t &device = CAMERA)
{
  char topic[MQTT_TOPIC_CAPACITY], text[MQTT_DISCOVERY_CAPACITY];
  JsonWriter writer(text, sizeof(text));
  EXPECT_TRUE(mqtt_discovery(index, device, topic, sizeof(topic), writer)) << index;
  return {topic, json::parse(text)}; // throws, and so fails the test, when it is not JSON
}

json state(const device_health_t &health, const uint32_t *cpu)
{
  char text[MQTT_STATE_CAPACITY];
  JsonWriter writer(text, sizeof(text));
  write_health_state(writer, health, cpu);
  EXPECT_TRUE(writer.ok());
  return json::parse(text);
}

// What Home Assistant refuses a sensor without, and what makes them one device.
TEST(MqttDiscovery, HasWhatHomeAssistantNeeds)
{
  std::set<std::string> topics, ids;
  for (size_t i = 0; i < mqtt_sensor_count(); ++i)
  {
    const auto [topic, body] = discovery(i);
    const std::string id = body.at("unique_id");
    const std::string key = id.substr(strlen("eagleeye_a0b1c2d3e4f5_"));
    const bool on_off = topic.rfind("homeassistant/binary_sensor/", 0) == 0;
    EXPECT_EQ(topic, (on_off ? "homeassistant/binary_sensor/eagleeye_a0b1c2d3e4f5/"
                             : "homeassistant/sensor/eagleeye_a0b1c2d3e4f5/") + key + "/config");
    EXPECT_TRUE(topics.insert(topic).second);
    EXPECT_TRUE(ids.insert(id).second);
    EXPECT_FALSE(body.at("name").get<std::string>().empty());
    EXPECT_EQ(body.at("state_topic"), "eagleeye/a0b1c2d3e4f5/state");
    EXPECT_EQ(body.at("availability_topic"), "eagleeye/a0b1c2d3e4f5/availability");
    EXPECT_THAT(body.at("value_template").get<std::string>(), HasSubstr("value_json." + key));
    EXPECT_EQ(body.at("device").at("identifiers"), json::array({"a0b1c2d3e4f5"}));
    EXPECT_EQ(body.at("device").at("name"), "Front door \"1\"");
    EXPECT_EQ(body.at("device").at("sw_version"), "1.2");
    EXPECT_EQ(body.at("origin").at("name"), "EagleEye");
  }
}

TEST(MqttDiscovery, DescribesTheUnits)
{
  std::map<std::string, json> sensors;
  for (size_t i = 0; i < mqtt_sensor_count(); ++i)
  {
    const json body = discovery(i).body;
    sensors[body.at("unique_id").get<std::string>().substr(strlen("eagleeye_a0b1c2d3e4f5_"))] = body;
  }
  const auto expect = [&](const char *key, const char *device_class, const char *unit, const char *state_class) {
    const json &sensor = sensors.at(key);
    EXPECT_EQ(sensor.at("device_class"), device_class) << key;
    EXPECT_EQ(sensor.at("unit_of_measurement"), unit) << key;
    EXPECT_EQ(sensor.at("state_class"), state_class) << key;
  };
  expect("wifi_rssi_dbm", "signal_strength", "dBm", "measurement");
  expect("chip_temperature_celsius", "temperature", "°C", "measurement");
  expect("uptime_seconds", "duration", "h", "measurement");
  expect("heap_free_bytes", "data_size", "kB", "measurement");
  // The message has bytes; nobody wants to read 7738851328.
  EXPECT_EQ(sensors.at("sd_size_bytes").at("value_template"),
            "{{ none if value_json.sd_size_bytes is none else (value_json.sd_size_bytes / 1000000000) | round(2) }}");
  // A counter: Home Assistant takes a drop as a restart and keeps adding up.
  EXPECT_EQ(sensors.at("clips_recorded").at("state_class"), "total_increasing");
  EXPECT_FALSE(sensors.at("clips_recorded").contains("device_class"));
  EXPECT_FALSE(sensors.at("boot_reason").contains("state_class")); // text
}

// The unique_id is how Home Assistant finds a sensor again, with its history.
TEST(MqttDiscovery, KeepsTheUniqueIdWhenTheRestChanges)
{
  const mqtt_device_t renamed = {CAMERA.id, "Back door", "2.0"};
  const mqtt_device_t other = {"ffffffffffff", CAMERA.name, CAMERA.version};
  for (size_t i = 0; i < mqtt_sensor_count(); ++i)
  {
    EXPECT_EQ(discovery(i).body.at("unique_id"), discovery(i, renamed).body.at("unique_id"));
    EXPECT_EQ(discovery(i).topic, discovery(i, renamed).topic);
    EXPECT_NE(discovery(i).body.at("unique_id"), discovery(i, other).body.at("unique_id"));
  }
}

TEST(MqttDiscovery, FitsWithTheLongestNames)
{
  const std::string name(31, '"'), version(31, '"'); // each one is escaped to two
  for (size_t i = 0; i < mqtt_sensor_count(); ++i) discovery(i, {CAMERA.id, name.c_str(), version.c_str()});
}

TEST(MqttDiscovery, RefusesWhatDoesNotFit)
{
  char topic[MQTT_TOPIC_CAPACITY], text[MQTT_DISCOVERY_CAPACITY];
  JsonWriter past_the_end(text, sizeof(text));
  EXPECT_FALSE(mqtt_discovery(mqtt_sensor_count(), CAMERA, topic, sizeof(topic), past_the_end));
  JsonWriter short_topic(text, sizeof(text));
  EXPECT_FALSE(mqtt_discovery(0, CAMERA, topic, 20, short_topic));
  JsonWriter short_text(text, 100);
  EXPECT_FALSE(mqtt_discovery(0, CAMERA, topic, sizeof(topic), short_text));
  EXPECT_FALSE(mqtt_state_topic(CAMERA, topic, 10));
}

TEST(MqttState, HoldsAValueForEverySensor)
{
  const uint32_t cpu[] = {12, 34};
  const json body = state(device_health_t{}, cpu);
  for (size_t i = 0; i < mqtt_sensor_count(); ++i)
  {
    const std::string id = discovery(i).body.at("unique_id");
    EXPECT_TRUE(body.contains(id.substr(strlen("eagleeye_a0b1c2d3e4f5_")))) << id;
  }
}

TEST(MqttState, WritesNumbersAsNumbers)
{
  device_health_t health;
  health.uptime_us = 61999999;
  health.wifi_connected = true;
  health.rssi_dbm = -70;
  health.fps_x10 = 97;
  health.sd_mounted = true;
  health.sd_free = 5000000000;
  const uint32_t cpu[] = {12, 34};
  const json body = state(health, cpu);
  EXPECT_EQ(body.at("uptime_seconds"), 61);
  EXPECT_EQ(body.at("wifi_rssi_dbm"), -70);
  EXPECT_DOUBLE_EQ(body.at("camera_frame_rate").get<double>(), 9.7);
  EXPECT_EQ(body.at("cpu_core1_percent"), 34);
  EXPECT_EQ(body.at("sd_free_bytes"), 5000000000);
  EXPECT_EQ(body.at("sd_mounted"), true);
  EXPECT_EQ(body.at("recording_failing"), false);
}

TEST(MqttState, WritesUnknownNumbersAsNull)
{
  const json body = state(device_health_t{}, nullptr);
  for (const char *key : {"cpu_core0_percent", "cpu_core1_percent", "wifi_rssi_dbm", "sd_size_bytes", "sd_free_bytes"})
    EXPECT_TRUE(body.at(key).is_null()) << key;
}

TEST(MqttState, FitsAtItsLongest)
{
  device_health_t health;
  static const std::string long_text(31, 'x');
  health.version = long_text.c_str();
  health.partition = "ota_1";
  health.boot_reason = "interrupt_watchdog";
  health.ota_state = "pending_verify";
  health.uptime_us = INT64_MAX;
  health.temperature_c = health.rssi_dbm = INT32_MIN;
  health.wifi_connected = health.sd_mounted = true;
  health.sd_total = health.sd_free = INT64_MAX;
  for (uint32_t *value : {&health.wifi_reconnects, &health.heap_free, &health.heap_largest_block, &health.heap_min_free,
                          &health.psram_free, &health.fps_x10, &health.frames_captured, &health.frames_dropped,
                          &health.capture_errors, &health.clients_console, &health.clients_lan,
                          &health.clients_playback, &health.clips_recorded, &health.clips_deleted,
                          &health.encrypt_failures, &health.write_failures})
    *value = UINT32_MAX;
  const uint32_t cpu[] = {100, 100};
  state(health, cpu);
}

TEST(BrokerUrl, TellsPlainFromEncrypted)
{
  EXPECT_EQ(check_broker_url("mqtt://192.168.1.5"), broker_url_t::plain);
  EXPECT_EQ(check_broker_url("mqtt://broker.local:1883"), broker_url_t::plain);
  EXPECT_EQ(check_broker_url("mqtts://192.168.1.5:8883"), broker_url_t::tls);
}

TEST(BrokerUrl, RefusesEverythingElse)
{
  for (const char *url : {"", "192.168.1.5", "mqtt://", "mqtts://:8883", "http://a", "mqtt://a:0", "mqtt://a:65536",
                          "mqtt://a:", "mqtt://a:12x", "mqtt://user:password@a", "mqtt://a/path", "mqtt://a b",
                          "MQTT://a", "mqtt://a\n"})
    EXPECT_EQ(check_broker_url(url), broker_url_t::invalid) << url;
  EXPECT_EQ(check_broker_url(nullptr), broker_url_t::invalid);
}

TEST(MqttRetry, WaitsLongerEachTimeUpToALimit)
{
  EXPECT_EQ(mqtt_retry_seconds(0), 2U);
  EXPECT_EQ(mqtt_retry_seconds(1), 4U);
  EXPECT_EQ(mqtt_retry_seconds(5), 64U);
  EXPECT_EQ(mqtt_retry_seconds(6), 120U);
  EXPECT_EQ(mqtt_retry_seconds(UINT32_MAX), 120U);
}
}
