#include "app_httpd.h"
#include "camera_service.h"
#include "sd_recording.h"
#include "ml_service.h"
#include "cred.h"
#include "wifi_service.h"
#include "net_logging.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace
{
constexpr char TAG[] = "eagleeye";
constexpr char DEVICE_HOSTNAME[] = "eagleeye-cam";
// TODO: Set this to your computer's IP address to receive logs over UDP
// Run `nc -ul 514` on your computer to receive logs
constexpr char NET_LOG_TARGET_IP[] = "192.168.10.38";
constexpr uint16_t NET_LOG_TARGET_PORT = 514;
constexpr gpio_num_t FLASH_LED_GPIO = GPIO_NUM_4;
constexpr ledc_mode_t FLASH_LED_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t FLASH_LED_TIMER = LEDC_TIMER_1;
constexpr ledc_channel_t FLASH_LED_CHANNEL = LEDC_CHANNEL_7;
constexpr uint32_t FLASH_LED_CONNECTING_DUTY = 48;
constexpr TickType_t FLASH_LED_TOGGLE_TICKS = pdMS_TO_TICKS(250);
constexpr TickType_t FLASH_LED_CONNECTED_TICKS = pdMS_TO_TICKS(150);

void set_flash_led(uint32_t duty)
{
  ESP_ERROR_CHECK(ledc_set_duty(FLASH_LED_MODE, FLASH_LED_CHANNEL, duty));
  ESP_ERROR_CHECK(ledc_update_duty(FLASH_LED_MODE, FLASH_LED_CHANNEL));
}

void flash_led_task(void *)
{
  bool was_connected = false;
  bool led_on = false;

  while (true)
  {
    if (wifi_service_is_connected())
    {
      if (!was_connected)
      {
        was_connected = true;
        set_flash_led(255);
        vTaskDelay(FLASH_LED_CONNECTED_TICKS);
        set_flash_led(0);
      }
    }
    else
    {
      was_connected = false;
      led_on = !led_on;
      set_flash_led(led_on ? FLASH_LED_CONNECTING_DUTY : 0);
    }
    vTaskDelay(FLASH_LED_TOGGLE_TICKS);
  }
}

esp_err_t initialize_flash_led()
{
  ledc_timer_config_t timer_config = {};
  timer_config.speed_mode = FLASH_LED_MODE;
  timer_config.duty_resolution = LEDC_TIMER_8_BIT;
  timer_config.timer_num = FLASH_LED_TIMER;
  timer_config.freq_hz = 5000;
  timer_config.clk_cfg = LEDC_AUTO_CLK;
  esp_err_t result = ledc_timer_config(&timer_config);
  if (result != ESP_OK)
  {
    return result;
  }

  ledc_channel_config_t channel_config = {};
  channel_config.gpio_num = FLASH_LED_GPIO;
  channel_config.speed_mode = FLASH_LED_MODE;
  channel_config.channel = FLASH_LED_CHANNEL;
  channel_config.timer_sel = FLASH_LED_TIMER;
  return ledc_channel_config(&channel_config);
}
}

extern "C" void app_main()
{
  esp_err_t result = nvs_flash_init();
  if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    ESP_ERROR_CHECK(nvs_flash_erase());
    result = nvs_flash_init();
  }
  ESP_ERROR_CHECK(result);

  ESP_ERROR_CHECK(initialize_flash_led());
  if (xTaskCreate(flash_led_task, "status_led", 3072, nullptr, 2, nullptr) != pdPASS)
  {
    ESP_LOGE(TAG, "Could not create status LED task");
    return;
  }

  ESP_ERROR_CHECK(wifi_service_start(home_ssid,
                                     home_password,
                                     fallback_ssid,
                                     fallback_password,
                                     DEVICE_HOSTNAME));

  // Initialize network logging (UDP syslog) after WiFi connects
  esp_err_t net_log_result = net_logging_init(NET_LOG_TARGET_IP, NET_LOG_TARGET_PORT);
  if (net_log_result != ESP_OK) {
    ESP_LOGW(TAG, "Network logging init failed: %s", esp_err_to_name(net_log_result));
  }

  ESP_ERROR_CHECK(sd_recording_start());
  ESP_ERROR_CHECK(ml_service_start());
  result = app_httpd_start(wifi_service_get_password());
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "HTTPS console did not start: %s; device will remain on Wi-Fi for diagnosis",
             esp_err_to_name(result));
  }

  // Validate a new OTA image once core network and HTTPS services are up.
  // Optional peripherals must not make a good web-management image roll back.
  const esp_partition_t *running_partition = esp_ota_get_running_partition();
  esp_ota_img_states_t ota_state;
  if (result == ESP_OK &&
      esp_ota_get_state_partition(running_partition, &ota_state) == ESP_OK &&
      ota_state == ESP_OTA_IMG_PENDING_VERIFY)
  {
    ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    ESP_LOGI(TAG, "OTA image passed startup checks; rollback cancelled");
  }

  // Keep the UI online if the camera sensor is absent or slow to answer.
  // Retry periodically so a transient SCCB/I2C failure can recover in place.
  while (!camera_service_is_ready())
  {
    result = camera_service_start();
    if (result == ESP_OK)
    {
      ESP_LOGI(TAG, "Camera services started");
      break;
    }
    ESP_LOGW(TAG, "Camera is offline; retrying in 30 seconds: %s",
             esp_err_to_name(result));
    vTaskDelay(pdMS_TO_TICKS(30000));
  }
}
