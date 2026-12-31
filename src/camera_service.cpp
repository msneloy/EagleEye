#include "camera_service.h"

#include "camera_pins.h"
#include <atomic>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace
{
constexpr char TAG[] = "camera";
std::atomic<bool> camera_ready{false};
constexpr camera_resolution_t RESOLUTIONS[] = {
    {"320x240", FRAMESIZE_QVGA},
    {"480x320", FRAMESIZE_HVGA},
    {"640x480", FRAMESIZE_VGA},
    {"800x600", FRAMESIZE_SVGA},
};
constexpr gpio_num_t SENSOR_SDA = static_cast<gpio_num_t>(SIOD_GPIO_NUM);
constexpr gpio_num_t SENSOR_SCL = static_cast<gpio_num_t>(SIOC_GPIO_NUM);
constexpr gpio_num_t SENSOR_POWER_DOWN = static_cast<gpio_num_t>(PWDN_GPIO_NUM);
constexpr int START_ATTEMPTS = 4;
constexpr TickType_t START_RETRY_DELAY = pdMS_TO_TICKS(300);
constexpr size_t RESOLUTION_COUNT = sizeof(RESOLUTIONS) / sizeof(RESOLUTIONS[0]);

// The sensor keeps its power when the chip resets. If that happened in the
// middle of a control transfer, the sensor still holds the data line low and
// every new transfer times out. Clocking it lets it finish and let go.
void release_control_bus()
{
  gpio_config_t power = {};
  power.pin_bit_mask = 1ULL << SENSOR_POWER_DOWN;
  power.mode = GPIO_MODE_OUTPUT;
  gpio_config(&power);
  gpio_set_level(SENSOR_POWER_DOWN, 0);

  gpio_config_t bus = {};
  bus.pin_bit_mask = (1ULL << SENSOR_SDA) | (1ULL << SENSOR_SCL);
  bus.mode = GPIO_MODE_INPUT_OUTPUT_OD;
  bus.pull_up_en = GPIO_PULLUP_ENABLE;
  gpio_config(&bus);
  gpio_set_level(SENSOR_SDA, 1);
  gpio_set_level(SENSOR_SCL, 1);
  esp_rom_delay_us(50);
  const int data = gpio_get_level(SENSOR_SDA);
  const int clock = gpio_get_level(SENSOR_SCL);
  if (data == 1 && clock == 1) return;

  for (int i = 0; i < 18 && gpio_get_level(SENSOR_SDA) == 0; ++i)
  {
    gpio_set_level(SENSOR_SCL, 0);
    esp_rom_delay_us(10);
    gpio_set_level(SENSOR_SCL, 1);
    esp_rom_delay_us(10);
  }
  // A stop condition: data rises while the clock is high.
  gpio_set_level(SENSOR_SDA, 0);
  esp_rom_delay_us(10);
  gpio_set_level(SENSOR_SDA, 1);
  esp_rom_delay_us(10);
  ESP_LOGW(TAG, "Control bus was stuck (data %d, clock %d); now data %d, clock %d", data, clock,
           gpio_get_level(SENSOR_SDA), gpio_get_level(SENSOR_SCL));
}
}

const camera_resolution_t *camera_service_resolutions(size_t *count)
{
  *count = RESOLUTION_COUNT;
  return RESOLUTIONS;
}

esp_err_t camera_service_start(uint8_t resolution, uint8_t jpeg_quality)
{
  if (resolution >= RESOLUTION_COUNT) return ESP_ERR_INVALID_ARG;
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
  config.frame_size = RESOLUTIONS[resolution].size;
  config.jpeg_quality = jpeg_quality;
  config.fb_count = 2;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;

  // Just after its clock restarts the sensor can answer with a wrong ID, so a
  // failed start gets a few more tries before the camera counts as missing.
  esp_err_t result = ESP_FAIL;
  for (int attempt = 0; attempt < START_ATTEMPTS && result != ESP_OK; ++attempt)
  {
    if (attempt > 0) vTaskDelay(START_RETRY_DELAY);
    release_control_bus();
    result = esp_camera_init(&config);
  }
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

  ESP_LOGI(TAG, "Camera initialized at %s JPEG, quality %u", RESOLUTIONS[resolution].name, jpeg_quality);
  camera_ready.store(true);
  return ESP_OK;
}

void camera_service_stop()
{
  camera_ready.store(false);
  esp_camera_deinit();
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
