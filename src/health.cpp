#include "health.h"

#include "camera_service.h"
#include "frame_hub.h"
#include "mjpeg_stream.h"
#include "sd_recording.h"
#include "wifi_service.h"

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>

// The original ESP32 exposes this ROM read, but ESP-IDF has no supported
// temperature-sensor driver for this target. Its result is a rough die trend.
extern "C" uint8_t temprature_sens_read(void);

namespace
{
static_assert(configNUMBER_OF_CORES == device_health_t::CORES);
static_assert(sizeof(configRUN_TIME_COUNTER_TYPE) == 8, "a 32-bit counter would wrap after 71 minutes");

std::atomic<const char *> ota_state{"undefined"};

const char *boot_reason()
{
  switch (esp_reset_reason())
  {
  case ESP_RST_POWERON: return "power_on";
  case ESP_RST_EXT: return "external";
  case ESP_RST_SW: return "software";
  case ESP_RST_PANIC: return "panic";
  case ESP_RST_INT_WDT: return "interrupt_watchdog";
  case ESP_RST_TASK_WDT: return "task_watchdog";
  case ESP_RST_WDT: return "watchdog";
  case ESP_RST_DEEPSLEEP: return "deep_sleep";
  case ESP_RST_BROWNOUT: return "brownout";
  default: return "unknown";
  }
}

const char *name_of(esp_ota_img_states_t state)
{
  switch (state)
  {
  case ESP_OTA_IMG_NEW: return "new";
  case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
  case ESP_OTA_IMG_VALID: return "valid";
  case ESP_OTA_IMG_INVALID: return "invalid";
  case ESP_OTA_IMG_ABORTED: return "aborted";
  default: return "undefined"; // flashed over USB, never updated
  }
}

// FreeRTOS adds to the counter on every task switch, and the kernel's reader
// does not lock out the other core. 64 bits are read in two halves, so read
// until two readings agree.
int64_t idle_us(int core)
{
  configRUN_TIME_COUNTER_TYPE before, after = ulTaskGetIdleRunTimeCounterForCore(core);
  do
  {
    before = after;
    after = ulTaskGetIdleRunTimeCounterForCore(core);
  } while (before != after);
  return static_cast<int64_t>(after);
}
}

void health_refresh_ota_state()
{
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  esp_ota_get_state_partition(esp_ota_get_running_partition(), &state);
  ota_state.store(name_of(state));
}

int32_t health_chip_temperature()
{
  const int32_t fahrenheit = temprature_sens_read();
  return ((fahrenheit - 32) * 5 + 4) / 9;
}

bool CpuSampler::sample(uint32_t (&percent)[device_health_t::CORES])
{
  const int64_t now = esp_timer_get_time();
  const int64_t elapsed = now - previous_us_;
  const bool valid = previous_us_ != 0 && elapsed > 0;
  for (int core = 0; core < device_health_t::CORES; ++core)
  {
    const int64_t idle = idle_us(core);
    const int64_t busy = elapsed - (idle - previous_idle_us_[core]);
    percent[core] = valid && busy > 0 ? static_cast<uint32_t>(busy * 100 / elapsed) : 0;
    previous_idle_us_[core] = idle;
  }
  previous_us_ = now;
  return valid;
}

device_health_t health_read()
{
  constexpr uint32_t INTERNAL = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  device_health_t health;
  health.version = esp_app_get_description()->version;
  health.partition = esp_ota_get_running_partition()->label;
  health.boot_reason = boot_reason();
  health.ota_state = ota_state.load();

  health.uptime_us = esp_timer_get_time();
  for (int core = 0; core < device_health_t::CORES; ++core) health.cpu_idle_us[core] = idle_us(core);
  health.temperature_c = health_chip_temperature();

  wifi_ap_record_t ap = {};
  health.wifi_connected = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
  health.rssi_dbm = ap.rssi;
  health.wifi_reconnects = wifi_service_reconnects();

  health.heap_free = heap_caps_get_free_size(INTERNAL);
  health.heap_largest_block = heap_caps_get_largest_free_block(INTERNAL);
  health.heap_min_free = heap_caps_get_minimum_free_size(INTERNAL);
  health.psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  const frame_hub_status_t hub = frame_hub_get_status();
  health.camera_ready = camera_service_is_ready();
  health.fps_x10 = hub.fps_x10;
  health.frames_captured = hub.captured;
  health.frames_dropped = hub.dropped;
  health.capture_errors = hub.errors;

  stream_client_t clients[MAX_STREAMS];
  const size_t count = mjpeg_stream_clients(clients);
  for (size_t i = 0; i < count; ++i)
  {
    switch (clients[i].kind)
    {
    case stream_kind_t::console: ++health.clients_console; break;
    case stream_kind_t::lan: ++health.clients_lan; break;
    case stream_kind_t::playback: ++health.clients_playback; break;
    }
  }

  const sd_recording_status_t sd = sd_recording_get_status();
  health.sd_mounted = sd.mounted;
  health.recording_failing = sd.failing;
  health.sd_total = sd.total_bytes;
  health.sd_free = sd.free_bytes;
  health.clips_recorded = sd.clips_recorded;
  health.clips_deleted = sd.clips_deleted;
  health.encrypt_failures = sd.encrypt_failures;
  health.write_failures = sd.write_failures;
  return health;
}
