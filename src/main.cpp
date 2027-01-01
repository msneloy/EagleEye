#include "app_httpd.h"
#include "device_settings.h"
#include "flash_led.h"
#include "frame_hub.h"
#include "health.h"
#include "sd_recording.h"
#include "ml_service.h"
#include "mqtt_service.h"
#include "update_trial.h"
#include "cred.h"
#include "wifi_service.h"
#include "net_logging.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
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

// Does nothing unless this firmware was just installed as an update. Then it
// either confirms it or restarts, and the bootloader starts the old one.
void finish_update_trial(bool console_started)
{
  if (!app_httpd_update_on_trial()) return;
  ESP_LOGI(TAG, "New firmware is on trial");
  const TickType_t started = xTaskGetTickCount();
  while (true)
  {
    const uint32_t running_ms = pdTICKS_TO_MS(xTaskGetTickCount() - started);
    const bool reachable = wifi_service_is_connected() || app_httpd_was_used();
    switch (trial_verdict(running_ms, console_started, reachable))
    {
    case trial_verdict_t::confirm:
      // Confirming writes flash, and the camera has to be off for that. If it
      // is still looking for its sensor, try again.
      if (frame_hub_suspend() == ESP_OK)
      {
        const esp_err_t result = esp_ota_mark_app_valid_cancel_rollback();
        frame_hub_resume();
        health_refresh_ota_state();
        if (result == ESP_OK)
        {
          ESP_LOGI(TAG, "New firmware works and is confirmed");
          return;
        }
        ESP_LOGE(TAG, "Could not confirm the new firmware: %s", esp_err_to_name(result));
      }
      break;
    case trial_verdict_t::go_back:
      ESP_LOGE(TAG, "Nobody can reach the new firmware; going back to the old one");
      vTaskDelay(pdMS_TO_TICKS(200)); // let the message out
      esp_restart();
    case trial_verdict_t::wait:
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}
}

// Weak: the on-board tests (test/test_board) bring an app_main of their own.
extern "C" __attribute__((weak)) void app_main()
{
  esp_err_t result = nvs_flash_init();
  if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    ESP_ERROR_CHECK(nvs_flash_erase());
    result = nvs_flash_init();
  }
  ESP_ERROR_CHECK(result);

  health_refresh_ota_state();
  ESP_ERROR_CHECK(device_settings_load());
  ESP_ERROR_CHECK(flash_led_start());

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

  ESP_ERROR_CHECK(frame_hub_start());
  ESP_ERROR_CHECK(sd_recording_start());
  ESP_ERROR_CHECK(ml_service_start());
  result = app_httpd_start(wifi_service_get_password());
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "HTTPS console did not start: %s; device will remain on Wi-Fi for diagnosis",
             esp_err_to_name(result));
  }

  const esp_err_t mqtt_result = mqtt_service_start();
  if (mqtt_result != ESP_OK) ESP_LOGW(TAG, "MQTT did not start: %s", esp_err_to_name(mqtt_result));

  finish_update_trial(result == ESP_OK);
}
