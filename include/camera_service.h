#pragma once

#include <stdbool.h>
#include "esp_camera.h"
#include "esp_err.h"

struct camera_resolution_t
{
  const char *name;
  framesize_t size;
};

// The resolutions offered in the dashboard; settings store an index into this.
const camera_resolution_t *camera_service_resolutions(size_t *count);

// Used only by the frame hub's capture task. Everything else reads frames
// through frame_hub.h.
esp_err_t camera_service_start(uint8_t resolution, uint8_t jpeg_quality);
void camera_service_stop();
camera_fb_t *camera_service_get_frame();
void camera_service_return_frame(camera_fb_t *frame);
int camera_service_get_jpeg_quality();
bool camera_service_is_ready();
