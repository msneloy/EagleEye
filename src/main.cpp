#include "app_httpd.h"
#include "device_settings.h"
#include "flash_led.h"
#include "frame_hub.h"
#include "sd_recording.h"
#include "ml_service.h"
#include "cred.h"
#include "wifi_service.h"
#include "net_logging.h"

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
}
