#include "camera_service.h"

#include "camera_pins.h"
#include <atomic>
#include "esp_log.h"

namespace
{
constexpr char TAG[] = "camera";
std::atomic<bool> camera_ready{false};
}

esp_err_t camera_service_start()
{
  camera_ready.store(false);
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 12;
  config.fb_count = 2;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;

  const esp_err_t result = esp_camera_init(&config);
  if (result != ESP_OK)
  {
    ESP_LOGW(TAG, "Camera initialization failed: %s", esp_err_to_name(result));
    return result;
  }

  sensor_t *sensor = esp_camera_sensor_get();
  if (sensor == nullptr)
  {
    ESP_LOGE(TAG, "Camera initialized but sensor handle is unavailable");
    esp_camera_deinit();
    return ESP_FAIL;
  }

  if (sensor->id.PID == OV3660_PID)
  {
    sensor->set_vflip(sensor, 1);
    sensor->set_brightness(sensor, 1);
    sensor->set_saturation(sensor, -2);
  }

  ESP_LOGI(TAG, "Camera initialized at QVGA JPEG");
  camera_ready.store(true);
  return ESP_OK;
}

camera_fb_t *camera_service_get_frame()
{
  if (!camera_ready.load()) return nullptr;
  return esp_camera_fb_get();
}

void camera_service_return_frame(camera_fb_t *frame)
{
  if (frame != nullptr)
  {
    esp_camera_fb_return(frame);
  }
}

int camera_service_get_jpeg_quality()
{
  if (!camera_ready.load()) return -1;
  sensor_t *sensor = esp_camera_sensor_get();
  return sensor == nullptr ? -1 : sensor->status.quality;
}

bool camera_service_is_ready()
{
  return camera_ready.load();
}
