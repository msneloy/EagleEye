#pragma once

#include <cstdint>

// A firmware update starts on trial. Until it is confirmed, any restart makes
// the bootloader return to the firmware that was there before. This decides
// when to confirm it and when to give up.
//
// What matters is that the next update can still get in: a camera or SD card
// that is missing is not the firmware's fault and must not undo an update.
enum class trial_verdict_t { wait, confirm, go_back };

constexpr uint32_t TRIAL_MIN_MS = 20000;  // time for a crash in the camera or recorder to show
constexpr uint32_t TRIAL_MAX_MS = 120000; // time for a slow router

// reachable: the board joined the Wi-Fi network, or somebody logged in to the
// console (over the setup access point, when there is no such network).
constexpr trial_verdict_t trial_verdict(uint32_t running_ms, bool console_started, bool reachable)
{
  if (console_started && reachable && running_ms >= TRIAL_MIN_MS) return trial_verdict_t::confirm;
  return running_ms >= TRIAL_MAX_MS ? trial_verdict_t::go_back : trial_verdict_t::wait;
}
