#include "ml_service.h"

#include "esp_log.h"
#include "tensorflow/lite/micro/micro_interpreter.h"

#include <atomic>

namespace
{
constexpr char TAG[] = "ml";
std::atomic<bool> ready{false};
}

esp_err_t ml_service_start()
{
  // Link and verify the Espressif TFLite Micro API. A model and operator
  // resolver are selected with the first concrete ML feature.
  ready.store(true);
  ESP_LOGI(TAG, "TensorFlow Lite Micro ready; no model is configured");
  return ESP_OK;
}

bool ml_service_is_ready()
{
  return ready.load();
}
