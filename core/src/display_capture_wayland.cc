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
#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif
#include <unistd.h>
#include <sys/mman.h>
#include <algorithm>
#include <atomic>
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

bool CallPortalRequest(GDBusConnection* conn, const char* method_name, GVariant* parameters,
                       GVariant** out_results) {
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
    return false;
  }

  const char* request_handle = nullptr;
  g_variant_get(reply, "(&o)", &request_handle);

  // Use a thread-local GMainContext so portal D-Bus waiting never collides
  // with a GTK/GLib main loop running on the global default context.
  GMainContext* ctx = g_main_context_new();
  g_main_context_push_thread_default(ctx);
  GMainLoop* loop = g_main_loop_new(ctx, FALSE);
  PortalResponseData resp_data;
  resp_data.loop = loop;

  guint sub_id = g_dbus_connection_signal_subscribe(conn,
                                                    "org.freedesktop.portal.Desktop",
                                                    "org.freedesktop.portal.Request",
                                                    "Response",
                                                    request_handle,
                                                    nullptr,
                                                    G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
                                                    OnPortalSignal,
                                                    &resp_data,
                                                    nullptr);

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
  g_dbus_connection_signal_unsubscribe(conn, sub_id);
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

    uint32_t node_id = 0;
    if (!RequestPortalSession(&node_id)) {
      LOG_ERROR << "Failed to acquire PipeWire stream node from xdg-desktop-portal";
      return false;
    }

    stream_failed_.store(false);
    running_ = true;
    capture_thread_ =
        std::thread(&PipeWirePortalCapture::StreamLoop, this, node_id, target_fps_.load());
    return true;
  }

  void Stop() override {
    if (!running_.exchange(false)) return;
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
  // when the compositor supports it. We probe once and cache the result.
  bool SupportsWindowCapture() const override {
    std::call_once(window_support_once_,
                   [this] { window_support_cached_ = ProbePortalWindowSupport(); });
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
  // Probe whether the running portal/compositor advertises the window source
  // type. AvailableSourceTypes is a D-Bus property of
  // org.freedesktop.portal.ScreenCast, not a method: calling a
  // "GetAvailableSourceTypes" method always failed with UnknownMethod, so the
  // Window toggle was hidden on every Wayland desktop. Returns false if the
  // property is unavailable (older portal) and the UI hides the toggle.
  static bool ProbePortalWindowSupport() {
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
    GVariant* value = nullptr;
    g_variant_get(reply, "(v)", &value);
    if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
      types = g_variant_get_uint32(value);
    }
    if (value) g_variant_unref(value);
    g_variant_unref(reply);
    return (types & kPortalSourceWindow) != 0;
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
    GVariantBuilder create_builder;
    g_variant_builder_init(&create_builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(
        &create_builder, "{sv}", "session_handle_token", g_variant_new_string(token_str.c_str()));
    g_variant_builder_add(&create_builder,
                          "{sv}",
                          "handle_token",
                          g_variant_new_string((token_str + "_req").c_str()));

    GVariant* create_results = nullptr;
    if (!CallPortalRequest(conn,
                           "CreateSession",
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
    std::string session_path(session_handle);
    g_variant_unref(create_results);

    // 2. SelectSources
    // types: 1 = Monitor, 2 = Window. The portal shows the compositor's
    // native picker for the requested kind; for Window the user chooses the
    // window in the system dialog (the requested_source_.id is ignored).
    const uint32_t source_types = PortalSourceTypesFor(requested_source_.kind);
    GVariantBuilder select_builder;
    g_variant_builder_init(&select_builder, G_VARIANT_TYPE("a{sv}"));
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
            g_variant_new(
                "(o@a{sv})", session_path.c_str(), g_variant_builder_end(&select_builder)),
            &select_results)) {
      g_object_unref(conn);
      return false;
    }
    if (select_results) g_variant_unref(select_results);

    // 3. Start
    GVariantBuilder start_builder;
    g_variant_builder_init(&start_builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&start_builder,
                          "{sv}",
                          "handle_token",
                          g_variant_new_string((token_str + "_start").c_str()));

    GVariant* start_results = nullptr;
    if (!CallPortalRequest(
            conn,
            "Start",
            g_variant_new(
                "(os@a{sv})", session_path.c_str(), "", g_variant_builder_end(&start_builder)),
            &start_results)) {
      g_object_unref(conn);
      return false;
    }

    GVariant* streams = nullptr;
    g_variant_lookup(start_results, "streams", "@a(ua{sv})", &streams);
    if (!streams) {
      LOG_ERROR << "No streams returned from ScreenCast.Start";
      g_variant_unref(start_results);
      g_object_unref(conn);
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
    return *out_node_id != 0;
  }

  void StreamLoop(uint32_t node_id, int target_fps) {
    struct RunningGuard {
      std::atomic<bool>& running;
      ~RunningGuard() { running.store(false); }
    } running_guard{running_};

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
            self->is_dmabuf_negotiated_ = true;
            LOG_INFO << "PipeWire format negotiated: NV12 " << self->width_ << "x" << self->height_
                     << " (DMA-BUF zero-copy)";
          } else {
            self->negotiated_format_ = info.format;
            self->stride_ = info.size.width * 4;
            self->is_dmabuf_negotiated_ = false;
            LOG_INFO << "PipeWire format negotiated: BGRx " << self->width_ << "x" << self->height_
                     << " (SW fallback)";
          }
        }
      };
      ev.process = [](void* data) {
        auto* self = static_cast<PipeWirePortalCapture*>(data);
        if (!self->running_.load() || !self->pw_stream_) return;

        struct pw_buffer* b = pw_stream_dequeue_buffer(self->pw_stream_);
        if (!b || !b->buffer) return;

        struct spa_buffer* sbuf = b->buffer;
        if (self->width_ <= 0 || self->height_ <= 0) {
          pw_stream_queue_buffer(self->pw_stream_, b);
          return;
        }

        // A buffer can carry no picture: a metadata-only update (size 0) or one
        // the producer flagged corrupted. Encoding it, or keeping it as the
        // idle re-send frame, would put a blank or stale picture on the TV.
        if (sbuf->n_datas == 0 || !sbuf->datas || !sbuf->datas[0].chunk ||
            (sbuf->datas[0].type != SPA_DATA_DmaBuf && sbuf->datas[0].chunk->size == 0) ||
            (sbuf->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
          self->frames_empty_.fetch_add(1);
          self->MaybeLogFrameStats();
          pw_stream_queue_buffer(self->pw_stream_, b);
          return;
        }
        self->frames_fresh_.fetch_add(1);
        self->MaybeLogFrameStats();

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

        const auto now = Clock::now();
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

        Clock::time_point source_ts = now;
        if (have_pts) {
          // A cursor-only update carries the previous presentation time. Using
          // it as-is would step video ahead by the present lag, so carry the
          // previous source instant instead, as the Windows capturer does.
          source_ts = (pts_ns <= self->last_pts_ns_)
                          ? self->last_source_ts_
                          : Clock::time_point(std::chrono::nanoseconds(pts_ns));
          self->last_pts_ns_ = pts_ns;
          self->last_source_ts_ = source_ts;
        } else {
          self->last_pts_ns_ = 0;
          self->last_source_ts_ = source_ts;
        }

        // Keep the source timeline monotonic. Portals without usable pts fall
        // back to now(); when that does not advance, step by elapsed time.
        // ResendIdleFrame() advances the same timeline from the PipeWire main
        // loop, hence the lock.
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

        bool handled = false;
        // Phase 1.2: DMA-BUF NV12 zero-copy path – avoid BGRA shadow copy entirely.
        // When portal negotiated DMA-BUF+NV12 and the buffer carries DmaBuf fds,
        // import the wl_buffer fd into AV_HWDEVICE_TYPE_VAAPI hw_frames_ctx_ via
        // the video_encoder's DRM PRIME mapping (0 extra GPU copies).
        if (self->negotiated_format_ == SPA_VIDEO_FORMAT_NV12 && sbuf->n_datas > 0) {
          bool is_dmabuf = false;
          int fd = -1;
          int stride = 0;
          int offset_y = 0;
          int offset_uv = 0;
          uint64_t modifier = DRM_FORMAT_MOD_INVALID;
          // PipeWire DmaBuf: each plane is a spa_data with type SPA_DATA_DmaBuf
          // For NV12 single-file case, datas[0] holds the fd, chunk stride covers Y and UV.
          // For multi-fd case, datas[0] Y, datas[1] UV with separate fds (we use first fd and offsets).
          if (sbuf->datas[0].type == SPA_DATA_DmaBuf) {
            is_dmabuf = true;
            fd = sbuf->datas[0].fd;
            if (sbuf->datas[0].chunk) {
              stride = sbuf->datas[0].chunk->stride;
              offset_y = sbuf->datas[0].chunk->offset;
            }
            if (sbuf->n_datas > 1 && sbuf->datas[1].type == SPA_DATA_DmaBuf) {
              // Multi-fd NV12: UV plane is separate fd – we keep single fd model
              // by using first fd and computing UV offset as height * stride.
              // If second fd differs, we cannot represent with single fd, fallback to MemPtr path.
              if (sbuf->datas[1].fd != fd) {
                // Fallback: treat as SW copy (mmap both)
                is_dmabuf = false;
              } else {
                if (sbuf->datas[1].chunk) {
                  offset_uv = sbuf->datas[1].chunk->offset;
                  // stride should be same; use first
                }
              }
              // For modifier, assume linear if not negotiated; compositor may not provide modifier
            } else {
              // Single fd, UV offset is Y_size
              if (stride > 0) {
                offset_uv = stride * self->height_;
                if (sbuf->datas[0].chunk) offset_uv += offset_y;
              }
            }
            // Modifier: if info provided modifier, use it; else linear
            // SPA not exposing modifier directly – keep INVALID sentinel
            if (is_dmabuf && fd >= 0 && stride > 0) {
              vf.is_dmabuf = true;
              vf.dmabuf_fd =
                  fd;  // note: PipeWire owns fd lifetime until queue, video_encoder will dup()
              vf.dmabuf_stride = stride > 0 ? stride : self->width_;
              vf.dmabuf_offset_y = offset_y;
              vf.dmabuf_offset_uv = offset_uv;
              vf.dmabuf_modifier = modifier;
              vf.dmabuf_format = DRM_FORMAT_NV12;
              vf.stride = stride;
              // No BGRA shadow copy – directly queue hw frame
              handled = true;
              self->EmitFrame(std::move(vf));
            }
          }
        }

        if (!handled && sbuf->n_datas > 0) {
          // SW fallback: MemPtr/MemFd/DmaBuf mmap copy
          const bool is_nv12 = (self->negotiated_format_ == SPA_VIDEO_FORMAT_NV12);
          int src_stride =
              self->stride_ > 0 ? self->stride_ : (is_nv12 ? self->width_ : self->width_ * 4);
          auto finalize_sw_frame = [&](const uint8_t* ptr, size_t avail_bytes, int stride) {
            if (!ptr || avail_bytes == 0 || stride <= 0) return;
            const size_t min_needed = is_nv12
                                          ? (static_cast<size_t>(stride) * self->height_ * 3 / 2)
                                          : (static_cast<size_t>(stride) * self->height_);
            size_t copy_size = std::min(avail_bytes, min_needed);
            if (copy_size == 0) return;
            // assign(), not resize()+memcpy(): resize zero-fills ~22 MB first.
            vf.data.assign(ptr, ptr + copy_size);
            vf.width = self->width_;
            vf.height = self->height_;
            vf.stride = stride;
            if (is_nv12) {
              // Signal NV12 CPU payload so GpuProcessor uses NV12->NV12 directly.
              vf.is_dmabuf = true;
              vf.dmabuf_fd = -1;
              vf.dmabuf_stride = stride;
              vf.dmabuf_offset_y = 0;
              vf.dmabuf_offset_uv = stride * self->height_;
              vf.dmabuf_format = DRM_FORMAT_NV12;
            } else {
              if (self->show_cursor_.load() && vf.has_cursor && !vf.cursor_data.empty() &&
                  vf.cursor_width > 0 && vf.cursor_height > 0 && vf.cursor_stride > 0) {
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

          if (sbuf->datas[0].type == SPA_DATA_MemPtr && sbuf->datas[0].data) {
            const uint8_t* src_data = static_cast<const uint8_t*>(sbuf->datas[0].data);
            if (sbuf->datas[0].chunk && sbuf->datas[0].chunk->stride > 0) {
              src_stride = sbuf->datas[0].chunk->stride;
            }
            size_t src_size = sbuf->datas[0].chunk && sbuf->datas[0].chunk->size > 0
                                  ? sbuf->datas[0].chunk->size
                                  : static_cast<size_t>(src_stride) * self->height_;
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
                const size_t avail =
                    std::min(chunk_size > 0 ? chunk_size : (map_size - offset), map_size - offset);
                finalize_sw_frame(static_cast<const uint8_t*>(mapped) + offset, avail, src_stride);
                munmap(mapped, map_size);
              }
            }
          }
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

    if (running_.load()) {
      pw_main_loop_run(pw_loop_);
    }
  }

  // Hands a frame to the session. Frames that own their pixels (BGRx, or an
  // NV12 CPU copy) are kept so ResendIdleFrame() can repeat them; a DMA-BUF
  // frame only borrows the PipeWire buffer's fd until the buffer is queued
  // back, so it is not kept.
  void EmitFrame(CapturedVideoFrame&& vf) {
    FrameCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cb = callback_;
    }
    if (cb) cb(vf);

    // Built outside the lock: this is a full-frame allocation.
    std::shared_ptr<CapturedVideoFrame> keep;
    if (!vf.is_dmabuf || vf.dmabuf_fd < 0) {
      keep = std::make_shared<CapturedVideoFrame>(std::move(vf));
    }
    std::lock_guard<std::mutex> lk(last_frame_mutex_);
    last_emit_ = Clock::now();
    last_frame_ = std::move(keep);
  }

  // Runs on the PipeWire main loop. The callback is called with no lock held,
  // so a slow callback cannot hold up fresh frames or Stop().
  void ResendIdleFrame() {
    if (!running_.load() || stream_failed_.load()) return;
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
    const uint64_t resent = frames_resent_.exchange(0);
    LOG_INFO << "PipeWire capture: " << static_cast<double>(fresh) / secs
             << " fps from compositor, " << empty << " empty/corrupt buffers skipped, " << resent
             << " idle re-sends";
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

  struct pw_main_loop* pw_loop_ = nullptr;
  struct pw_context* pw_context_ = nullptr;
  struct pw_core* pw_core_ = nullptr;
  struct pw_stream* pw_stream_ = nullptr;
  struct spa_hook stream_listener_{};
  struct spa_source* resend_timer_ = nullptr;

  // Token from this capture object's own portal session. CastSession makes a
  // new capture object per cast and reuses it across reconnects, so this is
  // what lets a reconnect skip the picker without skipping it on a new cast.
  std::string session_restore_token_;
  std::string session_restore_token_kind_;

  std::mutex last_frame_mutex_;
  // The last frame that owns its pixels, kept for idle re-send. Null when
  // there is none (nothing yet, or the last frame borrowed a DMA-BUF fd).
  std::shared_ptr<CapturedVideoFrame> last_frame_;

  std::atomic<bool> stream_failed_{false};
  std::atomic<uint64_t> frames_fresh_{0};
  std::atomic<uint64_t> frames_empty_{0};
  std::atomic<uint64_t> frames_resent_{0};
  std::atomic<int64_t> stats_logged_ms_{0};

  int width_ = 0;
  int height_ = 0;
  int stride_ = 0;
  enum spa_video_format negotiated_format_ = SPA_VIDEO_FORMAT_UNKNOWN;
  bool is_dmabuf_negotiated_ = false;
  std::atomic<int> target_fps_{60};
  using Clock = std::chrono::steady_clock;
  int64_t last_pts_ns_ = 0;
  Clock::time_point last_source_ts_{};
  Clock::time_point last_emit_ts_{};
  Clock::time_point last_emit_now_{};
  // When a frame last reached the session, fresh or re-sent (last_frame_mutex_).
  Clock::time_point last_emit_{};

  // Source tracking: requested_source_ is what the caller asked for;
  // resolved_source_ is what the portal actually gave us (filled from the
  // Start response stream props). ActiveSource() returns resolved when set.
  CaptureSource requested_source_{CaptureSourceKind::kMonitor, 0, "Wayland"};
  std::optional<CaptureSource> resolved_source_;
  // Cached window-support probe (mutable so the const override can lazily probe).
  mutable std::once_flag window_support_once_;
  mutable bool window_support_cached_ = false;
};

std::unique_ptr<IDisplayCapture> CreateWaylandPortalCapture() {
  return std::make_unique<PipeWirePortalCapture>();
}

}  // namespace castcore
#endif
