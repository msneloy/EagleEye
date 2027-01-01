#pragma once

#include "esp_err.h"

#include <cstddef>
#include <cstdint>

// Publishes the camera's health to an MQTT broker on the local network, with
// Home Assistant discovery. Off until the user switches it on.

struct mqtt_settings_t
{
  bool enabled = false;
  char url[96] = "";
  char user[64] = "";
  char password[64] = ""; // never sent back to the browser
  char name[32] = "EagleEye Camera";
  uint32_t interval_s = 60;
};

constexpr uint32_t MIN_MQTT_INTERVAL_S = 10;
constexpr uint32_t MAX_MQTT_INTERVAL_S = 3600;
constexpr size_t MQTT_CA_CAPACITY = 2500; // a PEM certificate; NVS is only 20 KB

// Loads the settings, and connects if it is switched on. A broker that is down
// is not an error: the camera works without it and keeps trying.
esp_err_t mqtt_service_start();

mqtt_settings_t mqtt_service_settings();
bool mqtt_service_has_ca();

// Saves and applies. ca is the broker's CA certificate as PEM: nullptr keeps
// the one that is there, "" removes it. On failure, reason says why in words
// for the user. Takes a few seconds if the old broker does not answer.
esp_err_t mqtt_service_save(const mqtt_settings_t &settings, const char *ca, const char *&reason);

// "off", "connecting" or "online".
const char *mqtt_service_state();
// What went wrong last; nullptr if nothing did since it last connected.
const char *mqtt_service_error();
