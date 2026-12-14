#ifndef CASTCORE_AUDIO_CAPTURE_H_
#define CASTCORE_AUDIO_CAPTURE_H_

#include "castcore/types.h"
#include <vector>
#include <memory>
#include <functional>

namespace castcore {

class IAudioCapture {
 public:
  using AudioCallback = std::function<void(const CapturedAudioFrame& frame)>;

  virtual ~IAudioCapture() = default;

  virtual bool Start(int sample_rate = 48000, int channels = 2) = 0;
  virtual void Stop() = 0;
  virtual bool IsCapturing() const = 0;
  // Advisory: silence local playback while capturing. Honoured on PipeWire,
  // where the sink monitor has its own volume. Windows WASAPI and real
  // PulseAudio ignore it: there the monitor tap follows the sink volume, so
  // turning the sink down would silence the captured stream too.
  virtual void SetHostSilence(bool silence) { (void)silence; }
  // Capture only this process (and the processes it starts) instead of everything
  // the PC plays. 0, the default, means the whole system. Set before Start().
  virtual void SetTargetProcess(uint32_t pid) { (void)pid; }
  // Manual A/V sync offset in milliseconds (clamped [-500, +500]). Positive
  // values shift audio timestamps forward so audio plays later on the receiver.
  virtual void SetAudioSyncOffsetMs(int offset_ms) { (void)offset_ms; }
  // When true, compensates host sink playout buffer latency on loopback capture
  // (e.g., Bluetooth/HDMI speakers when local video players sync to the sink).
  virtual void SetCompensateHostSinkLatency(bool compensate) { (void)compensate; }

  virtual void SetAudioCallback(AudioCallback callback) = 0;
};

class AudioCaptureFactory {
 public:
  static std::unique_ptr<IAudioCapture> Create();
  static std::unique_ptr<IAudioCapture> CreateSynthetic();
};

}  // namespace castcore

#endif  // CASTCORE_AUDIO_CAPTURE_H_
