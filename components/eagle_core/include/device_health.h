#pragma once

#include "metrics_writer.h"

#include <cstdint>

// The camera's health as plain numbers. src/health.cpp fills it in, and the
// functions that turn it into /metrics and into MQTT messages are pure.
struct device_health_t
{
  static constexpr int CORES = 2;

  const char *version = "";
  const char *partition = "";
  const char *boot_reason = "";
  const char *ota_state = "";

  int64_t uptime_us = 0;
  int64_t cpu_idle_us[CORES] = {}; // since the start: how long each core had nothing to do
  int32_t temperature_c = 0;       // uncalibrated

  bool wifi_connected = false;
  int32_t rssi_dbm = 0; // only when connected
  uint32_t wifi_reconnects = 0;

  uint32_t heap_free = 0; // internal RAM
  uint32_t heap_largest_block = 0;
  uint32_t heap_min_free = 0;
  uint32_t psram_free = 0;

  bool camera_ready = false;
  uint32_t fps_x10 = 0;
  uint32_t frames_captured = 0;
  uint32_t frames_dropped = 0;
  uint32_t capture_errors = 0;

  uint32_t clients_console = 0;
  uint32_t clients_lan = 0;
  uint32_t clients_playback = 0;

  bool sd_mounted = false;
  bool recording_failing = false; // the last try to record did not work
  uint64_t sd_total = 0; // both only when mounted
  uint64_t sd_free = 0;
  uint32_t clips_recorded = 0;
  uint32_t clips_deleted = 0; // by loop retention, not by formatting
  uint32_t encrypt_failures = 0;
  uint32_t write_failures = 0;
};

// Everything /metrics shows.
void write_health_metrics(MetricsWriter &metrics, const device_health_t &health);
