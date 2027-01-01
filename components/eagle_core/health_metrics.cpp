#include "device_health.h"

// A number the board cannot know right now (the signal strength without Wi-Fi,
// the size of a card that is not there) is left out. Prometheus then shows a
// gap, which is the truth; a 0 would look like a measurement.
void write_health_metrics(MetricsWriter &metrics, const device_health_t &health)
{
  metrics.gauge("eagleeye_build_info", "Firmware that is running. Always 1; the labels carry the information.")
      .label("version", health.version).label("partition", health.partition).value(1);
  metrics.gauge("eagleeye_boot_info", "Why the chip last started. Always 1.")
      .label("reason", health.boot_reason).value(1);
  metrics.gauge("eagleeye_ota_info", "State of the running firmware's update slot. Always 1.")
      .label("state", health.ota_state).value(1);

  metrics.gauge("eagleeye_uptime_seconds", "Time since the chip started.").seconds(health.uptime_us);
  metrics.counter("eagleeye_cpu_idle_seconds_total", "Time each core had nothing to do. Its load is 1 - rate().");
  for (int core = 0; core < device_health_t::CORES; ++core)
  {
    const char name[] = {static_cast<char>('0' + core), '\0'};
    metrics.label("core", name).seconds(health.cpu_idle_us[core]);
  }
  metrics.gauge("eagleeye_chip_temperature_celsius", "Chip temperature, uncalibrated: useful as a trend only.")
      .value(health.temperature_c);

  if (health.wifi_connected)
    metrics.gauge("eagleeye_wifi_rssi_dbm", "Wi-Fi signal strength.").value(health.rssi_dbm);
  metrics.counter("eagleeye_wifi_reconnects_total", "Times Wi-Fi came back after it was lost.")
      .value(health.wifi_reconnects);

  metrics.gauge("eagleeye_heap_free_bytes", "Free internal RAM.").value(health.heap_free);
  metrics.gauge("eagleeye_heap_largest_free_block_bytes", "Largest piece of internal RAM that can be allocated.")
      .value(health.heap_largest_block);
  metrics.gauge("eagleeye_heap_min_free_bytes", "Least internal RAM that was ever free since the start.")
      .value(health.heap_min_free);
  metrics.gauge("eagleeye_psram_free_bytes", "Free external RAM.").value(health.psram_free);

  metrics.gauge("eagleeye_camera_ready", "1 while the camera sensor works.").value(health.camera_ready);
  metrics.gauge("eagleeye_camera_frame_rate", "Pictures per second over the last few seconds.").tenths(health.fps_x10);
  metrics.counter("eagleeye_camera_frames_captured_total", "Pictures taken.").value(health.frames_captured);
  metrics.counter("eagleeye_camera_frames_dropped_total", "Pictures discarded because every buffer was in use.")
      .value(health.frames_dropped);
  metrics.counter("eagleeye_camera_capture_errors_total", "Times the camera did not deliver a picture.")
      .value(health.capture_errors);

  metrics.gauge("eagleeye_stream_clients", "Video streams being sent.");
  metrics.label("kind", "console").value(health.clients_console);
  metrics.label("kind", "lan").value(health.clients_lan);
  metrics.label("kind", "playback").value(health.clients_playback);

  metrics.gauge("eagleeye_sd_mounted", "1 while an SD card is in use.").value(health.sd_mounted);
  if (health.sd_mounted)
  {
    metrics.gauge("eagleeye_sd_size_bytes", "Size of the SD card.").value(static_cast<int64_t>(health.sd_total));
    metrics.gauge("eagleeye_sd_free_bytes", "Free space on the SD card.").value(static_cast<int64_t>(health.sd_free));
  }
  metrics.counter("eagleeye_clips_recorded_total", "Clips saved on the SD card.").value(health.clips_recorded);
  metrics.counter("eagleeye_clips_deleted_total", "Oldest clips deleted to make room for new ones.")
      .value(health.clips_deleted);
  metrics.counter("eagleeye_recording_failures_total", "Pictures or clips that could not be stored.");
  metrics.label("stage", "encrypt").value(health.encrypt_failures);
  metrics.label("stage", "write").value(health.write_failures);
}
