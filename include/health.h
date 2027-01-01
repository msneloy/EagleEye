#pragma once

#include "device_health.h"

#include <cstdint>

// Collects the numbers for /stats, /metrics and MQTT.

// Once at boot, before anything asks for the numbers. Call it again when the
// update slot's state has changed: it is read from flash, which a task with its
// stack in PSRAM must not do, so it is kept here.
void health_refresh_ota_state();

device_health_t health_read();

// Uncalibrated.
int32_t health_chip_temperature();

// Load of each core between two calls. Everyone who wants a load keeps one of
// their own: with a shared one, each reader would cut the other's interval short.
class CpuSampler
{
public:
  // False the first time: there is nothing to compare with yet.
  bool sample(uint32_t (&percent)[device_health_t::CORES]);

private:
  int64_t previous_us_ = 0;
  int64_t previous_idle_us_[device_health_t::CORES] = {};
};
