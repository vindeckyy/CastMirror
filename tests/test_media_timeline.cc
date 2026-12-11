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
  const auto elapsed_us =
      std::chrono::duration_cast<us>(timeline.Peek() - t0).count();
  EXPECT_GE(elapsed_us, 99989000);
  EXPECT_LE(elapsed_us, 99991000);
}
