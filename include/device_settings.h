#pragma once

#include "esp_err.h"

#include <cstdint>

enum class led_mode_t : uint8_t
{
  off = 0,    // never lit
  status = 1, // blinks while Wi-Fi is connecting
  on = 2,     // lamp, at led_brightness
};

// User choices that survive a reboot. The defaults match what the firmware did
// before these settings existed, and leave the LAN stream port closed.
struct device_settings_t
{
  uint8_t resolution = 0; // index into camera_service_resolutions()
  uint8_t jpeg_quality = 12;
  uint8_t stream_fps = 10;
  bool lan_stream = false;
  bool metrics = false; // /metrics on the console
  led_mode_t led_mode = led_mode_t::status;
  uint8_t led_brightness = 64;
};

constexpr uint32_t MIN_STREAM_FPS = 1;
constexpr uint32_t MAX_STREAM_FPS = 20;
constexpr uint32_t MIN_JPEG_QUALITY = 8; // lower number = better picture, bigger frame
constexpr uint32_t MAX_JPEG_QUALITY = 40;
constexpr char STREAM_USER[] = "frigate";

esp_err_t device_settings_load();
device_settings_t device_settings_get();
esp_err_t device_settings_save(const device_settings_t &settings);

// The LAN stream has its own random password. It crosses the network
// unencrypted, so it must not be the console password (the Wi-Fi password).
// Copies up to capacity bytes including the terminator.
void device_settings_stream_password(char *password, uint32_t capacity);
esp_err_t device_settings_new_stream_password();
