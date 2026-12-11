#ifndef CASTCORE_CONFIG_H_
#define CASTCORE_CONFIG_H_

#include "castcore/types.h"
#include <nlohmann/json_fwd.hpp>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace castcore {

struct DeviceProfile {
  int target_fps = 0;
  uint32_t bitrate_kbps = 0;
  int target_delay_ms = 200;
  QualityPreset preset = QualityPreset::kAuto;
  VideoCodec preferred_video_codec = VideoCodec::kH264;
};

struct AppConfig {
  std::string last_device_id;
  std::string last_device_name;
  std::string last_device_ip;
  int last_display_id = 0;
  // Last capture source: kind ("monitor"/"window"), id, and name. For
  // windows the id is not stable across restarts, so the name is used to
  // re-resolve on "cast to last" and falls back to monitor if missing.
  std::string last_source_kind = "monitor";
  int last_source_id = 0;
  std::string last_source_name;
  bool audio_enabled = true;
  QualityPreset quality_preset = QualityPreset::kAuto;
  int target_delay_ms = 200;
  VideoCodec preferred_video_codec = VideoCodec::kH264;
  uint32_t max_bitrate_kbps = 8000;
  // Per-preset video bitrate overrides in kbps. 0 = use the profile default.
  uint32_t bitrate_kbps_auto = 0;
  uint32_t bitrate_kbps_high = 0;
  uint32_t bitrate_kbps_balanced = 0;
  uint32_t bitrate_kbps_smooth = 0;
  uint32_t bitrate_kbps_game = 0;
  uint32_t bitrate_kbps_cinema = 0;
  bool enable_tray_on_startup = false;
  bool low_latency_mode = false;
  int capture_fps = 0;  // 0 = auto from display
  uint32_t audio_bitrate_bps = 192000;
  bool silence_host_speakers = true;
  bool adaptive_enabled = true;
  bool subnet_scan_enabled = false;
  std::string portal_restore_token;
  // Source kind ("monitor"/"window") the portal_restore_token was issued for.
  // A token restores the exact source it was issued for, without the picker,
  // so it must only be offered for the same kind.
  std::string portal_restore_token_kind;
  bool first_run_complete = false;
  int window_width = 920;
  int window_height = 700;
  bool notify_on_events = true;
  bool force_software_encode = false;
  bool force_x11_capture = false;
  bool close_to_tray = true;
  int schema_version = 3;
  bool verbose_json_logging = false;
  int launch_timeout_s = 8;
  int answer_timeout_s = 5;
  bool adaptive_resolution_enabled = true;
  bool verify_device_cert = true;
  bool latency_hud_enabled = false;
  bool show_cursor = true;  // draw the mouse pointer into the mirrored picture
  bool global_hotkeys =
      false;  // system-wide start/stop, freeze and mute shortcuts (client feature)
  std::string audio_process_name;  // exe name of the one app whose audio is shared; empty = all
  int reconnect_window_s = 30;  // seconds a dropped connection is retried (10-600)
  // UI color scheme preference ("", "light", "dark"). Empty means "follow the
  // system". Only the Windows (WinUI) front-end reads it today; persisted here
  // so settings stay in a single config file.
  std::string ui_theme;
  int audio_sync_offset_ms = 0;  // manual A/V sync offset in ms (clamped [-500, +500])
  bool compensate_host_sink_latency =
      false;  // query host sink output buffer latency for synced media playback

  // Per-device profile persistence
  std::map<std::string, DeviceProfile> device_profiles;

  std::optional<DeviceProfile> GetDeviceProfile(const std::string& device_id) const;
  void SetDeviceProfile(const std::string& device_id, const DeviceProfile& profile);

  uint32_t GetPresetBitrateOverrideKbps(QualityPreset preset) const;
  uint32_t GetPresetBitrateKbps(QualityPreset preset) const;
  void SetPresetBitrateKbps(QualityPreset preset, uint32_t kbps);
  void Validate();
};

// Values a caller wants to differ from the persisted configuration for one
// session. A disengaged optional means "whatever the user saved", which is what
// makes it safe for a caller that knows only two arguments (say the CLI's
// --bitrate) to start a session without resetting everything else.
struct SessionOverrides {
  std::optional<QualityPreset> preset;
  std::optional<bool> enable_audio;
  std::optional<VideoCodec> video_codec;
  std::optional<uint32_t> video_bitrate_kbps;  // unset or 0 = the preset's bitrate
  std::optional<int> target_delay_ms;  // unset or <= 0 = the configured delay, except
  // Game (150 ms) and Cinema (400 ms), which pin it
  std::optional<int> capture_fps;  // unset or <= 0 = follow the display
  std::optional<bool> verify_device_cert;
  std::optional<CaptureSource> source;
};

// The single place that turns configuration into a session. Every entry point
// (CLI, C API for the WinUI client, CastEngine's convenience overloads) builds
// its SessionOptions here.
//
// This is not a convenience: CastEngine::StartCasting persists the options back
// into ConfigStore, because a session's settings are also the user's "last
// used" settings. A caller that hand-assembles SessionOptions from struct
// defaults and passes them in does not merely run one session with wrong
// settings - it overwrites the user's saved ones. Routing every entry point
// through one builder is what keeps that impossible.
SessionOptions BuildSessionOptions(const AppConfig& cfg, const SessionOverrides& overrides = {});

// The playout delay a preset pins regardless of the saved setting, or 0 when the
// preset uses the delay the user configured.
int SessionPresetDefaultDelayMs(QualityPreset preset);

// Whether a session's playout delay should be written back to the saved config.
//
// StartCasting persists the options a session ran with, so they become the next
// session's "last used" settings (see BuildSessionOptions above). That is right
// for a delay the caller or the user chose and wrong for one the preset derived:
// a Game cast would otherwise overwrite a hand-set delay, and a later Balanced
// cast would silently inherit the Game buffer.
bool ShouldPersistTargetDelayMs(const SessionOptions& options);

// ---------------------------------------------------------------------------
// Strict JSON getters, shared by ConfigStore::Load (config file) and the C
// API's MergeConfigJson (client JSON). nlohmann's get<T>() silently coerces:
// get<uint32_t>(-1) wraps to 4294967295, get<int>(4294967296) truncates, and
// get<T> on the wrong JSON type throws - which in a per-file parse aborts the
// whole load and silently drops every key after the bad one. These helpers
// check the type first, log the rejected key, and leave *out untouched.
// ---------------------------------------------------------------------------
void ConfigReadInt(const nlohmann::json& j, const char* key, int* out);
void ConfigReadU32(const nlohmann::json& j, const char* key, uint32_t* out);
void ConfigReadBool(const nlohmann::json& j, const char* key, bool* out);
void ConfigReadString(const nlohmann::json& j, const char* key, std::string* out);

class ConfigStore {
 public:
  static ConfigStore& Instance();

  const AppConfig& Get() const;
  AppConfig& Mutable();

  bool Load(const std::string& custom_path = "");
  bool Save(const std::string& custom_path = "");

  uint64_t Revision() const { return revision_.load(std::memory_order_acquire); }
  void BumpRevision() { revision_.fetch_add(1, std::memory_order_release); }

  static std::string GetDefaultConfigPath();

 private:
  ConfigStore();
  // The body of Load(); the caller holds io_mutex_ so a recovery from the
  // .bak file can be attempted without locking recursively.
  bool LoadLocked(const std::string& path_to_load);

  AppConfig config_;
  std::string config_path_;
  mutable std::mutex io_mutex_;
  std::atomic<uint64_t> revision_{0};
  // Whether the file at config_path_ is known to hold valid JSON. Save() only
  // refreshes the .bak from it when this is true, so a corrupt file can never
  // overwrite the last good backup. Guarded by io_mutex_.
  bool last_load_ok_ = false;
};

}  // namespace castcore

#endif  // CASTCORE_CONFIG_H_
