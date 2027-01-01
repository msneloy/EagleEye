#include "device_settings.h"

#include "camera_service.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include <cstring>

namespace
{
constexpr char TAG[] = "settings";
constexpr char NAMESPACE[] = "eagle_cfg";
constexpr size_t PASSWORD_LENGTH = 20;

device_settings_t current;
char stream_password[PASSWORD_LENGTH + 1] = {};
SemaphoreHandle_t mutex = nullptr;

class Lock
{
public:
  Lock() { xSemaphoreTake(mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(mutex); }
};

void read_u8(nvs_handle_t storage, const char *key, uint32_t minimum, uint32_t maximum, uint8_t &value)
{
  uint8_t stored = 0;
  if (nvs_get_u8(storage, key, &stored) == ESP_OK && stored >= minimum && stored <= maximum) value = stored;
}

void generate_password(char (&password)[PASSWORD_LENGTH + 1])
{
  // 32 symbols, so "& 31" is unbiased: 20 symbols give 100 random bits. No
  // look-alikes, and nothing that needs escaping inside a URL.
  static constexpr char SYMBOLS[] = "abcdefghjkmnpqrstuvwxyz23456789A";
  static_assert(sizeof(SYMBOLS) == 33);
  uint8_t random[PASSWORD_LENGTH];
  esp_fill_random(random, sizeof(random));
  for (size_t i = 0; i < PASSWORD_LENGTH; ++i) password[i] = SYMBOLS[random[i] & 31];
  password[PASSWORD_LENGTH] = '\0';
}
}

esp_err_t device_settings_load()
{
  mutex = xSemaphoreCreateMutex();
  if (mutex == nullptr) return ESP_ERR_NO_MEM;

  nvs_handle_t storage;
  esp_err_t result = nvs_open(NAMESPACE, NVS_READWRITE, &storage);
  if (result != ESP_OK) return result;
  uint8_t lan = current.lan_stream;
  uint8_t metrics = current.metrics;
  uint8_t led = static_cast<uint8_t>(current.led_mode);
  size_t resolutions = 0;
  camera_service_resolutions(&resolutions);
  read_u8(storage, "res", 0, resolutions - 1, current.resolution);
  read_u8(storage, "quality", MIN_JPEG_QUALITY, MAX_JPEG_QUALITY, current.jpeg_quality);
  read_u8(storage, "fps", MIN_STREAM_FPS, MAX_STREAM_FPS, current.stream_fps);
  read_u8(storage, "lan", 0, 1, lan);
  read_u8(storage, "metrics", 0, 1, metrics);
  read_u8(storage, "led", 0, 2, led);
  read_u8(storage, "led_level", 1, 255, current.led_brightness);
  current.lan_stream = lan != 0;
  current.metrics = metrics != 0;
  current.led_mode = static_cast<led_mode_t>(led);

  size_t size = sizeof(stream_password);
  const bool have_password = nvs_get_str(storage, "stream_pw", stream_password, &size) == ESP_OK &&
                             strlen(stream_password) == PASSWORD_LENGTH;
  nvs_close(storage);
  return have_password ? ESP_OK : device_settings_new_stream_password();
}

device_settings_t device_settings_get()
{
  Lock lock;
  return current;
}

esp_err_t device_settings_save(const device_settings_t &settings)
{
  Lock lock;
  nvs_handle_t storage;
  esp_err_t result = nvs_open(NAMESPACE, NVS_READWRITE, &storage);
  if (result != ESP_OK) return result;
  result = nvs_set_u8(storage, "res", settings.resolution);
  if (result == ESP_OK) result = nvs_set_u8(storage, "quality", settings.jpeg_quality);
  if (result == ESP_OK) result = nvs_set_u8(storage, "fps", settings.stream_fps);
  if (result == ESP_OK) result = nvs_set_u8(storage, "lan", settings.lan_stream ? 1 : 0);
  if (result == ESP_OK) result = nvs_set_u8(storage, "metrics", settings.metrics ? 1 : 0);
  if (result == ESP_OK) result = nvs_set_u8(storage, "led", static_cast<uint8_t>(settings.led_mode));
  if (result == ESP_OK) result = nvs_set_u8(storage, "led_level", settings.led_brightness);
  if (result == ESP_OK) result = nvs_commit(storage);
  nvs_close(storage);
  if (result == ESP_OK) current = settings;
  else ESP_LOGE(TAG, "Could not save settings: %s", esp_err_to_name(result));
  return result;
}

void device_settings_stream_password(char *password, uint32_t capacity)
{
  Lock lock;
  strlcpy(password, stream_password, capacity);
}

esp_err_t device_settings_new_stream_password()
{
  Lock lock;
  char fresh[PASSWORD_LENGTH + 1];
  generate_password(fresh);
  nvs_handle_t storage;
  esp_err_t result = nvs_open(NAMESPACE, NVS_READWRITE, &storage);
  if (result != ESP_OK) return result;
  result = nvs_set_str(storage, "stream_pw", fresh);
  if (result == ESP_OK) result = nvs_commit(storage);
  nvs_close(storage);
  if (result == ESP_OK) memcpy(stream_password, fresh, sizeof(stream_password));
  memset(fresh, 0, sizeof(fresh));
  return result;
}
