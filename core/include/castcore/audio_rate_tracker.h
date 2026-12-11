#ifndef CASTCORE_AUDIO_RATE_TRACKER_H_
#define CASTCORE_AUDIO_RATE_TRACKER_H_

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>

namespace castcore {

// Converts a measured capture-clock offset into the timeline step that follows
// it: a 100 ppm-fast card produces its frames in 0.9999 of the nominal interval.
inline int64_t TimelineStepNsForClockPpm(int64_t nominal_step_ns, double ppm) {
  if (nominal_step_ns <= 0) return nominal_step_ns;
  const double adjusted =
      static_cast<double>(nominal_step_ns) / (1.0 + ppm * 1e-6);
  return static_cast<int64_t>(std::llround(adjusted));
}

// Estimates the true rate of a captured audio clock against steady_clock by
// fitting the cumulative number of captured units to the wall-clock time they
// arrived. A 48 kHz nominal rate is only nominal: the sound card's crystal can
// be hundreds of ppm off, and the audio timeline must follow the card rather
// than the nominal rate or the receiver's sound drifts against the picture.
//
// The caller feeds cumulative counts (bytes of S16 stereo are exact, unlike a
// frame count that floors a partial frame). The estimator needs a few seconds
// of samples and goes stale when the capture source stops delivering, so the
// caller can safely keep its last known correction.
class AudioRateTracker {
 public:
  using Clock = std::chrono::steady_clock;

  void Reset() {
    samples_.clear();
    have_seen_ = false;
    last_seen_ns_ = 0;
    last_push_ns_ = 0;
  }

  void AddSample(Clock::time_point now, int64_t cumulative_units) {
    const int64_t now_ns = ToNs(now);
    // A suspend, a device switch or a stalled server shows up as a long gap
    // with no new samples. Keeping the samples from before the gap would fit a
    // slope through time that never produced audio and report a bogus rate.
    if (have_seen_ && now_ns - last_seen_ns_ > kGapNs) {
      samples_.clear();
    }
    last_seen_ns_ = now_ns;
    have_seen_ = true;

    // Compare against the slot's *push* time, not the sample's time: the tail
    // is refreshed on every call so the window endpoint stays current, and
    // measuring spacing from that refreshed time would never reach one slot.
    if (!samples_.empty() && now_ns - last_push_ns_ < kMinSampleSpacingNs) {
      samples_.back().t_ns = now_ns;
      samples_.back().units = cumulative_units;
      return;
    }
    last_push_ns_ = now_ns;
    samples_.push_back({now_ns, cumulative_units});
    while (samples_.size() > kMaxSamples) {
      samples_.pop_front();
    }
  }

  // Returns false until there is a long enough, recent window to fit. On
  // success |out_ppm| is (measured rate / nominal rate - 1) * 1e6. A window
  // containing a delivery stall is discarded: the bytes still arrive later, but
  // their arrival times no longer describe when they were produced, and a fit
  // through the stall would report a rate that is wrong by the stall fraction.
  bool EstimatePpm(Clock::time_point now, int64_t nominal_units_per_second,
                   double* out_ppm) {
    if (!out_ppm || nominal_units_per_second <= 0) return false;
    if (samples_.size() < kMinSamples) return false;
    if (!have_seen_ || ToNs(now) - last_seen_ns_ > kStaleNs) return false;

    const int64_t span_ns = samples_.back().t_ns - samples_.front().t_ns;
    if (span_ns < kMinSpanNs) return false;
    for (size_t i = 1; i < samples_.size(); ++i) {
      if (samples_[i].t_ns - samples_[i - 1].t_ns > kMaxSampleGapNs) {
        samples_.clear();
        return false;
      }
    }

    // Least squares over the window, with time relative to the first sample so
    // the sums stay well inside double precision.
    const double n = static_cast<double>(samples_.size());
    const double t0 = static_cast<double>(samples_.front().t_ns);
    double mean_t = 0.0;
    double mean_units = 0.0;
    for (const auto& s : samples_) {
      mean_t += static_cast<double>(s.t_ns) - t0;
      mean_units += static_cast<double>(s.units);
    }
    mean_t /= n;
    mean_units /= n;

    double sxx = 0.0;
    double sxy = 0.0;
    for (const auto& s : samples_) {
      const double dt = (static_cast<double>(s.t_ns) - t0) - mean_t;
      const double du = static_cast<double>(s.units) - mean_units;
      sxx += dt * dt;
      sxy += dt * du;
    }
    if (sxx <= 0.0) return false;

    const double units_per_ns = sxy / sxx;
    if (!(units_per_ns > 0.0)) return false;
    const double measured_rate = units_per_ns * 1e9;
    *out_ppm = (measured_rate / static_cast<double>(nominal_units_per_second) - 1.0) * 1e6;
    return true;
  }

  size_t SampleCount() const { return samples_.size(); }

 private:
  struct Sample {
    int64_t t_ns;
    int64_t units;
  };

  static constexpr int64_t kMinSampleSpacingNs = 50000000;  // 20 Hz window
  static constexpr int64_t kMinSpanNs = 3000000000;         // 3 s to fit
  static constexpr int64_t kGapNs = 1000000000;             // 1 s gap resets
  static constexpr int64_t kStaleNs = 500000000;            // 0.5 s without data
  // Three push slots. The fit is cumulative units against arrival time, so a
  // delivery stall of duration D biases the slope by ~1.5*D/span: at 250 ms
  // even a short window reported a rate thousands of ppm off, far past the
  // caller's clamp, and the caller then applied that error for the rest of the
  // window. A tighter threshold is the only way to bound D without depending on
  // the span, because the window's own slot spacing (50 ms, or 100 ms where the
  // tail refresh swallows a slot) already fills a fraction of a short window.
  static constexpr int64_t kMaxSampleGapNs = 150000000;     // 0.15 s stall
  static constexpr size_t kMaxSamples = 512;                // 25.6 s at 20 Hz
  static constexpr size_t kMinSamples = 16;

  static int64_t ToNs(Clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
  }

  std::deque<Sample> samples_;
  bool have_seen_ = false;
  int64_t last_seen_ns_ = 0;
  int64_t last_push_ns_ = 0;
};

}  // namespace castcore

#endif  // CASTCORE_AUDIO_RATE_TRACKER_H_
