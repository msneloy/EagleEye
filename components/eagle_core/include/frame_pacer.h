#pragma once

#include <cstdint>

// Decides which frames of a faster source to keep so that the output runs at a
// fixed average rate.
//
// "Keep it if 100 ms have passed since the last one" looks right but is not:
// a 10 FPS source with 1 ms of jitter then loses every other frame. So the
// pacer keeps a schedule instead, and accepts a frame that is up to half an
// interval early.
class FramePacer
{
public:
  explicit FramePacer(uint32_t fps) : interval_us_(1000000 / (fps == 0 ? 1 : fps)) {}

  bool take(int64_t now_us)
  {
    if (!started_)
    {
      started_ = true;
      next_due_us_ = now_us + interval_us_;
      return true;
    }
    if (now_us < next_due_us_ - interval_us_ / 2) return false;
    next_due_us_ += interval_us_;
    // One late frame does not move the schedule, or an uneven source would lose
    // a little with each. After a longer stall start a new one: do not send a
    // burst to catch up.
    if (now_us > next_due_us_ + interval_us_) next_due_us_ = now_us + interval_us_;
    return true;
  }

private:
  int64_t interval_us_;
  int64_t next_due_us_ = 0;
  bool started_ = false;
};
