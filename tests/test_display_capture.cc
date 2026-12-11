#include <gtest/gtest.h>
#include "castcore/display_capture.h"
#include "castcore/logger.h"
#include "castcore/types.h"
#include "castcore/gpu_processor.h"

#if defined(__has_include)
#if __has_include(<libdrm/drm_fourcc.h>)
#include <libdrm/drm_fourcc.h>
#elif __has_include(<drm/drm_fourcc.h>)
#include <drm/drm_fourcc.h>
#elif __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#endif
#endif

#ifndef DRM_FORMAT_NV12
#define DRM_FORMAT_NV12 0x3231564e
#endif
#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <vector>
#include <condition_variable>
#include <mutex>
#include <thread>

#if !defined(_WIN32)
extern "C" {
#include <X11/Xlib.h>
}
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace castcore;
using namespace std::chrono_literals;

namespace {

// Waits for the first frame up to `timeout`; returns width/height via out.
class FrameWatcher {
 public:
  castcore::IDisplayCapture::FrameCallback Callback() {
    return [this](const CapturedVideoFrame& f) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!got_) {
        last_ = f;
        got_ = true;
        cv_.notify_all();
      }
    };
  }

  bool WaitFirstFrame(int timeout_ms, CapturedVideoFrame* out) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return got_; })) {
      return false;
    }
    *out = last_;
    return true;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool got_ = false;
  CapturedVideoFrame last_;
};

#if !defined(_WIN32)
bool X11Available() {
  Display* d = XOpenDisplay(nullptr);
  if (!d) return false;
  XCloseDisplay(d);
  return true;
}

int EvenRound(int v) {
  return v & ~1;
}
#endif

}  // namespace

TEST(DisplayCaptureTest, SyntheticEnumerateAndFrame) {
  auto capture = DisplayCaptureFactory::CreateSynthetic(640, 360);
  ASSERT_NE(capture, nullptr);
  EXPECT_EQ(capture->BackendName(), "Synthetic");
  auto displays = capture->EnumerateDisplays();
  ASSERT_EQ(displays.size(), 1u);
  EXPECT_EQ(displays[0].width, 640);
  EXPECT_EQ(displays[0].height, 360);
  EXPECT_TRUE(displays[0].is_primary);

  FrameWatcher watcher;
  capture->SetFrameCallback(watcher.Callback());
  ASSERT_TRUE(capture->Start(0, 10));
  EXPECT_TRUE(capture->IsCapturing());

  CapturedVideoFrame frame;
  EXPECT_TRUE(watcher.WaitFirstFrame(500, &frame));
  EXPECT_EQ(frame.width, 640);
  EXPECT_EQ(frame.height, 360);

  capture->Stop();
  EXPECT_FALSE(capture->IsCapturing());
}

TEST(DisplayCaptureTest, FactoryReturnsNonNull) {
  auto capture = DisplayCaptureFactory::Create();
  ASSERT_NE(capture, nullptr);
}

#if !defined(_WIN32)
TEST(DisplayCaptureTest, X11EnumerateHasGeometry) {
  if (!X11Available()) {
    GTEST_SKIP() << "No X11 display available";
  }
  auto capture = DisplayCaptureFactory::Create();
  auto displays = capture->EnumerateDisplays();
  if (displays.empty()) {
    GTEST_SKIP() << "X server exposes no displays";
  }
  bool any_primary = false;
  for (const auto& d : displays) {
    EXPECT_GT(d.width, 0);
    EXPECT_GT(d.height, 0);
    EXPECT_FALSE(d.name.empty());
    if (d.is_primary) any_primary = true;
  }
  EXPECT_TRUE(any_primary);
}

TEST(DisplayCaptureTest, X11StartHonorsDisplayId) {
  if (!X11Available()) {
    GTEST_SKIP() << "No X11 display available";
  }
  auto capture = DisplayCaptureFactory::Create();
  auto displays = capture->EnumerateDisplays();
  if (displays.empty()) {
    GTEST_SKIP() << "X server exposes no displays";
  }

  // Pick the last enumerated monitor (non-primary when multi-monitor).
  const DisplayInfo& target = displays.back();
  FrameWatcher watcher;
  capture->SetFrameCallback(watcher.Callback());
  ASSERT_TRUE(capture->Start(target.id, 10));

  CapturedVideoFrame frame;
  bool got = watcher.WaitFirstFrame(2000, &frame);
  capture->Stop();

  ASSERT_TRUE(got) << "No frame captured from monitor '" << target.name << "'";
  EXPECT_EQ(frame.width, EvenRound(target.width));
  EXPECT_EQ(frame.height, EvenRound(target.height));
}
#endif

#if defined(_WIN32)
// DXGI only delivers frames when the desktop changes, so the capturer must
// re-send the newest frame on a fixed cadence. Without pacing, an idle desktop
// starves the encoder and trips the session's video-stall detector.
class WgcPacingTest : public ::testing::TestWithParam<int> {};

// Moves a small always-on-top window so the desktop keeps changing for the
// duration of the measurement; without it a static desktop yields no frames.
class DesktopChangeProbe {
 public:
  DesktopChangeProbe() {
    running_ = true;
    thread_ = std::thread([this] {
      WNDCLASSA wc{};
      wc.lpfnWndProc = DefWindowProcA;
      wc.hInstance = GetModuleHandleA(nullptr);
      wc.lpszClassName = "CastMirrorPacingProbe";
      RegisterClassA(&wc);
      HWND hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                                  wc.lpszClassName,
                                  "",
                                  WS_POPUP | WS_VISIBLE,
                                  0,
                                  0,
                                  120,
                                  120,
                                  nullptr,
                                  nullptr,
                                  wc.hInstance,
                                  nullptr);
      if (hwnd == nullptr) return;
      for (int i = 0; running_ && i < 5000; ++i) {
        SetWindowPos(
            hwnd, HWND_TOPMOST, 80 + (i * 13) % 600, 80 + (i * 7) % 400, 120, 120, SWP_NOACTIVATE);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
      }
      DestroyWindow(hwnd);
    });
  }

  ~DesktopChangeProbe() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }

 private:
  std::atomic<bool> running_{false};
  std::thread thread_;
};

// Steady cadence: the requested rate ±25% (the first frame lands up to one
// interval after Start), monotonically advancing timestamps, and no gap beyond
// ~3 nominal intervals — a count-only check would also pass a burst.
void ExpectSteadyCadence(const std::vector<std::chrono::steady_clock::time_point>& stamps,
                         int target_fps, int seconds) {
  const int count = static_cast<int>(stamps.size());
  const int expected = target_fps * seconds;
  EXPECT_GE(count, expected * 3 / 4) << "too few frames: capture is not paced on an idle desktop";
  EXPECT_LE(count, expected * 5 / 4) << "too many frames: pacing is bursting";
  for (size_t i = 1; i < stamps.size(); ++i) {
    EXPECT_GT(stamps[i], stamps[i - 1]) << "frame timestamps must advance monotonically";
  }

  long long max_gap_ms = 0;
  for (size_t i = 1; i < stamps.size(); ++i) {
    max_gap_ms = std::max(
        max_gap_ms,
        std::chrono::duration_cast<std::chrono::milliseconds>(stamps[i] - stamps[i - 1]).count());
  }
  LOG_INFO << "Paced capture @" << target_fps << "fps: " << count << " frames in " << seconds
           << " s (" << (count / static_cast<double>(seconds)) << " fps), max gap " << max_gap_ms
           << " ms";
  EXPECT_LE(max_gap_ms, 3000 / target_fps)
      << "cadence gap too large: capture stalls between frames";
}

struct PacingMeasurement {
  bool started = false;
  std::vector<std::chrono::steady_clock::time_point> stamps;
};

// Runs a capture for `seconds` and collects the emitted frame timestamps.
PacingMeasurement MeasurePacedFrames(IDisplayCapture* capture, int display_id, int target_fps,
                                     int seconds) {
  PacingMeasurement result;
  std::mutex mutex;
  capture->SetFrameCallback([&](const CapturedVideoFrame& f) {
    std::lock_guard<std::mutex> lock(mutex);
    result.stamps.push_back(f.timestamp);
  });
  result.started = capture->Start(display_id, target_fps);
  if (!result.started) return result;
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  capture->Stop();
  std::lock_guard<std::mutex> lock(mutex);
  return result;
}

TEST_P(WgcPacingTest, WgcCapturePacedFrameRate) {
  const int target_fps = GetParam();
  auto capture = DisplayCaptureFactory::Create();
  ASSERT_NE(capture, nullptr);
  // Another test could leave force_x11_capture set; fail loudly rather than
  // silently measuring the synthetic fallback.
  ASSERT_EQ(capture->BackendName(), std::string("windows_desktop_duplication"));

  auto displays = capture->EnumerateDisplays();
  if (displays.empty()) {
    GTEST_SKIP() << "No DXGI outputs available";
  }

  DesktopChangeProbe probe;
  PacingMeasurement measured =
      MeasurePacedFrames(capture.get(), displays.front().id, target_fps, 2);
  if (!measured.started) {
    GTEST_SKIP() << "Desktop duplication unavailable in this session";
  }
  if (measured.stamps.empty()) {
    // A locked or non-interactive desktop never delivers a duplication frame,
    // so pacing cannot be observed. The cadence itself is covered by
    // FramePacerTest.
    GTEST_SKIP() << "Desktop duplication delivered no frames in this session";
  }
  ExpectSteadyCadence(measured.stamps, target_fps, 2);
}

// The user-visible requirement: a desktop that is not changing must still
// stream at the requested rate. Nothing here moves a window, so the only
// frames the capturer can emit are the placeholder seed and re-sends of it.
TEST_P(WgcPacingTest, WgcCapturePacedOnStaticDesktop) {
  const int target_fps = GetParam();
  auto capture = DisplayCaptureFactory::Create();
  ASSERT_NE(capture, nullptr);
  ASSERT_EQ(capture->BackendName(), std::string("windows_desktop_duplication"));

  auto displays = capture->EnumerateDisplays();
  if (displays.empty()) {
    GTEST_SKIP() << "No DXGI outputs available";
  }

  PacingMeasurement measured =
      MeasurePacedFrames(capture.get(), displays.front().id, target_fps, 2);
  if (!measured.started) {
    GTEST_SKIP() << "Desktop duplication unavailable in this session";
  }
  // No zero-frame escape hatch: an idle desktop must still produce the full
  // cadence, which is exactly what the seed frame and re-sends guarantee.
  ExpectSteadyCadence(measured.stamps, target_fps, 2);
}

INSTANTIATE_TEST_SUITE_P(DisplayCaptureTest, WgcPacingTest, ::testing::Values(30, 60));
#endif

TEST(DisplayCaptureTest, DmaBufMetadataHandling) {
  // 1. Verify default values of CapturedVideoFrame
  CapturedVideoFrame default_frame;
  EXPECT_FALSE(default_frame.is_dmabuf);
  EXPECT_EQ(default_frame.dmabuf_fd, -1);
  EXPECT_EQ(default_frame.dmabuf_stride, 0);
  EXPECT_EQ(default_frame.dmabuf_offset_y, 0);
  EXPECT_EQ(default_frame.dmabuf_offset_uv, 0);
  EXPECT_EQ(default_frame.dmabuf_modifier, 0u);
  EXPECT_EQ(default_frame.dmabuf_format, 0u);

  // 2. Populate complete DMA-BUF NV12 metadata
  CapturedVideoFrame dmabuf_frame;
  dmabuf_frame.width = 1920;
  dmabuf_frame.height = 1080;
  dmabuf_frame.is_dmabuf = true;
  dmabuf_frame.dmabuf_fd = 42;
  dmabuf_frame.dmabuf_stride = 1920;
  dmabuf_frame.dmabuf_offset_y = 0;
  dmabuf_frame.dmabuf_offset_uv = 1920 * 1080;
  dmabuf_frame.dmabuf_modifier = DRM_FORMAT_MOD_LINEAR;
  dmabuf_frame.dmabuf_format = DRM_FORMAT_NV12;

  // Verify fields
  EXPECT_TRUE(dmabuf_frame.is_dmabuf);
  EXPECT_EQ(dmabuf_frame.dmabuf_fd, 42);
  EXPECT_EQ(dmabuf_frame.dmabuf_stride, 1920);
  EXPECT_EQ(dmabuf_frame.dmabuf_offset_y, 0);
  EXPECT_EQ(dmabuf_frame.dmabuf_offset_uv, 1920 * 1080);
  EXPECT_EQ(dmabuf_frame.dmabuf_modifier, DRM_FORMAT_MOD_LINEAR);
  EXPECT_EQ(dmabuf_frame.dmabuf_format, DRM_FORMAT_NV12);

  // Validate NV12 layout constraints
  EXPECT_GE(dmabuf_frame.dmabuf_stride, dmabuf_frame.width);
  EXPECT_GE(dmabuf_frame.dmabuf_offset_uv,
            dmabuf_frame.dmabuf_offset_y + dmabuf_frame.dmabuf_stride * dmabuf_frame.height);

  // 3. Cursor plane preservation on DMA-BUF frames
  dmabuf_frame.has_cursor = true;
  dmabuf_frame.cursor_x = 100;
  dmabuf_frame.cursor_y = 200;
  dmabuf_frame.cursor_width = 32;
  dmabuf_frame.cursor_height = 32;
  dmabuf_frame.cursor_stride = 128;
  dmabuf_frame.cursor_data.resize(32 * 128, 0xFF);

  EXPECT_TRUE(dmabuf_frame.has_cursor);
  EXPECT_EQ(dmabuf_frame.cursor_x, 100);
  EXPECT_EQ(dmabuf_frame.cursor_y, 200);
  EXPECT_EQ(dmabuf_frame.cursor_data.size(), 32u * 128u);

  // 4. Test GpuProcessor handling of DMA-BUF frames
  GpuProcessor gpu_proc;
  ASSERT_TRUE(gpu_proc.Initialize(640, 360, 640, 360));

  // 4a. Zero-copy hardware frame: frame.data empty, dmabuf_fd valid
  // ConvertBgraToNv12 should return false so caller uses direct VAAPI hw_frames_ctx import
  CapturedVideoFrame hw_dmabuf;
  hw_dmabuf.width = 640;
  hw_dmabuf.height = 360;
  hw_dmabuf.is_dmabuf = true;
  hw_dmabuf.dmabuf_fd = 50;
  hw_dmabuf.dmabuf_stride = 640;
  hw_dmabuf.dmabuf_format = DRM_FORMAT_NV12;

  std::vector<uint8_t> dst_y(640 * 360);
  std::vector<uint8_t> dst_uv(640 * 180);
  EXPECT_FALSE(gpu_proc.ConvertBgraToNv12(hw_dmabuf, dst_y.data(), 640, dst_uv.data(), 640));

  // 4b. NV12 direct scaling fallback: frame.data contains NV12 CPU staging
  CapturedVideoFrame staged_nv12;
  staged_nv12.width = 640;
  staged_nv12.height = 360;
  staged_nv12.is_dmabuf = true;
  staged_nv12.dmabuf_fd = 50;
  staged_nv12.dmabuf_stride = 640;
  staged_nv12.dmabuf_offset_y = 0;
  staged_nv12.dmabuf_offset_uv = 640 * 360;
  staged_nv12.dmabuf_format = DRM_FORMAT_NV12;
  staged_nv12.data.resize(640 * 360 * 3 / 2, 0x80);

  EXPECT_TRUE(gpu_proc.ConvertBgraToNv12(staged_nv12, dst_y.data(), 640, dst_uv.data(), 640));
}

// --- Window capture tests (Phase C) ---

// Synthetic capturer advertises window support and returns at least one
// window with a non-empty title.
TEST(DisplayCaptureTest, SyntheticEnumerateWindows) {
  auto cap = DisplayCaptureFactory::CreateSynthetic(640, 480);
  ASSERT_TRUE(cap->SupportsWindowCapture());
  auto windows = cap->EnumerateWindows();
  ASSERT_EQ(windows.size(), 1u);
  EXPECT_EQ(windows[0].id, 1);
  EXPECT_FALSE(windows[0].title.empty());
  EXPECT_GT(windows[0].width, 0);
  EXPECT_GT(windows[0].height, 0);
}

// Starting the synthetic capturer with a window source must produce frames
// matching the window geometry and report the window via ActiveSource().
TEST(DisplayCaptureTest, SyntheticWindowStartProducesWindowFrames) {
  auto cap = DisplayCaptureFactory::CreateSynthetic(640, 480);
  auto windows = cap->EnumerateWindows();
  ASSERT_FALSE(windows.empty());

  CaptureSource src{CaptureSourceKind::kWindow, windows[0].id, windows[0].title, 0, 0, 320, 240};
  FrameWatcher watcher;
  cap->SetFrameCallback(watcher.Callback());
  ASSERT_TRUE(cap->Start(src, 10));

  CapturedVideoFrame frame;
  ASSERT_TRUE(watcher.WaitFirstFrame(500, &frame));
  EXPECT_EQ(frame.width, 320);
  EXPECT_EQ(frame.height, 240);
  EXPECT_FALSE(frame.source_lost);

  auto active = cap->ActiveSource();
  EXPECT_EQ(active.kind, CaptureSourceKind::kWindow);
  EXPECT_EQ(active.id, windows[0].id);

  cap->Stop();
}

// The synthetic capturer must not set source_lost during normal window
// capture (only on actual window destruction, which we can't simulate
// here). This guards against false-positive session failures.
TEST(DisplayCaptureTest, SyntheticWindowFrameNotLostDuringCapture) {
  auto cap = DisplayCaptureFactory::CreateSynthetic(640, 480);
  auto windows = cap->EnumerateWindows();
  ASSERT_FALSE(windows.empty());

  CaptureSource src{CaptureSourceKind::kWindow, windows[0].id, windows[0].title};
  FrameWatcher watcher;
  cap->SetFrameCallback(watcher.Callback());
  ASSERT_TRUE(cap->Start(src, 10));

  CapturedVideoFrame frame;
  ASSERT_TRUE(watcher.WaitFirstFrame(500, &frame));
  EXPECT_FALSE(frame.source_lost);

  cap->Stop();
}

// X11 window enumeration: only runs when an X server is available. On
// headless CI this test is skipped.
TEST(DisplayCaptureTest, X11EnumerateWindowsWhenAvailable) {
#if !defined(_WIN32)
  Display* d = XOpenDisplay(nullptr);
  if (!d) {
    GTEST_SKIP() << "No X11 display available";
  }
  XCloseDisplay(d);

  auto cap = DisplayCaptureFactory::Create();
  if (!cap->SupportsWindowCapture()) {
    GTEST_SKIP() << "Default backend does not support window capture";
  }
  // Enumeration should not crash even if there are no suitable windows.
  auto windows = cap->EnumerateWindows();
  // We don't assert non-empty: a minimal Xvfb may have no managed toplevels
  // with WM_STATE. The contract is just that it returns without error.
  for (const auto& w : windows) {
    EXPECT_FALSE(w.title.empty());
    EXPECT_GT(w.width, 0);
    EXPECT_GT(w.height, 0);
  }
#else
  GTEST_SKIP() << "X11 window tests not applicable on Windows";
#endif
}

// Starting the X11 capturer with an invalid window ID must fail cleanly
// (return false) rather than crashing.
TEST(DisplayCaptureTest, X11WindowStartInvalidIdFailsCleanly) {
#if !defined(_WIN32)
  Display* d = XOpenDisplay(nullptr);
  if (!d) {
    GTEST_SKIP() << "No X11 display available";
  }
  XCloseDisplay(d);

  auto cap = DisplayCaptureFactory::Create();
  // Use a window ID that is extremely unlikely to exist.
  CaptureSource src{CaptureSourceKind::kWindow, 0x7fffffff, "Nonexistent"};
  EXPECT_FALSE(cap->Start(src, 10));
  EXPECT_FALSE(cap->IsCapturing());
#else
  GTEST_SKIP() << "X11 window tests not applicable on Windows";
#endif
}

#include "castcore/latency_hud.h"

TEST(DisplayCaptureTest, LatencyHudRendersOntoFrameWhenEnabled) {
  CapturedVideoFrame frame;
  frame.width = 640;
  frame.height = 480;
  frame.stride = 640 * 4;
  frame.data.assign(static_cast<size_t>(frame.stride) * frame.height, 0);

  EXPECT_EQ(frame.data[25 * frame.stride + 25 * 4 + 0], 0);

  LatencyHud::Render(frame);

  uint8_t b = frame.data[25 * frame.stride + 25 * 4 + 0];
  uint8_t a = frame.data[25 * frame.stride + 25 * 4 + 3];
  EXPECT_EQ(a, 255);
  EXPECT_GT(b, 0);
}

TEST(DisplayCaptureTest, LatencyHudIgnoresDmabufAndUndersizedBuffers) {
  CapturedVideoFrame dmabuf;
  dmabuf.width = 640;
  dmabuf.height = 480;
  dmabuf.stride = 640;
  dmabuf.is_dmabuf = true;
  dmabuf.data.assign(640 * 480 * 3 / 2, 0x11);
  LatencyHud::Render(dmabuf);
  EXPECT_EQ(dmabuf.data[25 * dmabuf.stride + 25], 0x11);

  CapturedVideoFrame undersized;
  undersized.width = 640;
  undersized.height = 480;
  undersized.stride = 640 * 4;
  undersized.data.assign(640 * 4, 0x22);
  LatencyHud::Render(undersized);
  EXPECT_EQ(undersized.data[0], 0x22);
}

#if !defined(_WIN32)
// The X11 loop must deliver at the requested cadence on a real display. The
// old wait slept for a truncated millisecond slice and then spun on yield()
// through the remainder; this records what the callback actually sees.
TEST(DisplayCaptureTest, X11PacesFramesAtTheRequestedRate) {
  if (!X11Available()) {
    GTEST_SKIP() << "No X11 display available";
  }
  auto capture = DisplayCaptureFactory::Create();
  ASSERT_NE(capture, nullptr);
  auto displays = capture->EnumerateDisplays();
  if (displays.empty()) {
    GTEST_SKIP() << "No XRandR outputs";
  }

  std::mutex mutex;
  std::vector<int64_t> arrival_us;
  capture->SetFrameCallback([&](const CapturedVideoFrame& frame) {
    (void)frame;
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    std::lock_guard<std::mutex> lock(mutex);
    arrival_us.push_back(now_us);
  });
  if (!capture->Start(displays.front().id, 60)) {
    GTEST_SKIP() << "X11 capture could not start";
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));
  capture->Stop();

  std::vector<int64_t> samples;
  {
    std::lock_guard<std::mutex> lock(mutex);
    samples = arrival_us;
  }
  ASSERT_GE(samples.size(), 100u) << "2 s at 60 fps must emit about 120 frames";
  ASSERT_LE(samples.size(), 145u);

  std::vector<int64_t> intervals;
  intervals.reserve(samples.size());
  for (size_t i = 1; i < samples.size(); ++i) {
    intervals.push_back(samples[i] - samples[i - 1]);
  }
  std::sort(intervals.begin(), intervals.end());
  const int64_t p50 = intervals[intervals.size() / 2];
  const int64_t p90 = intervals[intervals.size() * 9 / 10];
  const int64_t worst = intervals.back();
  EXPECT_GE(p50, 15500) << "the cadence ran fast";
  EXPECT_LE(p50, 17800) << "the cadence ran slow";
  EXPECT_LE(p90, 22000) << "10% of ticks are more than 5 ms late";
  EXPECT_LE(worst, 60000) << "a 60 ms gap is a visible stutter";
}
#endif
