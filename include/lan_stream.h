#pragma once

#include "esp_err.h"

#include <cstdint>

// Plain-HTTP server for an NVR such as Frigate, which cannot verify this
// device's self-signed certificate. Off unless the user switches it on. It
// serves pictures only: /stream and /snapshot.jpg, with its own password.
constexpr uint16_t LAN_STREAM_PORT = 8080;

esp_err_t lan_stream_set_enabled(bool enabled);
bool lan_stream_is_running();
