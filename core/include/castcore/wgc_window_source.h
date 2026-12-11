#ifndef CASTCORE_WGC_WINDOW_SOURCE_H_
#define CASTCORE_WGC_WINDOW_SOURCE_H_

#include "castcore/types.h"

#include <chrono>
#include <cstdint>
#include <memory>

#if defined(_WIN32)

#include <windows.h>

namespace castcore {

// The content instant of one captured window frame, given the frame's
// SystemRelativeTime in 100-ns ticks (0 when it reported none).
//
// A frame that reports an instant updates the carried value. A frame that does
// not repeats the window's previous content, so the carried instant is reused:
// the wall clock is NOT an acceptable fallback here, because it runs about 20 ms
// ahead of the audio timeline and would put that lead into every frame of the
// session. Before any instant is known, "now" is the only defensible value.
//
// Kept free of COM and of the capture pool so the rule can be tested directly.
std::chrono::steady_clock::time_point ResolveContentInstant(
    int64_t system_relative_100ns, std::chrono::steady_clock::time_point* prev, bool* have_prev);

// Captures one window through Windows.Graphics.Capture (Windows 10 version 1903+).
// Unlike cropping the desktop image, this delivers the window's own composed
// content: other windows in front of it, or partly off-screen, do not appear in
// the picture. It is a polling source: the capture loop asks for the newest frame
// on its own cadence.
class WgcWindowSource {
 public:
  // Null when the API is unavailable (older Windows) or this window cannot be
  // captured (protected content, elevated process, not a top-level window).
  static std::unique_ptr<WgcWindowSource> Create(HWND hwnd);
  ~WgcWindowSource();

  WgcWindowSource(const WgcWindowSource&) = delete;
  WgcWindowSource& operator=(const WgcWindowSource&) = delete;

  // What one TryGetFrame() call found. The outcomes are not interchangeable:
  // kNoFrame is the normal "the window has not changed" case, where re-sending
  // the last frame is correct, while kFailed means the capture itself is gone
  // (pool or session closed, device removed/reset, texture no longer usable) and
  // will not deliver another frame, so the caller must report the source as lost
  // instead of keeping a frozen picture on screen.
  enum class FrameResult {
    kNoFrame,  // nothing new has arrived
    kFrame,  // `out` holds the newest frame
    kFailed,  // the capture is dead; polling again cannot help
  };

  // The newest frame delivered since the last call, as tightly packed BGRA with an
  // even width and height. Follows the window when it is resized.
  FrameResult TryGetFrame(CapturedVideoFrame* out);

 private:
  struct Impl;
  explicit WgcWindowSource(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace castcore

#endif  // _WIN32
#endif  // CASTCORE_WGC_WINDOW_SOURCE_H_