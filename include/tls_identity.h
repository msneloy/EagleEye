#pragma once

#include "esp_err.h"

#include <cstddef>

esp_err_t tls_identity_load(const unsigned char **certificate, size_t *certificate_length,
                            const unsigned char **private_key, size_t *private_key_length);
esp_err_t tls_identity_forget();
