#pragma once

#include "esp_err.h"

esp_err_t app_httpd_start(const char *web_password);

// Somebody has logged in since the start.
bool app_httpd_was_used();

// The running firmware is an update that is not confirmed yet: a restart now
// brings the old firmware back.
bool app_httpd_update_on_trial();
