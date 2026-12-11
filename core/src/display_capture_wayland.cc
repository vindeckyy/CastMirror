#include "castcore/display_capture.h"
#include "castcore/config.h"
#include "castcore/logger.h"
#include "castcore/latency_hud.h"

#if defined(CASTCORE_HAVE_PIPEWIRE)

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/buffer/buffer.h>
#include <spa/buffer/meta.h>
#include <gio/gio.h>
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
#include <sys/ioctl.h>
#include <sys/mman.h>
#if defined(__has_include)
#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#endif
#endif
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <memory>
#include <thread>
#include <vector>
#include <string>

namespace castcore {

namespace {

struct PortalResponseData {
  GMainLoop* loop = nullptr;
  guint response_code = 1;
  GVariant* results = nullptr;
};

void OnPortalSignal(GDBusConnection* conn, const gchar* sender_name, const gchar* object_path,
                    const gchar* interface_name, const gchar* signal_name, GVariant* parameters,
                    gpointer user_data) {
  (void)conn;
  (void)sender_name;
  (void)object_path;
  (void)interface_name;
  (void)signal_name;
  auto* data = static_cast<PortalResponseData*>(user_data);
  if (parameters) {
    // g_variant_get with "@a{sv}" already returns a new strong reference.
    g_variant_get(parameters, "(u@a{sv})", &data->response_code, &data->results);
  }
  if (data->loop && g_main_loop_is_running(data->loop)) {
    g_main_loop_quit(data->loop);
  }
}

// Object path the portal uses for the org.freedesktop.portal.Request of a call
// that carries `handle_token`:
//   /org/freedesktop/portal/desktop/request/<sender>/<handle_token>
// where <sender> is this process's unique bus name without the leading ':' and
// with '.' replaced by '_'. The portal is required to honour the caller's
// token, so the path is known before the call is issued — which is the only way
// to subscribe to Request.Response in time, because a request that needs no
// user interaction can answer before the method reply is delivered. Empty when
// either part is unusable.
std::string PredictedRequestPath(GDBusConnection* conn, const std::string& handle_token) {
  const char* unique = g_dbus_connection_get_unique_name(conn);
  if (!unique || unique[0] != ':' || handle_token.empty()) return std::string();
  std::string sender(unique + 1);
  std::replace(sender.begin(), sender.end(), '.', '_');
  return std::string("/org/freedesktop/portal/desktop/request/") + sender + "/" + handle_token;
}

guint SubscribePortalResponse(GDBusConnection* conn, const char* object_path,
                              PortalResponseData* resp_data) {
  // No match rule: the request path is already per-sender, and subscribing
  // before the method call means no AddMatch round-trip may sit between the
  // subscription and the portal's signal.
  return g_dbus_connection_signal_subscribe(conn,
                                            "org.freedesktop.portal.Desktop",
                                            "org.freedesktop.portal.Request",
                                            "Response",
                                            object_path,
                                            nullptr,
                                            G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
                                            OnPortalSignal,
                                            resp_data,
                                            nullptr);
}

bool CallPortalRequest(GDBusConnection* conn, const char* method_name,
                       const std::string& handle_token, GVariant* parameters,
                       GVariant** out_results) {
  // Use a thread-local GMainContext so portal D-Bus waiting never collides
  // with a GTK/GLib main loop running on the global default context. It is
  // also where Request.Response is delivered: the subscription below captures
  // this context, so a signal that arrives while call_sync is still blocking is
  // queued here and dispatched by the loop started further down.
  GMainContext* ctx = g_main_context_new();
  g_main_context_push_thread_default(ctx);
  GMainLoop* loop = g_main_loop_new(ctx, FALSE);
  PortalResponseData resp_data;
  resp_data.loop = loop;

  // Subscribe before the call. The portal reports the result of CreateSession,
  // SelectSources and Start only through Request.Response on the request
  // object, and for the requests that need no user interaction it can be
  // emitted before call_sync returns; subscribing afterwards lost that signal
  // and left the initialiser code 1 in place after blocking this thread for the
  // full 60 s timeout, reported as "permission denied".
  std::string request_path = PredictedRequestPath(conn, handle_token);
  guint sub_id =
      request_path.empty() ? 0u : SubscribePortalResponse(conn, request_path.c_str(), &resp_data);

  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(conn,
                                                "org.freedesktop.portal.Desktop",
                                                "/org/freedesktop/portal/desktop",
                                                "org.freedesktop.portal.ScreenCast",
                                                method_name,
                                                parameters,
                                                G_VARIANT_TYPE("(o)"),
                                                G_DBUS_CALL_FLAGS_NONE,
                                                10000,
                                                nullptr,
                                                &err);

  if (!reply) {
    LOG_ERROR << "Portal " << method_name << " failed: " << (err ? err->message : "unknown");
    if (err) g_error_free(err);
    if (sub_id) g_dbus_connection_signal_unsubscribe(conn, sub_id);
    g_main_loop_unref(loop);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    return false;
  }

  // Follow the reply when the portal picked a different request object than the
  // predicted one (older portal, or a token that was already taken). The
  // prediction is what makes the subscription early, not a substitute for it.
  const char* request_handle = nullptr;
  g_variant_get(reply, "(&o)", &request_handle);
  if (request_handle && request_path != request_handle) {
    if (sub_id) g_dbus_connection_signal_unsubscribe(conn, sub_id);
    request_path = request_handle;
    sub_id = SubscribePortalResponse(conn, request_path.c_str(), &resp_data);
  }

  // Timeout after 60 seconds (user interaction with screen-share dialog)
  GSource* timeout_source = g_timeout_source_new_seconds(60);
  g_source_set_callback(
      timeout_source,
      +[](gpointer data) -> gboolean {
        auto* d = static_cast<PortalResponseData*>(data);
        if (d->loop && g_main_loop_is_running(d->loop)) {
          g_main_loop_quit(d->loop);
        }
        return G_SOURCE_REMOVE;
      },
      &resp_data,
      nullptr);
  g_source_attach(timeout_source, ctx);

  g_main_loop_run(loop);

  g_source_destroy(timeout_source);
  g_source_unref(timeout_source);
  if (sub_id) g_dbus_connection_signal_unsubscribe(conn, sub_id);
  g_main_loop_unref(loop);
  g_main_context_pop_thread_default(ctx);
  g_main_context_unref(ctx);
  g_variant_unref(reply);

  if (resp_data.response_code != 0 || !resp_data.results) {
    LOG_WARN << "Portal " << method_name << " response code: " << resp_data.response_code;
    if (resp_data.results) g_variant_unref(resp_data.results);
    return false;
  }

  *out_results = resp_data.results;
  return true;
}

void SyncDmaBufRead(int fd, bool start) {
#if defined(DMA_BUF_IOCTL_SYNC)
  if (fd < 0) return;
  struct dma_buf_sync sync{};
  sync.flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ;
  while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == -1 && errno == EINTR) {}
#else
  (void)fd;
  (void)start;
#endif
}

}  // namespace

// xdg-desktop-portal ScreenCast source type bitmask constants.
//   1 = MONITOR, 2 = WINDOW, 4 = VIRTUAL.
constexpr uint32_t kPortalSourceMonitor = 1;
constexpr uint32_t kPortalSourceWindow = 2;

// Pure helper: map a CaptureSourceKind to the portal SelectSources "types" value.
uint32_t PortalSourceTypesFor(CaptureSourceKind kind) {
  return kind == CaptureSourceKind::kWindow ? kPortalSourceWindow : kPortalSourceMonitor;
}

// Pure helper: map a portal stream "source_type" u back to CaptureSourceKind.
CaptureSourceKind CaptureSourceKindFromPortalSourceType(uint32_t source_type) {
  return source_type == kPortalSourceWindow ? CaptureSourceKind::kWindow
                                            : CaptureSourceKind::kMonitor;
}

class PipeWirePortalCapture : public IDisplayCapture {
 public:
  PipeWirePortalCapture() = default;
  std::string BackendName() const override { return "PipeWire"; }
  ~PipeWirePortalCapture() override { Stop(); }

  bool Start(int display_id, int target_fps) override {
    return Start(CaptureSource{CaptureSourceKind::kMonitor, display_id, "Wayland"}, target_fps);
  }

  bool Start(const CaptureSource& source, int target_fps) override {
    Stop();
    requested_source_ = source;
    target_fps_.store(target_fps > 0 ? target_fps : 60);
    last_pts_ns_ = 0;
    last_source_ts_ = Clock::time_point{};
    last_emit_ts_ = Clock::time_point{};
    last_emit_now_ = Clock::time_point{};
    budget_next_emit_ = Clock::time_point{};

    uint32_t node_id = 0;
    if (!RequestPortalSession(&node_id)) {
      LOG_ERROR << "Failed to acquire PipeWire stream node from xdg-desktop-portal";
      return false;
    }

    stream_failed_.store(false);
    {
      std::lock_guard<std::mutex> lk(start_mutex_);
      start_reported_ = false;
      start_ok_ = false;
    }
    running_ = true;
    capture_thread_ =
        std::thread(&PipeWirePortalCapture::StreamLoop, this, node_id, target_fps_.load());

    // Wait for the capture thread to report either "the stream is connected and
    // its loop is about to run" or "gave up". Returning true as soon as the
    // thread was created claimed a working capture for a PipeWire half that had
    // already failed (no daemon, a stale portal node id, a rejected stream), and
    // the session then sat in its 60 s first-frame timeout and blamed the
    // screen-share dialog for it. Bounded, so a wedged PipeWire cannot wedge
    // Start().
    std::unique_lock<std::mutex> lk(start_mutex_);
    if (!start_cv_.wait_for(lk, std::chrono::seconds(5), [this] { return start_reported_; })) {
      LOG_ERROR << "PipeWire capture did not connect within 5 s";
      lk.unlock();
      Stop();
      return false;
    }
    const bool connected = start_ok_;
    lk.unlock();
    if (!connected) {
      LOG_ERROR << "Failed to start the PipeWire stream on the portal node " << node_id;
      Stop();
      return false;
    }
    return true;
  }

  void Stop() override {
    // No early return on running_: StreamLoop clears running_ itself on every
    // early-exit path, and a still-joinable std::thread member that reaches its
    // destructor calls std::terminate.
    running_.store(false);
    {
      std::lock_guard<std::mutex> lk(loop_mutex_);
      if (pw_loop_) {
        pw_main_loop_quit(pw_loop_);
      }
    }
    if (capture_thread_.joinable()) {
      capture_thread_.join();
    }
    if (resend_timer_ && pw_loop_) {
      pw_loop_destroy_source(pw_main_loop_get_loop(pw_loop_), resend_timer_);
      resend_timer_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lk(last_frame_mutex_);
      last_frame_.reset();
    }
    if (pw_stream_) {
      pw_stream_destroy(pw_stream_);
      pw_stream_ = nullptr;
    }
    if (pw_core_) {
      pw_core_disconnect(pw_core_);
      pw_core_ = nullptr;
    }
    if (pw_context_) {
      pw_context_destroy(pw_context_);
      pw_context_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lk(loop_mutex_);
      if (pw_loop_) {
        pw_main_loop_destroy(pw_loop_);
        pw_loop_ = nullptr;
      }
    }
    ClosePortalSession();
  }

  bool IsCapturing() const override { return running_.load(); }

  void SetShowCursor(bool show) override { show_cursor_.store(show); }

  void SetTargetFps(int fps) override {
    if (fps > 0) {
      target_fps_.store(fps);
    }
  }

  bool SizeKnownBeforeStart() const override { return false; }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    std::vector<DisplayInfo> list;
    DisplayInfo info;
    info.id = 0;
    info.name = "Wayland (pick in system dialog)";
    info.width = 1920;
    info.height = 1080;
    info.refresh_rate = 60;
    info.is_primary = true;
    list.push_back(info);
    return list;
  }

  void SetFrameCallback(FrameCallback callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(callback);
  }

  // The xdg-desktop-portal ScreenCast interface advertises window capture
  // when the compositor supports it. Only a definitive answer is cached: the
  // probe also fails when the session bus is unreachable or the portal is still
  // activating (it is the first D-Bus traffic this process makes), and latching
  // that transient failure hid window capture for the rest of the run.
  bool SupportsWindowCapture() const override {
    std::lock_guard<std::mutex> lock(window_support_mutex_);
    const auto now = Clock::now();
    if (window_support_known_ || now < window_support_retry_after_) {
      return window_support_cached_;
    }
    bool has_window = false;
    if (ProbePortalWindowSupport(&has_window)) {
      window_support_cached_ = has_window;
      window_support_known_ = true;
    } else {
      // Retry, but not on every call: a probe with no portal to answer it
      // blocks for its own timeout.
      window_support_retry_after_ = now + std::chrono::seconds(10);
    }
    return window_support_cached_;
  }

  // The portal does not expose a window list; the compositor's native picker
  // does the choosing. We return a single sentinel entry so the UI can show
  // "Pick in system dialog" instead of an empty list.
  std::vector<WindowInfo> EnumerateWindows() override {
    std::vector<WindowInfo> list;
    if (SupportsWindowCapture()) {
      WindowInfo w;
      w.id = 0;
      w.title = "Pick a window in the system dialog";
      w.app_class = "Wayland";
      w.visible = true;
      list.push_back(w);
    }
    return list;
  }

  CaptureSource ActiveSource() const override {
    return resolved_source_.has_value() ? *resolved_source_ : requested_source_;
  }

 private:
  using Clock = std::chrono::steady_clock;

  // Probe whether the running portal/compositor advertises the window source
  // type. AvailableSourceTypes is a D-Bus property of
  // org.freedesktop.portal.ScreenCast, not a method: calling a
  // "GetAvailableSourceTypes" method always failed with UnknownMethod, so the
  // Window toggle was hidden on every Wayland desktop. Returns true when the
  // portal answered with that property, i.e. when *out_has_window is a
  // definitive answer; false when the probe itself failed, which says nothing
  // about window support and must not be cached.
  static bool ProbePortalWindowSupport(bool* out_has_window) {
    *out_has_window = false;
    GError* err = nullptr;
    GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!conn) {
      if (err) g_error_free(err);
      return false;
    }
    GVariant* reply = g_dbus_connection_call_sync(
        conn,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.DBus.Properties",
        "Get",
        g_variant_new("(ss)", "org.freedesktop.portal.ScreenCast", "AvailableSourceTypes"),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NONE,
        5000,
        nullptr,
        &err);
    g_object_unref(conn);
    if (!reply) {
      if (err) g_error_free(err);
      return false;
    }
    uint32_t types = 0;
    bool definitive = false;
    GVariant* value = nullptr;
    g_variant_get(reply, "(v)", &value);
    if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
      types = g_variant_get_uint32(value);
      definitive = true;
    }
    if (value) g_variant_unref(value);
    g_variant_unref(reply);
    *out_has_window = (types & kPortalSourceWindow) != 0;
    return definitive;
  }

  // The portal keeps the ScreenCast session (and the compositor-side stream)
  // registered for as long as the app's session-bus connection lives unless it
  // is closed explicitly. Every Start would otherwise leak one session.
  void ClosePortalSession() {
    if (session_path_.empty()) return;
    GError* err = nullptr;
    GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!conn) {
      LOG_WARN << "Could not reach the session bus to close the portal session: "
               << (err ? err->message : "unknown");
      if (err) g_error_free(err);
      session_path_.clear();
      return;
    }
    GVariant* reply = g_dbus_connection_call_sync(conn,
                                                  "org.freedesktop.portal.Desktop",
                                                  session_path_.c_str(),
                                                  "org.freedesktop.portal.Session",
                                                  "Close",
                                                  nullptr,
                                                  nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE,
                                                  1000,
                                                  nullptr,
                                                  &err);
    if (!reply) {
      LOG_WARN << "Portal Session.Close failed: " << (err ? err->message : "unknown");
      if (err) g_error_free(err);
    } else {
      g_variant_unref(reply);
    }
    g_object_unref(conn);
    session_path_.clear();
  }

  bool RequestPortalSession(uint32_t* out_node_id) {
    GError* err = nullptr;
    GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!conn) {
      LOG_ERROR << "Failed to connect to D-Bus session bus: " << (err ? err->message : "unknown");
      if (err) g_error_free(err);
      return false;
    }

    std::string token_str =
        "castmirror_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());

    // 1. CreateSession
    // Every ScreenCast method that answers through a Request object is given a
    // handle_token here: it is what makes the request path predictable, and so
    // the Response signal subscribable before the call is issued.
    const std::string create_token = token_str + "_req";
    GVariantBuilder create_builder;
    g_variant_builder_init(&create_builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(
        &create_builder, "{sv}", "session_handle_token", g_variant_new_string(token_str.c_str()));
    g_variant_builder_add(
        &create_builder, "{sv}", "handle_token", g_variant_new_string(create_token.c_str()));

    GVariant* create_results = nullptr;
    if (!CallPortalRequest(conn,
                           "CreateSession",
                           create_token,
                           g_variant_new("(@a{sv})", g_variant_builder_end(&create_builder)),
                           &create_results)) {
      g_object_unref(conn);
      return false;
    }

    const char* session_handle = nullptr;
    g_variant_lookup(create_results, "session_handle", "&s", &session_handle);
    if (!session_handle) {
      LOG_ERROR << "No session_handle in CreateSession response";
      g_variant_unref(create_results);
      g_object_unref(conn);
      return false;
    }
    session_path_ = session_handle;
    g_variant_unref(create_results);

    // 2. SelectSources
    // types: 1 = Monitor, 2 = Window. The portal shows the compositor's
    // native picker for the requested kind; for Window the user chooses the
    // window in the system dialog (the requested_source_.id is ignored).
    const uint32_t source_types = PortalSourceTypesFor(requested_source_.kind);
    const std::string select_token = token_str + "_select";
    GVariantBuilder select_builder;
    g_variant_builder_init(&select_builder, G_VARIANT_TYPE("a{sv}"));
    // Without a handle_token the portal picks the request path itself and the
    // Response cannot be awaited from this side of the call.
    g_variant_builder_add(
        &select_builder, "{sv}", "handle_token", g_variant_new_string(select_token.c_str()));
    g_variant_builder_add(&select_builder, "{sv}", "types", g_variant_new_uint32(source_types));
    g_variant_builder_add(&select_builder, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&select_builder,
                          "{sv}",
                          "persist_mode",
                          g_variant_new_uint32(2));  // 2 = Persist until revoked

    // A restore_token makes the portal reuse a previous choice silently, with
    // no picker. Which token to offer:
    //  - This capture object already ran (a reconnect within one cast): its
    //    own token, so the picker never interrupts a running cast.
    //  - A new cast: the persisted token, if it was issued for the same kind.
    //    The portal only issues one when the user turns on "Remember this
    //    selection" in its dialog, so that switch decides whether the next
    //    cast skips the picker, for screens and windows alike.
    // The token's kind must match: the portal restores a monitor token as the
    // whole screen even for a Window request. (last_source_kind is the UI's
    // current choice, saved as soon as the toggle moves, so it cannot be used.)
    const auto& cfg = ConfigStore::Instance().Get();
    const std::string requested_kind = CaptureSourceKindToString(requested_source_.kind);
    std::string restore_token;
    if (!session_restore_token_.empty() && session_restore_token_kind_ == requested_kind) {
      restore_token = session_restore_token_;
    } else if (cfg.portal_restore_token_kind == requested_kind) {
      restore_token = cfg.portal_restore_token;
    }
    if (!restore_token.empty()) {
      g_variant_builder_add(
          &select_builder, "{sv}", "restore_token", g_variant_new_string(restore_token.c_str()));
    }

    GVariant* select_results = nullptr;
    if (!CallPortalRequest(
            conn,
            "SelectSources",
            select_token,
            g_variant_new(
                "(o@a{sv})", session_path_.c_str(), g_variant_builder_end(&select_builder)),
            &select_results)) {
      g_object_unref(conn);
      ClosePortalSession();
      return false;
    }
    if (select_results) g_variant_unref(select_results);

    // 3. Start
    const std::string start_token = token_str + "_start";
    GVariantBuilder start_builder;
    g_variant_builder_init(&start_builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(
        &start_builder, "{sv}", "handle_token", g_variant_new_string(start_token.c_str()));

    GVariant* start_results = nullptr;
    if (!CallPortalRequest(
            conn,
            "Start",
            start_token,
            g_variant_new(
                "(os@a{sv})", session_path_.c_str(), "", g_variant_builder_end(&start_builder)),
            &start_results)) {
      g_object_unref(conn);
      ClosePortalSession();
      return false;
    }

    GVariant* streams = nullptr;
    g_variant_lookup(start_results, "streams", "@a(ua{sv})", &streams);
    if (!streams) {
      LOG_ERROR << "No streams returned from ScreenCast.Start";
      g_variant_unref(start_results);
      g_object_unref(conn);
      ClosePortalSession();
      return false;
    }

    GVariantIter iter;
    g_variant_iter_init(&iter, streams);
    uint32_t node_id = 0;
    GVariant* stream_props = nullptr;
    if (g_variant_iter_next(&iter, "(u@a{sv})", &node_id, &stream_props)) {
      *out_node_id = node_id;
      // Resolve the actual source from stream props. The portal reports
      // source_type (u), size (ii), position (ii), and optionally title (s).
      if (stream_props) {
        CaptureSource resolved = requested_source_;
        uint32_t source_type = 0;
        if (g_variant_lookup(stream_props, "source_type", "u", &source_type)) {
          resolved.kind = CaptureSourceKindFromPortalSourceType(source_type);
        }
        gint32 sw = 0, sh = 0;
        if (g_variant_lookup(stream_props, "size", "(ii)", &sw, &sh)) {
          resolved.width = sw;
          resolved.height = sh;
        }
        gint32 px = 0, py = 0;
        if (g_variant_lookup(stream_props, "position", "(ii)", &px, &py)) {
          resolved.x = px;
          resolved.y = py;
        }
        const char* title = nullptr;
        if (g_variant_lookup(stream_props, "title", "&s", &title) && title && title[0]) {
          resolved.name = title;
        } else if (resolved.name.empty()) {
          resolved.name = resolved.IsWindow() ? "Wayland window" : "Wayland screen";
        }
        resolved.id = static_cast<int>(node_id);
        resolved_source_ = resolved;
        g_variant_unref(stream_props);
      }
    }
    g_variant_unref(streams);

    const char* new_restore_token = nullptr;
    const bool got_token =
        g_variant_lookup(start_results, "restore_token", "&s", &new_restore_token) &&
        new_restore_token && new_restore_token[0] != '\0';
    if (got_token) {
      session_restore_token_ = new_restore_token;
      session_restore_token_kind_ = CaptureSourceKindToString(requested_source_.kind);
      auto& mcfg = ConfigStore::Instance().Mutable();
      mcfg.portal_restore_token = new_restore_token;
      mcfg.portal_restore_token_kind = session_restore_token_kind_;
      ConfigStore::Instance().Save();
    } else if (session_restore_token_.empty()) {
      // No token: the user left "Remember this selection" off. Drop any stored
      // token for this kind (the dialog only showed because it was stale) so
      // the choice is honoured on the next cast too.
      auto& mcfg = ConfigStore::Instance().Mutable();
      if (mcfg.portal_restore_token_kind == CaptureSourceKindToString(requested_source_.kind)) {
        mcfg.portal_restore_token.clear();
        mcfg.portal_restore_token_kind.clear();
        ConfigStore::Instance().Save();
      }
    }

    g_variant_unref(start_results);
    g_object_unref(conn);
    if (*out_node_id == 0) ClosePortalSession();
    return *out_node_id != 0;
  }

  // Reports the outcome of StreamLoop's setup to a Start() that is waiting for
  // it. The first report wins: a stream error seconds into the cast must not
  // rewrite a start that already succeeded.
  void ReportStart(bool ok) {
    {
      std::lock_guard<std::mutex> lk(start_mutex_);
      if (start_reported_) return;
      start_reported_ = true;
      start_ok_ = ok;
    }
    start_cv_.notify_all();
  }

  void StreamLoop(uint32_t node_id, int target_fps) {
    struct RunningGuard {
      std::atomic<bool>& running;
      ~RunningGuard() { running.store(false); }
    } running_guard{running_};

    // Every early return below leaves no usable stream, and Start() must not
    // report success for it.
    struct StartGuard {
      PipeWirePortalCapture* self;
      ~StartGuard() { self->ReportStart(false); }
    } start_guard{this};

    static std::once_flag pw_init_once;
    std::call_once(pw_init_once, [] { pw_init(nullptr, nullptr); });
    {
      std::lock_guard<std::mutex> lk(loop_mutex_);
      if (!running_.load()) return;
      pw_loop_ = pw_main_loop_new(nullptr);
    }
    if (!pw_loop_) {
      LOG_ERROR << "Failed to create PipeWire main loop";
      return;
    }

    pw_context_ = pw_context_new(pw_main_loop_get_loop(pw_loop_), nullptr, 0);
    if (!pw_context_) {
      LOG_ERROR << "Failed to create PipeWire context";
      return;
    }

    pw_core_ = pw_context_connect(pw_context_, nullptr, 0);
    if (!pw_core_) {
      LOG_ERROR << "Failed to connect to PipeWire core";
      return;
    }

    static const struct pw_stream_events stream_events = []() {
      struct pw_stream_events ev{};
      ev.version = PW_VERSION_STREAM_EVENTS;
      ev.state_changed = [](void* data,
                            enum pw_stream_state old_state,
                            enum pw_stream_state state,
                            const char* error) {
        auto* self = static_cast<PipeWirePortalCapture*>(data);
        LOG_INFO << "PipeWire stream state: " << pw_stream_state_as_string(old_state) << " -> "
                 << pw_stream_state_as_string(state);
        if (state == PW_STREAM_STATE_ERROR) {
          // Seen on GNOME a few seconds into a cast: a format renegotiation
          // fails ("no more input formats") and the stream is dead. Stop the
          // idle re-send, or it would show the last frame on the TV forever;
          // without it the session's stall detector reconnects, which starts
          // a fresh stream with this cast's restore token (no picker).
          self->stream_failed_.store(true);
          LOG_ERROR << "PipeWire stream error: " << (error ? error : "unknown")
                    << "; stopping idle re-send so the session reconnects";
        }
      };
      ev.param_changed = [](void* data, uint32_t id, const struct spa_pod* param) {
        auto* self = static_cast<PipeWirePortalCapture*>(data);
        if (id != SPA_PARAM_Format || !param) return;
        struct spa_video_info_raw info{};
        if (spa_format_video_raw_parse(param, &info) >= 0) {
          self->width_ = info.size.width;
          self->height_ = info.size.height;
          // Phase 1.2: negotiate DMA-BUF+NV12 for zero-copy; keep BGRx fallback.
          // When info.format is NV12 we will use DmaBuf path and avoid BGRA shadow copy.
          if (info.format == SPA_VIDEO_FORMAT_NV12) {
            self->negotiated_format_ = SPA_VIDEO_FORMAT_NV12;
            // NV12 has 1.5 bytes per pixel: Y stride + UV stride (same)
            self->stride_ = info.size.width;  // Y stride, UV same
            LOG_INFO << "PipeWire format negotiated: NV12 " << self->width_ << "x" << self->height_
                     << " (DMA-BUF zero-copy)";
          } else {
            self->negotiated_format_ = info.format;
            self->stride_ = info.size.width * 4;
            LOG_INFO << "PipeWire format negotiated: BGRx " << self->width_ << "x" << self->height_
                     << " (SW fallback)";
          }

          // Request SPA_META_Header timestamps, SPA_META_Cursor, and shallow
          // 2..4 buffer depth so compositor frames do not pile up in the ring.
          uint8_t meta_buf[1024];
          struct spa_pod_builder mb = SPA_POD_BUILDER_INIT(meta_buf, sizeof(meta_buf));
          const struct spa_pod* meta_params[3];
          uint32_t n_meta = 0;

          if (const auto* header_meta =
                  static_cast<const struct spa_pod*>(spa_pod_builder_add_object(
                      &mb,
                      SPA_TYPE_OBJECT_ParamMeta,
                      SPA_PARAM_Meta,
                      SPA_PARAM_META_type,
                      SPA_POD_Id(SPA_META_Header),
                      SPA_PARAM_META_size,
                      SPA_POD_Int(static_cast<int32_t>(sizeof(struct spa_meta_header)))))) {
            meta_params[n_meta++] = header_meta;
          }
          constexpr int32_t kMinCursorMetaSize = static_cast<int32_t>(
              sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 4);
          constexpr int32_t kDefaultCursorMetaSize = static_cast<int32_t>(
              sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 64 * 64 * 4);
          constexpr int32_t kMaxCursorMetaSize = static_cast<int32_t>(
              sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 256 * 256 * 4);
          if (const auto* cursor_meta =
                  static_cast<const struct spa_pod*>(spa_pod_builder_add_object(
                      &mb,
                      SPA_TYPE_OBJECT_ParamMeta,
                      SPA_PARAM_Meta,
                      SPA_PARAM_META_type,
                      SPA_POD_Id(SPA_META_Cursor),
                      SPA_PARAM_META_size,
                      SPA_POD_CHOICE_RANGE_Int(
                          kDefaultCursorMetaSize, kMinCursorMetaSize, kMaxCursorMetaSize)))) {
            meta_params[n_meta++] = cursor_meta;
          }
          if (const auto* buf_param = static_cast<const struct spa_pod*>(spa_pod_builder_add_object(
                  &mb,
                  SPA_TYPE_OBJECT_ParamBuffers,
                  SPA_PARAM_Buffers,
                  SPA_PARAM_BUFFERS_buffers,
                  SPA_POD_CHOICE_RANGE_Int(3, 2, 4),
                  SPA_PARAM_BUFFERS_dataType,
                  SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_DmaBuf) | (1 << SPA_DATA_MemFd) |
                                           (1 << SPA_DATA_MemPtr))))) {
            meta_params[n_meta++] = buf_param;
          }
          if (n_meta > 0 && self->pw_stream_) {
            const int ret = pw_stream_update_params(self->pw_stream_, meta_params, n_meta);
            if (ret < 0) {
              LOG_DEBUG << "PipeWire pw_stream_update_params ignored (" << ret
                        << "); continuing with defaults";
            }
          }
        }
      };
      ev.process = [](void* data) {
        auto* self = static_cast<PipeWirePortalCapture*>(data);
        if (!self->running_.load() || !self->pw_stream_) return;

        auto is_valid_buffer = [](const struct pw_buffer* buf) -> bool {
          if (!buf || !buf->buffer) return false;
          const struct spa_buffer* sb = buf->buffer;
          if (sb->n_datas == 0 || !sb->datas || !sb->datas[0].chunk) return false;
          if (sb->datas[0].type != SPA_DATA_DmaBuf && sb->datas[0].chunk->size == 0) return false;
          if (sb->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) return false;
          return true;
        };

        // Drain the PipeWire queue to the newest valid buffer so superseded
        // frames never build multi-frame lag under load.
        struct pw_buffer* b = nullptr;
        while (struct pw_buffer* next = pw_stream_dequeue_buffer(self->pw_stream_)) {
          if (is_valid_buffer(next)) {
            self->frames_fresh_.fetch_add(1);
            if (b) {
              pw_stream_queue_buffer(self->pw_stream_, b);
            }
            b = next;
          } else {
            self->frames_empty_.fetch_add(1);
            pw_stream_queue_buffer(self->pw_stream_, next);
          }
        }
        self->MaybeLogFrameStats();
        if (!b) return;

        struct spa_buffer* sbuf = b->buffer;
        if (self->width_ <= 0 || self->height_ <= 0) {
          pw_stream_queue_buffer(self->pw_stream_, b);
          return;
        }

        // Check target-fps phase budget before any cursor/pixel copy or mmap.
        const auto now = Clock::now();
        if (!self->FrameBudgetOpen(now)) {
          self->frames_throttled_.fetch_add(1);
          pw_stream_queue_buffer(self->pw_stream_, b);
          return;
        }

        // Extract cursor plane if present (SPA_META_Cursor)
        bool has_cursor = false;
        int cursor_x = 0, cursor_y = 0, cursor_hotspot_x = 0, cursor_hotspot_y = 0;
        std::vector<uint8_t> cursor_bg;
        int cursor_w = 0, cursor_h = 0, cursor_stride = 0;
        uint32_t cursor_format = SPA_VIDEO_FORMAT_UNKNOWN;
        if (sbuf->n_metas > 0) {
          struct spa_meta* m = spa_buffer_find_meta(sbuf, SPA_META_Cursor);
          if (m && m->size >= sizeof(struct spa_meta_cursor)) {
            auto* cur = static_cast<struct spa_meta_cursor*>(m->data);
            if (spa_meta_cursor_is_valid(cur)) {
              has_cursor = true;
              cursor_x = cur->position.x;
              cursor_y = cur->position.y;
              cursor_hotspot_x = cur->hotspot.x;
              cursor_hotspot_y = cur->hotspot.y;
              if (cur->bitmap_offset >= sizeof(struct spa_meta_cursor) &&
                  cur->bitmap_offset <= m->size - sizeof(struct spa_meta_bitmap)) {
                auto* bm = reinterpret_cast<struct spa_meta_bitmap*>(
                    reinterpret_cast<uint8_t*>(cur) + cur->bitmap_offset);
                if (spa_meta_bitmap_is_valid(bm) && bm->offset >= sizeof(struct spa_meta_bitmap) &&
                    bm->size.width > 0 && bm->size.height > 0 && bm->stride > 0 &&
                    static_cast<uint64_t>(bm->stride) >=
                        static_cast<uint64_t>(bm->size.width) * 4u) {
                  const size_t avail = m->size - cur->bitmap_offset;
                  const size_t bmp_size =
                      static_cast<size_t>(bm->stride) * static_cast<size_t>(bm->size.height);
                  if (bm->offset <= avail && bmp_size <= avail - bm->offset) {
                    cursor_w = bm->size.width;
                    cursor_h = bm->size.height;
                    cursor_stride = bm->stride;
                    cursor_format = bm->format;
                    uint8_t* bmp_data = reinterpret_cast<uint8_t*>(bm) + bm->offset;
                    cursor_bg.assign(bmp_data, bmp_data + bmp_size);
                  }
                }
              }
            }
          }
        }

        CapturedVideoFrame vf;

        const int64_t now_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        int64_t pts_ns = 0;
        bool have_pts = false;
        if (sbuf->n_metas > 0) {
          struct spa_meta* timing = spa_buffer_find_meta(sbuf, SPA_META_Header);
          if (timing && timing->size >= sizeof(struct spa_meta_header)) {
            const int64_t candidate = static_cast<const struct spa_meta_header*>(timing->data)->pts;
            if (candidate != 0 && candidate >= now_ns - 5000000000LL &&
                candidate <= now_ns + 5000000000LL) {
              pts_ns = candidate;
              have_pts = true;
            }
          }
        }

        // Compute timeline state locally; commit only after copy/convert succeeds.
        int64_t next_pts_ns = 0;
        Clock::time_point source_ts = now;
        if (have_pts) {
          // A cursor-only update carries the previous presentation time. Using
          // it as-is would step video ahead by the present lag, so carry the
          // previous source instant instead, as the Windows capturer does.
          source_ts = (self->last_pts_ns_ != 0 && pts_ns <= self->last_pts_ns_ &&
                       self->last_source_ts_ != Clock::time_point{})
                          ? self->last_source_ts_
                          : Clock::time_point(std::chrono::nanoseconds(pts_ns));
          next_pts_ns = pts_ns;
        }

        vf.width = self->width_;
        vf.height = self->height_;
        vf.has_cursor = has_cursor;
        vf.cursor_x = cursor_x;
        vf.cursor_y = cursor_y;
        vf.cursor_hotspot_x = cursor_hotspot_x;
        vf.cursor_hotspot_y = cursor_hotspot_y;
        vf.cursor_data = std::move(cursor_bg);
        vf.cursor_width = cursor_w;
        vf.cursor_height = cursor_h;
        vf.cursor_stride = cursor_stride;

        // There is no DMA-BUF zero-copy hand-off here. The frame callback only
        // borrows this buffer: the session keeps a by-value copy of the frame
        // and the encode thread reads its pixels later, while the buffer is
        // queued back to the compositor at the end of this callback. Passing
        // `sbuf->datas[0].fd` on therefore let the compositor overwrite the
        // picture while VAAPI was still reading it (torn/ghosted frames), and
        // let the fd be recycled under the encoder when the frame outlived
        // Stop(). The SW path below copies from a mapping of the same buffer,
        // so an NV12 DMA-BUF still reaches the encoder as NV12 (is_dmabuf with
        // dmabuf_fd -1), just as pixels this object owns.
        if (sbuf->n_datas > 0) {
          // SW fallback: MemPtr/MemFd/DmaBuf mmap copy
          const bool is_nv12 = (self->negotiated_format_ == SPA_VIDEO_FORMAT_NV12);
          int src_stride =
              self->stride_ > 0 ? self->stride_ : (is_nv12 ? self->width_ : self->width_ * 4);
          // NV12 delivered as one spa_data per plane: the chroma rows are not
          // behind the Y rows in datas[0], so they are read from datas[1] and
          // stitched into the staging copy. A Y-only copy published with the
          // single-plane layout would carry unrelated bytes as chroma.
          const bool split_nv12 = is_nv12 && sbuf->n_datas > 1;
          const uint8_t* uv_ptr = nullptr;
          size_t uv_avail = 0;
          void* uv_map = nullptr;
          size_t uv_map_size = 0;
          int uv_dmabuf_fd = -1;
          auto finalize_sw_frame = [&](const uint8_t* ptr, size_t avail_bytes, int stride) {
            if (!ptr || avail_bytes == 0 || stride <= 0) return;
            const size_t y_bytes = static_cast<size_t>(stride) * self->height_;
            // Chroma has (height+1)/2 rows; height*3/2 is one stride short for
            // an odd height, and GpuProcessor then rejects every frame.
            const size_t uv_bytes =
                is_nv12 ? static_cast<size_t>(stride) * ((self->height_ + 1) / 2) : 0;
            const size_t min_needed = y_bytes + uv_bytes;
            size_t copy_size = std::min(avail_bytes, min_needed);
            if (copy_size == 0) return;
            if (split_nv12) {
              // Datas[1] unwired or Y plane short: no frame, never a false
              // contiguous NV12.
              if (!uv_ptr || uv_avail == 0 || copy_size < y_bytes) return;
              vf.data.reserve(min_needed);
              vf.data.insert(vf.data.end(), ptr, ptr + y_bytes);
              vf.data.insert(vf.data.end(), uv_ptr, uv_ptr + std::min(uv_avail, uv_bytes));
            } else {
              // assign(), not resize()+memcpy(): resize zero-fills ~22 MB first.
              vf.data.assign(ptr, ptr + copy_size);
            }
            vf.width = self->width_;
            vf.height = self->height_;
            vf.stride = stride;

            // Pixel copy succeeded: commit timeline state and budget now so failed
            // mmap/split_nv12 attempts never advance timeline or phase state.
            self->last_pts_ns_ = next_pts_ns;
            self->last_source_ts_ = source_ts;
            self->AdvanceFrameBudget(now);
            {
              std::lock_guard<std::mutex> lk(self->last_frame_mutex_);
              if (source_ts <= self->last_emit_ts_) {
                const auto elapsed = std::max(now - self->last_emit_now_, Clock::duration(1));
                vf.timestamp = self->last_emit_ts_ + elapsed;
              } else {
                vf.timestamp = source_ts;
              }
              self->last_emit_ts_ = vf.timestamp;
              self->last_emit_now_ = now;
            }

            if (is_nv12) {
              // Signal NV12 CPU payload so GpuProcessor uses NV12->NV12 directly.
              vf.is_dmabuf = true;
              vf.dmabuf_fd = -1;
              vf.dmabuf_stride = stride;
              vf.dmabuf_offset_y = 0;
              vf.dmabuf_offset_uv = stride * self->height_;
              vf.dmabuf_format = DRM_FORMAT_NV12;
            } else {
              // The blend writes every pixel of rows [0, height): it needs a
              // buffer that large and a stride that holds a whole pixel.
              const size_t dst_bytes =
                  static_cast<size_t>(vf.stride) * static_cast<size_t>(vf.height);
              if (self->show_cursor_.load() && vf.has_cursor && !vf.cursor_data.empty() &&
                  vf.cursor_width > 0 && vf.cursor_height > 0 && vf.cursor_stride > 0 &&
                  vf.stride >= vf.width * 4 && vf.data.size() >= dst_bytes) {
                const bool is_rgba = (cursor_format == SPA_VIDEO_FORMAT_RGBA);
                const int ox = vf.cursor_x - vf.cursor_hotspot_x;
                const int oy = vf.cursor_y - vf.cursor_hotspot_y;
                for (int y = 0; y < vf.cursor_height; ++y) {
                  const int py = oy + y;
                  if (py < 0 || py >= vf.height) continue;
                  const uint8_t* crow =
                      vf.cursor_data.data() + static_cast<size_t>(y) * vf.cursor_stride;
                  uint8_t* drow = vf.data.data() + static_cast<size_t>(py) * vf.stride;
                  for (int x = 0; x < vf.cursor_width; ++x) {
                    const int px = ox + x;
                    if (px < 0 || px >= vf.width) continue;
                    const uint8_t* s = crow + x * 4;
                    const uint8_t sb = is_rgba ? s[2] : s[0];
                    const uint8_t sg = s[1];
                    const uint8_t sr = is_rgba ? s[0] : s[2];
                    const uint32_t sa = s[3];
                    if (sa == 0) continue;
                    uint8_t* d = drow + px * 4;
                    if (sa == 255) {
                      d[0] = sb;
                      d[1] = sg;
                      d[2] = sr;
                      d[3] = 255;
                    } else {
                      const uint32_t inv = 255 - sa;
                      d[0] = static_cast<uint8_t>((sb * sa + d[0] * inv) / 255);
                      d[1] = static_cast<uint8_t>((sg * sa + d[1] * inv) / 255);
                      d[2] = static_cast<uint8_t>((sr * sa + d[2] * inv) / 255);
                      d[3] = 255;
                    }
                  }
                }
              }
              if (ConfigStore::Instance().Get().latency_hud_enabled && !vf.data.empty()) {
                LatencyHud::Render(vf);
              }
            }
            self->EmitFrame(std::move(vf));
          };

          if (split_nv12) {
            const struct spa_data& uv = sbuf->datas[1];
            const size_t uv_off = uv.chunk ? static_cast<size_t>(uv.chunk->offset) : 0;
            if (uv.type == SPA_DATA_MemPtr && uv.data) {
              const size_t uv_max = static_cast<size_t>(uv.maxsize);
              uv_ptr = static_cast<const uint8_t*>(uv.data) + uv_off;
              uv_avail = uv.chunk && uv.chunk->size > 0 ? static_cast<size_t>(uv.chunk->size)
                                                        : (uv_max > uv_off ? uv_max - uv_off : 0);
            } else if ((uv.type == SPA_DATA_MemFd || uv.type == SPA_DATA_DmaBuf) && uv.fd >= 0) {
              const size_t uv_chunk = uv.chunk ? static_cast<size_t>(uv.chunk->size) : 0;
              uv_map_size = uv.maxsize ? uv.maxsize : (uv_off + uv_chunk);
              if (uv_map_size == 0) {
                uv_map_size = static_cast<size_t>(src_stride) * ((self->height_ + 1) / 2);
              }
              if (uv_map_size > uv_off) {
                const int flags = uv.type == SPA_DATA_MemFd ? MAP_PRIVATE : MAP_SHARED;
                void* mapped = mmap(nullptr, uv_map_size, PROT_READ, flags, uv.fd, 0);
                if (mapped != MAP_FAILED) {
                  uv_map = mapped;
                  if (uv.type == SPA_DATA_DmaBuf) {
                    uv_dmabuf_fd = uv.fd;
                    SyncDmaBufRead(uv_dmabuf_fd, true);
                  }
                  uv_ptr = static_cast<const uint8_t*>(mapped) + uv_off;
                  uv_avail = std::min(uv_chunk > 0 ? uv_chunk : (uv_map_size - uv_off),
                                      uv_map_size - uv_off);
                }
              }
            }
          }

          if (sbuf->datas[0].type == SPA_DATA_MemPtr && sbuf->datas[0].data) {
            const uint8_t* src_data = static_cast<const uint8_t*>(sbuf->datas[0].data);
            if (sbuf->datas[0].chunk && sbuf->datas[0].chunk->stride > 0) {
              src_stride = sbuf->datas[0].chunk->stride;
            }
            size_t src_size = sbuf->datas[0].chunk && sbuf->datas[0].chunk->size > 0
                                  ? sbuf->datas[0].chunk->size
                                  : static_cast<size_t>(src_stride) * self->height_;
            if (sbuf->datas[0].maxsize != 0) {
              src_size = std::min(src_size, static_cast<size_t>(sbuf->datas[0].maxsize));
            }
            finalize_sw_frame(src_data, src_size, src_stride);
          } else if (sbuf->datas[0].type == SPA_DATA_MemFd && sbuf->datas[0].fd >= 0 &&
                     sbuf->datas[0].chunk) {
            int fd = sbuf->datas[0].fd;
            const size_t offset = sbuf->datas[0].chunk->offset;
            const size_t chunk_size = sbuf->datas[0].chunk->size;
            if (sbuf->datas[0].chunk->stride > 0) src_stride = sbuf->datas[0].chunk->stride;
            const size_t map_size =
                sbuf->datas[0].maxsize ? sbuf->datas[0].maxsize : (offset + chunk_size);
            if (map_size > 0 && offset < map_size) {
              void* mapped = mmap(nullptr, map_size, PROT_READ, MAP_PRIVATE, fd, 0);
              if (mapped != MAP_FAILED) {
                const size_t avail =
                    std::min(chunk_size > 0 ? chunk_size : (map_size - offset), map_size - offset);
                finalize_sw_frame(static_cast<const uint8_t*>(mapped) + offset, avail, src_stride);
                munmap(mapped, map_size);
              }
            }
          } else if (sbuf->datas[0].type == SPA_DATA_DmaBuf && sbuf->datas[0].fd >= 0 &&
                     sbuf->datas[0].chunk) {
            int fd = sbuf->datas[0].fd;
            const size_t offset = sbuf->datas[0].chunk->offset;
            const size_t chunk_size = sbuf->datas[0].chunk->size;
            if (sbuf->datas[0].chunk->stride > 0) src_stride = sbuf->datas[0].chunk->stride;
            size_t map_size =
                sbuf->datas[0].maxsize ? sbuf->datas[0].maxsize : (offset + chunk_size);
            if (map_size == 0) map_size = static_cast<size_t>(src_stride) * self->height_;
            if (map_size > 0 && offset < map_size) {
              void* mapped = mmap(nullptr, map_size, PROT_READ, MAP_SHARED, fd, 0);
              if (mapped != MAP_FAILED) {
                SyncDmaBufRead(fd, true);
                const size_t avail =
                    std::min(chunk_size > 0 ? chunk_size : (map_size - offset), map_size - offset);
                finalize_sw_frame(static_cast<const uint8_t*>(mapped) + offset, avail, src_stride);
                SyncDmaBufRead(fd, false);
                munmap(mapped, map_size);
              }
            }
          }
          if (uv_dmabuf_fd >= 0) SyncDmaBufRead(uv_dmabuf_fd, false);
          if (uv_map) munmap(uv_map, uv_map_size);
        }

        pw_stream_queue_buffer(self->pw_stream_, b);
      };
      return ev;
    }();

    pw_stream_ = pw_stream_new(pw_core_,
                               "CastMirror Portal ScreenCast",
                               pw_properties_new(PW_KEY_MEDIA_TYPE,
                                                 "Video",
                                                 PW_KEY_MEDIA_CATEGORY,
                                                 "Capture",
                                                 PW_KEY_MEDIA_ROLE,
                                                 "Screen",
                                                 nullptr));

    if (!pw_stream_) {
      LOG_ERROR << "Failed to create PipeWire stream";
      return;
    }

    pw_stream_add_listener(pw_stream_, &stream_listener_, &stream_events, this);

    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

    // Size and framerate must be ranges, not fixed values. GNOME/Mutter
    // advertises a fixed variable framerate of 0/1 (the real cap is in
    // maxFramerate) and a fixed size equal to the monitor, so a fixed 60/1
    // request never intersects and the stream silently gets no format and
    // no buffers. A range that includes 0/1 matches Mutter, KDE and wlroots.
    const int fps = target_fps > 0 ? target_fps : 60;
    auto build_format = [&](enum spa_video_format format) {
      struct spa_rectangle def_size = SPA_RECTANGLE(1920, 1080);
      struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
      struct spa_rectangle max_size = SPA_RECTANGLE(16384, 16384);
      struct spa_fraction def_rate = SPA_FRACTION(static_cast<uint32_t>(fps), 1);
      struct spa_fraction min_rate = SPA_FRACTION(0, 1);
      struct spa_fraction max_rate = SPA_FRACTION(360, 1);
      return static_cast<const struct spa_pod*>(spa_pod_builder_add_object(
          &b,
          SPA_TYPE_OBJECT_Format,
          SPA_PARAM_EnumFormat,
          SPA_FORMAT_mediaType,
          SPA_POD_Id(SPA_MEDIA_TYPE_video),
          SPA_FORMAT_mediaSubtype,
          SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
          SPA_FORMAT_VIDEO_format,
          SPA_POD_Id(format),
          SPA_FORMAT_VIDEO_size,
          SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
          SPA_FORMAT_VIDEO_framerate,
          SPA_POD_CHOICE_RANGE_Fraction(&def_rate, &min_rate, &max_rate)));
    };

    const struct spa_pod* params[2];
    // Phase 1.2: prefer DMA-BUF NV12 for zero-copy (0 extra GPU copies), fallback to BGRx shm
    params[0] = build_format(SPA_VIDEO_FORMAT_NV12);
    params[1] = build_format(SPA_VIDEO_FORMAT_BGRx);
    if (!params[0] || !params[1]) {
      LOG_ERROR << "Could not build the PipeWire format request (pod buffer too small)";
      return;
    }

    // No PW_STREAM_FLAG_RT_PROCESS: that runs the process callback on
    // PipeWire's realtime data-loop thread, which rtkit caps at 200 ms of CPU
    // without sleeping (RLIMIT_RTTIME). Copying a 2880x1920 BGRx frame per
    // callback at 60 fps outran that cap and the kernel SIGKILLed the whole
    // app mid-cast, with no log line or core dump. The callback runs on this
    // stream's own main-loop thread instead.
    if (pw_stream_connect(pw_stream_,
                          PW_DIRECTION_INPUT,
                          node_id,
                          static_cast<enum pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                                            PW_STREAM_FLAG_MAP_BUFFERS),
                          params,
                          2) < 0) {
      LOG_ERROR << "Failed to connect PipeWire stream to node " << node_id;
      return;
    }

    LOG_INFO << "Connected to PipeWire ScreenCast node " << node_id << " @ " << target_fps << "fps";

    // Mutter only produces a buffer when the screen changes, so a still screen
    // starves the encoder and trips the session's video-stall detector, which
    // tears the cast down after 5 s. Re-send the last frame while idle, the
    // same job FramePacer does for X11 and Windows desktop duplication.
    if (resend_timer_) {
      pw_loop_destroy_source(pw_main_loop_get_loop(pw_loop_), resend_timer_);
      resend_timer_ = nullptr;
    }
    resend_timer_ = pw_loop_add_timer(
        pw_main_loop_get_loop(pw_loop_),
        [](void* data, uint64_t) { static_cast<PipeWirePortalCapture*>(data)->ResendIdleFrame(); },
        this);
    if (resend_timer_) {
      struct timespec period{0, kIdleCheckPeriodNs};
      pw_loop_update_timer(pw_main_loop_get_loop(pw_loop_), resend_timer_, &period, &period, false);
    } else {
      LOG_WARN << "Could not create the idle re-send timer; a still screen may stall the cast";
    }

    // The stream is connected and its loop is about to run: this is what
    // Start() waits for. From here on a failure is a runtime error, reported
    // through the stream state, not a start that never happened.
    if (running_.load()) {
      ReportStart(true);
      pw_main_loop_run(pw_loop_);
    }
  }

  // True when the target-fps phase deadline allows another frame now.
  // Phase-deadline gating allows normal ±25% compositor jitter at 60 Hz
  // without dropping alternating frames, while still capping 120/144 Hz down.
  bool FrameBudgetOpen(Clock::time_point now) {
    const int fps = target_fps_.load();
    const auto interval = std::chrono::microseconds(1000000 / (fps > 0 ? fps : 60));
    if (budget_next_emit_ == Clock::time_point{}) return true;
    if (budget_next_emit_ > now + 2 * interval) {
      budget_next_emit_ = now;
      return true;
    }
    return now >= budget_next_emit_ - interval / 4;
  }

  void AdvanceFrameBudget(Clock::time_point now) {
    const int fps = target_fps_.load();
    const auto interval = std::chrono::microseconds(1000000 / (fps > 0 ? fps : 60));
    budget_next_emit_ = std::max(now, budget_next_emit_) + interval;
  }

  // Hands a frame to the session and keeps it so ResendIdleFrame() can repeat
  // it. Every frame emitted here owns its pixels (an NV12 DMA-BUF is copied out
  // of its mapping above), so the copy of the frame is always a valid re-send
  // source: a still screen stays alive instead of tripping the stall detector.
  void EmitFrame(CapturedVideoFrame&& vf) {
    FrameCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cb = callback_;
    }
    if (cb) cb(vf);

    // Built outside the lock: this is a full-frame allocation.
    auto keep = std::make_shared<CapturedVideoFrame>(std::move(vf));
    std::lock_guard<std::mutex> lk(last_frame_mutex_);
    last_emit_ = Clock::now();
    last_frame_ = std::move(keep);
  }

  // Runs on the PipeWire main loop. The callback is called with no lock held,
  // so a slow callback cannot hold up fresh frames or Stop().
  void ResendIdleFrame() {
    if (!running_.load()) {
      // Stop() can quit before pw_main_loop_run() starts, and that call clears
      // the quit flag again, so quit from inside the loop as well.
      if (pw_loop_) pw_main_loop_quit(pw_loop_);
      return;
    }
    if (stream_failed_.load()) return;
    // Also log from the timer: a compositor that stops sending frames never
    // runs the process callback, and that silence is what the line is for.
    MaybeLogFrameStats();
    const auto now = Clock::now();
    std::shared_ptr<CapturedVideoFrame> frame;
    {
      std::lock_guard<std::mutex> lk(last_frame_mutex_);
      if (!last_frame_ || now - last_emit_ < kIdleResendAfter) return;
      // Take a reference rather than copy ~22 MB of pixels ten times a second.
      // Only this function changes a kept frame, and only its timestamp: it
      // runs on the same thread as EmitFrame(), which replaces last_frame_
      // rather than changing it, and Stop() drops last_frame_ only after
      // joining that thread. So the frame cannot change while the callback
      // reads it.
      frame = last_frame_;
      // Advance the same monotonic timeline fresh frames use, as FramePacer
      // does, so the receiver keeps playing by RTP time while the screen is
      // still.
      const auto elapsed =
          std::max(now - last_emit_now_, Clock::duration(std::chrono::milliseconds(1)));
      frame->timestamp = last_emit_ts_ + elapsed;
      last_emit_ts_ = frame->timestamp;
      last_emit_now_ = now;
      last_emit_ = now;
    }
    FrameCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cb = callback_;
    }
    frames_resent_.fetch_add(1);
    if (cb) cb(*frame);
  }

  // One line every 10 s: what PipeWire delivered versus what we re-sent, so a
  // choppy or frozen picture can be traced to the compositor or to us.
  void MaybeLogFrameStats() {
    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count();
    int64_t last = stats_logged_ms_.load();
    if (last == 0) {
      stats_logged_ms_.compare_exchange_strong(last, now_ms);
      return;
    }
    if (now_ms - last < 10'000 || !stats_logged_ms_.compare_exchange_strong(last, now_ms)) return;
    const double secs = static_cast<double>(now_ms - last) / 1000.0;
    const uint64_t fresh = frames_fresh_.exchange(0);
    const uint64_t empty = frames_empty_.exchange(0);
    const uint64_t throttled = frames_throttled_.exchange(0);
    const uint64_t resent = frames_resent_.exchange(0);
    LOG_INFO << "PipeWire capture: " << static_cast<double>(fresh) / secs
             << " fps from compositor, " << empty << " empty/corrupt buffers skipped, " << throttled
             << " over target fps dropped, " << resent << " idle re-sends";
  }

  // Idle re-send cadence: well inside the session's 400 ms stall warning, but
  // slow enough that a still 2880x1920 screen costs ~10 copies a second
  // rather than a full 60 fps of re-encodes.
  static constexpr long kIdleCheckPeriodNs = 50'000'000L;
  static constexpr std::chrono::milliseconds kIdleResendAfter{100};

  std::atomic<bool> running_{false};
  std::atomic<bool> show_cursor_{false};
  std::thread capture_thread_;
  std::mutex mutex_;
  std::mutex loop_mutex_;
  FrameCallback callback_;

  // StreamLoop's first handshake with Start(): reported_ turns true once the
  // setup outcome is in, ok_ says whether the stream is usable.
  std::mutex start_mutex_;
  std::condition_variable start_cv_;
  bool start_reported_ = false;
  bool start_ok_ = false;

  struct pw_main_loop* pw_loop_ = nullptr;
  struct pw_context* pw_context_ = nullptr;
  struct pw_core* pw_core_ = nullptr;
  struct pw_stream* pw_stream_ = nullptr;
  struct spa_hook stream_listener_{};
  struct spa_source* resend_timer_ = nullptr;

  // Handle of the live org.freedesktop.portal.Session, closed by
  // ClosePortalSession(). Empty when no session is open.
  std::string session_path_;

  // Token from this capture object's own portal session. CastSession makes a
  // new capture object per cast and reuses it across reconnects, so this is
  // what lets a reconnect skip the picker without skipping it on a new cast.
  std::string session_restore_token_;
  std::string session_restore_token_kind_;

  std::mutex last_frame_mutex_;
  // The last frame handed to the session, kept for idle re-send. Null only
  // until the first frame arrives, or after Stop() dropped it.
  std::shared_ptr<CapturedVideoFrame> last_frame_;

  std::atomic<bool> stream_failed_{false};
  std::atomic<uint64_t> frames_fresh_{0};
  std::atomic<uint64_t> frames_empty_{0};
  std::atomic<uint64_t> frames_throttled_{0};
  std::atomic<uint64_t> frames_resent_{0};
  std::atomic<int64_t> stats_logged_ms_{0};

  int width_ = 0;
  int height_ = 0;
  int stride_ = 0;
  enum spa_video_format negotiated_format_ = SPA_VIDEO_FORMAT_UNKNOWN;
  std::atomic<int> target_fps_{60};
  int64_t last_pts_ns_ = 0;
  Clock::time_point last_source_ts_{};
  Clock::time_point last_emit_ts_{};
  Clock::time_point last_emit_now_{};
  // Phase deadline for the target-fps budget. Process callback only, so it
  // never holds back an idle re-send.
  Clock::time_point budget_next_emit_{};
  // When a frame last reached the session, fresh or re-sent (last_frame_mutex_).
  Clock::time_point last_emit_{};

  // Source tracking: requested_source_ is what the caller asked for;
  // resolved_source_ is what the portal actually gave us (filled from the
  // Start response stream props). ActiveSource() returns resolved when set.
  CaptureSource requested_source_{CaptureSourceKind::kMonitor, 0, "Wayland"};
  std::optional<CaptureSource> resolved_source_;
  // Window-support probe state (mutable so the const override can lazily probe).
  // known_ marks a definitive answer; retry_after_ spaces the retries of a
  // probe that failed without answering.
  mutable std::mutex window_support_mutex_;
  mutable bool window_support_known_ = false;
  mutable bool window_support_cached_ = false;
  mutable Clock::time_point window_support_retry_after_{};
};

std::unique_ptr<IDisplayCapture> CreateWaylandPortalCapture() {
  return std::make_unique<PipeWirePortalCapture>();
}

}  // namespace castcore
#endif
