#include <gtest/gtest.h>

#include "castcore/media_timeline.h"

#include <chrono>
#include <cmath>

namespace {

using Clock = castcore::MediaTimeline::Clock;
using castcore::MediaTimeline;
using ms = std::chrono::milliseconds;
using us = std::chrono::microseconds;

Clock::time_point T0() {
  return Clock::time_point{} + ms(1000);
}

int64_t SteadyUs(Clock::time_point tp) {
  return std::chrono::duration_cast<us>(tp.time_since_epoch()).count();
}

}  // namespace

TEST(MediaTimelineTest, NextStepsExactlyByFrameDuration) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  for (int k = 0; k < 10000; ++k) {
    EXPECT_EQ(timeline.Next(), t0 + us(10000 * k));
    EXPECT_EQ(timeline.Index(), k + 1);
  }
}

TEST(MediaTimelineTest, DueCountsPassedFrames) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  EXPECT_EQ(timeline.Due(t0 - us(1)), 0);
  EXPECT_EQ(timeline.Due(t0), 1);
  EXPECT_EQ(timeline.Due(t0 + us(9999)), 1);
  EXPECT_EQ(timeline.Due(t0 + us(10000)), 2);
  EXPECT_EQ(timeline.Due(t0 + us(25000)), 3);
}

TEST(MediaTimelineTest, InvalidTimelineIsInertUntilReset) {
  MediaTimeline timeline;
  EXPECT_FALSE(timeline.valid());
  EXPECT_EQ(timeline.Next(), Clock::time_point{});
  EXPECT_EQ(timeline.Peek(), Clock::time_point{});
  EXPECT_EQ(timeline.Due(Clock::now()), 0);
  EXPECT_EQ(timeline.Index(), 0);

  timeline.Next();
  EXPECT_EQ(timeline.Index(), 0);

  const auto t0 = T0();
  timeline.Reset(t0, us(10000));
  timeline.Next();
  timeline.Invalidate();
  EXPECT_EQ(timeline.Index(), 0);
  EXPECT_EQ(timeline.Next(), Clock::time_point{});
}

// The Opus encoder derives RTP time as (timestamp - origin) * 48000 / 1e6.
// A 10 ms step lands exactly on 480 ticks, so an hour cannot accumulate a
// rounding remainder the way a 90 kHz / non-integer frame step could.
TEST(MediaTimelineTest, AudioRtpTicksAreExactForOneHour) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  const auto origin_us = std::chrono::duration_cast<us>(t0.time_since_epoch()).count();
  for (int64_t frame = 0; frame < 360000; ++frame) {
    const auto stamp_us =
        std::chrono::duration_cast<us>(timeline.Next().time_since_epoch()).count();
    const int64_t rtp = (stamp_us - origin_us) * 48000 / 1000000;
    EXPECT_EQ(rtp, frame * 480);
  }
}

// A retuned step must not move the next timestamp: the anchor is rebased so the
// change is a rate change, not a discontinuity the receiver would hear as a
// jump in playout time.
TEST(MediaTimelineTest, RateRetuneKeepsTheNextTimestampAndStaysMonotonic) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  for (int i = 0; i < 100; ++i) {
    timeline.Next();
  }
  const auto next_before = timeline.Peek();
  timeline.SetStepNanoseconds(9999000);  // +100 ppm capture clock
  EXPECT_EQ(timeline.Peek(), next_before);
  EXPECT_EQ(timeline.step_nanoseconds(), 9999000);

  auto previous = timeline.Next();
  EXPECT_EQ(previous, next_before);
  for (int i = 0; i < 1000; ++i) {
    const auto now = timeline.Next();
    EXPECT_GT(now, previous);
    previous = now;
  }
}

// The PulseAudio loop retunes every second and resets the timeline when the
// stream stalls. Neither path may ever emit an equal or backwards timestamp.
TEST(MediaTimelineTest, RepeatedRateChangesNeverStepBackwards) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  const int64_t steps[] = {9999000, 10001000, 9998000, 10002000};
  auto previous = timeline.Next();
  for (int i = 1; i <= 5000; ++i) {
    if (i % 7 == 0) {
      timeline.SetStepNanoseconds(steps[(i / 7) % 4]);
    }
    if (i % 500 == 0) {
      timeline.Reset(previous, us(10000));
    }
    const auto now = timeline.Next();
    EXPECT_GT(now, previous) << "backwards step at frame " << i;
    previous = now;
  }
}

// A fast card produces the same 480 samples in slightly less than 10 ms. The
// timeline must follow the card: 10 000 frames at +100 ppm cover 99.990 s, not
// 100 s, so audio does not accumulate a lag against the steady-clock-stamped
// video.
TEST(MediaTimelineTest, FastCaptureClockShortensTheStep) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));
  const int64_t step_ns = static_cast<int64_t>(std::llround(10000000.0 / 1.0001));
  timeline.SetStepNanoseconds(step_ns);

  timeline.Next();
  for (int i = 0; i < 9999; ++i) {
    timeline.Next();
  }
  const auto elapsed_us = std::chrono::duration_cast<us>(timeline.Peek() - t0).count();
  EXPECT_GE(elapsed_us, 99989000);
  EXPECT_LE(elapsed_us, 99991000);
}

TEST(MediaTimelineTest, ReanchorPreservingRateKeepsStepAndSteadyUsMonotonicity) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  constexpr int64_t kCustomStepNs = 9995300;  // +470 ppm with sub-us remainder
  timeline.SetStepNanoseconds(kCustomStepNs);
  ASSERT_EQ(timeline.step_nanoseconds(), kCustomStepNs);

  Clock::time_point prev{};
  for (int i = 0; i < 40; ++i) {
    const auto p = timeline.Peek();
    const auto n = timeline.Next();
    EXPECT_EQ(p, n);
    if (i > 0) {
      EXPECT_GT(SteadyUs(n), SteadyUs(prev));
    }
    prev = n;
  }

  // Backward re-anchor behind last_output_ns_: step_nanoseconds() must survive,
  // Peek() must match Next(), and SteadyUs must advance by >= 1 us.
  timeline.ReanchorPreservingRate(prev - ms(30));
  EXPECT_TRUE(timeline.valid());
  EXPECT_EQ(timeline.Index(), 0);
  EXPECT_EQ(timeline.step_nanoseconds(), kCustomStepNs);

  const auto peek_after_back = timeline.Peek();
  EXPECT_EQ(SteadyUs(peek_after_back), SteadyUs(prev) + 1);
  const auto next_after_back = timeline.Next();
  EXPECT_EQ(next_after_back, peek_after_back);

  // Sub-microsecond backward re-anchor must still advance SteadyUs by >= 1 us.
  timeline.ReanchorPreservingRate(next_after_back - std::chrono::nanoseconds(100));
  const auto peek_sub_us = timeline.Peek();
  EXPECT_EQ(SteadyUs(peek_sub_us), SteadyUs(next_after_back) + 1);
  EXPECT_EQ(timeline.Next(), peek_sub_us);
  EXPECT_EQ(timeline.step_nanoseconds(), kCustomStepNs);
}

TEST(MediaTimelineTest, PeekMatchesNextAcrossReanchorsAndRateRetunes) {
  const auto t0 = T0();
  MediaTimeline timeline;
  timeline.Reset(t0, us(10000));

  const int64_t steps[] = {9991000, 10004500, 9998250, 10000000};
  int64_t prev_us = SteadyUs(timeline.Next());

  for (int i = 1; i <= 200; ++i) {
    if (i % 15 == 0) {
      timeline.SetStepNanoseconds(steps[(i / 15) % 4]);
    }
    if (i % 40 == 0) {
      // Forward re-anchor jumps ahead while keeping Peek() == Next() and step_ns.
      const int64_t saved_step = timeline.step_nanoseconds();
      const auto forward_anchor = Clock::time_point(us(prev_us + 80000));
      timeline.ReanchorPreservingRate(forward_anchor);
      EXPECT_EQ(timeline.step_nanoseconds(), saved_step);
      EXPECT_EQ(timeline.Peek(), forward_anchor);
    } else if (i % 40 == 20) {
      // Backward re-anchor clamps monotonically to >= prev_us + 1 us.
      const int64_t saved_step = timeline.step_nanoseconds();
      timeline.ReanchorPreservingRate(Clock::time_point(us(prev_us - 15000)));
      EXPECT_EQ(timeline.step_nanoseconds(), saved_step);
    }

    const auto peeked = timeline.Peek();
    const auto emitted = timeline.Next();
    EXPECT_EQ(peeked, emitted) << "Peek/Next mismatch at step " << i;
    const int64_t cur_us = SteadyUs(emitted);
    EXPECT_GT(cur_us, prev_us) << "SteadyUs not strictly monotonic at step " << i;
    prev_us = cur_us;
  }
}
