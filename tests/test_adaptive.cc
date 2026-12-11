#include <gtest/gtest.h>
#include "castcore/adaptive_controller.h"
#include <thread>

using namespace castcore;

TEST(AdaptiveTest, DownshiftsOnPacketLoss) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 400;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  int initial_rung = adaptive.GetCurrentLadderIndex();

  // Simulate lossy network: 8% packet loss
  RtcpFeedback fb;
  fb.fraction_lost = 0.08;
  fb.has_report_block = true;
  fb.rtt_ms = 45.0;
  fb.has_rtt = true;

  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  StreamStats updated;
  adaptive.CheckAdaptation(updated);

  // Second tick of loss triggers downshift
  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  bool changed = adaptive.CheckAdaptation(updated);
  EXPECT_TRUE(changed);
  EXPECT_GT(adaptive.GetCurrentLadderIndex(), initial_rung);
  EXPECT_LT(updated.bitrate_kbps, 8000u);
}

TEST(AdaptiveTest, DownshiftChangesFramerate) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 400;

  adaptive.Initialize(initial, QualityPreset::kAuto);

  RtcpFeedback fb;
  fb.fraction_lost = 0.08;
  fb.has_report_block = true;
  fb.rtt_ms = 45.0;
  fb.has_rtt = true;

  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  StreamStats updated;
  adaptive.CheckAdaptation(updated);

  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  bool changed = adaptive.CheckAdaptation(updated);
  EXPECT_TRUE(changed);
  // First downshift from 1080p60 (rung 3) is 1080p30 (rung 4)
  EXPECT_EQ(updated.current_resolution.width, 1920);
  EXPECT_EQ(updated.current_resolution.height, 1080);
  EXPECT_EQ(updated.current_framerate, 30);
}

TEST(AdaptiveTest, SecondDownshiftDropsTo720p) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 400;

  adaptive.Initialize(initial, QualityPreset::kAuto);

  RtcpFeedback fb;
  fb.fraction_lost = 0.08;
  fb.has_report_block = true;
  fb.rtt_ms = 45.0;
  fb.has_rtt = true;

  StreamStats updated;
  // Feed loss until we reach rung 5 (720p60)
  for (int i = 0; i < 6; ++i) {
    adaptive.OnFeedback(fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    adaptive.CheckAdaptation(updated);
    if (adaptive.GetCurrentLadderIndex() >= 5) break;
  }

  EXPECT_GE(adaptive.GetCurrentLadderIndex(), 5);
  EXPECT_LE(updated.current_resolution.width, 1280);
  EXPECT_LE(updated.current_resolution.height, 720);
}

TEST(AdaptiveTest, NeverExceedsInitialMax) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1280, 720};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 5000;
  initial.target_delay_ms = 200;

  adaptive.Initialize(initial, QualityPreset::kSmooth);

  RtcpFeedback clean_fb;
  clean_fb.fraction_lost = 0.0;
  clean_fb.has_report_block = true;
  clean_fb.rtt_ms = 10.0;
  clean_fb.has_rtt = true;

  StreamStats updated;
  for (int i = 0; i < 20; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Force time advance by setting last_eval_time_ through CheckAdaptation interval
  }

  EXPECT_LE(adaptive.GetCurrentLadderIndex(), 7);
  // Rung index should never go below 5 (720p60) since max is 720p
  EXPECT_GE(adaptive.GetCurrentLadderIndex(), 5);
}

TEST(AdaptiveTest, NackBurstTriggersImmediateDownshift) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  const int initial_rung = adaptive.GetCurrentLadderIndex();

  // NACKs with actual packet loss should trigger downshift
  RtcpFeedback fb;
  fb.fraction_lost = 0.05;
  fb.has_report_block = true;
  for (uint16_t i = 0; i < 12; ++i) {
    fb.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  StreamStats updated;
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_GT(adaptive.GetCurrentLadderIndex(), initial_rung);
  EXPECT_LT(updated.bitrate_kbps, initial.bitrate_kbps);
}

TEST(AdaptiveTest, RaisingBitrateCapDoesNotRaiseAdaptiveTarget) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  adaptive.Initialize(initial, QualityPreset::kBalanced);

  adaptive.SetBitrateCapKbps(25000);
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 8000u);

  adaptive.SetBitrateCapKbps(5000);
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 5000u);
}

TEST(AdaptiveTest, NacksWithZeroLossDoNotDownshift) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  const int initial_rung = adaptive.GetCurrentLadderIndex();

  // 12 NACKs with 0% loss — retransmissions are working, no downshift needed
  RtcpFeedback fb;
  fb.fraction_lost = 0.0;
  fb.has_report_block = true;
  for (uint16_t i = 0; i < 12; ++i) {
    fb.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  StreamStats updated;
  EXPECT_FALSE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), initial_rung);
}

TEST(AdaptiveTest, DuplicateNacksCountOncePerFeedbackWindow) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  const int initial_rung = adaptive.GetCurrentLadderIndex();

  RtcpFeedback fb;
  for (int i = 0; i < 20; ++i) {
    fb.nacks.push_back(PacketNack{42, 7});
  }
  adaptive.OnFeedback(fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  StreamStats updated;
  EXPECT_FALSE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), initial_rung);
}

TEST(AdaptiveTest, DownshiftCooldownPreventsRungCascade) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  adaptive.Initialize(initial, QualityPreset::kAuto);

  RtcpFeedback burst;
  burst.fraction_lost = 0.05;
  burst.has_report_block = true;
  for (uint16_t i = 0; i < 12; ++i) {
    burst.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(burst);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  StreamStats updated;
  ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  const int first_downshift = adaptive.GetCurrentLadderIndex();

  adaptive.OnFeedback(burst);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_FALSE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), first_downshift);
}

TEST(AdaptiveTest, ResetFeedbackWindowDropsPreReconnectNacks) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  const int initial_rung = adaptive.GetCurrentLadderIndex();

  RtcpFeedback burst;
  for (uint16_t i = 0; i < 12; ++i) {
    burst.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(burst);
  adaptive.ResetFeedbackWindow();
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  StreamStats updated;
  EXPECT_FALSE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), initial_rung);
}

TEST(AdaptiveTest, DynamicPlayoutDelayScaling) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = AdaptiveController::kMinPlayoutDelayMs;  // 150ms

  adaptive.Initialize(initial, QualityPreset::kAuto);
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), AdaptiveController::kMinPlayoutDelayMs);
  EXPECT_EQ(adaptive.GetCurrentTargetDelayMs(), 150);

  adaptive.SetEvaluationIntervalMsForTest(10);

  // 1. Step up from 150ms to 200ms with packet loss (> 3%)
  RtcpFeedback loss_fb;
  loss_fb.fraction_lost = 0.05;
  loss_fb.has_report_block = true;
  loss_fb.rtt_ms = 15.0;
  loss_fb.has_rtt = true;
  adaptive.OnFeedback(loss_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));

  StreamStats updated;
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 200);
  EXPECT_EQ(updated.target_delay_ms, 200);

  // 2. Step up from 200ms to 300ms on next loss interval
  adaptive.ResetEvalTimeForTest();
  adaptive.OnFeedback(loss_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 300);
  EXPECT_EQ(updated.target_delay_ms, 300);

  // 3. Step up from 300ms to 400ms on next loss interval
  adaptive.ResetEvalTimeForTest();
  adaptive.OnFeedback(loss_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 400);
  EXPECT_EQ(updated.target_delay_ms, 400);

  // 4. Stays at max playout delay (400ms) on further loss
  adaptive.ResetEvalTimeForTest();
  adaptive.OnFeedback(loss_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  adaptive.CheckAdaptation(updated);
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), AdaptiveController::kMaxPlayoutDelayMs);

  // 5. Clean network: 14 intervals do not step down yet
  RtcpFeedback clean_fb;
  clean_fb.fraction_lost = 0.0;
  clean_fb.has_report_block = true;
  clean_fb.rtt_ms = 10.0;
  clean_fb.has_rtt = true;
  clean_fb.jitter = 2;

  for (int i = 0; i < 14; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
    EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 400);
  }

  // 15th clean interval triggers step down: 400ms -> 300ms
  adaptive.OnFeedback(clean_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 300);
  EXPECT_EQ(updated.target_delay_ms, 300);

  // 15 more clean intervals triggers step down: 300ms -> 200ms
  for (int i = 0; i < 14; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
    EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 300);
  }
  adaptive.OnFeedback(clean_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 200);

  // 15 more clean intervals triggers step down: 200ms -> 150ms
  for (int i = 0; i < 14; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
    EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 200);
  }
  adaptive.OnFeedback(clean_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 150);

  // Further clean intervals stay at 150ms floor
  for (int i = 0; i < 15; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
  }
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), AdaptiveController::kMinPlayoutDelayMs);

  // 6. Test manual / dynamic playout delay update and clamping
  adaptive.SetPlayoutDelayMs(250);
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 250);
  adaptive.SetPlayoutDelayMs(50);  // below min
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 150);
  adaptive.SetPlayoutDelayMs(800);  // above max
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 400);
}

TEST(AdaptiveTest, JitterAwareDelayAdaptation) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 150;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);

  // 1. Verify EWMA RTT & Jitter smoothing formulas:
  // Sample 1: RTT = 50ms, Jitter = 20ms
  RtcpFeedback fb1;
  fb1.rtt_ms = 50.0;
  fb1.has_rtt = true;
  fb1.jitter = 20;
  fb1.fraction_lost = 0.0;
  fb1.has_report_block = true;
  adaptive.OnFeedback(fb1);
  EXPECT_DOUBLE_EQ(adaptive.GetEwmaRttMs(), 50.0);
  EXPECT_DOUBLE_EQ(adaptive.GetEwmaJitterMs(), 20.0);

  // Sample 2: RTT = 100ms, Jitter = 40ms
  // EWMA_RTT = 0.8 * 50.0 + 0.2 * 100.0 = 60.0 ms
  // EWMA_Jitter = 0.9 * 20.0 + 0.1 * 40.0 = 22.0 ms
  RtcpFeedback fb2;
  fb2.rtt_ms = 100.0;
  fb2.has_rtt = true;
  fb2.jitter = 40;
  fb2.fraction_lost = 0.0;
  fb2.has_report_block = true;
  adaptive.OnFeedback(fb2);
  EXPECT_NEAR(adaptive.GetEwmaRttMs(), 60.0, 0.001);
  EXPECT_NEAR(adaptive.GetEwmaJitterMs(), 22.0, 0.001);

  // 2. High Jitter without packet loss (> 30ms EWMA Jitter) causes playout delay step up:
  // Inject higher jitter sample to push EWMA_Jitter > 30ms (sample = 120ms)
  // EWMA_Jitter = 0.9 * 22.0 + 0.1 * 120.0 = 19.8 + 12.0 = 31.8 ms
  RtcpFeedback high_jitter_fb;
  high_jitter_fb.rtt_ms = 20.0;
  high_jitter_fb.has_rtt = true;
  high_jitter_fb.jitter = 120;
  high_jitter_fb.fraction_lost = 0.0;
  high_jitter_fb.has_report_block = true;
  adaptive.OnFeedback(high_jitter_fb);
  EXPECT_GT(adaptive.GetEwmaJitterMs(), 30.0);

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  StreamStats updated;
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  // Delay stepped up from 150ms -> 200ms solely due to high jitter
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 200);
  EXPECT_EQ(updated.target_delay_ms, 200);

  // Second tick with high jitter steps up delay from 200ms -> 300ms
  adaptive.ResetEvalTimeForTest();
  adaptive.OnFeedback(high_jitter_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 300);
  EXPECT_EQ(updated.target_delay_ms, 300);

  // Third tick with high jitter steps up delay from 300ms -> 400ms
  adaptive.ResetEvalTimeForTest();
  adaptive.OnFeedback(high_jitter_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 400);
  EXPECT_EQ(updated.target_delay_ms, 400);

  // 3. Jitter recovery: jitter drops to 2ms, RTT drops to 10ms, loss is 0
  RtcpFeedback clean_fb;
  clean_fb.rtt_ms = 10.0;
  clean_fb.has_rtt = true;
  clean_fb.jitter = 2;
  clean_fb.fraction_lost = 0.0;
  clean_fb.has_report_block = true;

  // Run iterations to decay EWMA Jitter below 8ms and accumulate clean intervals
  for (int i = 0; i < 30; ++i) {
    adaptive.OnFeedback(clean_fb);
  }
  EXPECT_LT(adaptive.GetEwmaJitterMs(), 8.0);
  EXPECT_LT(adaptive.GetEwmaRttMs(), 25.0);

  // Evaluate clean intervals to step down 400ms -> 300ms
  for (int i = 0; i < 14; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
    EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 400);
  }
  adaptive.OnFeedback(clean_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetPlayoutDelayMs(), 300);
}

TEST(AdaptiveTest, UpshiftAfterRecoveryForAllPresets) {
  // Verify that upshift works for Balanced preset.
  // With the hold-and-ramp behavior, bitrate ramps back (8 clean intervals
  // per step) and resolution upshifts on the slow cadence (10 clean + 15s cooldown)
  // after bitrate has recovered.
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kBalanced);
  adaptive.SetEvaluationIntervalMsForTest(50);

  // Force a downshift with severe loss
  RtcpFeedback lossy;
  lossy.fraction_lost = 0.20;
  lossy.has_report_block = true;
  for (uint16_t i = 0; i < 60; ++i) {
    lossy.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(lossy);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  StreamStats updated;
  ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  ASSERT_GT(adaptive.GetCurrentLadderIndex(), 0);
  ASSERT_LT(adaptive.GetCurrentBitrateKbps(), 8000u);

  // Feed clean feedback for bitrate ramp-back (4 steps * 8 clean = 32 intervals)
  RtcpFeedback clean;
  clean.fraction_lost = 0.0;
  clean.has_report_block = true;
  clean.rtt_ms = 10.0;
  clean.has_rtt = true;
  for (int i = 0; i < 36; ++i) {
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    adaptive.CheckAdaptation(updated);
  }
  // Bitrate should have ramped back to the custom target (8000)
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 8000u);

  // Advance time past 15s downshift cooldown to test resolution upshift
  adaptive.ResetEvalTimeForTest();
  for (int i = 0; i < 12; ++i) {
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    adaptive.CheckAdaptation(updated);
  }
  // Resolution should have upshifted back to the original rung (3 = 1080p60)
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), 3);
}

TEST(AdaptiveTest, CustomBitrateHoldsAndRampsBackUp) {
  // Verify that a user-selected custom bitrate is held on a clean link,
  // drops on congestion, and aggressively ramps back to the target.
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(50);

  // Confirm bitrate holds at 8000 on clean feedback
  RtcpFeedback clean;
  clean.fraction_lost = 0.0;
  clean.has_report_block = true;
  clean.rtt_ms = 10.0;
  clean.has_rtt = true;
  clean.jitter = 2;
  for (int i = 0; i < 5; ++i) {
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    StreamStats updated;
    adaptive.CheckAdaptation(updated);
  }
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 8000u);

  // Force a downshift with severe congestion
  RtcpFeedback severe;
  severe.fraction_lost = 0.20;
  severe.has_report_block = true;
  for (uint16_t i = 0; i < 60; ++i) {
    severe.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(severe);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  StreamStats updated;
  ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  ASSERT_LT(adaptive.GetCurrentBitrateKbps(), 8000u);

  uint32_t after_drop = adaptive.GetCurrentBitrateKbps();

  // Feed clean feedback — bitrate should ramp back
  // (8 clean intervals per step * 4 steps = 32 intervals)
  for (int i = 0; i < 36; ++i) {
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    adaptive.CheckAdaptation(updated);
  }

  // Bitrate should have ramped back to the custom target (8000)
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 8000u);
  EXPECT_GT(adaptive.GetCurrentBitrateKbps(), after_drop);
}

TEST(AdaptiveTest, DelayGradientRttTrendTriggersPreemptiveDownshiftWithoutLoss) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);
  int initial_rung = adaptive.GetCurrentLadderIndex();

  // Simulate rising RTT slope for 3+ consecutive evaluation intervals with 0% packet loss
  // (preemptive congestion detection before packet drop)
  RtcpFeedback fb;
  fb.fraction_lost = 0.0;
  fb.has_report_block = true;
  fb.jitter = 5;

  double rtt_samples[] = {30.0, 40.0, 55.0, 70.0, 85.0};
  StreamStats updated;
  for (int i = 0; i < 5; ++i) {
    fb.rtt_ms = rtt_samples[i];
    fb.has_rtt = true;
    adaptive.OnFeedback(fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
  }

  // Preemptive downshift must have triggered without any packet loss
  EXPECT_GT(adaptive.GetCurrentLadderIndex(), initial_rung);
  EXPECT_LT(adaptive.GetCurrentBitrateKbps(), 8000u);
}

// A slow RTT drift must not accumulate into a phantom congestion trend. The
// streak counter used to reset only when RTT actually fell, so a tick that
// rose by less than the old 2 ms margin counted as neither a rise nor a
// break. A steady climb of a few hundred microseconds per tick -- ordinary
// scheduling noise on a healthy link -- therefore ratcheted the counter up
// until it demanded a downshift with zero loss and zero NACKs. That is the
// visible "bitrate jumps around" complaint.
//
// The rise here is deliberately larger than the old 2 ms threshold but
// smaller than kRttTrendMinRiseMs (3 ms): each tick fails to clear the real
// margin, so each tick breaks the streak.
TEST(AdaptiveTest, SlowRttDriftDoesNotAccumulateIntoAPhantomTrend) {
  AdaptiveController ctrl;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;
  ctrl.Initialize(initial, QualityPreset::kAuto);
  ctrl.SetEvaluationIntervalMsForTest(10);

  const int initial_rung = ctrl.GetCurrentLadderIndex();
  const uint32_t initial_bitrate = ctrl.GetCurrentBitrateKbps();

  RtcpFeedback fb;
  fb.fraction_lost = 0.0;
  fb.has_report_block = true;
  fb.has_rtt = true;
  fb.jitter = 2;
  // +5 ms of raw RTT per tick. The detector compares the smoothed RTT, which
  // climbs ~2.4-3.4 ms per tick here: above the old 2 ms increment threshold
  // on every tick, but only some ticks clear the 3 ms real margin.
  const double rtt_samples[] = {20.0, 25.0, 30.0, 35.0, 40.0, 45.0};
  StreamStats updated;
  for (double rtt : rtt_samples) {
    fb.rtt_ms = rtt;
    ctrl.OnFeedback(fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ctrl.CheckAdaptation(updated);
  }

  EXPECT_EQ(ctrl.GetCurrentLadderIndex(), initial_rung)
      << "a sub-margin RTT drift must not be read as a filling queue";
  EXPECT_EQ(ctrl.GetCurrentBitrateKbps(), initial_bitrate)
      << "bitrate must not move on a healthy link with zero loss and zero NACKs";
}

TEST(AdaptiveTest, RecoveryHysteresisHoldsForEightSeconds) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);

  // Force downshift with severe loss (> 0.15 triggers immediate emergency downshift)
  RtcpFeedback loss_fb;
  loss_fb.fraction_lost = 0.20;
  loss_fb.has_report_block = true;
  loss_fb.rtt_ms = 15.0;
  loss_fb.has_rtt = true;
  for (uint16_t i = 0; i < 60; ++i) {
    loss_fb.nacks.push_back(PacketNack{10, i});
  }
  adaptive.OnFeedback(loss_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  StreamStats updated;
  ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  uint32_t dropped_bitrate = adaptive.GetCurrentBitrateKbps();
  ASSERT_LT(dropped_bitrate, 8000u);

  // Feed clean feedback for 7 intervals (< 8 intervals recovery hysteresis)
  RtcpFeedback clean_fb;
  clean_fb.fraction_lost = 0.0;
  clean_fb.has_report_block = true;
  clean_fb.rtt_ms = 15.0;
  clean_fb.has_rtt = true;
  clean_fb.jitter = 2;

  for (int i = 0; i < 7; ++i) {
    adaptive.OnFeedback(clean_fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
    // Hysteresis holds: bitrate must NOT have stepped up yet
    EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), dropped_bitrate);
  }

  // On the 8th clean interval, hysteresis condition is met and recovery begins
  adaptive.OnFeedback(clean_fb);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_GT(adaptive.GetCurrentBitrateKbps(), dropped_bitrate);
}

// A NACK-only packet has no report block. Its zero RTT must not drag the
// smoothed RTT down (it used to, hiding real latency from the controller).
TEST(AdaptiveTest, FeedbackWithoutReportBlockLeavesRttUntouched) {
  AdaptiveController ctrl;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  ctrl.Initialize(initial, QualityPreset::kAuto);

  RtcpFeedback rr;
  rr.has_report_block = true;
  rr.has_rtt = true;
  rr.rtt_ms = 80.0;
  ctrl.OnFeedback(rr);
  const double before = ctrl.GetEwmaRttMs();
  EXPECT_DOUBLE_EQ(before, 80.0);

  RtcpFeedback nack_only;  // rtt_ms == 0, no report block
  nack_only.nacks.push_back({1, 1});
  for (int i = 0; i < 10; ++i)
    ctrl.OnFeedback(nack_only);
  EXPECT_DOUBLE_EQ(ctrl.GetEwmaRttMs(), before);
}

// A congestion-imposed ceiling must lift once the link is clean again. It used
// to share its "10 clean intervals" counter with the 8-interval bitrate ramp,
// and the ramp reset that counter every time it fired, so the ceiling was
// never cleared: the bitrate ramped up and apply_caps() clamped it straight
// back. That is the "bitrate jumps around and never recovers" symptom.
TEST(AdaptiveTest, CongestionCeilingLiftsAndBitrateReturnsToFullTarget) {
  AdaptiveController ctrl;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 12000;
  initial.target_delay_ms = 200;
  ctrl.Initialize(initial, QualityPreset::kAuto);
  ctrl.SetEvaluationIntervalMsForTest(10);

  const uint32_t full_target = ctrl.GetCurrentBitrateKbps();

  // Two rounds of sustained loss: the second reaches the >= 2 loss-event
  // downshift path that installs the 8000 kbps stability ceiling.
  RtcpFeedback lossy;
  lossy.fraction_lost = 0.08;
  lossy.has_report_block = true;
  lossy.rtt_ms = 15.0;
  lossy.has_rtt = true;
  StreamStats updated;
  for (int i = 0; i < 4; ++i) {
    ctrl.OnFeedback(lossy);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    ctrl.CheckAdaptation(updated);
  }
  const uint32_t after_congestion = ctrl.GetCurrentBitrateKbps();
  ASSERT_LT(after_congestion, full_target) << "lossy feedback must reduce the bitrate";

  // Now the link is clean for good. Long enough to clear both the ramp
  // hysteresis (8) and the ceiling (10) and drive several ramp steps.
  RtcpFeedback clean;
  clean.fraction_lost = 0.0;
  clean.has_report_block = true;
  clean.rtt_ms = 15.0;
  clean.has_rtt = true;
  clean.jitter = 2;
  for (int i = 0; i < 200; ++i) {
    ctrl.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(12));
    ctrl.CheckAdaptation(updated);
  }

  EXPECT_EQ(ctrl.GetCurrentBitrateKbps(), full_target)
      << "bitrate must recover all the way to its target once the link is clean";
}

TEST(AdaptiveTest, UpshiftSkipsIntermediateHigherFpsRung) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 30;
  initial.bitrate_kbps = 5000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 4);  // 1080p30

  // Downshift twice past rung 5 (720p60) to rung 6 (720p30).
  RtcpFeedback lossy;
  lossy.fraction_lost = 0.20;
  lossy.has_report_block = true;
  for (uint16_t i = 0; i < 60; ++i) {
    lossy.nacks.push_back(PacketNack{10, i});
  }
  StreamStats updated;
  for (int i = 0; i < 2; ++i) {
    adaptive.ResetEvalTimeForTest();
    adaptive.OnFeedback(lossy);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  }
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 6);  // 720p30

  // Recover on clean feedback; rung 5 has fps=60 > initial 30, so upshift must
  // skip rung 5 and return to rung 4 (1080p30).
  RtcpFeedback clean;
  clean.fraction_lost = 0.0;
  clean.has_report_block = true;
  clean.rtt_ms = 10.0;
  clean.has_rtt = true;
  clean.jitter = 2;
  for (int i = 0; i < 60; ++i) {
    adaptive.ResetEvalTimeForTest();
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
  }
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), 4);
  EXPECT_EQ(adaptive.GetCurrentResolution().width, 1920);
  EXPECT_EQ(adaptive.GetCurrentFramerate(), 30);
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 5000u);
}

TEST(AdaptiveTest, UpshiftPreservesCustomTargetBitrateAboveRungDefault) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 12000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kHigh);
  adaptive.SetEvaluationIntervalMsForTest(10);
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 3);  // 1080p60 (8000 nominal)

  RtcpFeedback lossy;
  lossy.fraction_lost = 0.20;
  lossy.has_report_block = true;
  StreamStats updated;
  adaptive.OnFeedback(lossy);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 4);

  RtcpFeedback clean;
  clean.fraction_lost = 0.0;
  clean.has_report_block = true;
  clean.rtt_ms = 10.0;
  clean.has_rtt = true;
  clean.jitter = 2;
  for (int i = 0; i < 60; ++i) {
    adaptive.ResetEvalTimeForTest();
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    adaptive.CheckAdaptation(updated);
  }
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), 3);
  EXPECT_EQ(adaptive.GetCurrentBitrateKbps(), 12000u);
}

TEST(AdaptiveTest, InitializeHandlesZeroDimensionsAndZeroBitrateSafely) {
  AdaptiveController adaptive;
  StreamStats zero_stats;
  zero_stats.current_resolution = {0, 0};
  zero_stats.current_framerate = 0;
  zero_stats.bitrate_kbps = 0;
  adaptive.Initialize(zero_stats, QualityPreset::kBalanced);
  EXPECT_GT(adaptive.GetCurrentResolution().width, 0);
  EXPECT_GT(adaptive.GetCurrentResolution().height, 0);
  EXPECT_GT(adaptive.GetCurrentFramerate(), 0);
  EXPECT_GT(adaptive.GetCurrentBitrateKbps(), 0u);
}
// A machine that cannot encode the current rung in its frame budget must lose
// resolution, not frames. Three sustained overrun windows move 1080p60 to
// 720p60 rather than to the ladder's next rung (1080p30), which would halve the
// cadence. A single busy window is noise and is covered by the spike test.
TEST(AdaptiveTest, EncodePressureKeepsFramerateAndDropsResolution) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 3);
  adaptive.SetEvaluationIntervalMsForTest(10);
  adaptive.ResetEvalTimeForTest();

  adaptive.ReportEncodeUtilization(1.15, 0.0);
  adaptive.ReportEncodeUtilization(1.16, 0.0);
  adaptive.ReportEncodeUtilization(1.14, 0.0);

  StreamStats updated;
  ASSERT_TRUE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(updated.current_framerate, 60);
  EXPECT_EQ(updated.current_resolution.width, 1280);
  EXPECT_EQ(updated.current_resolution.height, 720);
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), 5);
}

// One busy window is noise (a keyframe, a scheduler hiccup). It must not move
// the ladder.
TEST(AdaptiveTest, ASingleEncodeSpikeDoesNotDownshift) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);
  adaptive.ResetEvalTimeForTest();

  adaptive.ReportEncodeUtilization(0.95, 0.0);

  StreamStats updated;
  EXPECT_FALSE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), 3);
}

// A clean local pipeline never triggers the local path; without RTCP feedback
// there is nothing else to adapt on.
TEST(AdaptiveTest, ComfortableEncodeDoesNotDownshift) {
  AdaptiveController adaptive;

  StreamStats initial;
  initial.current_resolution = {1920, 1080};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 8000;
  initial.target_delay_ms = 200;

  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);
  adaptive.ResetEvalTimeForTest();

  adaptive.ReportEncodeUtilization(0.4, 0.0);
  adaptive.ReportEncodeUtilization(0.5, 0.0);

  StreamStats updated;
  EXPECT_FALSE(adaptive.CheckAdaptation(updated));
  EXPECT_EQ(adaptive.GetCurrentLadderIndex(), 3);
}

// The congestion ceiling must hold for a full kStabilityCapCleanTicks every time
// it is installed, not just the first time. The clean-tick counter used to be
// left at 10 after the first ceiling lifted, so the next congestion event's
// ceiling was dropped on its very first clean tick: the ramp below then reached
// 10600 kbps on a link that had just lost 8% of its packets.
TEST(AdaptiveTest, SecondCongestionCeilingHoldsForItsFullCleanWindow) {
  AdaptiveController adaptive;
  StreamStats initial;
  initial.current_resolution = {1280, 720};
  initial.current_framerate = 60;
  initial.bitrate_kbps = 20000;
  initial.target_delay_ms = 200;
  adaptive.Initialize(initial, QualityPreset::kAuto);
  adaptive.SetEvaluationIntervalMsForTest(10);
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 5);  // 720p60, the session's ceiling

  RtcpFeedback lossy;
  lossy.fraction_lost = 0.08;
  lossy.has_report_block = true;
  lossy.rtt_ms = 15.0;
  lossy.has_rtt = true;
  RtcpFeedback clean;
  clean.fraction_lost = 0.0;
  clean.has_report_block = true;
  clean.rtt_ms = 15.0;
  clean.has_rtt = true;
  clean.jitter = 2;

  StreamStats updated;
  const auto tick = [&](const RtcpFeedback& fb) {
    adaptive.OnFeedback(fb);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    adaptive.CheckAdaptation(updated);
  };
  const auto clean_tick = [&]() {
    adaptive.OnFeedback(clean);
    std::this_thread::sleep_for(std::chrono::milliseconds(12));
    adaptive.CheckAdaptation(updated);
  };

  // First congestion: two loss events downshift one rung and install the ceiling.
  tick(lossy);
  tick(lossy);
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 6);
  // Ten clean ticks lift it, which is exactly what leaves the counter at its limit.
  for (int i = 0; i < 10; ++i)
    clean_tick();
  ASSERT_LE(adaptive.GetCurrentBitrateKbps(), 8000u);

  // Second congestion: the ceiling is installed again, from an exhausted counter.
  tick(lossy);
  tick(lossy);
  ASSERT_EQ(adaptive.GetCurrentLadderIndex(), 7);

  // The ramp fires on the 8th clean tick and reaches 10600 kbps if the ceiling
  // has already lifted; it must still be capped at 8000.
  for (int i = 1; i <= 9; ++i) {
    clean_tick();
    EXPECT_LE(adaptive.GetCurrentBitrateKbps(), 8000u)
        << "clean tick " << i << " lifted the re-installed ceiling early";
  }
  // ...and it must not be stuck either: after its clean window the bitrate is
  // allowed past it again.
  for (int i = 0; i < 15; ++i)
    clean_tick();
  EXPECT_GT(adaptive.GetCurrentBitrateKbps(), 8000u)
      << "ceiling never lifted after its clean window";
}
