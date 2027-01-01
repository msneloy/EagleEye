#include "frame_hub.h"

#include "app_httpd.h"
#include "camera_service.h"
#include "device_settings.h"
#include "frame_pacer.h"
#include "sd_recording.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace
{
constexpr char TAG[] = "frame_hub";
constexpr int64_t RATE_WINDOW_US = 5000000;
// Recorder + 2 console viewers + 2 LAN viewers can each hold one, one is the
// latest, and one is being filled.
constexpr size_t SLOT_COUNT = 7;
constexpr size_t SLOT_GRANULARITY = 4096;
constexpr TickType_t CAMERA_RETRY = pdMS_TO_TICKS(30000);

struct slot_t
{
  hub_frame_t frame; // first member: frame_hub_release() casts back
  uint8_t *buffer;
  size_t capacity;
  uint32_t readers;
};

slot_t slots[SLOT_COUNT] = {};
slot_t *latest = nullptr;
uint32_t sequence = 0;
SemaphoreHandle_t mutex = nullptr;
// Bit 0 is set while the latest sequence is even, bit 1 while it is odd. A
// reader waits for the bit its next frame will set, so a frame published
// between its check and its wait still wakes it.
EventGroupHandle_t published = nullptr;
TaskHandle_t task = nullptr;

std::atomic<bool> settings_changed{false};
std::atomic<bool> suspended{false};
std::atomic<bool> parked{false}; // the capture task has seen `suspended` and the camera is off
std::atomic<uint32_t> captured{0};
std::atomic<uint32_t> errors{0};
std::atomic<uint32_t> dropped{0};
std::atomic<uint32_t> interval_ms{0};
std::atomic<uint32_t> fps_x10{0};
std::atomic<int64_t> last_picture_us{0};
std::atomic<uint32_t> last_bytes{0};
std::atomic<uint32_t> dimensions{0};

// A software restart leaves the pins of the always-on (RTC) domain as they
// were, and four of the camera's pins are in it. If the sensor is missing after
// one, reset the whole chip once, which is as good as a power cycle. The reset
// reason is then ESP_RST_WDT, so an absent sensor cannot cause a restart loop.
void reset_whole_chip_once()
{
  const esp_reset_reason_t reason = esp_reset_reason();
  if (reason == ESP_RST_POWERON || reason == ESP_RST_WDT || reason == ESP_RST_BROWNOUT) return;
  if (app_httpd_update_on_trial()) return; // a restart would undo the update; the next retry can do it
  ESP_LOGW(TAG, "No camera after a soft restart; resetting the whole chip");
  vTaskDelay(pdMS_TO_TICKS(200)); // let the message out
  wdt_hal_context_t watchdog = {};
  wdt_hal_init(&watchdog, WDT_RWDT, 0, false);
  wdt_hal_write_protect_disable(&watchdog);
  wdt_hal_config_stage(&watchdog, WDT_STAGE0, rtc_clk_slow_freq_get_hz() / 10, WDT_STAGE_ACTION_RESET_RTC);
  wdt_hal_enable(&watchdog);
  wdt_hal_write_protect_enable(&watchdog);
  vTaskDelay(portMAX_DELAY);
}

EventBits_t bit_for(uint32_t value) { return (value & 1U) != 0 ? BIT1 : BIT0; }

slot_t *free_slot()
{
  slot_t *found = nullptr;
  xSemaphoreTake(mutex, portMAX_DELAY);
  for (slot_t &slot : slots)
  {
    if (slot.readers == 0 && &slot != latest)
    {
      found = &slot;
      break;
    }
  }
  xSemaphoreGive(mutex);
  // Only this task fills slots, and readers only ever borrow `latest`, so the
  // slot stays free after the mutex is given back.
  return found;
}

bool ensure_capacity(slot_t &slot, size_t length)
{
  if (slot.capacity >= length) return true;
  const size_t capacity = (length + SLOT_GRANULARITY - 1) / SLOT_GRANULARITY * SLOT_GRANULARITY;
  heap_caps_free(slot.buffer);
  slot.buffer = static_cast<uint8_t *>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  slot.capacity = slot.buffer == nullptr ? 0 : capacity;
  return slot.buffer != nullptr;
}

void publish(const camera_fb_t &picture, int64_t now_us)
{
  slot_t *slot = free_slot();
  if (slot == nullptr || !ensure_capacity(*slot, picture.len))
  {
    dropped.fetch_add(1);
    return;
  }
  memcpy(slot->buffer, picture.buf, picture.len);
  xSemaphoreTake(mutex, portMAX_DELAY);
  slot->frame = {slot->buffer, picture.len, ++sequence, now_us,
                 static_cast<uint16_t>(picture.width), static_cast<uint16_t>(picture.height)};
  latest = slot;
  const uint32_t published_sequence = sequence;
  xSemaphoreGive(mutex);
  xEventGroupClearBits(published, bit_for(published_sequence + 1));
  xEventGroupSetBits(published, bit_for(published_sequence));

  captured.fetch_add(1);
  last_bytes.store(picture.len);
  dimensions.store((static_cast<uint32_t>(picture.width) << 16) | picture.height);
}

uint32_t capture_rate()
{
  // The recorder needs its full rate even when the streams are set slower. Offer
  // half as many again: each reader thins them out itself, and can then make up
  // for a picture that came late.
  return std::max<uint32_t>(device_settings_get().stream_fps, SD_RECORDING_FPS) * 3 / 2;
}

void capture_task(void *)
{
  while (true)
  {
    while (suspended.load())
    {
      parked.store(true);
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    parked.store(false);
    settings_changed.store(false);
    const device_settings_t settings = device_settings_get();
    const esp_err_t started = camera_service_start(settings.resolution, settings.jpeg_quality);
    if (started != ESP_OK)
    {
      // Keep the console online without a sensor, and pick it up if it returns.
      reset_whole_chip_once();
      ESP_LOGW(TAG, "Camera is offline; retrying in 30 seconds: %s", esp_err_to_name(started));
      ulTaskNotifyTake(pdTRUE, CAMERA_RETRY);
      continue;
    }

    FramePacer pacer(capture_rate());
    int64_t previous_us = 0;
    int64_t window_us = 0;
    uint32_t window_pictures = 0;
    while (!settings_changed.load() && !suspended.load())
    {
      camera_fb_t *picture = camera_service_get_frame();
      if (picture == nullptr)
      {
        errors.fetch_add(1);
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
      }
      const int64_t now = esp_timer_get_time();
      if (pacer.take(now))
      {
        publish(*picture, now);
        if (previous_us != 0) interval_ms.store(static_cast<uint32_t>((now - previous_us) / 1000));
        previous_us = now;
        last_picture_us.store(now);
        if (window_us == 0) window_us = now;
        else if (++window_pictures; now - window_us >= RATE_WINDOW_US)
        {
          fps_x10.store(static_cast<uint32_t>(window_pictures * 10000000LL / (now - window_us)));
          window_us = now;
          window_pictures = 0;
        }
      }
      camera_service_return_frame(picture);
    }
    camera_service_stop();
    ESP_LOGI(TAG, "Camera stopped");
  }
}
}

esp_err_t frame_hub_start()
{
  mutex = xSemaphoreCreateMutex();
  published = xEventGroupCreate();
  if (mutex == nullptr || published == nullptr) return ESP_ERR_NO_MEM;
  return xTaskCreate(capture_task, "frame_hub", 4096, nullptr, 5, &task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

const hub_frame_t *frame_hub_acquire(uint32_t after_sequence, uint32_t timeout_ms)
{
  if (mutex == nullptr) return nullptr;
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
  while (true)
  {
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (latest != nullptr && latest->frame.sequence > after_sequence)
    {
      ++latest->readers;
      const hub_frame_t *frame = &latest->frame;
      xSemaphoreGive(mutex);
      return frame;
    }
    const uint32_t next = sequence + 1;
    xSemaphoreGive(mutex);
    const TickType_t waited = xTaskGetTickCount() - started;
    if (waited >= timeout) return nullptr;
    xEventGroupWaitBits(published, bit_for(next), pdFALSE, pdFALSE, timeout - waited);
  }
}

void frame_hub_release(const hub_frame_t *frame)
{
  if (frame == nullptr) return;
  slot_t *slot = reinterpret_cast<slot_t *>(const_cast<hub_frame_t *>(frame));
  xSemaphoreTake(mutex, portMAX_DELAY);
  --slot->readers;
  xSemaphoreGive(mutex);
}

void frame_hub_apply_settings()
{
  settings_changed.store(true);
  if (task != nullptr) xTaskNotifyGive(task);
}

esp_err_t frame_hub_suspend()
{
  if (task == nullptr) return ESP_OK;
  suspended.store(true);
  xTaskNotifyGive(task);
  // Long enough for a start attempt that is still probing for the sensor.
  for (int i = 0; i < 300; ++i)
  {
    if (parked.load()) return ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  frame_hub_resume();
  return ESP_ERR_TIMEOUT;
}

void frame_hub_resume()
{
  suspended.store(false);
  if (task != nullptr) xTaskNotifyGive(task);
}

frame_hub_status_t frame_hub_get_status()
{
  const uint32_t size = dimensions.load();
  const bool stopped = esp_timer_get_time() - last_picture_us.load() > RATE_WINDOW_US;
  return {captured.load(), errors.load(), dropped.load(), interval_ms.load(), stopped ? 0 : fps_x10.load(),
          last_bytes.load(),
          static_cast<uint16_t>(size >> 16), static_cast<uint16_t>(size & 0xffff)};
}
