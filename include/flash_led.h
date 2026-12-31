#pragma once

#include "esp_err.h"

// The white LED on GPIO4. Follows the saved LED setting: off, Wi-Fi status
// (the default), or a steady lamp.
esp_err_t flash_led_start();
