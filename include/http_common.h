#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

// Shared by the HTTPS console and the LAN stream server.

// True if the client is on this device's own subnet; otherwise answers 403.
bool http_require_local(httpd_req_t *request);

// http_require_local(), then HTTP Basic. Answers 401 when it does not match.
bool http_authorize(httpd_req_t *request, const char *user, const char *password);

// One current JPEG, or 503 while the camera is offline.
esp_err_t http_send_snapshot(httpd_req_t *request);
