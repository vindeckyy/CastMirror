#ifndef CASTCORE_WIN_TIME_H_
#define CASTCORE_WIN_TIME_H_

#include <chrono>
#include <cstdint>

#if defined(_WIN32)

namespace castcore {

// Converts a raw QPC tick count into the std::chrono::steady_clock timeline.
//
// DXGI's LastPresentTime and WASAPI's IAudioCaptureClient::GetBuffer QPC
// position are raw QPC values; WGC's frame SystemRelativeTime is a 100-ns
// duration instead and goes through SystemRelativeTimeToSteadyClock below.
// steady_clock is QPC-backed on Windows, but its epoch is unspecified, so a
// constant offset is latched on first use. Both capture streams then share one
// timeline and A/V sync is exact.
std::chrono::steady_clock::time_point QpcTicksToSteadyClock(uint64_t qpc_ticks);

// Converts a WGC frame's SystemRelativeTime into the std::chrono::steady_clock
// timeline. SystemRelativeTime is a Windows::Foundation::TimeSpan, i.e. 100-ns
// ticks since boot, not a raw QPC count: dividing it by the performance counter
// frequency stamps every window frame off by 10^7 / QPF.
std::chrono::steady_clock::time_point SystemRelativeTimeToSteadyClock(int64_t ticks_100ns);

}  // namespace castcore

#endif  // _WIN32

#endif  // CASTCORE_WIN_TIME_H_
