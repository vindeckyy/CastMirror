#include <gtest/gtest.h>

#include "castcore/audio_rate_tracker.h"

#include <chrono>
#include <cmath>
#include <cstdint>

namespace {

using castcore::AudioRateTracker;
using Clock = AudioRateTracker::Clock;
using ms = std::chrono::milliseconds;
using us = std::chrono::microseconds;

constexpr int64_t kNominalUnitsPerSecond = 192000;  // 48 kHz stereo S16

Clock::time_point T0() {
  return Clock::time_point{} + ms(1000);
}

// Feeds one sample every 50 ms for |seconds| at a clock offset of |ppm| and
// returns the cumulative unit count at the end of the run.
int64_t Feed(AudioRateTracker* tracker, Clock::time_point base, double ppm, int seconds,
             int64_t start_units) {
  const int samples = seconds * 20;
  const double rate = kNominalUnitsPerSecond * (1.0 + ppm * 1e-6);
  for (int i = 0; i <= samples; ++i) {
    const int64_t t_us = static_cast<int64_t>(i) * 50000;
    // Deterministic +/-2 ms arrival wobble, the shape of a server timer that
    // delivers a batch a little early or late.
    const int64_t jitter_us = (i % 5 == 0) ? -2000 : ((i % 7 == 0) ? 2000 : 0);
    tracker->AddSample(base + us(t_us + jitter_us),
                       start_units + static_cast<int64_t>(std::llround(i * 0.05 * rate)));
  }
  return start_units + static_cast<int64_t>(std::llround(samples * 0.05 * rate));
}

}  // namespace

TEST(AudioRateTrackerTest, NeedsAFewSecondsBeforeEstimating) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  Feed(&tracker, base, 0.0, 2, 0);

  double ppm = 0.0;
  EXPECT_FALSE(tracker.EstimatePpm(base + ms(2000), kNominalUnitsPerSecond, &ppm));
}

TEST(AudioRateTrackerTest, RecoversAFastSoundCardClock) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  Feed(&tracker, base, 120.0, 12, 0);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + ms(12000), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, 120.0, 10.0);
}

TEST(AudioRateTrackerTest, RecoversASlowSoundCardClock) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  Feed(&tracker, base, -250.0, 12, 0);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + ms(12000), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, -250.0, 10.0);
}

TEST(AudioRateTrackerTest, GoesStaleWhenDataStops) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  Feed(&tracker, base, 50.0, 8, 0);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + ms(8000), kNominalUnitsPerSecond, &ppm));
  // The sink was corked: the last known correction stays with the caller, but
  // the estimator itself must not present an old window as current.
  EXPECT_FALSE(tracker.EstimatePpm(base + ms(9000), kNominalUnitsPerSecond, &ppm));
}

TEST(AudioRateTrackerTest, LongGapDiscardsTheOldWindow) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  const int64_t units_after_first = Feed(&tracker, base, 100.0, 8, 0);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + ms(8000), kNominalUnitsPerSecond, &ppm));

  // A two-second suspend, then capture resumes on a fresh window. Fitting
  // through the gap would report a wildly slow clock.
  const auto resumed = base + ms(10000);
  int64_t units = Feed(&tracker, resumed, 100.0, 1, units_after_first);
  EXPECT_FALSE(tracker.EstimatePpm(resumed + ms(1000), kNominalUnitsPerSecond, &ppm));

  units = Feed(&tracker, resumed + ms(1000), 100.0, 5, units);
  (void)units;
  ASSERT_TRUE(tracker.EstimatePpm(resumed + ms(6000), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, 100.0, 15.0);
}

TEST(AudioRateTrackerTest, StallContaminatedWindowIsDiscarded) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  const int64_t units_after_first = Feed(&tracker, base, 100.0, 4, 0);

  // A 300 ms delivery stall: the samples still arrive, but their arrival times
  // no longer describe when they were produced. Fitting through it would
  // under-report the rate by the stall fraction.
  const auto resumed = base + ms(4300);
  int64_t units = Feed(&tracker, resumed, 100.0, 4, units_after_first);

  double ppm = 0.0;
  EXPECT_FALSE(tracker.EstimatePpm(resumed + ms(4000), kNominalUnitsPerSecond, &ppm));

  // The contaminated window was dropped; a clean window locks again.
  units = Feed(&tracker, resumed + ms(4400), 100.0, 5, units);
  ASSERT_TRUE(tracker.EstimatePpm(resumed + ms(9400), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, 100.0, 15.0);
}

// The capture loop polls every few milliseconds and refreshes the same window
// slot until one slot interval has passed. That refresh must not stop new
// slots from being pushed: comparing spacing against the refreshed tail time
// left the window at a single sample forever, so no estimate was ever produced.
TEST(AudioRateTrackerTest, HighCallRateStillFillsTheWindow) {
  AudioRateTracker tracker;
  Clock::time_point base = T0();
  const double rate = kNominalUnitsPerSecond * 1.0001;
  for (int i = 0; i <= 1200; ++i) {
    tracker.AddSample(base + std::chrono::milliseconds(i * 10),
                      static_cast<int64_t>(std::llround(i * 0.01 * rate)));
  }
  EXPECT_GE(tracker.SampleCount(), 200u);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + ms(12000), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, 100.0, 10.0);
}

TEST(AudioRateTrackerTest, TwentyMsJitterAtThreeSecondSpanIsUnbiased) {
  AudioRateTracker tracker;
  const Clock::time_point base = T0();
  constexpr double kTruePpm = 100.0;
  const double rate = kNominalUnitsPerSecond * (1.0 + kTruePpm * 1e-6);

  // Symmetric 4-phase +-20 ms callback jitter pattern (zero linear trend
  // correlation over full 4-sample periods) across a 3.1 s window at 10 Hz.
  constexpr int64_t kJitterUs[4] = {20000, -20000, -20000, 20000};
  int64_t last_t_us = 0;
  for (int i = 0; i < 32; ++i) {
    last_t_us = static_cast<int64_t>(i) * 100000 + kJitterUs[i % 4];
    const int64_t units = static_cast<int64_t>(std::llround(i * 0.1 * rate));
    tracker.AddSample(base + us(last_t_us), units);
  }
  ASSERT_EQ(tracker.SampleCount(), 32u);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + us(last_t_us), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, kTruePpm, 5.0);
}

TEST(AudioRateTrackerTest, LargePipeWireQuantumDoesNotWipeHistory) {
  AudioRateTracker tracker;
  const Clock::time_point base = T0();
  constexpr int64_t kQuantumSamples = 8192;
  constexpr int64_t kQuantumBytes = kQuantumSamples * 4;  // 48 kHz stereo S16
  constexpr double kTruePpm = 120.0;
  const double quantum_us =
      (static_cast<double>(kQuantumSamples) * 1e6) / (48000.0 * (1.0 + kTruePpm * 1e-6));

  int64_t last_t_us = 0;
  for (int i = 0; i < 36; ++i) {
    last_t_us = std::llround(static_cast<double>(i) * quantum_us);
    tracker.AddSample(base + us(last_t_us), static_cast<int64_t>(i + 1) * kQuantumBytes);
  }
  EXPECT_EQ(tracker.SampleCount(), 36u);

  double ppm = 0.0;
  ASSERT_TRUE(tracker.EstimatePpm(base + us(last_t_us), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, kTruePpm, 5.0);
}

TEST(AudioRateTrackerTest, SubThresholdXrunTrimmedCleanly) {
  AudioRateTracker tracker;
  const Clock::time_point base = T0();
  constexpr double kTruePpm = 100.0;

  // 4 s clean pre-xrun stream, followed by a 100 ms xrun stall (150 ms delta
  // between samples, which is < 250 ms kMaxSampleGapNs).
  const int64_t units_before = Feed(&tracker, base, kTruePpm, 4, 0);
  const auto after_xrun = base + ms(4150);

  // 2 s post-xrun tail is < 3 s kMinSpanNs: must reject rather than poison.
  const int64_t units_mid = Feed(&tracker, after_xrun, kTruePpm, 2, units_before);
  double ppm = 0.0;
  EXPECT_FALSE(tracker.EstimatePpm(after_xrun + ms(2000), kNominalUnitsPerSecond, &ppm));

  // Extending the post-xrun tail to 5 s allows clean recovery without pre-xrun
  // bias.
  Feed(&tracker, after_xrun + ms(2000), kTruePpm, 3, units_mid);
  ASSERT_TRUE(tracker.EstimatePpm(after_xrun + ms(5000), kNominalUnitsPerSecond, &ppm));
  EXPECT_NEAR(ppm, kTruePpm, 10.0);
}
