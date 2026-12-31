#include "frame_pacer.h"

#include <gtest/gtest.h>

namespace
{
// Counts how many frames of a source are kept over ten seconds.
int kept(uint32_t target_fps, uint32_t source_fps, int64_t jitter_us)
{
  FramePacer pacer(target_fps);
  int count = 0;
  for (uint32_t i = 0; i < source_fps * 10; ++i)
  {
    const int64_t jitter = i % 2 == 0 ? jitter_us : -jitter_us;
    if (pacer.take(1000000 + i * (1000000LL / source_fps) + jitter)) ++count;
  }
  return count;
}

TEST(FramePacer, ThinsAFasterSource)
{
  EXPECT_NEAR(kept(10, 25, 0), 100, 1);
  EXPECT_NEAR(kept(5, 20, 0), 50, 1);
}

TEST(FramePacer, KeepsEveryFrameOfAMatchingSourceDespiteJitter)
{
  EXPECT_EQ(kept(10, 10, 0), 100);
  EXPECT_EQ(kept(10, 10, 8000), 100); // "100 ms since the last one" would keep half
}

TEST(FramePacer, AnUnevenSourceStillReachesTheRate)
{
  // The camera under load: 10.7 pictures a second, 80 to 160 ms apart.
  FramePacer pacer(10);
  const int64_t gaps[] = {80, 80, 80, 120, 80, 80, 80, 160, 80, 80, 120, 80, 80};
  int64_t now = 0;
  int count = 0;
  while (now < 60000000)
  {
    for (const int64_t gap : gaps)
    {
      if (pacer.take(now)) ++count;
      now += gap * 1000;
    }
  }
  EXPECT_NEAR(count, now / 100000, 3);
}

TEST(FramePacer, ASlowerSourceIsPassedThrough)
{
  EXPECT_EQ(kept(20, 7, 0), 70);
}

TEST(FramePacer, DoesNotBurstAfterAStall)
{
  FramePacer pacer(10);
  EXPECT_TRUE(pacer.take(0));
  EXPECT_TRUE(pacer.take(5000000)); // five seconds late
  EXPECT_FALSE(pacer.take(5010000));
  EXPECT_FALSE(pacer.take(5040000));
  EXPECT_TRUE(pacer.take(5100000));
}

TEST(FramePacer, ZeroFpsIsTreatedAsOne)
{
  FramePacer pacer(0);
  EXPECT_TRUE(pacer.take(0));
  EXPECT_FALSE(pacer.take(100000));
  EXPECT_TRUE(pacer.take(1000000));
}
}
