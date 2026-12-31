#include "tls_memory.h"

#include "esp_heap_caps.h"
#include "mbedtls/platform.h"
#include "mbedtls/ssl.h"

namespace
{
// A connection's send buffer holds one record (CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN)
// and some room for its header and tag. Nothing else in TLS has this size.
constexpr size_t SEND_BUFFER_MIN = MBEDTLS_SSL_OUT_CONTENT_LEN;
constexpr size_t SEND_BUFFER_MAX = MBEDTLS_SSL_OUT_CONTENT_LEN + 512;
// Wi-Fi, tasks and the camera need internal memory more than speed does.
constexpr size_t KEEP_INTERNAL = 48 * 1024;

void *tls_calloc(size_t count, size_t size)
{
  const size_t bytes = count * size;
  if (bytes >= SEND_BUFFER_MIN && bytes <= SEND_BUFFER_MAX &&
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= KEEP_INTERNAL + bytes)
  {
    void *memory = heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (memory != nullptr) return memory;
  }
  return heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
}

esp_err_t tls_memory_start()
{
  return mbedtls_platform_set_calloc_free(tls_calloc, heap_caps_free) == 0 ? ESP_OK : ESP_FAIL;
}
