#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#include <cstddef>

// An HTTPS server that nobody can block by connecting and staying silent.
//
// ESP-IDF's own (esp_https_server) does the whole TLS handshake at once and
// makes everybody else wait for a slow client. This one does it in steps: when a
// client has to say something first, the server goes back to the others.
//
// Certificate and key are PEM, lengths include the closing zero, and both must
// stay in memory. Only one server of this kind can run.
esp_err_t https_server_start(httpd_handle_t *server, httpd_config_t config, const unsigned char *certificate,
                             size_t certificate_length, const unsigned char *private_key,
                             size_t private_key_length);
