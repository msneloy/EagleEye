#include "flash_led.h"

#include "device_settings.h"
#include "wifi_service.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace
{
constexpr gpio_num_t LED_GPIO = GPIO_NUM_4;
constexpr ledc_mode_t LED_SPEED_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t LED_TIMER = LEDC_TIMER_1;
constexpr ledc_channel_t LED_CHANNEL = LEDC_CHANNEL_7;
constexpr uint32_t CONNECTING_DUTY = 48;
constexpr uint32_t CONNECTED_DUTY = 255;
constexpr TickType_t TOGGLE_TICKS = pdMS_TO_TICKS(250);
constexpr TickType_t CONNECTED_TICKS = pdMS_TO_TICKS(150);

void set_duty(uint32_t duty)
{
  static uint32_t applied = UINT32_MAX;
  if (duty == applied) return;
  ESP_ERROR_CHECK(ledc_set_duty(LED_SPEED_MODE, LED_CHANNEL, duty));
  ESP_ERROR_CHECK(ledc_update_duty(LED_SPEED_MODE, LED_CHANNEL));
  applied = duty;
}

void led_task(void *)
{
  bool was_connected = false;
  bool blink = false;
  while (true)
  {
    const device_settings_t settings = device_settings_get();
    const bool connected = wifi_service_is_connected();
    if (settings.led_mode == led_mode_t::on) set_duty(settings.led_brightness);
    else if (settings.led_mode == led_mode_t::off) set_duty(0);
    else if (!connected)
    {
      blink = !blink;
      set_duty(blink ? CONNECTING_DUTY : 0);
    }
    else
    {
      if (!was_connected)
      {
        set_duty(CONNECTED_DUTY);
        vTaskDelay(CONNECTED_TICKS);
      }
      set_duty(0);
    }
    was_connected = connected;
    vTaskDelay(TOGGLE_TICKS);
  }
}
}

esp_err_t flash_led_start()
{
  ledc_timer_config_t timer = {};
  timer.speed_mode = LED_SPEED_MODE;
  timer.duty_resolution = LEDC_TIMER_8_BIT;
  timer.timer_num = LED_TIMER;
  timer.freq_hz = 5000;
  timer.clk_cfg = LEDC_AUTO_CLK;
  esp_err_t result = ledc_timer_config(&timer);
  if (result != ESP_OK) return result;

  ledc_channel_config_t channel = {};
  channel.gpio_num = LED_GPIO;
  channel.speed_mode = LED_SPEED_MODE;
  channel.channel = LED_CHANNEL;
  channel.timer_sel = LED_TIMER;
  result = ledc_channel_config(&channel);
  if (result != ESP_OK) return result;
  return xTaskCreate(led_task, "status_led", 3072, nullptr, 2, nullptr) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
