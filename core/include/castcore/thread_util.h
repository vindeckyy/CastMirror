#ifndef CASTCORE_THREAD_UTIL_H_
#define CASTCORE_THREAD_UTIL_H_

#include "castcore/logger.h"
#include <cerrno>
#include <cstdint>
#include <thread>
#include <chrono>

#if defined(__linux__)
#include <ctime>
#endif

namespace castcore {

// Sleeps to an absolute steady-clock deadline. On Linux steady_clock is
// CLOCK_MONOTONIC, so clock_nanosleep with TIMER_ABSTIME is exact: no relative
// sleep drift, no wakeup rounding, and a system-clock step cannot move it.
// Elsewhere falls back to the standard absolute sleep.
inline void SleepUntilDeadline(std::chrono::steady_clock::time_point deadline) {
#if defined(__linux__)
  const int64_t ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count();
  timespec ts{};
  ts.tv_sec = static_cast<time_t>(ns / 1000000000LL);
  ts.tv_nsec = static_cast<long>(ns % 1000000000LL);
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
  }
#else
  std::this_thread::sleep_until(deadline);
#endif
}

// Join a worker after Stop() has already interrupted it (CV notify, Pulse
// wakeup, UDP shutdown). timeout_ms is a reporting budget only: a join can't
// be abandoned, so the only alternative to an unbounded wait is leaving the
// worker detached while objects it touches are destroyed - which is worse.
// A worker that exceeds the budget is logged loudly instead of silently
// hanging the Stop <= 500 ms contract.
// If called from the worker itself, detach (joining self would throw).
inline void JoinOrDetach(std::thread& t, int timeout_ms, const char* name) {
  if (!t.joinable()) {
    return;
  }
  if (std::this_thread::get_id() == t.get_id()) {
    LOG_ERROR << "Refusing to join " << name << " from itself; detaching";
    t.detach();
    return;
  }
  auto start = std::chrono::steady_clock::now();
  t.join();
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
  if (elapsed_ms > static_cast<long>(timeout_ms)) {
    LOG_WARN << "JoinOrDetach \"" << name << "\" exceeded " << timeout_ms
             << "ms budget: " << elapsed_ms << "ms";
  } else if (elapsed_ms > 100) {
    LOG_INFO << "JoinOrDetach \"" << name << "\" took " << elapsed_ms << "ms";
  }
}

}  // namespace castcore

#endif  // CASTCORE_THREAD_UTIL_H_
