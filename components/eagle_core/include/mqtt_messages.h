#pragma once

#include "device_health.h"
#include "json_writer.h"

#include <cstddef>
#include <cstdint>

// The MQTT topics and messages, and the rules around them. Sending them is the
// job of src/mqtt_service.cpp.

struct mqtt_device_t
{
  const char *id;      // the chip's MAC address, 12 hex digits: never changes
  const char *name;    // chosen by the user
  const char *version; // firmware
};

constexpr size_t MQTT_TOPIC_CAPACITY = 96;
constexpr size_t MQTT_DISCOVERY_CAPACITY = 1024;
constexpr size_t MQTT_STATE_CAPACITY = 1024;

// "eagleeye/<id>/state" and "eagleeye/<id>/availability". False if it does not fit.
bool mqtt_state_topic(const mqtt_device_t &device, char *topic, size_t capacity);
bool mqtt_availability_topic(const mqtt_device_t &device, char *topic, size_t capacity);

// The state message: the numbers of /metrics as one flat JSON object. Two
// differ, because Home Assistant has no rate(): the cores' load is a percentage
// since the last message (cpu_percent, nullptr when not known yet), and unknown
// numbers are null.
void write_health_state(JsonWriter &json, const device_health_t &health, const uint32_t *cpu_percent);

// Home Assistant discovery: one retained message per sensor tells it what the
// state message holds. index runs from 0 to mqtt_sensor_count() - 1.
size_t mqtt_sensor_count();
bool mqtt_discovery(size_t index, const mqtt_device_t &device, char *topic, size_t topic_capacity, JsonWriter &json);

enum class broker_url_t
{
  invalid,
  plain, // mqtt://
  tls,   // mqtts://
};
// Accepts mqtt://host, mqtts://host and both with :port. A user name inside the
// address is refused: it belongs in its own field, which is never shown again.
broker_url_t check_broker_url(const char *url);

// How long to wait before connection attempt number `failures` + 1: 2, 4, 8 ...
// seconds, and never more than two minutes. A broker that is down for the night
// is not asked every second, and one that restarts is found again quickly.
uint32_t mqtt_retry_seconds(uint32_t failures);
