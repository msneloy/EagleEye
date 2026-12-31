#pragma once

#include "esp_err.h"

// Puts the buffer that TLS encrypts outgoing data in into internal memory, which
// makes the live view much cheaper. Call it once, before the first connection.
esp_err_t tls_memory_start();
