#pragma once

#include "esp_err.h"

#include <cstddef>
#include <cstdint>

constexpr uint32_t SD_RECORDING_FPS = 10;
constexpr uint64_t SD_KEEP_FREE_BYTES = 80ULL * 1024 * 1024;

struct sd_recording_status_t
{
  bool mounted;
  bool recording;
  bool failing; // the last try to record did not work
  char model[9];
  uint64_t total_bytes;
  uint64_t free_bytes;
  uint32_t write_bytes_per_second;
  uint32_t clips;
  uint32_t latest_sequence;
  uint32_t oldest_sequence;
  uint32_t current_sequence; // 0 when no clip is being written
  uint32_t current_seconds;
  uint32_t current_frames;
  int64_t oldest_time; // Unix time the clip ended, 0 if the clock was not set
  int64_t latest_time;
  // Since the start. They only go up.
  uint32_t clips_recorded;
  uint32_t clips_deleted;    // the oldest, to make room
  uint32_t encrypt_failures; // pictures, or a clip whose key could not be loaded
  uint32_t write_failures;   // pictures, or a clip that could not be opened or closed, or no room for one
};

struct sd_clip_t
{
  uint32_t sequence;
  uint32_t bytes;
  int64_t ended; // Unix time, 0 if the clock was not set
};

esp_err_t sd_recording_start();
esp_err_t sd_recording_format();
// The oldest clips are deleted when less than this is free. For the board test:
// with a high limit a half-empty card counts as full.
void sd_recording_keep_free(uint64_t bytes);
// time_ms is when the picture was taken, counted from the start of the clip.
using sd_frame_callback_t = esp_err_t (*)(void *context, const uint8_t *jpeg, size_t length, uint32_t time_ms);
// Asked before a picture is read from the card; false skips it.
using sd_frame_filter_t = bool (*)(void *context, uint32_t time_ms);
esp_err_t sd_recording_read_clip(uint32_t sequence, sd_frame_callback_t callback, void *context,
                                 sd_frame_filter_t wanted = nullptr);
bool sd_recording_has_clip(uint32_t sequence);
// Fills clips with those numbered below before, newest first. Returns false if
// the card could not be read.
bool sd_recording_list(uint32_t before, sd_clip_t *clips, size_t capacity, size_t &count);
sd_recording_status_t sd_recording_get_status();
