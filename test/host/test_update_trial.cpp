#include "update_trial.h"

#include <gtest/gtest.h>

namespace
{
TEST(UpdateTrial, ConfirmsWorkingFirmwareOnlyAfterItRanForAWhile)
{
  EXPECT_EQ(trial_verdict(0, true, true), trial_verdict_t::wait);
  EXPECT_EQ(trial_verdict(TRIAL_MIN_MS - 1, true, true), trial_verdict_t::wait);
  EXPECT_EQ(trial_verdict(TRIAL_MIN_MS, true, true), trial_verdict_t::confirm);
}

TEST(UpdateTrial, WaitsForASlowRouter)
{
  EXPECT_EQ(trial_verdict(TRIAL_MAX_MS - 1, true, false), trial_verdict_t::wait);
  EXPECT_EQ(trial_verdict(TRIAL_MAX_MS - 1, true, true), trial_verdict_t::confirm);
}

TEST(UpdateTrial, GoesBackWhenNobodyCanReachIt)
{
  EXPECT_EQ(trial_verdict(TRIAL_MAX_MS, true, false), trial_verdict_t::go_back);
}

TEST(UpdateTrial, GoesBackWithoutAConsoleEvenWhenWifiWorks)
{
  EXPECT_EQ(trial_verdict(TRIAL_MIN_MS, false, true), trial_verdict_t::wait);
  EXPECT_EQ(trial_verdict(TRIAL_MAX_MS, false, true), trial_verdict_t::go_back);
}
}
