#ifndef CASTCORE_MEDIA_TIMELINE_H_
#define CASTCORE_MEDIA_TIMELINE_H_

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>

namespace castcore {

// Produces one timestamp per frame from a single measured anchor and a step.
// Capture jitter, silence insertion and scheduling delays cannot move the
// resulting timeline backwards. The caller owns the clock reads; this class
// never calls now().
//
// The step is retunable at runtime. PulseAudio's 48 kHz stream is clocked by
// the sound card, and a card that is 100 ppm fast produces 480 samples every
// 9.999 ms, not every 10 ms. Retuning the step makes the emitted timestamps
// follow the audio clock instead of the nominal rate, so the receiver's sound
// does not drift against the picture over a long session.
class MediaTimeline {
 public:
  using Clock = std::chrono::steady_clock;

  void Reset(Clock::time_point anchor, std::chrono::microseconds step) {
    anchor_ns_ = ToNs(anchor);
    // Clamp before the multiply so a huge count cannot overflow int64_t, and so
    // a step the class calls a broken reading cannot be installed here either.
    const int64_t requested_ns = step.count() > 0
                                     ? std::min<int64_t>(step.count(), kMaxStepNs / 1000) * 1000
                                     : kDefaultStepNs;
    step_ns_ = std::clamp<int64_t>(requested_ns, kMinStepNs, kMaxStepNs);
    next_index_ = 0;
    // last_output_ns_ survives: a re-anchor may never hand the encoder a stamp
    // at or behind one already emitted, even when the new anchor projects a
    // little into the past. Invalidate() is the explicit way to start a fresh
    // timeline with no such guard.
    valid_ = true;
  }

  // Re-anchors the timeline to |anchor| while keeping the rate-corrected step
  // and last_output_ns_ monotonicity floor intact.
  void ReanchorPreservingRate(Clock::time_point anchor) {
    anchor_ns_ = ToNs(anchor);
    next_index_ = 0;
    valid_ = true;
  }

  // Retunes the step without moving the next timestamp: the anchor is rebased
  // so Peek() returns the same instant it did before the call. A rate change
  // therefore never punches a hole in, or steps back, the emitted timeline.
  void SetStepNanoseconds(int64_t step_ns) {
    const int64_t clamped = std::clamp<int64_t>(step_ns, kMinStepNs, kMaxStepNs);
    if (valid_ && clamped != step_ns_) {
      const int64_t next_ns = anchor_ns_ + next_index_ * step_ns_;
      anchor_ns_ = next_ns - next_index_ * clamped;
    }
    step_ns_ = clamped;
  }

  void Invalidate() {
    anchor_ns_ = 0;
    step_ns_ = kDefaultStepNs;
    next_index_ = 0;
    last_output_ns_ = kNoOutput;
    valid_ = false;
  }

  bool valid() const { return valid_; }

  int64_t step_nanoseconds() const { return step_ns_; }

  int64_t LastOutputNs() const { return last_output_ns_; }

  bool HasOutput() const { return last_output_ns_ != kNoOutput; }

  Clock::time_point Next() {
    if (!valid_) return Clock::time_point{};
    const int64_t ts_ns = ClampedNextNs();
    ++next_index_;
    last_output_ns_ = ts_ns;
    return FromNs(ts_ns);
  }

  Clock::time_point Peek() const {
    if (!valid_) return Clock::time_point{};
    return FromNs(ClampedNextNs());
  }

  int64_t Index() const { return next_index_; }

  // Number of frame slots whose content instant is at or before now. Index 0
  // is due at the anchor; a time before the anchor has nothing due.
  int64_t Due(Clock::time_point now) const {
    if (!valid_) return 0;
    const int64_t delta_ns = ToNs(now) - anchor_ns_;
    if (delta_ns < 0) return 0;
    return delta_ns / step_ns_ + 1;
  }

  // Emission policy shared with the PulseAudio capture loop. Keeping this here
  // lets the long-run drift test exercise the exact production decision.
  int64_t FramesToEmit(Clock::time_point now, int64_t max_catchup) const {
    return std::min<int64_t>(std::max<int64_t>(Due(now) - Index(), 0), max_catchup);
  }

  bool NeedsReanchor(Clock::time_point now, int64_t threshold_frames) const {
    return Due(now) - Index() > threshold_frames;
  }

 private:
  static constexpr int64_t kDefaultStepNs = 10000000;
  // 0.1 ms to 100 ms: a capture clock outside this range is a broken reading,
  // not a crystal tolerance.
  static constexpr int64_t kMinStepNs = 100000;
  static constexpr int64_t kMaxStepNs = 100000000;
  static constexpr int64_t kNoOutput = std::numeric_limits<int64_t>::min();

  int64_t ClampedNextNs() const {
    int64_t ts_ns = anchor_ns_ + next_index_ * step_ns_;
    // A rate change or backward re-anchor must never make consecutive emitted
    // timestamps equal or go backwards, including after microsecond truncation.
    if (last_output_ns_ != kNoOutput && ts_ns <= last_output_ns_) {
      int64_t floor_ns = std::numeric_limits<int64_t>::max();
      if (last_output_ns_ <= floor_ns - 1000) {
        floor_ns = ((last_output_ns_ / 1000) + 1) * 1000;
      }
      ts_ns = std::max(ts_ns, floor_ns);
    }
    return ts_ns;
  }

  static int64_t ToNs(Clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
  }

  static Clock::time_point FromNs(int64_t ns) {
    return Clock::time_point(std::chrono::nanoseconds(ns));
  }

  int64_t anchor_ns_ = 0;
  int64_t step_ns_ = kDefaultStepNs;
  int64_t next_index_ = 0;
  int64_t last_output_ns_ = kNoOutput;
  bool valid_ = false;
};

}  // namespace castcore

#endif  // CASTCORE_MEDIA_TIMELINE_H_
