#include "mqtt_messages.h"

#include "http_request.h"

#include <cstdio>
#include <cstring>

namespace
{
struct sensor_t
{
  const char *key; // in the state message, and the end of the unique_id
  const char *name;
  const char *device_class; // nullptr: Home Assistant has none that fits
  const char *unit;
  const char *state_class;  // nullptr: text
  uint32_t divide_by;       // what makes `unit` of the number in the message; 0: nothing
  bool on_off;              // a binary_sensor
};

constexpr char MEASUREMENT[] = "measurement";
constexpr char INCREASING[] = "total_increasing"; // a counter: may restart at 0

constexpr sensor_t SENSORS[] = {
    {"uptime_seconds", "Uptime", "duration", "h", MEASUREMENT, 3600, false},
    {"cpu_core0_percent", "Core 0 load", nullptr, "%", MEASUREMENT, 0, false},
    {"cpu_core1_percent", "Core 1 load", nullptr, "%", MEASUREMENT, 0, false},
    {"chip_temperature_celsius", "Chip temperature", "temperature", "°C", MEASUREMENT, 0, false},
    {"wifi_rssi_dbm", "Wi-Fi signal", "signal_strength", "dBm", MEASUREMENT, 0, false},
    {"wifi_reconnects", "Wi-Fi reconnects", nullptr, nullptr, INCREASING, 0, false},
    {"heap_free_bytes", "Free heap", "data_size", "kB", MEASUREMENT, 1000, false},
    {"heap_largest_free_block_bytes", "Largest free heap block", "data_size", "kB", MEASUREMENT, 1000, false},
    {"heap_min_free_bytes", "Least free heap", "data_size", "kB", MEASUREMENT, 1000, false},
    {"psram_free_bytes", "Free PSRAM", "data_size", "MB", MEASUREMENT, 1000000, false},
    {"camera_ready", "Camera", "connectivity", nullptr, nullptr, 0, true},
    {"camera_frame_rate", "Frame rate", nullptr, "fps", MEASUREMENT, 0, false},
    {"camera_frames_captured", "Frames captured", nullptr, nullptr, INCREASING, 0, false},
    {"camera_frames_dropped", "Frames dropped", nullptr, nullptr, INCREASING, 0, false},
    {"camera_capture_errors", "Capture errors", nullptr, nullptr, INCREASING, 0, false},
    {"stream_clients_console", "Browser viewers", nullptr, nullptr, MEASUREMENT, 0, false},
    {"stream_clients_lan", "NVR viewers", nullptr, nullptr, MEASUREMENT, 0, false},
    {"stream_clients_playback", "Clip viewers", nullptr, nullptr, MEASUREMENT, 0, false},
    {"sd_mounted", "SD card", "connectivity", nullptr, nullptr, 0, true},
    {"recording_failing", "Recording", "problem", nullptr, nullptr, 0, true},
    {"sd_size_bytes", "SD card size", "data_size", "GB", MEASUREMENT, 1000000000, false},
    {"sd_free_bytes", "SD card free", "data_size", "GB", MEASUREMENT, 1000000000, false},
    {"clips_recorded", "Clips recorded", nullptr, nullptr, INCREASING, 0, false},
    {"clips_deleted", "Clips deleted", nullptr, nullptr, INCREASING, 0, false},
    {"encrypt_failures", "Encryption failures", nullptr, nullptr, INCREASING, 0, false},
    {"write_failures", "Write failures", nullptr, nullptr, INCREASING, 0, false},
    {"boot_reason", "Last boot reason", nullptr, nullptr, nullptr, 0, false},
    {"ota_state", "Update state", nullptr, nullptr, nullptr, 0, false},
    {"partition", "Update slot", nullptr, nullptr, nullptr, 0, false},
};

bool fits(int written, size_t capacity) { return written > 0 && static_cast<size_t>(written) < capacity; }

// Home Assistant evaluates this on every state message. It shows "none" as unknown.
bool value_template(const sensor_t &sensor, char *text, size_t capacity)
{
  if (sensor.on_off) return fits(snprintf(text, capacity, "{{ 'ON' if value_json.%s else 'OFF' }}", sensor.key), capacity);
  if (sensor.divide_by == 0) return fits(snprintf(text, capacity, "{{ value_json.%s }}", sensor.key), capacity);
  return fits(snprintf(text, capacity, "{{ none if value_json.%s is none else (value_json.%s / %lu) | round(2) }}",
                       sensor.key, sensor.key, static_cast<unsigned long>(sensor.divide_by)), capacity);
}

bool device_topic(const mqtt_device_t &device, const char *end, char *topic, size_t capacity)
{
  return fits(snprintf(topic, capacity, "eagleeye/%s/%s", device.id, end), capacity);
}
}

bool mqtt_state_topic(const mqtt_device_t &device, char *topic, size_t capacity)
{
  return device_topic(device, "state", topic, capacity);
}

bool mqtt_availability_topic(const mqtt_device_t &device, char *topic, size_t capacity)
{
  return device_topic(device, "availability", topic, capacity);
}

void write_health_state(JsonWriter &json, const device_health_t &health, const uint32_t *cpu_percent)
{
  json.begin_object()
      .integer("uptime_seconds", health.uptime_us / 1000000)
      .optional("cpu_core0_percent", cpu_percent != nullptr, cpu_percent == nullptr ? 0 : cpu_percent[0])
      .optional("cpu_core1_percent", cpu_percent != nullptr, cpu_percent == nullptr ? 0 : cpu_percent[1])
      .integer("chip_temperature_celsius", health.temperature_c)
      .optional("wifi_rssi_dbm", health.wifi_connected, health.rssi_dbm)
      .integer("wifi_reconnects", health.wifi_reconnects)
      .integer("heap_free_bytes", health.heap_free)
      .integer("heap_largest_free_block_bytes", health.heap_largest_block)
      .integer("heap_min_free_bytes", health.heap_min_free)
      .integer("psram_free_bytes", health.psram_free)
      .boolean("camera_ready", health.camera_ready)
      .tenths("camera_frame_rate", health.fps_x10)
      .integer("camera_frames_captured", health.frames_captured)
      .integer("camera_frames_dropped", health.frames_dropped)
      .integer("camera_capture_errors", health.capture_errors)
      .integer("stream_clients_console", health.clients_console)
      .integer("stream_clients_lan", health.clients_lan)
      .integer("stream_clients_playback", health.clients_playback)
      .boolean("sd_mounted", health.sd_mounted)
      .boolean("recording_failing", health.recording_failing)
      .optional("sd_size_bytes", health.sd_mounted, static_cast<int64_t>(health.sd_total))
      .optional("sd_free_bytes", health.sd_mounted, static_cast<int64_t>(health.sd_free))
      .integer("clips_recorded", health.clips_recorded)
      .integer("clips_deleted", health.clips_deleted)
      .integer("encrypt_failures", health.encrypt_failures)
      .integer("write_failures", health.write_failures)
      .string("boot_reason", health.boot_reason)
      .string("ota_state", health.ota_state)
      .string("partition", health.partition)
      .string("version", health.version)
      .end_object();
}

size_t mqtt_sensor_count() { return sizeof(SENSORS) / sizeof(SENSORS[0]); }

bool mqtt_discovery(size_t index, const mqtt_device_t &device, char *topic, size_t topic_capacity, JsonWriter &json)
{
  if (index >= mqtt_sensor_count()) return false;
  const sensor_t &sensor = SENSORS[index];
  char state[MQTT_TOPIC_CAPACITY], availability[MQTT_TOPIC_CAPACITY], unique_id[80], value[160];
  if (!mqtt_state_topic(device, state, sizeof(state)) ||
      !mqtt_availability_topic(device, availability, sizeof(availability)) ||
      !fits(snprintf(unique_id, sizeof(unique_id), "eagleeye_%s_%s", device.id, sensor.key), sizeof(unique_id)) ||
      !value_template(sensor, value, sizeof(value)) ||
      !fits(snprintf(topic, topic_capacity, "homeassistant/%s/eagleeye_%s/%s/config",
                     sensor.on_off ? "binary_sensor" : "sensor", device.id, sensor.key), topic_capacity))
    return false;

  json.begin_object()
      .string("name", sensor.name)
      .string("unique_id", unique_id)
      .string("state_topic", state)
      .string("value_template", value)
      .string("availability_topic", availability) // "online" and "offline" are its defaults
      .string("entity_category", "diagnostic");
  if (sensor.device_class != nullptr) json.string("device_class", sensor.device_class);
  if (sensor.unit != nullptr) json.string("unit_of_measurement", sensor.unit);
  if (sensor.state_class != nullptr) json.string("state_class", sensor.state_class);
  json.begin_object("device")
      .begin_array("identifiers").string(nullptr, device.id).end_array()
      .string("name", device.name)
      .string("manufacturer", "EagleEye")
      .string("model", "ESP32-CAM")
      .string("sw_version", device.version)
      .end_object();
  json.begin_object("origin").string("name", "EagleEye").string("sw_version", device.version).end_object();
  json.end_object();
  return json.ok();
}

broker_url_t check_broker_url(const char *url)
{
  if (url == nullptr) return broker_url_t::invalid;
  broker_url_t kind = broker_url_t::invalid;
  size_t scheme = 0;
  if (strncmp(url, "mqtt://", 7) == 0) kind = broker_url_t::plain, scheme = 7;
  else if (strncmp(url, "mqtts://", 8) == 0) kind = broker_url_t::tls, scheme = 8;
  else return broker_url_t::invalid;

  const char *host = url + scheme;
  const size_t host_length = strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
  if (host_length == 0) return broker_url_t::invalid;
  const char *rest = host + host_length;
  if (*rest == '\0') return kind;
  uint32_t port = 0;
  return *rest == ':' && parse_u32(rest + 1, 1, 65535, port) ? kind : broker_url_t::invalid;
}

uint32_t mqtt_retry_seconds(uint32_t failures)
{
  constexpr uint32_t LONGEST = 120;
  return failures >= 6 ? LONGEST : 2U << failures;
}
