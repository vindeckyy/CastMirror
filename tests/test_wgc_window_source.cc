#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include <gtest/gtest.h>

#include "castcore/wgc_window_source.h"
#include "castcore/win_time.h"

#include <chrono>
#include <cmath>
#include <cstdint>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace castcore;
using Clock = std::chrono::steady_clock::time_point;

namespace {

// Ticks on the content-instant timeline. A WGC frame's SystemRelativeTime is a
// Windows::Foundation::TimeSpan - 100-ns ticks since boot - not a raw QPC
// count, so the expectation is stated in that unit rather than as a wall-clock
// read.
Clock FromContentInstant(int64_t ticks_100ns) {
  return SystemRelativeTimeToSteadyClock(ticks_100ns);
}

}  // namespace

// The rule under test: a window frame is stamped with its own content instant,
// and a frame that reports none repeats the previous content's instant rather
// than falling back to the wall clock. The wall clock runs about 20 ms ahead of
// the audio timeline, so a single fallback would skew every frame of the session.

TEST(WgcContentInstantTest, AFrameWithAnInstantUpdatesTheCarriedValue) {
  Clock prev{};
  bool have_prev = false;
  const Clock stamped = ResolveContentInstant(1000, &prev, &have_prev);

  EXPECT_TRUE(have_prev);
  EXPECT_EQ(stamped, FromContentInstant(1000));
  EXPECT_EQ(prev, FromContentInstant(1000));
}

TEST(WgcContentInstantTest, AFrameWithoutAnInstantReusesThePreviousOne) {
  Clock prev{};
  bool have_prev = false;
  ResolveContentInstant(1000, &prev, &have_prev);

  // 0 is what the frame reports when it has no content instant.
  const Clock stamped = ResolveContentInstant(0, &prev, &have_prev);

  EXPECT_EQ(stamped, FromContentInstant(1000))
      << "a frame with no instant repeats the previous content";
  EXPECT_EQ(prev, FromContentInstant(1000)) << "the carried instant must not move";
}

TEST(WgcContentInstantTest, TheFirstFrameWithNoInstantFallsBackToNow) {
  Clock prev{};
  bool have_prev = false;

  const auto before = std::chrono::steady_clock::now();
  const Clock stamped = ResolveContentInstant(0, &prev, &have_prev);
  const auto after = std::chrono::steady_clock::now();

  EXPECT_FALSE(have_prev) << "nothing has been stamped from the source yet";
  EXPECT_GE(stamped, before);
  EXPECT_LE(stamped, after);
}

TEST(WgcContentInstantTest, ANegativeInstantIsTreatedAsAbsent) {
  Clock prev{};
  bool have_prev = false;
  ResolveContentInstant(1000, &prev, &have_prev);

  const Clock stamped = ResolveContentInstant(-1, &prev, &have_prev);

  EXPECT_EQ(stamped, FromContentInstant(1000));
}

// A run of frames that report no instant must not drift: the timeline holds the
// content instant rather than free-running on the wall clock.
TEST(WgcContentInstantTest, RepeatedFramesWithNoInstantDoNotDrift) {
  Clock prev{};
  bool have_prev = false;
  ResolveContentInstant(1000, &prev, &have_prev);

  for (int i = 0; i < 500; ++i) {
    EXPECT_EQ(ResolveContentInstant(0, &prev, &have_prev), FromContentInstant(1000))
        << "frame " << i;
  }
}

#if defined(_WIN32)
TEST(WgcContentInstantTest, CalibratedWgcTimeMatchesQpc100nsTimeline) {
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
  LARGE_INTEGER qpc{};
  ASSERT_TRUE(QueryPerformanceFrequency(&freq));
  ASSERT_GT(freq.QuadPart, 0);
  ASSERT_TRUE(QueryPerformanceCounter(&qpc));

  ULONGLONG uit_100ns = 0;
  bool have_uit = false;
  if (query_uit_precise) {
    query_uit_precise(&uit_100ns);
    have_uit = true;
  } else if (query_uit && query_uit(&uit_100ns) != FALSE) {
    have_uit = true;
  }
  const Clock steady_now = std::chrono::steady_clock::now();

  const int64_t qpc_100ns = ScaleQpcTicks(qpc.QuadPart, freq.QuadPart, 10000000LL);
  const Clock from_ticks = QpcTicksToSteadyClock(static_cast<uint64_t>(qpc.QuadPart));
  const Clock from_100ns = Qpc100nsToSteadyClock(static_cast<uint64_t>(qpc_100ns));

  const int64_t ticks_vs_100ns_us =
      std::chrono::duration_cast<std::chrono::microseconds>(from_ticks - from_100ns).count();
  EXPECT_LE(std::llabs(ticks_vs_100ns_us), 50);

  if (have_uit) {
    const Clock from_wgc = CalibratedWgcTimeToSteadyClock(static_cast<int64_t>(uit_100ns));
    const int64_t wgc_vs_qpc_us =
        std::chrono::duration_cast<std::chrono::microseconds>(from_wgc - from_100ns).count();
    const int64_t wgc_vs_steady_us =
        std::chrono::duration_cast<std::chrono::microseconds>(from_wgc - steady_now).count();
    const int64_t max_skew_us = query_uit_precise ? 5000 : 25000;
    EXPECT_LE(std::llabs(wgc_vs_qpc_us), max_skew_us);
    EXPECT_LE(std::llabs(wgc_vs_steady_us), 25000);

    // Rate consistency across 1 hour (3600 * 10^7 100-ns units): 0 ns drift.
    constexpr int64_t kOneHour100ns = 3600LL * 10000000LL;
    const auto wgc_delta =
        CalibratedWgcTimeToSteadyClock(static_cast<int64_t>(uit_100ns) + kOneHour100ns) - from_wgc;
    const auto qpc_delta =
        Qpc100nsToSteadyClock(static_cast<uint64_t>(qpc_100ns + kOneHour100ns)) - from_100ns;
    EXPECT_EQ(wgc_delta, qpc_delta);
  }
}
#endif