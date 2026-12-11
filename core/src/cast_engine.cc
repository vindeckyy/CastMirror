#include "castcore/cast_engine.h"
#include "castcore/video_encoder.h"
#include "castcore/logger.h"
#include <csignal>
#include <filesystem>
#include <cstdlib>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
namespace castcore {

namespace {

std::string CastmirrorConfigDir() {
  const char* override_dir = std::getenv("CASTMIRROR_CONFIG_DIR");
  if (override_dir && override_dir[0] != '\0') {
    return override_dir;
  }
#if defined(_WIN32)
  const char* appdata = std::getenv("APPDATA");
  std::string home_dir = appdata ? appdata : "C:\\ProgramData";
  return home_dir + "\\CastMirror";
#else
  const char* home = std::getenv("HOME");
  std::string home_dir = home ? home : "/tmp";
  return home_dir + "/.config/castmirror";
#endif
}

void EnterSessionLogging() {
  std::string dir = CastmirrorConfigDir();
  try {
    std::filesystem::create_directories(dir);
  } catch (...) {}
#if defined(_WIN32)
  Logger::Instance().SetSessionFileLogging(dir + "\\castmirror-session.log");
#else
  Logger::Instance().SetSessionFileLogging(dir + "/castmirror-session.log");
#endif
  Logger::Instance().SetMinLevel(LogLevel::kDebug);
}

void LeaveSessionLogging() {
  Logger::Instance().SetMinLevel(LogLevel::kInfo);
  Logger::Instance().ClearSessionFileLogging();
}

}  // namespace

CastEngine& CastEngine::Instance() {
  static CastEngine instance;
  return instance;
}

CastEngine::CastEngine() {
  // Function-local statics are destroyed in reverse order of construction. The destructor runs
  // Shutdown(), which saves the config and logs, so those singletons must be built first to
  // outlive the engine. Without this, exit after a test run read a freed config path.
  (void)ConfigStore::Instance();
  (void)Logger::Instance();
  state_machine_.RegisterCallback(
      [this](SessionState old_s, SessionState new_s, const std::string& msg) {
        StateChangedCallback cb;
        {
          std::lock_guard<std::mutex> lock(callbacks_mutex_);
          cb = state_cb_;
        }
        if (cb) {
          cb(old_s, new_s, msg);
        }
      });

  discovery_.SetCallback([this](const std::vector<CastDevice>& devices) {
    DevicesChangedCallback cb;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      cb = devices_cb_;
    }
    if (cb) {
      cb(devices);
    }
  });
}

CastEngine::~CastEngine() {
  Shutdown();
}

bool CastEngine::Initialize() {
#if !defined(_WIN32)
  std::signal(SIGPIPE, SIG_IGN);
#endif
  // One caller does the work; a concurrent caller waits for it instead of
  // returning true while discovery and logging are still half set up.
  std::lock_guard<std::mutex> init_lock(init_mutex_);
  if (is_initialized_.load()) return true;
  struct Publish {
    std::atomic<bool>& flag;
    ~Publish() { flag = true; }
  } publish{is_initialized_};

  std::string dir_path = CastmirrorConfigDir();
#if defined(_WIN32)
  std::string log_file = dir_path + "\\castmirror.log";
#else
  std::string log_file = dir_path + "/castmirror.log";
#endif

  try {
    std::filesystem::create_directories(dir_path);
  } catch (...) {}

  Logger::Instance().SetFileLogging(log_file);
  Logger::Instance().SetMinLevel(LogLevel::kInfo);

  LOG_INFO << "Initializing CastEngine (Logging to " << log_file << ")...";
  ConfigStore::Instance().Load();
  // Wire structured diagnostics JSON sidecar opt-in via Config flag verbose_json (default false)
  // Also respect env var CASTMIRROR_VERBOSE_JSON=1 for CI/benchmarks
  {
    const auto& cfg = ConfigStore::Instance().Get();
    bool want_json = cfg.verbose_json_logging;
    const char* env = std::getenv("CASTMIRROR_VERBOSE_JSON");
    if (env &&
        (std::string(env) == "1" || std::string(env) == "true" || std::string(env) == "TRUE")) {
      want_json = true;
    }
    if (want_json) {
      Logger::Instance().SetVerboseJsonEnabled(true);
      // Ensure sidecar file is initialized at default path
      Logger::Instance().SetJsonLogging(Logger::GetDefaultJsonPath());
    }
  }
  discovery_.Start();
  return true;
}

void CastEngine::Shutdown() {
  std::lock_guard<std::mutex> init_lock(init_mutex_);
  if (!is_initialized_.exchange(false)) return;

  LOG_INFO << "Shutting down CastEngine...";
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    ++stop_epoch_;
  }
  StopCasting();
  discovery_.Stop();
  // StopCasting() posts the session's hardware encoder to the release worker,
  // where freeing it costs ~250 ms. Wait for that here rather than letting it
  // run while the process starts destroying statics.
  DrainEncoderReleases();
  // A failed cast leaves the shared machine at Failed so the UI can report the
  // error, and CastSession::Stop() has no business clearing it while a newer
  // session may own the machine. Once the engine is torn down, though, no
  // session is left to own that state: the next Initialize() must present a
  // fresh Idle engine, which is what the C API's init contract asserts.
  if (state_machine_.GetState() != SessionState::kIdle) {
    state_machine_.TransitionTo(SessionState::kIdle, "Engine shut down");
  }
  ConfigStore::Instance().Save();
}

void CastEngine::StartDiscovery() {
  discovery_.Start();
}

void CastEngine::StopDiscovery() {
  discovery_.Stop();
}

std::vector<CastDevice> CastEngine::GetDevices() const {
  return discovery_.GetDevices();
}

std::vector<DisplayInfo> CastEngine::GetDisplays() const {
  auto capturer = DisplayCaptureFactory::Create();
  if (!capturer) return {};
  return capturer->EnumerateDisplays();
}

std::vector<WindowInfo> CastEngine::GetWindows() const {
  auto capturer = DisplayCaptureFactory::Create();
  if (!capturer) return {};
  return capturer->EnumerateWindows();
}

bool CastEngine::WindowCaptureSupported() const {
  auto capturer = DisplayCaptureFactory::Create();
  if (!capturer) return false;
  return capturer->SupportsWindowCapture();
}

bool CastEngine::StartCasting(const std::string& device_id, int display_id, QualityPreset preset,
                              bool audio_enabled, uint32_t bitrate_kbps) {
  SessionOverrides overrides;
  overrides.preset = preset;
  overrides.enable_audio = audio_enabled;
  overrides.video_bitrate_kbps = bitrate_kbps;
  return StartCasting(
      device_id, display_id, BuildSessionOptions(ConfigStore::Instance().Get(), overrides));
}

bool CastEngine::StartCasting(const std::string& device_id, int display_id,
                              const SessionOptions& options) {
  uint64_t entry_stop_epoch = 0;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    entry_stop_epoch = stop_epoch_;
  }

  auto dev_opt = discovery_.FindDeviceById(device_id);
  if (!dev_opt.has_value()) {
    dev_opt = discovery_.FindDeviceByIp(device_id);
  }

  if (!dev_opt.has_value()) {
    const auto& cfg = ConfigStore::Instance().Get();
    struct sockaddr_in sa{};
    if (inet_pton(AF_INET, device_id.c_str(), &sa.sin_addr) > 0) {
      CastDevice d;
      d.id = device_id;
      d.name = (!cfg.last_device_name.empty() && cfg.last_device_ip == device_id)
                   ? cfg.last_device_name
                   : ("Cast Device (" + device_id + ")");
      d.model_name = "Chromecast";
      d.ip_address = device_id;
      d.port = 8009;
      d.capabilities = kCapVideoOut | kCapAudioOut;
      d.status = DeviceStatus::kReady;
      discovery_.AddOrUpdateDevice(d);
      dev_opt = d;
    } else if (!cfg.last_device_ip.empty() &&
               (device_id == cfg.last_device_id || device_id == cfg.last_device_name)) {
      CastDevice d;
      d.id = cfg.last_device_id.empty() ? cfg.last_device_ip : cfg.last_device_id;
      d.name = cfg.last_device_name.empty() ? cfg.last_device_ip : cfg.last_device_name;
      d.model_name = "Chromecast";
      d.ip_address = cfg.last_device_ip;
      d.port = 8009;
      d.capabilities = kCapVideoOut | kCapAudioOut;
      d.status = DeviceStatus::kReady;
      discovery_.AddOrUpdateDevice(d);
      dev_opt = d;
    }
  }

  if (!dev_opt.has_value()) {
    const std::string err =
        "Target device not found: " + device_id + ". Please verify the TV is online or add by IP.";
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      last_error_ = err;
    }
    LOG_ERROR << err;
    return false;
  }
  CastDevice dev = dev_opt.value();
  const bool custom_endpoint =
      dev.model_name == "Custom Chromecast" || dev.ip_address.rfind("127.", 0) == 0;
  if (!custom_endpoint && dev.port != 8009 && dev.port != 8008) {
    LOG_WARN << "Correcting stale Cast control port " << dev.port << " -> 8009 for "
             << dev.ip_address;
    dev.port = 8009;
    discovery_.AddOrUpdateDevice(dev);
  }

  // Cancel any in-flight start or active session outside start_mutex_ and
  // engine_mutex_ (Stop() fires state callbacks and unblocks Start()), then
  // serialize session construction/start so two concurrent StartCasting() calls
  // never race on StateMachine or session logging.
  {
    std::shared_ptr<CastSession> previous;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      previous = std::move(active_session_);
    }
    if (previous) previous->Stop();
  }
  std::lock_guard<std::mutex> start_lock(start_mutex_);
  {
    std::shared_ptr<CastSession> previous;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      previous = std::move(active_session_);
    }
    if (previous) previous->Stop();
  }

  auto& cfg = ConfigStore::Instance().Mutable();
  cfg.last_device_id = dev.id;
  cfg.last_device_name = dev.name;
  cfg.last_device_ip = dev.ip_address;
  cfg.last_display_id = display_id;
  // Persist the capture source so "Cast to last" can rebuild it. When the
  // caller passed an explicit options.source we record it; otherwise this is
  // a Monitor source derived from display_id (legacy path).
  CaptureSource persisted_source =
      options.source.value_or(CaptureSource{CaptureSourceKind::kMonitor, display_id, ""});
  cfg.last_source_kind = CaptureSourceKindToString(persisted_source.kind);
  cfg.last_source_id = persisted_source.id;
  cfg.last_source_name = persisted_source.name;
  cfg.quality_preset = options.preset;
  cfg.audio_enabled = options.enable_audio;
  cfg.capture_fps = options.capture_fps;
  cfg.audio_bitrate_bps = options.audio_bitrate_bps;
  cfg.silence_host_speakers = options.silence_host_speakers;
  cfg.adaptive_enabled = options.adaptive_enabled;
  if (ShouldPersistTargetDelayMs(options)) {
    cfg.target_delay_ms = options.target_delay_ms;
  }
  if (options.video_bitrate_kbps > 0) {
    cfg.SetPresetBitrateKbps(options.preset, options.video_bitrate_kbps);
    cfg.max_bitrate_kbps = options.video_bitrate_kbps;
  }
  ConfigStore::Instance().Save();

  EnterSessionLogging();
  auto session = std::make_shared<CastSession>(state_machine_);
  session->SetDeviceLookup([this](const std::string& id, const std::string& ip) {
    auto d = discovery_.FindDeviceById(id);
    if (!d) d = discovery_.FindDeviceByIp(ip);
    return d;
  });
  session->SetErrorCallback([this](const std::string& err) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    last_error_ = err;
  });
  {
    std::lock_guard<std::mutex> clock(callbacks_mutex_);
    last_error_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    if (stop_epoch_ != entry_stop_epoch) {
      LOG_INFO
          << "StartCasting cancelled by concurrent StopCasting/Shutdown before session publish";
      LeaveSessionLogging();
      return false;
    }
    active_session_ = session;
  }

  // Start() blocks for the whole connect/negotiate; StopCasting() can cancel
  // it from another thread because `session` keeps the object alive here.
  bool ok = session->Start(dev, display_id, options);
  if (!ok) {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    if (active_session_ == session) {
      active_session_.reset();
      LeaveSessionLogging();
    }
  }
  return ok;
}

bool CastEngine::StartCasting(const std::string& device_id, const CaptureSource& source,
                              const SessionOptions& options) {
  SessionOptions opts = options;
  opts.source = source;
  // For Monitor sources, pass source.id as the legacy display_id so backends
  // that only implement Start(int,int) keep working. For Window sources the
  // display_id is unused by source-aware backends.
  return StartCasting(device_id, source.id, opts);
}

bool CastEngine::StartCastingLastDevice() {
  return StartCastingLastDevice(SessionOverrides{});
}

bool CastEngine::StartCastingLastDevice(const SessionOverrides& overrides) {
  const auto& cfg = ConfigStore::Instance().Get();
  if (cfg.last_device_id.empty() && cfg.last_device_ip.empty()) {
    const std::string err = "No previous Cast device found in config.";
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      last_error_ = err;
    }
    LOG_WARN << err;
    return false;
  }

  std::string target = !cfg.last_device_id.empty() ? cfg.last_device_id : cfg.last_device_ip;
  SessionOptions options = BuildSessionOptions(cfg, overrides);

  // Rebuild the last capture source. For windows the persisted id is not
  // stable across restarts, so try to re-resolve by name; if not found, fall
  // back to the last monitor so "Cast to last" never silently targets a
  // stale window handle.
  CaptureSourceKind last_kind = CaptureSourceKindFromString(cfg.last_source_kind);
  if (last_kind == CaptureSourceKind::kWindow && !cfg.last_source_name.empty()) {
    auto windows = GetWindows();
    bool found = false;
    for (const auto& w : windows) {
      if (w.title == cfg.last_source_name) {
        options.source =
            CaptureSource{CaptureSourceKind::kWindow, w.id, w.title, w.x, w.y, w.width, w.height};
        found = true;
        break;
      }
    }
    if (!found) {
      LOG_WARN << "Last-cast window '" << cfg.last_source_name
               << "' is no longer open; falling back to monitor " << cfg.last_display_id;
      options.source = CaptureSource{CaptureSourceKind::kMonitor, cfg.last_display_id, ""};
    }
    return StartCasting(target, options.source->id, options);
  }
  // Monitor (default): use the legacy display_id path.
  return StartCasting(target, cfg.last_display_id, options);
}

std::shared_ptr<CastSession> CastEngine::CurrentSession() const {
  std::lock_guard<std::mutex> lock(engine_mutex_);
  return active_session_;
}

void CastEngine::StopCasting() {
  // Detach first, stop outside the lock: Stop() fires state callbacks that may
  // call back into the engine, and a concurrent Start() still holds its own
  // reference so the session cannot be freed underneath it.
  std::shared_ptr<CastSession> session;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    ++stop_epoch_;
    session = std::move(active_session_);
  }
  if (session) {
    session->Stop();
  }
  LeaveSessionLogging();
}

void CastEngine::SetLiveVideoBitrateKbps(uint32_t kbps) {
  if (auto session = CurrentSession()) {
    session->SetLiveVideoBitrateKbps(kbps);
  }
  auto& cfg = ConfigStore::Instance().Mutable();
  cfg.SetPresetBitrateKbps(cfg.quality_preset, kbps);
  cfg.max_bitrate_kbps = kbps;
  ConfigStore::Instance().Save();
}

void CastEngine::SetLiveAudioBitrateBps(uint32_t bps) {
  if (auto session = CurrentSession()) {
    session->SetLiveAudioBitrateBps(bps);
  }
  ConfigStore::Instance().Mutable().audio_bitrate_bps = bps;
  ConfigStore::Instance().Save();
}

void CastEngine::SetFreezeStream(bool freeze) {
  if (auto session = CurrentSession()) {
    session->SetStreamFrozen(freeze);
  }
}

bool CastEngine::IsStreamFrozen() const {
  if (auto session = CurrentSession()) {
    return session->IsStreamFrozen();
  }
  return false;
}

void CastEngine::SetLiveAudioMuted(bool muted) {
  if (auto session = CurrentSession()) {
    session->SetAudioMuted(muted);
  }
}

bool CastEngine::IsLiveAudioMuted() const {
  if (auto session = CurrentSession()) {
    return session->IsAudioMuted();
  }
  return false;
}

void CastEngine::SetPlayoutDelayMs(int delay_ms) {
  if (auto session = CurrentSession()) {
    session->SetPlayoutDelayMs(delay_ms);
  }
}

void CastEngine::SetAdaptiveResolutionChangeAllowed(bool allow) {
  if (auto session = CurrentSession()) {
    session->SetAdaptiveResolutionChangeAllowed(allow);
  }
}

SessionState CastEngine::GetState() const {
  return state_machine_.GetState();
}

StreamStats CastEngine::GetStats() const {
  if (auto session = CurrentSession()) {
    return session->GetStats();
  }
  return StreamStats{};
}

const AppConfig& CastEngine::GetConfig() const {
  return ConfigStore::Instance().Get();
}

std::string CastEngine::GetLastError() const {
  std::lock_guard<std::mutex> lock(callbacks_mutex_);
  return last_error_;
}

void CastEngine::SetOnDevicesChanged(DevicesChangedCallback callback) {
  std::lock_guard<std::mutex> lock(callbacks_mutex_);
  devices_cb_ = std::move(callback);
}

void CastEngine::SetOnStateChanged(StateChangedCallback callback) {
  std::lock_guard<std::mutex> lock(callbacks_mutex_);
  state_cb_ = std::move(callback);
}

void CastEngine::SetOnStatsUpdated(StatsUpdatedCallback callback) {
  std::lock_guard<std::mutex> lock(callbacks_mutex_);
  stats_cb_ = std::move(callback);
}

}  // namespace castcore
