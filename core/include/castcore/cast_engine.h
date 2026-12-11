#ifndef CASTCORE_CAST_ENGINE_H_
#define CASTCORE_CAST_ENGINE_H_

#include "castcore/types.h"
#include "castcore/state_machine.h"
#include "castcore/config.h"
#include "castcore/device_discovery.h"
#include "castcore/display_capture.h"
#include "castcore/cast_session.h"

#include <memory>
#include <vector>
#include <string>
#include <functional>
#include <mutex>
#include <atomic>

namespace castcore {

class CastEngine {
 public:
  using DevicesChangedCallback = std::function<void(const std::vector<CastDevice>& devices)>;
  using StateChangedCallback = std::function<void(SessionState old_state, SessionState new_state,
                                                  const std::string& message)>;
  using StatsUpdatedCallback = std::function<void(const StreamStats& stats)>;

  static CastEngine& Instance();

  bool Initialize();
  void Shutdown();

  void StartDiscovery();
  void StopDiscovery();

  std::vector<CastDevice> GetDevices() const;
  std::vector<DisplayInfo> GetDisplays() const;
  std::vector<WindowInfo> GetWindows() const;
  bool WindowCaptureSupported() const;

  bool StartCasting(const std::string& device_id, int display_id = 0,
                    QualityPreset preset = QualityPreset::kAuto, bool audio_enabled = true,
                    uint32_t bitrate_kbps = 0);

  bool StartCasting(const std::string& device_id, int display_id, const SessionOptions& options);

  // Source-aware entry point: capture a monitor or a single window. Sets
  // options.source and delegates to the (device, display_id, options) overload.
  bool StartCasting(const std::string& device_id, const CaptureSource& source,
                    const SessionOptions& options);

  bool StartCastingLastDevice();
  // Same as above with CLI/GUI overrides layered over the saved config, for a
  // front-end that only overrides what the user typed this run.
  bool StartCastingLastDevice(const SessionOverrides& overrides);
  void StopCasting();

  void SetLiveVideoBitrateKbps(uint32_t kbps);
  void SetLiveAudioBitrateBps(uint32_t bps);
  void SetFreezeStream(bool freeze);
  bool IsStreamFrozen() const;
  void SetLiveAudioMuted(bool muted);
  bool IsLiveAudioMuted() const;
  void SetPlayoutDelayMs(int delay_ms);
  void SetAdaptiveResolutionChangeAllowed(bool allow);

  SessionState GetState() const;
  StreamStats GetStats() const;
  const AppConfig& GetConfig() const;
  std::string GetLastError() const;

  void SetOnDevicesChanged(DevicesChangedCallback callback);
  void SetOnStateChanged(StateChangedCallback callback);
  void SetOnStatsUpdated(StatsUpdatedCallback callback);

  StateMachine& GetStateMachine() { return state_machine_; }
  DeviceDiscovery& GetDiscovery() { return discovery_; }

 private:
  CastEngine();
  ~CastEngine();

  StateMachine state_machine_;
  DeviceDiscovery discovery_;
  // shared so Start()/Stop() can run without holding engine_mutex_ (session
  // callbacks re-enter the engine) while the object stays alive.
  std::shared_ptr<CastSession> active_session_;
  std::shared_ptr<CastSession> CurrentSession() const;
  mutable std::mutex engine_mutex_;
  mutable std::mutex callbacks_mutex_;
  mutable std::mutex start_mutex_;
  uint64_t stop_epoch_ = 0;  // guarded by engine_mutex_

  DevicesChangedCallback devices_cb_;
  StateChangedCallback state_cb_;
  StatsUpdatedCallback stats_cb_;

  std::string last_error_;
  std::atomic<bool> is_initialized_{false};
  std::mutex init_mutex_;
};

}  // namespace castcore

#endif  // CASTCORE_CAST_ENGINE_H_
