#ifndef CASTCORE_TYPES_H_
#define CASTCORE_TYPES_H_

#include <cstdint>
#include <string>
#include <vector>
#include <chrono>
#include <optional>
#include <span>
#include <memory>
#include <functional>
#include <cassert>
#include <algorithm>
#include <cctype>

namespace castcore {

// Quality presets for user-visible quality control (Auto / High / Balanced / Smooth / Game / Cinema)
enum class QualityPreset {
  kAuto,
  kHigh,  // Max quality: 1080p60 / 4K30, high bitrate (~8-12 Mbps)
  kBalanced,  // Balanced: 1080p30 / 1080p60, balanced bitrate (~5 Mbps)
  kSmooth,  // Smooth: 720p60 / 720p30, lower bitrate (~2.5-3.5 Mbps), low latency
  kGame,  // Game (Ultra-Low Latency): 150ms delay, locked adaptive resolution
  kCinema  // Cinema (Max Quality): 400ms delay, maximum bit budget (~16 Mbps)
};

inline const char* QualityPresetToString(QualityPreset preset) {
  switch (preset) {
    case QualityPreset::kAuto: return "Auto";
    case QualityPreset::kHigh: return "High";
    case QualityPreset::kBalanced: return "Balanced";
    case QualityPreset::kSmooth: return "Smooth";
    case QualityPreset::kGame: return "Game";
    case QualityPreset::kCinema: return "Cinema";
  }
  return "Auto";
}

inline QualityPreset QualityPresetFromString(const std::string& str) {
  std::string lower;
  lower.reserve(str.size());
  for (unsigned char c : str) {
    if (!std::isspace(c)) {
      lower.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  if (lower == "high") return QualityPreset::kHigh;
  if (lower == "balanced") return QualityPreset::kBalanced;
  if (lower == "smooth") return QualityPreset::kSmooth;
  if (lower == "game") return QualityPreset::kGame;
  if (lower == "cinema") return QualityPreset::kCinema;
  return QualityPreset::kAuto;
}

// Nominal video bitrate for each quality preset (kbps). Used as the slider
// default until the user customizes that profile.
inline uint32_t QualityPresetDefaultBitrateKbps(QualityPreset preset) {
  switch (preset) {
    case QualityPreset::kCinema: return 16000;
    case QualityPreset::kHigh: return 12000;
    case QualityPreset::kGame: return 8000;
    case QualityPreset::kSmooth: return 5000;
    case QualityPreset::kBalanced:
    case QualityPreset::kAuto:
    default: return 8000;
  }
}

// Application and session states
enum class SessionState {
  kIdle,
  kDiscovering,
  kReady,
  kConnecting,
  kNegotiating,
  kStreaming,
  kReconnecting,
  kStopping,
  kFailed
};

inline const char* SessionStateToString(SessionState state) {
  switch (state) {
    case SessionState::kIdle: return "Idle";
    case SessionState::kDiscovering: return "Discovering";
    case SessionState::kReady: return "Ready";
    case SessionState::kConnecting: return "Connecting";
    case SessionState::kNegotiating: return "Negotiating";
    case SessionState::kStreaming: return "Streaming";
    case SessionState::kReconnecting: return "Reconnecting";
    case SessionState::kStopping: return "Stopping";
    case SessionState::kFailed: return "Failed";
  }
  return "Unknown";
}

// Lifecycle invariant: capture must run if and only if a session is active.
// "Capture must not run except while an active Cast session is streaming" is a
// documented success bar (docs/ARCHITECTURE.md), so it is checked in Release
// builds too.
//
// It used to be a bare assert(), which NDEBUG compiles out of every Release
// build — i.e. the guarantee was never actually verified in production. The
// check now always runs and reports; the assert is kept only under
// CASTMIRROR_STRICT_INVARIANTS for developers who want a hard trap.
//
// types.h cannot include logger.h (logger.h would pull this back in), so a
// reporter is installed once by the core rather than logging directly.
using CaptureInvariantReporter = void (*)(bool is_active, bool capture_running,
                                          const char* context);

inline CaptureInvariantReporter detail_capture_invariant_reporter = nullptr;

inline void SetCaptureInvariantReporter(CaptureInvariantReporter reporter) {
  detail_capture_invariant_reporter = reporter;
}

inline CaptureInvariantReporter GetCaptureInvariantReporter() {
  return detail_capture_invariant_reporter;
}

inline bool CheckCaptureInvariant(bool is_active, bool capture_running,
                                  const char* context = "unknown") {
  if (is_active == capture_running) {
    return true;
  }
  if (CaptureInvariantReporter reporter = detail_capture_invariant_reporter) {
    reporter(is_active, capture_running, context);
  }
#if defined(CASTMIRROR_STRICT_INVARIANTS)
  assert(false && "IsActive() must match capture_running");
#else
  (void)context;
#endif
  return false;
}

#define CASTCORE_CHECK_CAPTURE_INVARIANT(is_active_expr, capture_running_expr) \
  (void)::castcore::CheckCaptureInvariant((is_active_expr), (capture_running_expr), __func__)

// Helper to verify Stop budget: measure StopMediaPipeline duration.
// Returns elapsed ms and logs WARN if > 400ms (Stop contract is <=500ms).
inline long MeasureStopBudgetMs(std::chrono::steady_clock::time_point start) {
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count();
  return elapsed;
}

// Video Codecs
enum class VideoCodec { kH264, kVP8, kVP9, kHEVC, kAV1 };

inline const char* VideoCodecToString(VideoCodec codec) {
  switch (codec) {
    case VideoCodec::kH264: return "h264";
    case VideoCodec::kVP8: return "vp8";
    case VideoCodec::kVP9: return "vp9";
    case VideoCodec::kHEVC: return "hevc";
    case VideoCodec::kAV1: return "av1";
  }
  return "h264";
}

inline VideoCodec VideoCodecFromString(const std::string& str) {
  std::string lower;
  lower.reserve(str.size());
  for (unsigned char c : str) {
    if (!std::isspace(c)) {
      lower.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  if (lower == "vp8") return VideoCodec::kVP8;
  if (lower == "vp9") return VideoCodec::kVP9;
  if (lower == "hevc" || lower == "h265") return VideoCodec::kHEVC;
  if (lower == "av1") return VideoCodec::kAV1;
  return VideoCodec::kH264;
}

// Audio Codecs
enum class AudioCodec { kOpus, kAAC };

inline const char* AudioCodecToString(AudioCodec codec) {
  switch (codec) {
    case AudioCodec::kOpus: return "opus";
    case AudioCodec::kAAC: return "aac";
  }
  return "opus";
}

// Device status
enum class DeviceStatus { kReady, kBusy, kOffline };

inline const char* DeviceStatusToString(DeviceStatus status) {
  switch (status) {
    case DeviceStatus::kReady: return "Ready";
    case DeviceStatus::kBusy: return "Busy";
    case DeviceStatus::kOffline: return "Offline";
  }
  return "Offline";
}

// Capability flags from mDNS 'ca' bitmask
enum CapabilityFlags : uint32_t {
  kCapVideoOut = 1 << 0,
  kCapVideoIn = 1 << 1,
  kCapAudioOut = 1 << 2,
  kCapAudioIn = 1 << 3,
  kCapMultizoneGroup = 1 << 5
};

// Information about a discovered Cast Device
struct CastDevice {
  std::string id;  // UUID from 'id' TXT record
  std::string name;  // Friendly name from 'fn' TXT record
  std::string
      model_name;  // Hardware model from 'md' TXT record (e.g. "Chromecast", "Chromecast Ultra")
  std::string ip_address;  // IPv4 address
  uint16_t port = 8009;  // Port (default 8009)
  DeviceStatus status = DeviceStatus::kReady;
  uint32_t capabilities = 0;  // Bitmask from 'ca'
  std::chrono::steady_clock::time_point last_seen;

  bool HasVideoOut() const { return (capabilities & kCapVideoOut) != 0 || capabilities == 0; }
  bool HasAudioOut() const { return (capabilities & kCapAudioOut) != 0 || capabilities == 0; }
};

// Display / Monitor Information
struct DisplayInfo {
  int id = 0;
  std::string name;
  int x = 0;
  int y = 0;
  int width = 1920;
  int height = 1080;
  int refresh_rate = 60;
  bool is_primary = false;
};

// Capture source kind: a physical monitor or a single application window.
enum class CaptureSourceKind { kMonitor, kWindow };

inline const char* CaptureSourceKindToString(CaptureSourceKind kind) {
  switch (kind) {
    case CaptureSourceKind::kMonitor: return "monitor";
    case CaptureSourceKind::kWindow: return "window";
  }
  return "monitor";
}

inline CaptureSourceKind CaptureSourceKindFromString(const std::string& str) {
  if (str == "window" || str == "Window" || str == "WINDOW") return CaptureSourceKind::kWindow;
  return CaptureSourceKind::kMonitor;
}

// A selected capture source. For Monitor, id is the DisplayInfo::id from
// EnumerateDisplays(). For Window, id is a backend-specific window handle
// (X11 XID cast to int, or a portal node id) and name is the window title.
// Geometry is filled in for stats/encoder setup; backends keep it fresh.
struct CaptureSource {
  CaptureSourceKind kind = CaptureSourceKind::kMonitor;
  int id = 0;
  std::string name;
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;

  bool IsMonitor() const { return kind == CaptureSourceKind::kMonitor; }
  bool IsWindow() const { return kind == CaptureSourceKind::kWindow; }

  bool operator==(const CaptureSource& o) const { return kind == o.kind && id == o.id; }
  bool operator!=(const CaptureSource& o) const { return !(*this == o); }
};

// Enumerated window (transient snapshot). id is the same handle used in
// CaptureSource::id for Window sources.
struct WindowInfo {
  int id = 0;
  std::string title;
  std::string app_class;  // WM_CLASS, second field (application name)
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  bool visible = true;
};

// Frame Resolution
struct Resolution {
  int width = 1920;
  int height = 1080;

  bool operator==(const Resolution& o) const { return width == o.width && height == o.height; }
  bool operator!=(const Resolution& o) const { return !(*this == o); }
};

// Frame Dependency
enum class FrameDependency { kKeyFrame, kDependent };

// Encoded Frame Metadata and Buffer
struct EncodedFrame {
  FrameDependency dependency = FrameDependency::kDependent;
  uint32_t frame_id = 0;
  uint32_t referenced_frame_id = 0;
  uint32_t rtp_timestamp = 0;
  std::chrono::steady_clock::time_point capture_time;
  std::chrono::milliseconds playout_delay{200};
  std::vector<uint8_t> data;
};

// Raw Captured Video Frame (BGRA / RGBA)
struct CapturedVideoFrame {
  int width = 0;
  int height = 0;
  int stride = 0;
  std::chrono::steady_clock::time_point timestamp;
  std::vector<uint8_t> data;
  // Phase 1.2 / WP-2: DMA-BUF zero-copy (PipeWire). When is_dmabuf is true the frame
  // is described by a prime fd + NV12 layout for import into
  // AV_HWDEVICE_TYPE_VAAPI hw_frames_ctx_. data is empty and SW fallback is
  // achieved via the regular BGRA path (copy from mapped dmabuf or MemPtr).
  bool is_dmabuf = false;
  int dmabuf_fd = -1;
  int dmabuf_stride = 0;
  int dmabuf_offset_y = 0;
  int dmabuf_offset_uv = 0;
  uint64_t dmabuf_modifier = 0;  // DRM_FORMAT_MOD_INVALID sentinel, 0 = unknown
  uint32_t dmabuf_format = 0;  // DRM FourCC format (e.g. DRM_FORMAT_NV12)
  bool has_cursor = false;
  int cursor_x = 0;
  int cursor_y = 0;
  int cursor_hotspot_x = 0;
  int cursor_hotspot_y = 0;
  std::vector<uint8_t> cursor_data;
  int cursor_width = 0;
  int cursor_height = 0;
  int cursor_stride = 0;
  // Set by the capturer when the source disappeared mid-session (e.g. the
  // shared window was closed). The session uses this to fail gracefully
  // instead of stalling on the last frame.
  bool source_lost = false;
  // Tagged true on startup synthetic placeholder frames so FramePacer lets the
  // first real source timestamp anchor the timeline.
  bool is_synthetic_seed = false;
};

// Raw Audio Frame (PCM 48kHz Stereo S16LE)
struct CapturedAudioFrame {
  int sample_rate = 48000;
  int channels = 2;
  int samples_per_channel = 480;  // 10ms frame
  std::chrono::steady_clock::time_point timestamp;
  std::vector<uint8_t> pcm_data;
};

// Live Streaming Performance Statistics
struct StreamStats {
  double current_fps = 0.0;
  uint32_t bitrate_kbps = 0;
  double round_trip_time_ms = 0.0;
  double packet_loss_fraction = 0.0;
  uint32_t packets_sent = 0;
  uint32_t frames_sent = 0;
  uint32_t nacks_received = 0;
  uint32_t pli_received = 0;
  int target_delay_ms = 200;
  Resolution current_resolution{1920, 1080};
  int current_framerate = 60;
  std::string active_codec = "h264";

  std::string encoder_name;
  std::string capture_backend;
  std::string display_name;
  std::string source_kind;  // "monitor" or "window"
  std::string device_name;
  std::string device_ip;
  int adaptive_rung_index = 0;
  int adaptive_rung_count = 0;
  bool adaptive_enabled = true;
  int recovery_attempt = 0;
  int recovery_elapsed_s = 0;
  uint64_t capture_skipped = 0;  // XDamage / PipeWire skip optimization
  uint64_t video_frames_dropped_capture = 0;
  uint64_t video_queue_overruns = 0;
  std::string health_hint;
  int32_t av_sync_offset_ms = 0;
  int32_t av_sync_drift_us_per_s = 0;
};

// Options for one mirroring session (GUI / engine / session).
struct SessionOptions {
  QualityPreset preset = QualityPreset::kAuto;
  bool enable_audio = true;
  VideoCodec video_codec = VideoCodec::kH264;
  uint32_t video_bitrate_kbps = 0;  // 0 = preset default
  uint32_t audio_bitrate_bps = 192000;
  int capture_fps = 0;  // 0 = follow display refresh
  int target_delay_ms = 200;
  // Ignored on Windows: zeroing the endpoint volume can mute WASAPI loopback
  // capture (driver-dependent), which would send silence to the receiver.
  bool silence_host_speakers = true;
  bool adaptive_enabled = true;
  bool adaptive_resolution_enabled = true;
  bool show_cursor = false;  // Composite hardware cursor into captured frames
  int reconnect_window_s = 30;  // How long a dropped connection is retried
  // Share only this app's sound (exe file name, e.g. "spotify.exe"). Empty means
  // everything the PC plays. If the app is not running when the cast starts, no
  // audio is shared, rather than falling back to everything.
  std::string audio_process_name;
  bool verify_device_cert = true;  // Verify receiver certificates against Cast Root CA
  // Selected capture source. When unset, the legacy display_id argument
  // (passed alongside these options) is used as a Monitor source.
  std::optional<CaptureSource> source;
};

// Standard Cast App IDs
inline constexpr const char* kMirroringAudioVideoAppId = "0F5096E8";
inline constexpr const char* kMirroringAudioOnlyAppId = "85CDB22F";

// Cast Namespaces
inline constexpr const char* kNamespaceConnection = "urn:x-cast:com.google.cast.tp.connection";
inline constexpr const char* kNamespaceHeartbeat = "urn:x-cast:com.google.cast.tp.heartbeat";
inline constexpr const char* kNamespaceReceiver = "urn:x-cast:com.google.cast.receiver";
inline constexpr const char* kNamespaceWebrtc = "urn:x-cast:com.google.cast.webrtc";
inline constexpr const char* kNamespaceDeviceAuth = "urn:x-cast:com.google.cast.tp.deviceauth";
inline constexpr const char* kNamespaceMedia = "urn:x-cast:com.google.cast.media";

// Standard Sender / Receiver IDs
inline constexpr const char* kPlatformSenderId = "sender-0";
inline constexpr const char* kPlatformReceiverId = "receiver-0";
inline constexpr const char* kBroadcastId = "*";

}  // namespace castcore

#endif  // CASTCORE_TYPES_H_
