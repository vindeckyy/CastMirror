#include "castcore/win_time.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <limits>
#include <mutex>

namespace castcore {

namespace {

std::once_flag g_init_once;
int64_t g_qpc_origin_ticks = 0;
int64_t g_qpc_origin_100ns = 0;
int64_t g_steady_origin_ns = 0;
int64_t g_qpc_freq = 1;
uint64_t g_wgc_origin_100ns = 0;
bool g_has_wgc_origin = false;

int64_t ClampToInt64(uint64_t value) {
  constexpr uint64_t kMaxInt64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  return value <= kMaxInt64 ? static_cast<int64_t>(value) : std::numeric_limits<int64_t>::max();
}

int64_t SteadyNs(std::chrono::steady_clock::time_point tp) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

std::chrono::steady_clock::time_point SteadyFromOriginOffsetNs(int64_t delta_ns) {
  const int64_t max_pos_ns =
      std::numeric_limits<int64_t>::max() - std::max<int64_t>(g_steady_origin_ns, 0);
  const int64_t min_neg_ns =
      std::numeric_limits<int64_t>::min() - std::min<int64_t>(g_steady_origin_ns, 0);
  const int64_t clamped_ns = std::clamp(delta_ns, min_neg_ns, max_pos_ns);
  const int64_t total_ns = g_steady_origin_ns + clamped_ns;

  return std::chrono::steady_clock::time_point(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::nanoseconds(total_ns)));
}

std::chrono::steady_clock::time_point Offset100nsToSteadyClock(int64_t delta_100ns) {
  return SteadyFromOriginOffsetNs(Qpc100nsDeltaToNs(delta_100ns));
}

void InitOnce() {
  using QueryUnbiasedInterruptTimePreciseFn = void(WINAPI*)(PULONGLONG);
  using QueryUnbiasedInterruptTimeFn = BOOL(WINAPI*)(PULONGLONG);

  QueryUnbiasedInterruptTimePreciseFn query_uit_precise = nullptr;
  if (HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll")) {
    query_uit_precise = reinterpret_cast<QueryUnbiasedInterruptTimePreciseFn>(
        GetProcAddress(kernelbase, "QueryUnbiasedInterruptTimePrecise"));
  }
  QueryUnbiasedInterruptTimeFn query_uit = nullptr;
  if (HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll")) {
    query_uit = reinterpret_cast<QueryUnbiasedInterruptTimeFn>(
        GetProcAddress(kernel32, "QueryUnbiasedInterruptTime"));
  }

  LARGE_INTEGER freq{};
  QueryPerformanceFrequency(&freq);
  g_qpc_freq = freq.QuadPart > 0 ? freq.QuadPart : 1;

  bool have_best = false;
  int64_t best_span = std::numeric_limits<int64_t>::max();
  LARGE_INTEGER best_t0{};
  LARGE_INTEGER best_t1{};
  int64_t best_steady_ns = 0;
  ULONGLONG best_uit = 0;
  bool have_best_uit = false;

  for (int i = 0; i < 8; ++i) {
    LARGE_INTEGER t0{};
    LARGE_INTEGER t1{};
    ULONGLONG uit0 = 0;
    ULONGLONG uit1 = 0;
    bool uit_ok = false;

    QueryPerformanceCounter(&t0);
    if (query_uit_precise) {
      query_uit_precise(&uit0);
      uit_ok = true;
    } else if (query_uit) {
      uit_ok = (query_uit(&uit0) != FALSE);
    }
    const auto steady_now = std::chrono::steady_clock::now();
    if (uit_ok) {
      if (query_uit_precise) {
        query_uit_precise(&uit1);
      } else {
        uit_ok = (query_uit(&uit1) != FALSE);
      }
    }
    QueryPerformanceCounter(&t1);

    if (t1.QuadPart >= t0.QuadPart) {
      const int64_t span = t1.QuadPart - t0.QuadPart;
      if (!have_best || span < best_span) {
        have_best = true;
        best_span = span;
        best_t0 = t0;
        best_t1 = t1;
        best_steady_ns = SteadyNs(steady_now);
        if (uit_ok && uit1 >= uit0) {
          best_uit = uit0 + (uit1 - uit0) / 2;
          have_best_uit = true;
        } else {
          have_best_uit = false;
        }
      }
    }
  }

  if (!have_best) {
    QueryPerformanceCounter(&best_t0);
    const auto steady_now = std::chrono::steady_clock::now();
    best_t1 = best_t0;
    best_steady_ns = SteadyNs(steady_now);
  }

  g_qpc_origin_ticks = best_t0.QuadPart + (best_t1.QuadPart - best_t0.QuadPart) / 2;
  g_steady_origin_ns = best_steady_ns;
  g_qpc_origin_100ns = ScaleQpcTicks(g_qpc_origin_ticks, g_qpc_freq, 10000000LL);
  g_wgc_origin_100ns = best_uit;
  g_has_wgc_origin = have_best_uit;
}

}  // namespace

std::chrono::steady_clock::time_point QpcTicksToSteadyClock(uint64_t qpc_ticks) {
  std::call_once(g_init_once, InitOnce);

  const int64_t ticks_signed = ClampToInt64(qpc_ticks);
  const int64_t delta_ticks = ticks_signed - g_qpc_origin_ticks;
  const int64_t delta_ns = QpcTicksDeltaToNs(delta_ticks, g_qpc_freq);
  return SteadyFromOriginOffsetNs(delta_ns);
}

std::chrono::steady_clock::time_point Qpc100nsToSteadyClock(uint64_t qpc_100ns) {
  std::call_once(g_init_once, InitOnce);

  const int64_t qpc_100ns_signed = ClampToInt64(qpc_100ns);
  return Offset100nsToSteadyClock(qpc_100ns_signed - g_qpc_origin_100ns);
}

std::chrono::steady_clock::time_point SystemRelativeTimeToSteadyClock(int64_t ticks_100ns) {
  return std::chrono::steady_clock::time_point(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<int64_t, std::ratio<1, 10000000>>(ticks_100ns)));
}

std::chrono::steady_clock::time_point CalibratedWgcTimeToSteadyClock(int64_t ticks_100ns) {
  std::call_once(g_init_once, InitOnce);
  if (!g_has_wgc_origin) {
    return SystemRelativeTimeToSteadyClock(ticks_100ns);
  }

  const int64_t origin_100ns = ClampToInt64(g_wgc_origin_100ns);
  int64_t delta_100ns = std::numeric_limits<int64_t>::min();
  if (ticks_100ns >= 0 || ticks_100ns > std::numeric_limits<int64_t>::min() + origin_100ns) {
    delta_100ns = ticks_100ns - origin_100ns;
  }
  return Offset100nsToSteadyClock(delta_100ns);
}

}  // namespace castcore

#endif  // _WIN32
