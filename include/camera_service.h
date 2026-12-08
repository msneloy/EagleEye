#pragma once

#include <stdbool.h>
#include "esp_camera.h"
#include "esp_err.h"

esp_err_t camera_service_start();
camera_fb_t *camera_service_get_frame();
void camera_service_return_frame(camera_fb_t *frame);
int camera_service_get_jpeg_quality();
bool camera_service_is_ready();
