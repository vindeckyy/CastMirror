#ifndef CASTCORE_WIN_TIME_H_
#define CASTCORE_WIN_TIME_H_

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>

namespace castcore {

// Overflow-safe integer tick scaling from |freq| Hz to |target_hz| Hz.
// Portable pure math used by QpcTicksToSteadyClock and cross-platform tests.
inline int64_t ScaleQpcTicks(int64_t ticks, int64_t freq, int64_t target_hz) {
  if (freq <= 0 || target_hz <= 0) return 0;
  const int64_t whole_s = ticks / freq;
  const int64_t rem = ticks % freq;
  const int64_t max_whole_s = (std::numeric_limits<int64_t>::max)() / target_hz - 1;
  const int64_t min_whole_s = (std::numeric_limits<int64_t>::min)() / target_hz + 1;
  const int64_t clamped_whole_s = std::clamp(whole_s, min_whole_s, max_whole_s);
  int64_t frac = 0;
  if (freq <= (std::numeric_limits<int64_t>::max)() / target_hz) {
    frac = (rem * target_hz) / freq;
  } else {
    frac = static_cast<int64_t>((static_cast<double>(rem) * static_cast<double>(target_hz)) /
                                static_cast<double>(freq));
  }
  return clamped_whole_s * target_hz + frac;
}

// Converts a raw QPC tick delta at |qpc_freq| Hz to nanoseconds.
inline int64_t QpcTicksDeltaToNs(int64_t delta_ticks, int64_t qpc_freq) {
  return ScaleQpcTicks(delta_ticks, qpc_freq, 1000000000LL);
}

// Converts a 100-ns QPC delta (10^7 Hz) to nanoseconds without int64 overflow.
inline int64_t Qpc100nsDeltaToNs(int64_t delta_100ns) {
  constexpr int64_t kMax100ns = (std::numeric_limits<int64_t>::max)() / 100LL;
  constexpr int64_t kMin100ns = (std::numeric_limits<int64_t>::min)() / 100LL;
  const int64_t clamped = std::clamp(delta_100ns, kMin100ns, kMax100ns);
  return clamped * 100LL;
}

}  // namespace castcore

#if defined(_WIN32)

namespace castcore {

// Converts a raw QPC tick count (e.g. DXGI's LastPresentTime) into the
// std::chrono::steady_clock timeline. steady_clock is QPC-backed on MSVC,
// while MinGW/UCRT64 implementations may differ in epoch, so a bracketed
// origin pair is latched once on first use so both capture streams share one
// timeline and A/V sync stays exact.
std::chrono::steady_clock::time_point QpcTicksToSteadyClock(uint64_t qpc_ticks);

// Converts a 100-ns QPC position (e.g. WASAPI's IAudioCaptureClient::GetBuffer
// pu64QPCPosition) into the std::chrono::steady_clock timeline. Unlike raw QPC
// ticks, pu64QPCPosition is always expressed in 100-ns units (10^7 Hz), so
// dividing it by QueryPerformanceFrequency breaks whenever QPF != 10 MHz.
std::chrono::steady_clock::time_point Qpc100nsToSteadyClock(uint64_t qpc_100ns);

// Converts a WGC frame's SystemRelativeTime into the std::chrono::steady_clock
// timeline. SystemRelativeTime is a Windows::Foundation::TimeSpan, i.e. 100-ns
// ticks since boot, not a raw QPC count: dividing it by the performance counter
// frequency stamps every window frame off by 10^7 / QPF.
std::chrono::steady_clock::time_point SystemRelativeTimeToSteadyClock(int64_t ticks_100ns);

// Converts a WGC frame's SystemRelativeTime (unbiased interrupt time in 100-ns
// units) into the calibrated std::chrono::steady_clock timeline using the
// origin sampled alongside QPC and steady_clock in InitOnce. Falls back to
// SystemRelativeTimeToSteadyClock if unbiased interrupt time is unavailable.
std::chrono::steady_clock::time_point CalibratedWgcTimeToSteadyClock(int64_t ticks_100ns);

}  // namespace castcore

#endif  // _WIN32

#endif  // CASTCORE_WIN_TIME_H_
