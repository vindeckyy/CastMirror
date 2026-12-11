#include <gtest/gtest.h>
#include "castcore/config.h"
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace castcore;

namespace {

// ConfigStore is a process-wide singleton: without this guard a test that
// mutates it leaks into every later test in the same binary (capture backend
// selection, bitrates, fps). Snapshots on construction, restores on exit.
class ConfigGuard {
 public:
  ConfigGuard() : saved_(ConfigStore::Instance().Get()) {}
  ~ConfigGuard() { ConfigStore::Instance().Mutable() = saved_; }

  ConfigGuard(const ConfigGuard&) = delete;
  ConfigGuard& operator=(const ConfigGuard&) = delete;

 private:
  AppConfig saved_;
};

}  // namespace

TEST(ConfigTest, DefaultsAndSaveLoad) {
  ConfigGuard guard;
  std::string temp_path = "/tmp/castmirror_test_config.json";
  if (std::filesystem::exists(temp_path)) {
    std::filesystem::remove(temp_path);
  }

  auto& store = ConfigStore::Instance();
  auto& cfg = store.Mutable();

  cfg.last_device_id = "test-device-uuid-1234";
  cfg.last_device_name = "Living Room TV";
  cfg.last_device_ip = "192.168.1.150";
  cfg.last_display_id = 1;
  cfg.audio_enabled = true;
  cfg.quality_preset = QualityPreset::kHigh;
  cfg.target_delay_ms = 200;
  cfg.max_bitrate_kbps = 12000;
  cfg.bitrate_kbps_high = 15000;
  cfg.bitrate_kbps_smooth = 0;
  cfg.capture_fps = 45;
  cfg.audio_bitrate_bps = 96000;
  cfg.silence_host_speakers = false;
  cfg.adaptive_enabled = false;
  cfg.subnet_scan_enabled = true;
  cfg.first_run_complete = true;
  cfg.window_width = 1000;
  cfg.window_height = 800;
  cfg.notify_on_events = false;
  cfg.force_software_encode = true;
  cfg.force_x11_capture = true;
  cfg.close_to_tray = false;
  EXPECT_EQ(cfg.GetPresetBitrateKbps(QualityPreset::kHigh), 15000u);
  EXPECT_EQ(cfg.GetPresetBitrateKbps(QualityPreset::kSmooth), 5000u);

  EXPECT_TRUE(store.Save(temp_path));
  EXPECT_TRUE(std::filesystem::exists(temp_path));

  // Reset and load back
  cfg.last_device_id = "";
  cfg.last_device_name = "";
  cfg.quality_preset = QualityPreset::kSmooth;
  cfg.bitrate_kbps_high = 0;
  cfg.capture_fps = 0;
  cfg.audio_bitrate_bps = 192000;
  cfg.silence_host_speakers = true;
  cfg.subnet_scan_enabled = false;
  cfg.first_run_complete = false;
  cfg.window_width = 920;
  cfg.window_height = 700;
  cfg.notify_on_events = true;
  cfg.force_software_encode = false;
  cfg.force_x11_capture = false;
  cfg.close_to_tray = true;
  EXPECT_TRUE(store.Load(temp_path));
  EXPECT_EQ(cfg.last_device_id, "test-device-uuid-1234");
  EXPECT_EQ(cfg.last_device_name, "Living Room TV");
  EXPECT_EQ(cfg.last_device_ip, "192.168.1.150");
  EXPECT_EQ(cfg.last_display_id, 1);
  EXPECT_EQ(cfg.quality_preset, QualityPreset::kHigh);
  EXPECT_EQ(cfg.target_delay_ms, 200);
  EXPECT_EQ(cfg.max_bitrate_kbps, 12000u);
  EXPECT_EQ(cfg.bitrate_kbps_high, 15000u);
  EXPECT_EQ(cfg.GetPresetBitrateKbps(QualityPreset::kHigh), 15000u);
  EXPECT_EQ(cfg.GetPresetBitrateKbps(QualityPreset::kSmooth), 5000u);
  EXPECT_EQ(cfg.capture_fps, 45);
  EXPECT_EQ(cfg.audio_bitrate_bps, 96000u);
  EXPECT_FALSE(cfg.silence_host_speakers);
  // adaptive_enabled is forced to true by Validate() — the toggle was
  // removed from the UI and the hold-and-ramp behavior is always on.
  EXPECT_TRUE(cfg.adaptive_enabled);
  EXPECT_TRUE(cfg.subnet_scan_enabled);
  EXPECT_TRUE(cfg.first_run_complete);
  EXPECT_EQ(cfg.window_width, 1000);
  EXPECT_EQ(cfg.window_height, 800);
  EXPECT_FALSE(cfg.notify_on_events);
  EXPECT_TRUE(cfg.force_software_encode);
  EXPECT_TRUE(cfg.force_x11_capture);
  EXPECT_FALSE(cfg.close_to_tray);
  std::filesystem::remove(temp_path);
}

// A hostile or typo'd value in the file must not abort the parse of the keys
// after it: nlohmann's get<T>() throws on a type mismatch, and the old
// unchecked gets let one bad entry silently drop every later key (and wrapped
// negatives into u32 fields). The strict readers reject per key instead.
TEST(ConfigTest, LoadRejectsBadValueAndKeepsNeighboringKeys) {
  ConfigGuard guard;
  std::string temp_path = "/tmp/castmirror_test_hostile_config.json";

  {
    std::ofstream file(temp_path, std::ios::out | std::ios::trunc);
    ASSERT_TRUE(file.is_open());
    // Deliberately hostile: audio_enabled has the wrong JSON type (would have
    // thrown mid-parse before), max_bitrate_kbps is negative (wrapped to
    // 4294967295), window_width overflows an int. capture_fps sits between
    // them and must still load.
    file << R"({
      "capture_fps": 45,
      "audio_enabled": "yes",
      "max_bitrate_kbps": -1,
      "window_width": 4294967296,
      "close_to_tray": false
    })";
  }

  auto& store = ConfigStore::Instance();
  auto& cfg = store.Mutable();
  cfg.capture_fps = 0;
  cfg.audio_enabled = true;
  cfg.max_bitrate_kbps = 8000;
  cfg.window_width = 920;
  cfg.close_to_tray = true;

  EXPECT_TRUE(store.Load(temp_path));
  // Good keys applied, hostile keys kept their previous values.
  EXPECT_EQ(cfg.capture_fps, 45);
  EXPECT_FALSE(cfg.close_to_tray);
  EXPECT_TRUE(cfg.audio_enabled);
  EXPECT_EQ(cfg.max_bitrate_kbps, 8000u);
  EXPECT_EQ(cfg.window_width, 920);

  std::filesystem::remove(temp_path);
}

TEST(ConfigTest, PerDeviceProfilesPersistenceAndPresets) {
  ConfigGuard guard;
  std::string temp_path = "/tmp/castmirror_test_device_profiles.json";
  if (std::filesystem::exists(temp_path)) {
    std::filesystem::remove(temp_path);
  }

  auto& store = ConfigStore::Instance();
  auto& cfg = store.Mutable();

  DeviceProfile living_room;
  living_room.preset = QualityPreset::kCinema;
  living_room.bitrate_kbps = 16000;
  living_room.target_delay_ms = 400;
  living_room.target_fps = 60;
  cfg.SetDeviceProfile("dev-living-room", living_room);

  DeviceProfile bedroom;
  bedroom.preset = QualityPreset::kGame;
  bedroom.bitrate_kbps = 8000;
  bedroom.target_delay_ms = 150;
  bedroom.target_fps = 60;
  cfg.SetDeviceProfile("dev-bedroom", bedroom);

  EXPECT_TRUE(store.Save(temp_path));

  // Clear profiles in memory
  cfg.device_profiles.clear();
  EXPECT_FALSE(cfg.GetDeviceProfile("dev-living-room").has_value());

  // Load back
  EXPECT_TRUE(store.Load(temp_path));

  auto lr_loaded = cfg.GetDeviceProfile("dev-living-room");
  ASSERT_TRUE(lr_loaded.has_value());
  EXPECT_EQ(lr_loaded->preset, QualityPreset::kCinema);
  EXPECT_EQ(lr_loaded->bitrate_kbps, 16000u);
  EXPECT_EQ(lr_loaded->target_delay_ms, 400);

  auto br_loaded = cfg.GetDeviceProfile("dev-bedroom");
  ASSERT_TRUE(br_loaded.has_value());
  EXPECT_EQ(br_loaded->preset, QualityPreset::kGame);
  EXPECT_EQ(br_loaded->bitrate_kbps, 8000u);
  EXPECT_EQ(br_loaded->target_delay_ms, 150);

  std::filesystem::remove(temp_path);
}

TEST(ConfigTest, PreferredVideoCodecAndCaseInsensitivePresetsRoundTrip) {
  ConfigGuard guard;
  std::string temp_path = "/tmp/castmirror_test_codec_config.json";
  if (std::filesystem::exists(temp_path)) {
    std::filesystem::remove(temp_path);
  }

  EXPECT_EQ(QualityPresetFromString("high"), QualityPreset::kHigh);
  EXPECT_EQ(QualityPresetFromString("GAME"), QualityPreset::kGame);
  EXPECT_EQ(QualityPresetFromString("  cinema  "), QualityPreset::kCinema);
  EXPECT_EQ(VideoCodecFromString("vp8"), VideoCodec::kVP8);
  EXPECT_EQ(VideoCodecFromString("VP8"), VideoCodec::kVP8);
  EXPECT_EQ(VideoCodecFromString("unknown"), VideoCodec::kH264);

  auto& store = ConfigStore::Instance();
  auto& cfg = store.Mutable();
  cfg.preferred_video_codec = VideoCodec::kVP8;
  DeviceProfile prof;
  prof.preset = QualityPreset::kBalanced;
  prof.preferred_video_codec = VideoCodec::kVP8;
  cfg.SetDeviceProfile("dev-vp8", prof);

  const uint64_t rev_before_save = store.Revision();
  ASSERT_TRUE(store.Save(temp_path));
  EXPECT_GT(store.Revision(), rev_before_save);

  cfg.preferred_video_codec = VideoCodec::kH264;
  cfg.device_profiles.clear();
  const uint64_t rev_before_load = store.Revision();
  ASSERT_TRUE(store.Load(temp_path));
  EXPECT_GT(store.Revision(), rev_before_load);
  EXPECT_EQ(cfg.preferred_video_codec, VideoCodec::kVP8);

  auto loaded_prof = cfg.GetDeviceProfile("dev-vp8");
  ASSERT_TRUE(loaded_prof.has_value());
  EXPECT_EQ(loaded_prof->preferred_video_codec, VideoCodec::kVP8);

  // Non-object root JSON must be rejected cleanly.
  {
    std::ofstream bad(temp_path, std::ios::out | std::ios::trunc);
    bad << "[1, 2, 3]";
  }
  EXPECT_FALSE(store.Load(temp_path));

  std::filesystem::remove(temp_path);
}

// The .bak is the recovery copy Load() falls back to when config.json is torn,
// so refreshing it must not be the write that tears it: the old code copied
// straight onto the backup path, which truncates it, and a crash during that
// copy lost the last good file at exactly the moment it was needed. Same rule
// as the main file - sibling, sync, rename.
TEST(ConfigTest, SaveRefreshesBackupWithoutLeavingPartialFiles) {
  ConfigGuard guard;
  const std::string temp_path = "/tmp/castmirror_test_config_backup.json";
  const std::string bak_path = temp_path + ".bak";
  const std::string bak_tmp_path = bak_path + ".tmp";
  // error_code on every cleanup: a Windows handle left behind by an earlier
  // run must not turn into an exception from the test's own housekeeping.
  std::error_code ec;
  for (const auto& p : {temp_path, bak_path, bak_tmp_path, temp_path + ".tmp"}) {
    std::filesystem::remove(p, ec);
  }

  auto& store = ConfigStore::Instance();
  store.Mutable().last_device_name = "First";
  ASSERT_TRUE(store.Save(temp_path));
  store.Mutable().last_device_name = "Second";
  ASSERT_TRUE(store.Save(temp_path));

  // No half-written sibling survives a successful save either way.
  EXPECT_FALSE(std::filesystem::exists(bak_tmp_path));
  EXPECT_FALSE(std::filesystem::exists(temp_path + ".tmp"));

  // Each file is read in its own scope: the handle must be closed before the
  // cleanup below, because Windows refuses to delete a file that is still open
  // and the test then fails on a sharing violation instead of on Save().
  std::string bak_contents;
  {
    std::ifstream bak(bak_path);
    ASSERT_TRUE(bak.is_open());
    std::stringstream bak_text;
    bak_text << bak.rdbuf();
    bak_contents = bak_text.str();
  }
  // The backup holds the previous save, complete enough to parse again.
  EXPECT_NE(bak_contents.find("\"First\""), std::string::npos);

  std::string main_contents;
  {
    std::ifstream main_file(temp_path);
    ASSERT_TRUE(main_file.is_open());
    std::stringstream main_text;
    main_text << main_file.rdbuf();
    main_contents = main_text.str();
  }
  EXPECT_NE(main_contents.find("\"Second\""), std::string::npos);

  for (const auto& p : {temp_path, bak_path, bak_tmp_path}) {
    std::filesystem::remove(p, ec);
  }
}

// StartCasting writes the session's options back into the config, so a preset
// that derives its own playout delay must not overwrite a delay the user set.
// Before this, one Game cast replaced a hand-set 260ms with 150ms, and the next
// Balanced cast inherited the Game buffer.
TEST(ConfigTest, PresetDerivedDelayIsNotPersistedOverTheUsersChoice) {
  ConfigGuard guard;
  auto& store = ConfigStore::Instance();
  store.Mutable().target_delay_ms = 260;
  store.Mutable().quality_preset = QualityPreset::kBalanced;

  SessionOptions balanced = BuildSessionOptions(store.Get());
  EXPECT_EQ(balanced.target_delay_ms, 260);
  EXPECT_TRUE(ShouldPersistTargetDelayMs(balanced))
      << "a delay taken from the config is the user's own value";

  SessionOverrides game;
  game.preset = QualityPreset::kGame;
  SessionOptions game_opts = BuildSessionOptions(store.Get(), game);
  EXPECT_EQ(game_opts.target_delay_ms, 150) << "Game must still run the short buffer";
  EXPECT_FALSE(ShouldPersistTargetDelayMs(game_opts))
      << "150 here is derived from the preset, not chosen";

  SessionOverrides cinema;
  cinema.preset = QualityPreset::kCinema;
  SessionOptions cinema_opts = BuildSessionOptions(store.Get(), cinema);
  EXPECT_EQ(cinema_opts.target_delay_ms, 400);
  EXPECT_FALSE(ShouldPersistTargetDelayMs(cinema_opts));

  // An explicit --delay wins over the preset, and is a real choice, so it is
  // persisted.
  SessionOverrides explicit_delay;
  explicit_delay.preset = QualityPreset::kGame;
  explicit_delay.target_delay_ms = 320;
  SessionOptions explicit_opts = BuildSessionOptions(store.Get(), explicit_delay);
  EXPECT_EQ(explicit_opts.target_delay_ms, 320);
  EXPECT_TRUE(ShouldPersistTargetDelayMs(explicit_opts));

  // End to end on the persistence rule: a Game cast leaves 260 alone.
  if (ShouldPersistTargetDelayMs(game_opts))
    store.Mutable().target_delay_ms = game_opts.target_delay_ms;
  EXPECT_EQ(store.Get().target_delay_ms, 260);
  // A Balanced cast with the config's own value is a no-op too.
  if (ShouldPersistTargetDelayMs(balanced))
    store.Mutable().target_delay_ms = balanced.target_delay_ms;
  EXPECT_EQ(store.Get().target_delay_ms, 260);
  // A hand-set 320 does move it.
  if (ShouldPersistTargetDelayMs(explicit_opts))
    store.Mutable().target_delay_ms = explicit_opts.target_delay_ms;
  EXPECT_EQ(store.Get().target_delay_ms, 320);
}
