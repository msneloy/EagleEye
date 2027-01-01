#pragma once

#include "esp_err.h"

#include <cstddef>

esp_err_t tls_identity_load(const unsigned char **certificate, size_t *certificate_length,
                            const unsigned char **private_key, size_t *private_key_length);
// The certificate the console shows, as PEM text. It is public; the key is not.
const char *tls_identity_certificate();
esp_err_t tls_identity_forget();
