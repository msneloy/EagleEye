#pragma once

#include "esp_err.h"

#include <cstddef>
#include <cstdint>

struct sd_recording_status_t
{
  bool mounted;
  bool recording;
  char model[9];
  uint64_t total_bytes;
  uint64_t free_bytes;
  uint32_t write_bytes_per_second;
  uint32_t clips;
  uint32_t latest_sequence;
};

esp_err_t sd_recording_start();
esp_err_t sd_recording_format();
using sd_frame_callback_t = esp_err_t (*)(void *context, const uint8_t *jpeg, size_t length);
esp_err_t sd_recording_read_clip(uint32_t sequence, sd_frame_callback_t callback, void *context);
sd_recording_status_t sd_recording_get_status();
