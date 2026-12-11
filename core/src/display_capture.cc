#include "castcore/display_capture.h"
#include "castcore/frame_pacer.h"
#include "castcore/logger.h"
#include "castcore/config.h"
#include "castcore/latency_hud.h"
#include "castcore/thread_util.h"
#include "castcore/display_capture_wgc.h"
#include <chrono>
#include <cstring>
#include <cmath>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <thread>
#include <unordered_set>

#if !defined(_WIN32)
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xfixes.h>
#if defined(CASTCORE_HAVE_XDAMAGE)
#include <X11/extensions/Xdamage.h>
#endif
#if defined(CASTCORE_HAVE_XCOMPOSITE)
#include <X11/extensions/Xcomposite.h>
#endif
#include <sys/ipc.h>
#include <sys/shm.h>
#endif

namespace castcore {

#if !defined(_WIN32)
namespace {
void EnsureX11Threads() {
  static std::once_flag once;
  std::call_once(once, [] { XInitThreads(); });
}
}  // namespace
#endif

// Synthetic Capturer: produces clean 60fps BGRA frames with smooth animation
class SyntheticDisplayCapture : public IDisplayCapture {
 public:
  SyntheticDisplayCapture(int width = 1920, int height = 1080) : width_(width), height_(height) {}

  std::string BackendName() const override { return "Synthetic"; }

  ~SyntheticDisplayCapture() override { Stop(); }

  bool Start(int display_id, int target_fps) override {
    return Start(
        CaptureSource{CaptureSourceKind::kMonitor, display_id, "Synthetic Primary Display"},
        target_fps);
  }

  bool Start(const CaptureSource& source, int target_fps) override {
    Stop();
    target_fps_.store(target_fps > 0 ? target_fps : 60);
    active_source_ = source;
    if (source.IsWindow() && source.width > 0 && source.height > 0) {
      // The render loop indexes frame_buffer with the window geometry, so clip
      // it to the canvas the frame was allocated from.
      win_w_ = std::min(source.width, width_) & ~1;
      win_h_ = std::min(source.height, height_) & ~1;
    } else {
      // Monitor (or window with no geometry): use the full synthetic frame.
      win_w_ = 0;
      win_h_ = 0;
    }
    running_ = true;
    capture_thread_ = std::thread(&SyntheticDisplayCapture::CaptureLoop, this);
    LOG_INFO << "Started Synthetic Display Capture (" << width_ << "x" << height_ << " @ "
             << target_fps_.load() << "fps)";
    return true;
  }

  void Stop() override {
    running_.store(false);
    // A frame callback runs on the capture thread, so a callback that calls
    // Stop() re-enters this function; joining self would throw. Leave the join
    // to the next Stop() (the destructor always runs one) so a joinable thread
    // object is never left behind for ~std::thread to abort on.
    if (!capture_thread_.joinable()) return;
    if (capture_thread_.get_id() == std::this_thread::get_id()) return;
    capture_thread_.join();
  }

  bool IsCapturing() const override { return running_.load(); }

  void SetTargetFps(int fps) override {
    if (fps > 0) {
      target_fps_.store(fps);
    }
  }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    std::vector<DisplayInfo> list;
    DisplayInfo d;
    d.id = 0;
    d.name = "Synthetic Primary Display";
    d.width = width_;
    d.height = height_;
    d.refresh_rate = 60;
    d.is_primary = true;
    list.push_back(d);
    return list;
  }

  void SetFrameCallback(FrameCallback callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(callback);
  }

  uint64_t GetCaptureSkipped() const override { return 0; }

  // Synthetic window support: used by tests and the GUI fallback path to
  // exercise the window-selector flow without a real X11/portal backend.
  bool SupportsWindowCapture() const override { return true; }

  std::vector<WindowInfo> EnumerateWindows() override {
    std::vector<WindowInfo> list;
    WindowInfo w;
    w.id = 1;
    w.title = "Synthetic Window";
    w.app_class = "Synthetic";
    w.x = 0;
    w.y = 0;
    w.width = width_;
    w.height = height_;
    w.visible = true;
    list.push_back(w);
    return list;
  }

  CaptureSource ActiveSource() const override { return active_source_; }

 private:
  void CaptureLoop() {
    int ball_x = 100, ball_y = 100;
    int dx = 6, dy = 4;
    int ball_size = 80;

    std::vector<uint8_t> frame_buffer(width_ * height_ * 4);

    while (running_.load()) {
      int fps = std::max(target_fps_.load(), 1);
      auto frame_interval = std::chrono::microseconds(1000000 / fps);
      auto start_time = std::chrono::steady_clock::now();

      // Effective output dimensions: window geometry when a window source is
      // active, else the full synthetic frame.
      const int out_w = (win_w_ > 0) ? win_w_ : width_;
      const int out_h = (win_h_ > 0) ? win_h_ : height_;

      // Render test pattern
      // Dark gradient background
      for (int y = 0; y < out_h; ++y) {
        uint8_t bg_val = static_cast<uint8_t>(20 + (y * 40 / out_h));
        uint8_t* row = &frame_buffer[y * width_ * 4];
        for (int x = 0; x < out_w; ++x) {
          row[x * 4 + 0] = bg_val + 10;  // B
          row[x * 4 + 1] = bg_val;  // G
          row[x * 4 + 2] = bg_val;  // R
          row[x * 4 + 3] = 255;  // A
        }
      }

      // Draw bouncing glowing square / ball
      ball_x += dx;
      ball_y += dy;
      if (ball_x <= 20 || ball_x + ball_size >= out_w - 20) dx = -dx;
      if (ball_y <= 20 || ball_y + ball_size >= out_h - 20) dy = -dy;

      for (int by = 0; by < ball_size; ++by) {
        int py = ball_y + by;
        if (py < 0 || py >= out_h) continue;
        uint8_t* row = &frame_buffer[py * width_ * 4];
        for (int bx = 0; bx < ball_size; ++bx) {
          int px = ball_x + bx;
          if (px < 0 || px >= out_w) continue;
          row[px * 4 + 0] = 240;  // B
          row[px * 4 + 1] = 180;  // G
          row[px * 4 + 2] = 40;  // R (Amber/Cyan)
          row[px * 4 + 3] = 255;
        }
      }

      // Draw top header bar
      for (int y = 0; y < 40 && y < out_h; ++y) {
        uint8_t* row = &frame_buffer[y * width_ * 4];
        for (int x = 0; x < out_w; ++x) {
          row[x * 4 + 0] = 60;
          row[x * 4 + 1] = 40;
          row[x * 4 + 2] = 200;
          row[x * 4 + 3] = 255;
        }
      }

      CapturedVideoFrame vf;
      vf.width = out_w;
      vf.height = out_h;
      vf.stride = width_ * 4;
      vf.timestamp = start_time;
      vf.data = frame_buffer;

      if (ConfigStore::Instance().Get().latency_hud_enabled && !vf.data.empty()) {
        LatencyHud::Render(vf);
      }

      FrameCallback cb;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = callback_;
      }
      if (cb) {
        cb(vf);
      }

      auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - start_time);
      if (elapsed < frame_interval) {
        std::this_thread::sleep_for(frame_interval - elapsed);
      }
    }
  }

  int width_ = 1920;
  int height_ = 1080;
  // Effective output dimensions for the active source (window geometry or
  // full frame). Set by Start(CaptureSource); defaults to width_/height_.
  int win_w_ = 0;
  int win_h_ = 0;
  CaptureSource active_source_{CaptureSourceKind::kMonitor, 0, ""};
  std::atomic<int> target_fps_{60};
  std::atomic<bool> running_{false};
  std::thread capture_thread_;
  std::mutex mutex_;
  FrameCallback callback_;
};

#if !defined(_WIN32)
namespace {

// Enumerate active monitors via XRandR: one DisplayInfo per connected output
// with a live CRTC. Returns empty when XRandR is unavailable or no output is
// active (caller falls back to root-window geometry).
std::vector<DisplayInfo> EnumerateRandrDisplays(Display* d) {
  std::vector<DisplayInfo> list;
  int event_base = 0, error_base = 0;
  if (!XRRQueryExtension(d, &event_base, &error_base)) {
    return list;
  }
  Window root = DefaultRootWindow(d);
  XRRScreenResources* res = XRRGetScreenResourcesCurrent(d, root);
  if (!res) return list;
  RROutput primary_out = XRRGetOutputPrimary(d, root);

  int id = 0;
  for (int i = 0; i < res->noutput; ++i) {
    XRROutputInfo* out = XRRGetOutputInfo(d, res, res->outputs[i]);
    if (!out) continue;
    if (out->crtc == None || out->connection != RR_Connected || out->ncrtc == 0) {
      XRRFreeOutputInfo(out);
      continue;
    }
    XRRCrtcInfo* crtc = XRRGetCrtcInfo(d, res, out->crtc);
    if (!crtc || crtc->mode == None) {
      if (crtc) XRRFreeCrtcInfo(crtc);
      XRRFreeOutputInfo(out);
      continue;
    }

    DisplayInfo info;
    info.id = id++;
    info.name = out->name ? out->name : ("Output " + std::to_string(i));
    info.x = crtc->x;
    info.y = crtc->y;
    info.width = static_cast<int>(crtc->width);
    info.height = static_cast<int>(crtc->height);
    info.refresh_rate = 60;
    for (int m = 0; m < res->nmode; ++m) {
      const XRRModeInfo& mi = res->modes[m];
      if (mi.id != crtc->mode) continue;
      unsigned long long denom =
          static_cast<unsigned long long>(mi.hTotal) * static_cast<unsigned long long>(mi.vTotal);
      if (denom > 0 && mi.dotClock > 0) {
        info.refresh_rate = static_cast<int>((mi.dotClock + denom / 2) / denom);
      }
      break;
    }
    info.is_primary =
        (primary_out != None) ? (res->outputs[i] == primary_out) : (info.x == 0 && info.y == 0);
    list.push_back(info);

    XRRFreeCrtcInfo(crtc);
    XRRFreeOutputInfo(out);
  }
  XRRFreeScreenResources(res);
  return list;
}

}  // namespace

// X11 window enumeration: uses the EWMH _NET_CLIENT_LIST property to get
// the list of managed client windows (correct under reparenting WMs where
// XQueryTree on root returns WM frames, not clients). Falls back to
// XQueryTree + WM_STATE filtering if _NET_CLIENT_LIST is unavailable.
// Override-redirect windows (popups, tooltips, docks) are excluded by
// definition since they're not in _NET_CLIENT_LIST. Returns WindowInfo
// with id = XID cast to int, title from _NET_WM_NAME or WM_NAME, and
// geometry from XGetWindowAttributes.
std::vector<WindowInfo> EnumerateX11Windows(Display* d) {
  std::vector<WindowInfo> list;
  if (!d) return list;

  Window root = DefaultRootWindow(d);
  Atom net_wm_name = XInternAtom(d, "_NET_WM_NAME", True);
  Atom utf8_string = XInternAtom(d, "UTF8_STRING", True);
  Atom wm_state = XInternAtom(d, "WM_STATE", True);
  Atom net_client_list = XInternAtom(d, "_NET_CLIENT_LIST", True);
  Atom net_wm_window_type = XInternAtom(d, "_NET_WM_WINDOW_TYPE", True);
  Atom win_type_desktop = XInternAtom(d, "_NET_WM_WINDOW_TYPE_DESKTOP", True);
  Atom win_type_dock = XInternAtom(d, "_NET_WM_WINDOW_TYPE_DOCK", True);
  Atom win_type_splash = XInternAtom(d, "_NET_WM_WINDOW_TYPE_SPLASH", True);
  Atom win_type_tooltip = XInternAtom(d, "_NET_WM_WINDOW_TYPE_TOOLTIP", True);
  Atom win_type_notification = XInternAtom(d, "_NET_WM_WINDOW_TYPE_NOTIFICATION", True);

  // Helper lambda to build a WindowInfo from a window XID.
  auto build_info = [&](Window w) -> bool {
    XWindowAttributes attrs{};
    if (!XGetWindowAttributes(d, w, &attrs)) return false;
    if (attrs.override_redirect) return false;
    if (attrs.map_state != IsViewable) return false;
    if (attrs.width <= 1 || attrs.height <= 1) return false;

    // Skip desktop chrome: panels/docks, desktop background, splash screens,
    // tooltips, and notifications. These are never useful to share.
    if (net_wm_window_type != None) {
      Atom actual_type = None;
      int actual_format = 0;
      unsigned long nitems = 0, bytes_after = 0;
      unsigned char* prop_data = nullptr;
      if (XGetWindowProperty(d,
                             w,
                             net_wm_window_type,
                             0,
                             16,
                             False,
                             XA_ATOM,
                             &actual_type,
                             &actual_format,
                             &nitems,
                             &bytes_after,
                             &prop_data) == Success) {
        if (prop_data && nitems > 0 && actual_format == 32) {
          Atom* types = reinterpret_cast<Atom*>(prop_data);
          bool skip = false;
          for (unsigned long i = 0; i < nitems; ++i) {
            if (types[i] == win_type_desktop || types[i] == win_type_dock ||
                types[i] == win_type_splash || types[i] == win_type_tooltip ||
                types[i] == win_type_notification) {
              skip = true;
              break;
            }
          }
          XFree(prop_data);
          if (skip) return false;
        } else if (prop_data) {
          XFree(prop_data);
        }
      }
    }

    // Read _NET_WM_NAME (UTF-8) first, fall back to WM_NAME.
    std::string title;
    if (net_wm_name != None && utf8_string != None) {
      Atom type = None;
      int fmt = 0;
      unsigned long n = 0, after = 0;
      unsigned char* name_data = nullptr;
      if (XGetWindowProperty(d,
                             w,
                             net_wm_name,
                             0,
                             1024,
                             False,
                             utf8_string,
                             &type,
                             &fmt,
                             &n,
                             &after,
                             &name_data) == Success) {
        if (name_data && n > 0) {
          title = std::string(reinterpret_cast<char*>(name_data), n);
        }
        if (name_data) XFree(name_data);
      }
    }
    if (title.empty()) {
      XTextProperty tp;
      if (XGetWMName(d, w, &tp) && tp.value) {
        char** list_str = nullptr;
        int count = 0;
        if (XmbTextPropertyToTextList(d, &tp, &list_str, &count) >= 0 && count > 0 && list_str[0]) {
          title = list_str[0];
        }
        if (list_str) XFreeStringList(list_str);
        XFree(tp.value);
      }
    }
    if (title.empty()) return false;  // unnamed windows are usually not interesting

    // Read WM_CLASS. res_class is the generic app name (e.g. "Firefox"),
    // res_name is the instance (e.g. "Navigator"). Use res_class for the
    // display name, but clean it up: strip common noise like "python3",
    // "electron", etc. so the title is the primary identifier.
    std::string app_class;
    XClassHint ch;
    if (XGetClassHint(d, w, &ch)) {
      if (ch.res_class) {
        app_class = ch.res_class;
        XFree(ch.res_class);
      }
      // res_name is the per-instance name and is redundant next to res_class;
      // it is only freed here.
      if (ch.res_name) XFree(ch.res_name);
    }

    // If the app class is a generic runtime (python, electron, etc.), it's
    // not helpful — clear it so the display falls back to just the title.
    static const std::unordered_set<std::string> kGenericClasses = {"python3",
                                                                    "python",
                                                                    "python2",
                                                                    "electron",
                                                                    "node",
                                                                    "nw",
                                                                    "wrapper",
                                                                    "appimage",
                                                                    "gnome-terminal",
                                                                    "xterm",
                                                                    "urxvt"};
    std::string lower_class = app_class;
    std::transform(
        lower_class.begin(), lower_class.end(), lower_class.begin(), [](unsigned char c) {
          return std::tolower(c);
        });
    if (kGenericClasses.count(lower_class)) {
      app_class.clear();
    }

    WindowInfo info;
    info.id = static_cast<int>(static_cast<uint32_t>(w));
    info.title = std::move(title);
    info.app_class = std::move(app_class);
    info.x = attrs.x;
    info.y = attrs.y;
    info.width = attrs.width;
    info.height = attrs.height;
    info.visible = true;
    list.push_back(info);
    return true;
  };

  // Primary path: _NET_CLIENT_LIST (EWMH). This is a list of Window XIDs.
  bool used_client_list = false;
  if (net_client_list != None) {
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long nitems = 0, bytes_after = 0;
    unsigned char* prop_data = nullptr;
    if (XGetWindowProperty(d,
                           root,
                           net_client_list,
                           0,
                           1024,
                           False,
                           XA_WINDOW,
                           &actual_type,
                           &actual_format,
                           &nitems,
                           &bytes_after,
                           &prop_data) == Success) {
      if (prop_data && nitems > 0 && actual_format == 32) {
        Window* wins = reinterpret_cast<Window*>(prop_data);
        for (unsigned long i = 0; i < nitems; ++i) {
          build_info(wins[i]);
        }
        used_client_list = true;
      }
      if (prop_data) XFree(prop_data);
    }
  }

  // Fallback: XQueryTree + WM_STATE filtering (for non-EWMH WMs).
  if (!used_client_list) {
    Window parent = 0;
    Window* children = nullptr;
    unsigned int nchildren = 0;
    if (XQueryTree(d, root, &root, &parent, &children, &nchildren) && children) {
      for (unsigned int i = 0; i < nchildren; ++i) {
        Window w = children[i];
        XWindowAttributes attrs{};
        if (!XGetWindowAttributes(d, w, &attrs)) continue;
        if (attrs.override_redirect) continue;
        if (attrs.map_state != IsViewable) continue;
        if (attrs.width <= 1 || attrs.height <= 1) continue;

        // Check WM_STATE == NormalState (managed toplevel, not iconified).
        Atom actual_type = None;
        int actual_format = 0;
        unsigned long nitems = 0, bytes_after = 0;
        unsigned char* prop_data = nullptr;
        bool is_normal = false;
        if (wm_state != None && XGetWindowProperty(d,
                                                   w,
                                                   wm_state,
                                                   0,
                                                   2,
                                                   False,
                                                   AnyPropertyType,
                                                   &actual_type,
                                                   &actual_format,
                                                   &nitems,
                                                   &bytes_after,
                                                   &prop_data) == Success) {
          if (prop_data && nitems >= 1 && actual_format == 32) {
            long state_val = reinterpret_cast<long*>(prop_data)[0];
            is_normal = (state_val == 1);  // NormalState
          }
          if (prop_data) XFree(prop_data);
        }
        if (!is_normal) continue;

        build_info(w);
      }
      XFree(children);
    }
  }

  return list;
}

// Custom X11 error handler that logs instead of aborting. This is critical
// for window capture: querying an invalid/destroyed window ID raises
// BadWindow, which the default handler would abort on. We store the last
// error in a thread-local so callers can check it after X calls.
thread_local int g_x11_last_error_code = 0;
thread_local unsigned long g_x11_last_error_resource = 0;

// XSetErrorHandler is per-process, not per-connection, so this handler also
// receives the errors of every other X client in the process — in the GUI that
// is GDK's gdk_x_error, which is what gdk_x11_display_error_trap_push/pop()
// relies on. Remember the handler we replace and put it back when the last user
// releases it; leaving ours installed would silently disable GDK's error traps
// for the rest of the process. The count is refcounted because the engine
// enumerates displays on a throwaway connection while a cast is already running.
static std::mutex g_x11_error_handler_mutex;
static XErrorHandler g_x11_prev_error_handler = nullptr;
static int g_x11_error_handler_users = 0;
static std::atomic<bool> g_x11_error_reported{false};

static int X11QuietErrorHandler(Display* d, XErrorEvent* ev) {
  (void)d;
  g_x11_last_error_code = ev->error_code;
  g_x11_last_error_resource = ev->resourceid;
  // Swallowing these silently turned a failed XShmAttach or a dead drawable
  // into invisible state divergence. Report the first one of each installed
  // session; a connection that is truly gone would otherwise flood the log.
  if (!g_x11_error_reported.exchange(true)) {
    LOG_WARN << "X11 error " << static_cast<int>(ev->error_code) << " on resource 0x" << std::hex
             << ev->resourceid << std::dec << " handled without aborting";
  }
  return 0;
}

// Install the quiet handler for the lifetime of one connection; `owner` records
// that this caller holds a reference, so a Stop() on a capturer that never
// installed cannot release a handler another capturer is still relying on.
// Every install needs a matching RestoreX11QuietErrorHandler().
static void InstallX11QuietErrorHandler(bool& owner) {
  if (owner) return;
  std::lock_guard<std::mutex> lock(g_x11_error_handler_mutex);
  if (g_x11_error_handler_users++ == 0) {
    g_x11_prev_error_handler = XSetErrorHandler(X11QuietErrorHandler);
    g_x11_error_reported.store(false);
  }
  owner = true;
}

static void RestoreX11QuietErrorHandler(bool& owner) {
  if (!owner) return;
  owner = false;
  std::lock_guard<std::mutex> lock(g_x11_error_handler_mutex);
  if (g_x11_error_handler_users == 0) return;
  if (--g_x11_error_handler_users == 0) {
    XSetErrorHandler(g_x11_prev_error_handler);
    g_x11_prev_error_handler = nullptr;
  }
}

// Native X11 Capturer for Linux: XRandR per-monitor crop, MIT-SHM fast path,
// XFixes cursor compositing. Falls back to a cropped XGetImage when SHM is
// unavailable; never captures the full virtual desktop when a monitor exists.
class X11DisplayCapture : public IDisplayCapture {
 public:
  X11DisplayCapture() { shm_info_.shmid = -1; }
  std::string BackendName() const override { return "X11"; }
  ~X11DisplayCapture() override { Stop(); }

  void SetShowCursor(bool show) override { show_cursor_ = show; }

  bool Start(int display_id, int target_fps) override {
    Stop();
    EnsureX11Threads();
    display_ = XOpenDisplay(nullptr);
    if (!display_) {
      LOG_WARN << "Cannot open X11 Display, falling back to Synthetic Capturer";
      return false;
    }
    InstallX11QuietErrorHandler(error_handler_held_);
    // The whole pipeline publishes X11 pixels as 32 bpp BGRA; a 16-bpp server
    // would have every frame rejected further down, so refuse here instead.
    if (!VisualIsBgra32()) {
      XCloseDisplay(display_);
      display_ = nullptr;
      RestoreX11QuietErrorHandler(error_handler_held_);
      return false;
    }
    target_fps_.store(target_fps > 0 ? target_fps : 60);
    pacer_.Reset(std::chrono::steady_clock::now());
    pacer_.SetTargetFps(target_fps_.load());
    root_window_ = DefaultRootWindow(display_);
    target_window_ = 0;  // monitor mode: capture from root
    {
      std::lock_guard<std::mutex> lock(source_mutex_);
      active_source_ = CaptureSource{CaptureSourceKind::kMonitor, display_id, ""};
    }

    auto displays = EnumerateRandrDisplays(display_);
    display_refresh_hz_ = 60;
    if (displays.empty()) {
      XWindowAttributes attrs{};
      XGetWindowAttributes(display_, root_window_, &attrs);
      crop_x_ = 0;
      crop_y_ = 0;
      crop_w_ = attrs.width & ~1;
      crop_h_ = attrs.height & ~1;
      LOG_INFO << "XRandR unavailable; capturing full root " << crop_w_ << "x" << crop_h_;
    } else {
      const DisplayInfo* sel = nullptr;
      for (const auto& di : displays) {
        if (di.id == display_id) {
          sel = &di;
          break;
        }
      }
      if (!sel) {
        for (const auto& di : displays) {
          if (di.is_primary) {
            sel = &di;
            break;
          }
        }
      }
      if (!sel) sel = &displays.front();
      crop_x_ = sel->x;
      crop_y_ = sel->y;
      crop_w_ = sel->width & ~1;
      crop_h_ = sel->height & ~1;
      display_refresh_hz_ = sel->refresh_rate > 0 ? sel->refresh_rate : 60;
      {
        std::lock_guard<std::mutex> lock(source_mutex_);
        active_source_ = CaptureSource{
            CaptureSourceKind::kMonitor, sel->id, sel->name, sel->x, sel->y, crop_w_, crop_h_};
      }
      LOG_INFO << "Capturing monitor '" << sel->name << "' " << crop_w_ << "x" << crop_h_ << " at ("
               << crop_x_ << "," << crop_y_ << ")";
    }
    if (crop_w_ < 2 || crop_h_ < 2) {
      LOG_ERROR << "Display capture dimensions too small: " << crop_w_ << "x" << crop_h_;
      XCloseDisplay(display_);
      display_ = nullptr;
      RestoreX11QuietErrorHandler(error_handler_held_);
      return false;
    }

    int fixes_event_base = 0, fixes_error_base = 0;
    xfixes_ok_ = XFixesQueryExtension(display_, &fixes_event_base, &fixes_error_base);
    shm_ok_ = SetupShm();
    SetupDamage();

    running_ = true;
    capture_thread_ = std::thread(&X11DisplayCapture::CaptureLoop, this);
    LOG_INFO << "Started X11 Display Capture (" << crop_w_ << "x" << crop_h_ << " @ "
             << target_fps_.load() << "fps, " << (shm_ok_ ? "MIT-SHM" : "XGetImage") << ", cursor "
             << ((xfixes_ok_ && show_cursor_) ? "on" : "off") << ", damage "
             << (xdamage_ok_ ? "on" : "off") << ")";
    return true;
  }

  void Stop() override {
    // A frame callback runs on the capture thread, so a callback that calls
    // Stop() re-enters this function. It must return before stop_mutex_ is
    // taken: the other thread may already hold it while parked in join()
    // waiting for this very thread, which would deadlock, and a thread cannot
    // join itself. Clearing running_ is enough — the loop leaves on its next
    // iteration and the outer Stop() (or the destructor) does the teardown.
    if (capture_thread_.joinable() && capture_thread_.get_id() == std::this_thread::get_id()) {
      running_.store(false);
      return;
    }
    // Two threads can reach Stop (the session and the destructor); the second must wait for the
    // first to finish tearing down instead of racing it.
    std::lock_guard<std::mutex> stop_lock(stop_mutex_);
    running_.store(false);
    if (capture_thread_.joinable()) {
      // The loop clears running_ itself when the shared window dies, so the
      // flag cannot gate the join: a stale joinable thread object is destroyed
      // at ~X11DisplayCapture and aborts the process.
      capture_thread_.join();
    }
    TeardownDamage();
    TeardownComposite();
    TeardownShm();
    if (display_) {
      XCloseDisplay(display_);
      display_ = nullptr;
    }
    xfixes_ok_ = false;
    target_window_ = 0;
    window_root_x_ = 0;
    window_root_y_ = 0;
    display_refresh_hz_ = 60;
    // Hand the process-global handler back to its owner (GDK's error traps in
    // the GUI) now that this connection is gone.
    RestoreX11QuietErrorHandler(error_handler_held_);
  }

  bool IsCapturing() const override { return running_.load(); }

  void SetTargetFps(int fps) override {
    if (fps > 0) {
      target_fps_.store(fps);
      // The pacer owns the cadence: storing the new rate without retuning it
      // left the capture at the old rate while the encoder and its VUI claimed
      // the new one, which the receiver can play at the wrong frame rate.
      pacer_.SetTargetFps(fps);
    }
  }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    std::vector<DisplayInfo> list;
    EnsureX11Threads();
    Display* d = XOpenDisplay(nullptr);
    if (!d) return list;

    // A hotplug, DPMS cycle or resolution change between the RandR round trips
    // below raises BadRROutput/BadRRCrtc, which Xlib's default handler answers
    // by exiting the process. This is the first X entry point of a pristine
    // process (engine display list, capability probe, session start), so the
    // quiet handler has to be installed here too, not only for window capture.
    bool handler_held = false;
    InstallX11QuietErrorHandler(handler_held);
    g_x11_last_error_code = 0;
    list = EnumerateRandrDisplays(d);
    if (list.empty()) {
      XWindowAttributes attrs{};
      XGetWindowAttributes(d, DefaultRootWindow(d), &attrs);
      DisplayInfo info;
      info.id = 0;
      info.name = "X11 Display";
      info.width = attrs.width;
      info.height = attrs.height;
      info.refresh_rate = 60;
      info.is_primary = true;
      list.push_back(info);
    }
    if (g_x11_last_error_code != 0) {
      // Keep the geometry that did come back: replacing a real multi-monitor
      // layout with one virtual-screen entry would mis-key the crop rect.
      LOG_WARN << "RandR enumeration hit an X error; the display list may be incomplete";
    }
    XCloseDisplay(d);
    RestoreX11QuietErrorHandler(handler_held);
    return list;
  }

  void SetFrameCallback(FrameCallback callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(callback);
  }

  uint64_t GetCaptureSkipped() const override {
    return capture_skipped_.load(std::memory_order_relaxed);
  }

  // --- Window capture support ---

  bool SupportsWindowCapture() const override {
#if !defined(_WIN32)
    EnsureX11Threads();
    Display* d = XOpenDisplay(nullptr);
    if (!d) return false;
    XCloseDisplay(d);
    return true;
#else
    return false;
#endif
  }

  std::vector<WindowInfo> EnumerateWindows() override {
    std::vector<WindowInfo> list;
    EnsureX11Threads();
    Display* d = XOpenDisplay(nullptr);
    if (!d) return list;
    bool handler_held = false;
    InstallX11QuietErrorHandler(handler_held);
    list = EnumerateX11Windows(d);
    XCloseDisplay(d);
    RestoreX11QuietErrorHandler(handler_held);
    return list;
  }

  bool Start(const CaptureSource& source, int target_fps) override {
    if (source.IsWindow()) {
      return StartWindow(source, target_fps);
    }
    return Start(source.id, target_fps);
  }

  CaptureSource ActiveSource() const override {
    std::lock_guard<std::mutex> lock(source_mutex_);
    return active_source_;
  }

 private:
  bool StartWindow(const CaptureSource& source, int target_fps) {
    Stop();
    EnsureX11Threads();
    display_ = XOpenDisplay(nullptr);
    if (!display_) {
      LOG_WARN << "Cannot open X11 Display for window capture";
      return false;
    }
    // Install quiet error handler so BadWindow on invalid IDs doesn't abort.
    InstallX11QuietErrorHandler(error_handler_held_);
    g_x11_last_error_code = 0;
    // The whole pipeline publishes X11 pixels as 32 bpp BGRA; a 16-bpp server
    // would have every frame rejected further down, so refuse here instead.
    if (!VisualIsBgra32()) {
      XCloseDisplay(display_);
      display_ = nullptr;
      RestoreX11QuietErrorHandler(error_handler_held_);
      return false;
    }
    target_fps_.store(target_fps > 0 ? target_fps : 60);
    pacer_.Reset(std::chrono::steady_clock::now());
    pacer_.SetTargetFps(target_fps_.load());
    root_window_ = DefaultRootWindow(display_);
    target_window_ = static_cast<Window>(static_cast<uint32_t>(source.id));
    {
      std::lock_guard<std::mutex> lock(source_mutex_);
      active_source_ = source;
    }

    // Query initial geometry. XGetWindowAttributes returns 0 on failure
    // (including BadWindow), and our error handler prevents abort.
    XWindowAttributes attrs{};
    if (!XGetWindowAttributes(display_, target_window_, &attrs) || g_x11_last_error_code != 0 ||
        attrs.map_state != IsViewable) {
      LOG_ERROR << "Target window 0x" << std::hex << target_window_ << std::dec
                << " is not viewable or does not exist";
      XCloseDisplay(display_);
      display_ = nullptr;
      target_window_ = 0;
      RestoreX11QuietErrorHandler(error_handler_held_);
      return false;
    }
    crop_x_ = 0;
    crop_y_ = 0;
    crop_w_ = attrs.width & ~1;
    crop_h_ = attrs.height & ~1;
    if (crop_w_ < 2 || crop_h_ < 2) {
      LOG_ERROR << "Target window dimensions too small: " << crop_w_ << "x" << crop_h_;
      XCloseDisplay(display_);
      display_ = nullptr;
      target_window_ = 0;
      RestoreX11QuietErrorHandler(error_handler_held_);
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(source_mutex_);
      active_source_.width = crop_w_;
      active_source_.height = crop_h_;
    }
    {
      int rx = attrs.x, ry = attrs.y;
      Window dummy = None;
      if (XTranslateCoordinates(display_, target_window_, root_window_, 0, 0, &rx, &ry, &dummy)) {
        window_root_x_ = rx;
        window_root_y_ = ry;
      } else {
        window_root_x_ = attrs.x;
        window_root_y_ = attrs.y;
      }
    }
    display_refresh_hz_ = 60;
    {
      const auto displays = EnumerateRandrDisplays(display_);
      const int cx = window_root_x_ + crop_w_ / 2;
      const int cy = window_root_y_ + crop_h_ / 2;
      const DisplayInfo* matched = nullptr;
      const DisplayInfo* primary = nullptr;
      for (const auto& di : displays) {
        if (di.is_primary) primary = &di;
        if (cx >= di.x && cx < di.x + di.width && cy >= di.y && cy < di.y + di.height) {
          matched = &di;
          break;
        }
      }
      const DisplayInfo* sel = matched ? matched : (primary ? primary : nullptr);
      if (!sel && !displays.empty()) sel = &displays.front();
      if (sel && sel->refresh_rate > 0) display_refresh_hz_ = sel->refresh_rate;
    }

    // XComposite redirect so occluded windows still capture correctly.
    SetupComposite();

    int fixes_event_base = 0, fixes_error_base = 0;
    xfixes_ok_ = XFixesQueryExtension(display_, &fixes_event_base, &fixes_error_base);
    shm_ok_ = SetupShm();
    SetupDamage();

    // Select input events for lifecycle tracking (resize, destroy, unmap).
    XSelectInput(display_, target_window_, StructureNotifyMask | SubstructureNotifyMask);

    running_ = true;
    capture_thread_ = std::thread(&X11DisplayCapture::CaptureLoop, this);
    LOG_INFO << "Started X11 Window Capture (0x" << std::hex << target_window_ << std::dec << ", "
             << crop_w_ << "x" << crop_h_ << " @ " << target_fps_.load() << "fps, "
             << (shm_ok_ ? "MIT-SHM" : "XGetImage") << ", cursor "
             << ((xfixes_ok_ && show_cursor_) ? "on" : "off") << ", damage "
             << (xdamage_ok_ ? "on" : "off") << ", composite " << (xcomposite_ok_ ? "on" : "off")
             << ")";
    return true;
  }

  void SetupComposite() {
    xcomposite_ok_ = false;
#if defined(CASTCORE_HAVE_XCOMPOSITE)
    if (!display_ || target_window_ == 0) return;
    int event_base = 0, error_base = 0;
    if (!XCompositeQueryExtension(display_, &event_base, &error_base)) {
      LOG_WARN << "XComposite not available; occluded windows may tear";
      return;
    }
    int major = 0, minor = 0;
    XCompositeQueryVersion(display_, &major, &minor);
    // Use CompositeRedirectAutomatic so the window drawable stays updated
    // by the application. With CompositeRedirectManual, rendering is diverted
    // to an offscreen pixmap and the window drawable becomes stale, so
    // XShmGetImage returns empty frames and XDamage never fires.
    // Automatic redirection still allows capturing occluded windows because
    // the application keeps drawing to its window drawable regardless of
    // whether the compositor shows it on screen.
    XCompositeRedirectWindow(display_, target_window_, CompositeRedirectAutomatic);
    xcomposite_ok_ = true;
#endif
  }

  void TeardownComposite() {
#if defined(CASTCORE_HAVE_XCOMPOSITE)
    if (xcomposite_ok_ && display_ && target_window_ != 0) {
      XCompositeUnredirectWindow(display_, target_window_, CompositeRedirectAutomatic);
    }
#endif
    xcomposite_ok_ = false;
  }

  // Drain all pending X events once, dispatching both window lifecycle
  // notifications and XDamage notifications so neither starves the other.
  void PollXEvents(bool* out_window_alive, bool* out_has_damage) {
    bool alive = true;
#if defined(CASTCORE_HAVE_XDAMAGE)
    bool has_damage = false;
    // Kept apart from has_damage: every event has to be acknowledged, only the
    // ones that touched the crop may wake the capture up.
    bool saw_damage_event = false;
    const bool window_mode = (target_window_ != 0);
#endif
    if (display_) {
      while (XPending(display_)) {
        XEvent ev{};
        XNextEvent(display_, &ev);
        if (target_window_ != 0) {
          if (ev.type == ConfigureNotify && ev.xconfigure.window == target_window_) {
            int rx = ev.xconfigure.x, ry = ev.xconfigure.y;
            Window dummy = None;
            if (XTranslateCoordinates(
                    display_, target_window_, root_window_, 0, 0, &rx, &ry, &dummy)) {
              window_root_x_ = rx;
              window_root_y_ = ry;
            } else {
              window_root_x_ = ev.xconfigure.x;
              window_root_y_ = ev.xconfigure.y;
            }
            int new_w = ev.xconfigure.width & ~1;
            int new_h = ev.xconfigure.height & ~1;
            if (new_w >= 2 && new_h >= 2 && (new_w != crop_w_ || new_h != crop_h_)) {
              crop_w_ = new_w;
              crop_h_ = new_h;
              {
                std::lock_guard<std::mutex> lock(source_mutex_);
                active_source_.width = crop_w_;
                active_source_.height = crop_h_;
              }
              ResizeShm(crop_w_, crop_h_);
              LOG_INFO << "Window resized to " << crop_w_ << "x" << crop_h_;
            }
          } else if (ev.type == DestroyNotify && ev.xdestroywindow.window == target_window_) {
            LOG_WARN << "Target window destroyed";
            alive = false;
          } else if (ev.type == UnmapNotify && ev.xunmap.window == target_window_) {
            LOG_WARN << "Target window unmapped";
            alive = false;
          }
        }
#if defined(CASTCORE_HAVE_XDAMAGE)
        if (xdamage_ok_ && damage_ && ev.type == damage_event_base_ + XDamageNotify) {
          // In monitor mode the Damage object watches the root window, so its
          // region spans the whole virtual screen: this event may describe a
          // different monitor, and it is still ours to subtract.
          saw_damage_event = true;
          auto* de = reinterpret_cast<XDamageNotifyEvent*>(&ev);
          if (window_mode) {
            has_damage = true;
          } else {
            int ax = de->area.x;
            int ay = de->area.y;
            int aw = de->area.width;
            int ah = de->area.height;
            bool intersects = true;
            if (aw > 0 && ah > 0) {
              intersects = !(ax + aw <= crop_x_ || ax >= crop_x_ + crop_w_ || ay + ah <= crop_y_ ||
                             ay >= crop_y_ + crop_h_);
            }
            if (intersects) {
              has_damage = true;
            }
          }
        }
#endif
      }
    }
    if (out_window_alive) *out_window_alive = alive;
#if defined(CASTCORE_HAVE_XDAMAGE)
    if (xdamage_ok_ && display_ && damage_) {
      // XDamageReportNonEmpty reports the empty->non-empty transition of the
      // region and re-arms only when the client subtracts it. Acknowledging
      // only the damage that intersected the crop left off-monitor damage
      // pending forever, which stopped notifications for the whole drawable:
      // the skip path below then froze the cast with IsCapturing() still true.
      if (saw_damage_event) {
        XDamageSubtract(display_, damage_, None, None);
      }
      if (has_damage) {
        undamaged_frames_ = 0;
      }
      if (out_has_damage) *out_has_damage = has_damage;
    } else if (out_has_damage) {
      *out_has_damage = true;
    }
#else
    if (out_has_damage) *out_has_damage = true;
#endif
  }

  void ResizeShm(int w, int h) {
    TeardownShm();
    crop_w_ = w;
    crop_h_ = h;
    shm_ok_ = SetupShm();
  }

  // --- End window capture support ---

 private:
  // The pipeline publishes the X drawable as-is: CapturedVideoFrame is BGRA and
  // the cursor blend, the HUD and GpuProcessor all require 4 bytes per pixel,
  // dropping the frame otherwise. A 16-bpp server (Xvfb, VNC) would lose every
  // frame one per-frame error at a time, so report the mismatch once here.
  bool VisualIsBgra32() {
    const int depth = DefaultDepth(display_, DefaultScreen(display_));
    if (depth >= 24) return true;
    LOG_ERROR << "X11 visual depth " << depth << " is not 24/32-bit; CastMirror capture needs a "
              << "32 bpp BGRA visual";
    return false;
  }

  bool SetupShm() {
    int major = 0, minor = 0;
    Bool shared_pixel_format = False;
    if (!XShmQueryVersion(display_, &major, &minor, &shared_pixel_format) || !shared_pixel_format) {
      return false;
    }
    const int screen = DefaultScreen(display_);
    shm_image_ = XShmCreateImage(display_,
                                 DefaultVisual(display_, screen),
                                 DefaultDepth(display_, screen),
                                 ZPixmap,
                                 nullptr,
                                 &shm_info_,
                                 crop_w_,
                                 crop_h_);
    if (!shm_image_) return false;

    size_t seg_size = static_cast<size_t>(shm_image_->bytes_per_line) * shm_image_->height;
    shm_info_.shmid = shmget(IPC_PRIVATE, seg_size, IPC_CREAT | 0600);
    if (shm_info_.shmid < 0) {
      XDestroyImage(shm_image_);
      shm_image_ = nullptr;
      return false;
    }
    char* addr = static_cast<char*>(shmat(shm_info_.shmid, nullptr, 0));
    if (addr == reinterpret_cast<char*>(-1)) {
      shmctl(shm_info_.shmid, IPC_RMID, nullptr);
      shm_info_.shmid = -1;
      XDestroyImage(shm_image_);
      shm_image_ = nullptr;
      return false;
    }
    shm_info_.shmaddr = addr;
    shm_info_.readOnly = False;
    shm_image_->data = addr;
    if (!XShmAttach(display_, &shm_info_)) {
      shmdt(addr);
      shmctl(shm_info_.shmid, IPC_RMID, nullptr);
      shm_info_.shmid = -1;
      shm_info_.shmaddr = nullptr;
      shm_image_->data = nullptr;
      XDestroyImage(shm_image_);
      shm_image_ = nullptr;
      return false;
    }
    return true;
  }

  void TeardownShm() {
    // No member may keep claiming the segment exists: a frame that runs after
    // the teardown would otherwise call XShmGetImage on a freed image.
    shm_ok_ = false;
    if (shm_image_) {
      if (display_) XShmDetach(display_, &shm_info_);
      shm_image_->data = nullptr;  // pixel store owned by the shm segment
      XDestroyImage(shm_image_);
      shm_image_ = nullptr;
    }
    if (shm_info_.shmid >= 0) {
      if (shm_info_.shmaddr) shmdt(shm_info_.shmaddr);
      shmctl(shm_info_.shmid, IPC_RMID, nullptr);
      shm_info_.shmid = -1;
      shm_info_.shmaddr = nullptr;
    }
  }

#if defined(CASTCORE_HAVE_XDAMAGE)
  bool SetupDamage() {
    TeardownDamage();
    if (!display_) return false;
    if (!XDamageQueryExtension(display_, &damage_event_base_, &damage_error_base_)) {
      return false;
    }
    int major = 0, minor = 0;
    XDamageQueryVersion(display_, &major, &minor);
    // In window mode, subscribe to damage on the target window (no crop
    // filtering needed — damage is window-relative). In monitor mode,
    // subscribe to the root window and filter by the monitor crop rect.
    Drawable damage_drawable = (target_window_ != 0) ? target_window_ : root_window_;
    damage_ = XDamageCreate(display_, damage_drawable, XDamageReportNonEmpty);
    if (!damage_) return false;
    xdamage_ok_ = true;
    undamaged_frames_ = 0;
    return true;
  }

  void TeardownDamage() {
    if (damage_) {
      if (display_) XDamageDestroy(display_, damage_);
      damage_ = 0;
    }
    xdamage_ok_ = false;
    damage_event_base_ = 0;
    damage_error_base_ = 0;
    undamaged_frames_ = 0;
  }
#else
  bool SetupDamage() { return false; }
  void TeardownDamage() {}
#endif

  // Blend the hardware cursor (XFixes) over the cropped BGRA frame.
  // In monitor mode, the cursor position is screen-relative and we offset
  // by crop_x_/crop_y_. In window mode, the cursor position is still
  // screen-relative, so we offset by the window's root-relative position.
  void CompositeCursor(CapturedVideoFrame& vf) {
    if (!xfixes_ok_ || !display_) return;
    // The blend writes 4-byte BGRA pixels. On a non-32-bpp visual the server's
    // stride is shorter (16-bpp Xvfb, VNC servers) and the last row would run
    // past the frame buffer.
    if (vf.width <= 0 || vf.height <= 0 || vf.stride < vf.width * 4) return;
    if (vf.data.size() < static_cast<size_t>(vf.height - 1) * static_cast<size_t>(vf.stride) +
                             static_cast<size_t>(vf.width) * 4) {
      return;
    }
    XFixesCursorImage* ci = XFixesGetCursorImage(display_);
    if (!ci) return;
    // Effective origin: in window mode use the window's root position; in
    // monitor mode use the crop rect origin.
    const int origin_x = (target_window_ != 0) ? window_root_x_ : crop_x_;
    const int origin_y = (target_window_ != 0) ? window_root_y_ : crop_y_;
    const int ox = ci->x - ci->xhot - origin_x;
    const int oy = ci->y - ci->yhot - origin_y;
    for (int y = 0; y < ci->height; ++y) {
      const int py = oy + y;
      if (py < 0 || py >= vf.height) continue;
      uint8_t* row = vf.data.data() + static_cast<size_t>(py) * vf.stride;
      for (int x = 0; x < ci->width; ++x) {
        const int px = ox + x;
        if (px < 0 || px >= vf.width) continue;
        const uint32_t c = static_cast<uint32_t>(ci->pixels[y * ci->width + x]);
        const uint32_t a = (c >> 24) & 0xFF;
        if (a == 0) continue;
        uint8_t* d = row + px * 4;  // BGRA pixel
        if (a == 255) {
          d[0] = c & 0xFF;
          d[1] = (c >> 8) & 0xFF;
          d[2] = (c >> 16) & 0xFF;
          d[3] = 255;
        } else {
          const uint32_t inv = 255 - a;
          d[0] = static_cast<uint8_t>(((c & 0xFF) * a + d[0] * inv) / 255);
          d[1] = static_cast<uint8_t>((((c >> 8) & 0xFF) * a + d[1] * inv) / 255);
          d[2] = static_cast<uint8_t>((((c >> 16) & 0xFF) * a + d[2] * inv) / 255);
          d[3] = 255;
        }
      }
    }
    XFree(ci);
  }

  void CaptureLoop() {
    constexpr int kDamageSkipThreshold = 3;  // N vsyncs without damage => skip capture
    const auto deliver = [this](const CapturedVideoFrame* frame) {
      FrameCallback cb;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = callback_;
      }
      if (cb) cb(*frame);
    };

    const auto half_scanout =
        std::chrono::microseconds(1000000LL / (2 * std::max(display_refresh_hz_, 1)));

    while (running_.load()) {
      // Wait to the next cadence deadline first, then acquire and emit
      // immediately so captured pixels are never held for a full frame interval.
      const auto wait_now = std::chrono::steady_clock::now();
      auto wake = pacer_.NextTick();
      const auto poll_cap = wait_now + std::chrono::milliseconds(100);
      if (wake > poll_cap) wake = poll_cap;
      if (wake > wait_now) SleepUntilDeadline(wake);
      if (!running_.load()) break;

      // Poll X events once per tick for both window lifecycle and XDamage.
      bool window_alive = true;
      bool has_damage = true;
      PollXEvents(&window_alive, &has_damage);

      if (target_window_ != 0 && !window_alive) {
        CapturedVideoFrame vf;
        vf.width = crop_w_;
        vf.height = crop_h_;
        vf.stride = crop_w_ * 4;
        vf.timestamp = std::chrono::steady_clock::now();
        vf.source_lost = true;
        deliver(&vf);
        running_ = false;
        break;
      }

      bool skip_capture = false;
#if defined(CASTCORE_HAVE_XDAMAGE)
      // Damage-based frame skipping is only used in monitor mode (root window).
      // In window mode, the selected window may be static (not actively redrawn),
      // so damage may never fire. We must always capture to ensure frames are
      // delivered — the user explicitly chose this window to share.
      if (xdamage_ok_ && target_window_ == 0 && !has_damage && pacer_.HasFrame()) {
        undamaged_frames_++;
        if (undamaged_frames_ >= kDamageSkipThreshold) {
          capture_skipped_.fetch_add(1, std::memory_order_relaxed);
          skip_capture = true;
        }
      }
#else
      (void)has_damage;
#endif

      if (!skip_capture) {
        // In window mode, capture from target_window_ at origin (0,0).
        // In monitor mode, capture from root_window_ at (crop_x_, crop_y_).
        const Drawable capture_drawable = (target_window_ != 0) ? target_window_ : root_window_;
        const int capture_x = (target_window_ != 0) ? 0 : crop_x_;
        const int capture_y = (target_window_ != 0) ? 0 : crop_y_;

        const auto read_start = std::chrono::steady_clock::now();
        XImage* image = nullptr;
        bool image_owned = false;
        if (shm_ok_) {
          if (XShmGetImage(
                  display_, capture_drawable, shm_image_, capture_x, capture_y, AllPlanes)) {
            image = shm_image_;
          }
        }
        if (!image) {
          // Fallback to XGetImage – must not break existing X11 capture path
          image = XGetImage(display_,
                            capture_drawable,
                            capture_x,
                            capture_y,
                            crop_w_,
                            crop_h_,
                            AllPlanes,
                            ZPixmap);
          image_owned = (image != nullptr);
        }
        const auto read_end = std::chrono::steady_clock::now();

        if (image) {
          CapturedVideoFrame vf;
          vf.data = pacer_.TakeSupersededBuffer();
          vf.width = crop_w_;
          vf.height = crop_h_;
          vf.stride = image->bytes_per_line;
          // Estimate physical scanout instant as readback midpoint minus half
          // the display refresh period so X11 tracks the true display timeline.
          vf.timestamp = read_start + (read_end - read_start) / 2 - half_scanout;
          const size_t needed = static_cast<size_t>(image->bytes_per_line) * crop_h_;
          if (vf.data.size() != needed) vf.data.resize(needed);
          std::memcpy(vf.data.data(), image->data, needed);
          if (image_owned) {
            XDestroyImage(image);
          }
          pacer_.Submit(std::move(vf), crop_x_, crop_y_);
        }
      }

      // Emit right after capture (or re-send when skipped / sub-interval),
      // keeping cursor and LatencyHud aligned with vf.timestamp.
      const auto emit = pacer_.Tick(std::chrono::steady_clock::now());
      if (emit.emit && emit.frame != nullptr) {
        const bool want_cursor = show_cursor_;
        const bool want_hud = ConfigStore::Instance().Get().latency_hud_enabled;
        if ((want_cursor || want_hud) && !emit.frame->data.empty()) {
          CapturedVideoFrame overlay = *emit.frame;
          if (want_cursor) CompositeCursor(overlay);
          if (want_hud) LatencyHud::Render(overlay);
          deliver(&overlay);
        } else {
          deliver(emit.frame);
        }
      }
    }
  }

  Display* display_ = nullptr;
  Window root_window_ = 0;
  // Window capture state: target_window_ != 0 means window mode.
  Window target_window_ = 0;
  int window_root_x_ = 0;  // window's root-relative position (for cursor offset)
  int window_root_y_ = 0;
  bool xcomposite_ok_ = false;
  bool show_cursor_ = false;
  CaptureSource active_source_{CaptureSourceKind::kMonitor, 0, ""};
  // The capture thread rewrites active_source_ geometry on ConfigureNotify
  // while the session thread reads it through ActiveSource().
  mutable std::mutex source_mutex_;
  int crop_x_ = 0;
  int crop_y_ = 0;
  int crop_w_ = 0;
  int crop_h_ = 0;
  int display_refresh_hz_ = 60;
  XShmSegmentInfo shm_info_{};
  XImage* shm_image_ = nullptr;
  bool shm_ok_ = false;
  bool xfixes_ok_ = false;
  // True while this connection holds a reference on the process-global quiet X
  // error handler (see InstallX11QuietErrorHandler).
  bool error_handler_held_ = false;
#if defined(CASTCORE_HAVE_XDAMAGE)
  bool xdamage_ok_ = false;
  int damage_event_base_ = 0;
  int damage_error_base_ = 0;
  Damage damage_ = 0;
  int undamaged_frames_ = 0;
#else
  bool xdamage_ok_ = false;
#endif
  std::atomic<uint64_t> capture_skipped_{0};
  std::atomic<int> target_fps_{60};
  std::mutex stop_mutex_;
  std::atomic<bool> running_{false};
  std::thread capture_thread_;
  std::mutex mutex_;
  FrameCallback callback_;
  FramePacer pacer_;
};
#endif

#if defined(CASTCORE_HAVE_PIPEWIRE)
std::unique_ptr<IDisplayCapture> CreateWaylandPortalCapture();
#endif

std::unique_ptr<IDisplayCapture> DisplayCaptureFactory::Create() {
#if !defined(_WIN32)
  // X11-only escape hatch. On Windows this must not be able to select the
  // synthetic backend: a persisted force_x11_capture or a stray
  // CASTMIRROR_FORCE_X11 in the environment would otherwise silently cast a
  // generated test pattern instead of the screen.
  const char* force_x11 = std::getenv("CASTMIRROR_FORCE_X11");
  bool env_force = force_x11 && force_x11[0] != '\0' && std::strcmp(force_x11, "0") != 0;
  bool cfg_force = ConfigStore::Instance().Get().force_x11_capture;
  if (env_force || cfg_force) {
    EnsureX11Threads();
    Display* d = XOpenDisplay(nullptr);
    if (d) {
      XCloseDisplay(d);
      return std::make_unique<X11DisplayCapture>();
    }
    return std::make_unique<SyntheticDisplayCapture>();
  }
#endif

#if defined(CASTCORE_HAVE_PIPEWIRE)
  const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
  if (wayland_display && wayland_display[0] != '\0') {
    return CreateWaylandPortalCapture();
  }
#endif

#if defined(_WIN32)
  return std::make_unique<DisplayCaptureWgc>();
#endif

#if !defined(_WIN32)
  EnsureX11Threads();
  Display* d = XOpenDisplay(nullptr);
  if (d) {
    XCloseDisplay(d);
    return std::make_unique<X11DisplayCapture>();
  }
#endif

  return std::make_unique<SyntheticDisplayCapture>();
}

std::unique_ptr<IDisplayCapture> DisplayCaptureFactory::CreateSynthetic(int width, int height) {
  return std::make_unique<SyntheticDisplayCapture>(width, height);
}

}  // namespace castcore
