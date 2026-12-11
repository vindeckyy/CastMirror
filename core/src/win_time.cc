#include "castcore/win_time.h"

#if defined(_WIN32)

#include <windows.h>

#include <mutex>

namespace castcore {

namespace {

std::once_flag g_init_once;
int64_t g_qpc_origin_ticks = 0;
int64_t g_steady_origin_ns = 0;
int64_t g_qpc_freq = 1;

void InitOnce() {
  LARGE_INTEGER freq{};
  LARGE_INTEGER now{};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&now);
  g_qpc_freq = freq.QuadPart > 0 ? freq.QuadPart : 1;
  g_qpc_origin_ticks = now.QuadPart;
  g_steady_origin_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
}

}  // namespace

std::chrono::steady_clock::time_point QpcTicksToSteadyClock(uint64_t qpc_ticks) {
  std::call_once(g_init_once, InitOnce);

  const int64_t delta_ticks = static_cast<int64_t>(qpc_ticks) - g_qpc_origin_ticks;
  const int64_t whole_s = delta_ticks / g_qpc_freq;
  const int64_t rem_ticks = delta_ticks % g_qpc_freq;
  const int64_t delta_ns = whole_s * 1000000000LL + (rem_ticks * 1000000000LL) / g_qpc_freq;
  const int64_t total_ns = g_steady_origin_ns + delta_ns;

  return std::chrono::steady_clock::time_point(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::nanoseconds(total_ns)));
}

std::chrono::steady_clock::time_point SystemRelativeTimeToSteadyClock(int64_t ticks_100ns) {
  return std::chrono::steady_clock::time_point(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<int64_t, std::ratio<1, 10000000>>(ticks_100ns)));
}

}  // namespace castcore

#endif  // _WIN32
