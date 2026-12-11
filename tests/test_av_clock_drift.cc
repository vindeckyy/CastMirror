#include <gtest/gtest.h>

#include "castcore/audio_rate_tracker.h"
#include "castcore/frame_pacer.h"
#include "castcore/media_timeline.h"
#include "castcore/win_time.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <vector>

namespace {

using castcore::CapturedVideoFrame;
using castcore::FramePacer;
using castcore::MediaTimeline;

using Clock = std::chrono::steady_clock;
using ms = std::chrono::milliseconds;
using us = std::chrono::microseconds;

constexpr int64_t kHours = 2;
constexpr int64_t kCheckpointUs = 600000000;  // 10 minutes

int64_t Us(Clock::time_point tp) {
  return std::chrono::duration_cast<us>(tp.time_since_epoch()).count();
}

CapturedVideoFrame MakeFrame(Clock::time_point ts) {
  CapturedVideoFrame frame;
  frame.width = 4;
  frame.height = 2;
  frame.stride = 16;
  frame.timestamp = ts;
  frame.data.assign(32, 0x42);
  return frame;
}

// The audio capture loop's fixed-step emission policy, driven by a synthetic
// jittery clock. It uses the production MediaTimeline decisions, not a copy.
std::vector<int64_t> AudioTimestampsAtCheckpoints(Clock::time_point base) {
  MediaTimeline timeline;
  timeline.Reset(base, us(10000));

  std::vector<int64_t> samples;
  int64_t next_checkpoint = Us(base) + kCheckpointUs;
  auto now = base;
  const int64_t frames = kHours * 360000;
  int64_t last = Us(base);
  for (int64_t i = 0; i < frames; ++i) {
    const int64_t jitter = (i % 3 == 0) ? 9700 : ((i % 3 == 1) ? 10300 : 10000);
    if (i == frames / 2) now += ms(2000);  // suspend / dead stream
    now += us(jitter);

    const int64_t emit = timeline.FramesToEmit(now, 5);
    for (int64_t k = 0; k < emit; ++k)
      last = Us(timeline.Next());

    if (timeline.NeedsReanchor(now, 50)) {
      timeline.Reset(now - ms(10), us(10000));
    }
    while (Us(now) >= next_checkpoint) {
      samples.push_back(last);
      next_checkpoint += kCheckpointUs;
    }
  }
  return samples;
}

// The X11 capture loop's paced video timeline, driven by the same synthetic
// clock shape. Source timestamps are the post-read instants; idle re-sends use
// the pacer's elapsed-time step.
std::vector<int64_t> VideoTimestampsAtCheckpoints(Clock::time_point base) {
  FramePacer pacer;
  pacer.Reset(base);
  pacer.SetTargetFps(60);

  std::vector<int64_t> samples;
  int64_t next_checkpoint = Us(base) + kCheckpointUs;
  auto now = base;
  const int64_t frames = kHours * 216000;
  int64_t last = Us(base);
  for (int64_t i = 0; i < frames; ++i) {
    const int64_t jitter = (i % 3 == 0) ? 16600 : 16700;
    if (i == frames / 2) now += ms(2000);  // same suspend as the audio loop
    now += us(jitter);

    pacer.Submit(MakeFrame(now), 0, 0);
    const auto decision = pacer.Tick(now);
    if (decision.emit && decision.frame != nullptr) last = Us(decision.frame->timestamp);

    while (Us(now) >= next_checkpoint) {
      samples.push_back(last);
      next_checkpoint += kCheckpointUs;
    }
  }
  return samples;
}

}  // namespace

// Two hours of synthetic jitter and a 2-second suspend. Both streams derive
// from one clock; if either timestamp path ratcheted, the A/V epoch difference
// at the 10-minute checkpoints would grow instead of staying bounded.
TEST(AvClockDriftTest, LongRunSkewStaysBoundedWithJitterAndSuspend) {
  const auto base = Clock::time_point{} + ms(1000);
  const auto audio = AudioTimestampsAtCheckpoints(base);
  const auto video = VideoTimestampsAtCheckpoints(base);

  ASSERT_EQ(audio.size(), 12u);
  ASSERT_EQ(video.size(), 12u);

  // The 2-second suspend causes at most one bounded re-anchor offset. Drift
  // would keep growing checkpoint after checkpoint, so check both the absolute
  // bound and the flatness of the second half of the run.
  int64_t first_skew = 0;
  int64_t min_skew = INT64_MAX;
  int64_t max_skew = INT64_MIN;
  for (size_t i = 0; i < audio.size(); ++i) {
    const int64_t skew = audio[i] - video[i];
    if (i == 0) first_skew = skew;
    min_skew = std::min(min_skew, skew);
    max_skew = std::max(max_skew, skew);
    EXPECT_LE(skew - first_skew, 15000) << "skew grew at checkpoint " << i + 1;
    EXPECT_GE(skew - first_skew, -15000) << "skew shrank at checkpoint " << i + 1;
  }
  EXPECT_LE(max_skew - min_skew, 15000);

  int64_t late_min = INT64_MAX;
  int64_t late_max = INT64_MIN;
  for (size_t i = audio.size() / 2; i < audio.size(); ++i) {
    const int64_t skew = audio[i] - video[i];
    late_min = std::min(late_min, skew);
    late_max = std::max(late_max, skew);
  }
  EXPECT_LE(late_max - late_min, 1000) << "skew kept drifting after the suspend";

  // Each 10-minute interval must carry exactly the negotiated tick count.
  // The one interval containing the 2-second suspend is skipped: both streams
  // jump there by design, and the checks above already bound that offset.
  for (size_t i = 1; i < audio.size(); ++i) {
    const int64_t audio_dt = audio[i] - audio[i - 1];
    const int64_t video_dt = video[i] - video[i - 1];
    if (audio_dt > 601000000 || video_dt > 601000000) continue;
    EXPECT_NEAR(audio_dt * 48000 / 1000000, 28800000, 1000)
        << "audio RTP rate wrong in interval " << i + 1;
    EXPECT_NEAR(video_dt * 90 / 1000, 54000000, 1000)
        << "video RTP rate wrong in interval " << i + 1;
  }
}

// Two hours of 10 ms frames produced by a sound card 100 ppm fast, run through
// the production rate tracker and the exact step conversion the PulseAudio
// capture uses. Without the servo the nominal step accumulates a 720 ms lag;
// with it the queued-frame depth stays flat and every emitted timestamp stays
// within a couple of milliseconds of the frame's real content instant.
TEST(AudioClockServoTest, FastCardStaysLockedForTwoHours) {
  constexpr double kPpm = 100.0;
  constexpr int64_t kNominalStepNs = 10000000;
  constexpr int64_t kFrames = 720000;  // 2 hours of nominal 10 ms frames
  const double frame_us = 10000.0 / (1.0 + kPpm * 1e-6);
  const auto base = Clock::time_point{} + ms(1000);

  MediaTimeline timeline;
  castcore::AudioRateTracker tracker;
  std::deque<int64_t> pending_us;
  int64_t emitted = 0;
  int64_t dropped = 0;
  int64_t max_abs_error_us = 0;

  for (int64_t k = 0; k < kFrames; ++k) {
    const int64_t content_us = std::llround(static_cast<double>(k) * frame_us);
    pending_us.push_back(content_us);

    // The capture loop sees one 480-frame buffer every 10 ms; the rate fit is
    // sampled at 20 Hz, exactly as AddSample subsamples it.
    if (k % 5 == 0) {
      tracker.AddSample(base + us(content_us), (k + 1) * 1920);
    }
    if (k % 100 == 0) {
      double ppm = 0.0;
      if (tracker.EstimatePpm(base + us(content_us), 192000, &ppm)) {
        ppm = std::clamp(ppm, -2000.0, 2000.0);
        timeline.SetStepNanoseconds(castcore::TimelineStepNsForClockPpm(kNominalStepNs, ppm));
      }
    }
    if (k == 0) {
      timeline.Reset(base, us(10000));
    }

    const auto now = base + us(content_us);
    const int64_t emit = timeline.FramesToEmit(now, 5);
    for (int64_t i = 0; i < emit; ++i) {
      const auto stamp = timeline.Next();
      if (!pending_us.empty()) {
        const int64_t error_us =
            std::chrono::duration_cast<us>(stamp - base).count() - pending_us.front();
        // Skip the first few frames while the first window is still filling.
        if (k > 500) {
          max_abs_error_us = std::max<int64_t>(max_abs_error_us, std::llabs(error_us));
        }
        pending_us.pop_front();
        ++emitted;
      }
    }

    if (pending_us.size() > 12) {
      const size_t excess = pending_us.size() - 12;
      pending_us.erase(pending_us.begin(),
                       pending_us.begin() + static_cast<std::ptrdiff_t>(excess));
      dropped += static_cast<int64_t>(excess);
    }
  }

  EXPECT_GT(emitted, kFrames - 10);
  EXPECT_EQ(dropped, 0) << "the corrected timeline must not let a backlog build";
  EXPECT_LT(max_abs_error_us, 5000)
      << "audio content instants drifted " << max_abs_error_us << " us from the timeline";
}

TEST(AvClockDriftTest, WinTimeQpcAnd100nsHaveZeroSkewAcrossFrequencies) {
  constexpr int64_t kOneHourSeconds = 3600;
  constexpr int64_t kPriorUptimeSeconds = 36000;
  constexpr int64_t kFrequenciesHz[] = {24000000LL, 3579545LL, 10000000LL};

  for (int64_t qpc_freq : kFrequenciesHz) {
    // Exact 1-hour uptime interval must yield 0 ns skew between raw QPC ticks
    // (DXGI LastPresentTime) and 100-ns QPC position (WASAPI pu64QPCPosition).
    const int64_t ticks_1hr = kOneHourSeconds * qpc_freq;
    const int64_t qpc_100ns_1hr = kOneHourSeconds * 10000000LL;
    const int64_t ticks_ns = castcore::QpcTicksDeltaToNs(ticks_1hr, qpc_freq);
    const int64_t unit100ns_ns = castcore::Qpc100nsDeltaToNs(qpc_100ns_1hr);
    EXPECT_EQ(ticks_ns, 3600000000000LL) << "freq=" << qpc_freq;
    EXPECT_EQ(unit100ns_ns, 3600000000000LL) << "freq=" << qpc_freq;
    EXPECT_EQ(ticks_ns - unit100ns_ns, 0LL) << "non-zero 1-hr skew at freq=" << qpc_freq;

    // Non-zero session origin after 10 hours of prior OS uptime + fractional tick:
    // stepping across 1 hour in 600 s + 16.666 ms increments keeps < 1 us skew.
    const int64_t origin_ticks = kPriorUptimeSeconds * qpc_freq + (qpc_freq / 7);
    const int64_t origin_100ns = castcore::ScaleQpcTicks(origin_ticks, qpc_freq, 10000000LL);
    for (int step = 0; step <= 6; ++step) {
      const int64_t elapsed_us = static_cast<int64_t>(step) * 600000000LL + 16666LL;
      const int64_t cur_ticks =
          origin_ticks + castcore::ScaleQpcTicks(elapsed_us, 1000000LL, qpc_freq);
      const int64_t cur_100ns = origin_100ns + elapsed_us * 10LL;
      const int64_t dxgi_ns = castcore::QpcTicksDeltaToNs(cur_ticks - origin_ticks, qpc_freq);
      const int64_t wasapi_ns = castcore::Qpc100nsDeltaToNs(cur_100ns - origin_100ns);
      EXPECT_LT(std::llabs(dxgi_ns - wasapi_ns), 1000LL)
          << "skew exceeded 1 us at freq=" << qpc_freq << " step=" << step;
    }

    // Negative deltas stay symmetric and accurate.
    EXPECT_EQ(castcore::QpcTicksDeltaToNs(-qpc_freq, qpc_freq), -1000000000LL);
    EXPECT_EQ(castcore::Qpc100nsDeltaToNs(-10000000LL), -1000000000LL);
  }

  // Degenerate frequencies and extreme bounds clamp safely without overflow.
  EXPECT_EQ(castcore::QpcTicksDeltaToNs(1000, 0), 0LL);
  EXPECT_EQ(castcore::QpcTicksDeltaToNs(1000, -1), 0LL);
  EXPECT_GT(castcore::Qpc100nsDeltaToNs(std::numeric_limits<int64_t>::max()), 0LL);
  EXPECT_LT(castcore::Qpc100nsDeltaToNs(std::numeric_limits<int64_t>::min()), 0LL);
}
