#pragma once

#include "esp_err.h"

#include <cstddef>
#include <cstdint>

// One task owns the camera and shares each picture with every reader.
//
// The camera driver has two frame buffers. When each viewer took its own, a
// slow network client could hold both and the recorder got nothing. Here the
// capture task copies a picture into a slot in PSRAM and gives the driver its
// buffer back at once. Readers borrow the slot, which is reused only when the
// last of them has released it. A slow reader misses pictures; it never delays
// another reader.
struct hub_frame_t
{
  const uint8_t *data; // a complete JPEG
  size_t length;
  uint32_t sequence;   // counts up by one per captured picture
  int64_t captured_us; // esp_timer time
  uint16_t width;
  uint16_t height;
};

esp_err_t frame_hub_start();

// Borrows the newest frame that is newer than after_sequence (0 = any), waiting
// up to timeout_ms for one. nullptr on timeout. Pair with frame_hub_release().
const hub_frame_t *frame_hub_acquire(uint32_t after_sequence, uint32_t timeout_ms);
void frame_hub_release(const hub_frame_t *frame);

// Applies the saved resolution, quality and frame rate. Returns at once; the
// capture task restarts the camera between two pictures.
void frame_hub_apply_settings();

// Turns the camera off and returns once it is off. Needed around firmware
// updates: writing flash switches the instruction cache off, and the camera's
// interrupts then hang the chip until the watchdog resets it.
esp_err_t frame_hub_suspend();
void frame_hub_resume();

struct frame_hub_status_t
{
  uint32_t captured;
  uint32_t errors;
  uint32_t dropped;     // no free slot: every one was borrowed
  uint32_t interval_ms; // between the last two pictures, 0 before that
  uint32_t fps_x10;     // over the last few seconds, 0 once the pictures stop
  uint32_t last_bytes;
  uint16_t width;
  uint16_t height;
};
frame_hub_status_t frame_hub_get_status();
