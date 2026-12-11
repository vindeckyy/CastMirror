#ifndef CASTCORE_AUDIO_ENCODER_H_
#define CASTCORE_AUDIO_ENCODER_H_

#include "castcore/types.h"
#include <vector>
#include <memory>
#include <chrono>
#include <cstdint>

namespace castcore {

struct AudioEncoderConfig {
  int sample_rate = 48000;
  int channels = 2;
  int bitrate_bps = 192000;
  AudioCodec codec = AudioCodec::kOpus;
  int playout_delay_ms = 200;
};

class IAudioEncoder {
 public:
  virtual ~IAudioEncoder() = default;

  virtual bool Initialize(const AudioEncoderConfig& config) = 0;
  virtual bool Encode(const CapturedAudioFrame& frame, EncodedFrame& out_encoded_frame) = 0;
  virtual void SetBitrate(int bitrate_bps) = 0;

  // Set a shared clock origin for RTP timestamp generation. See
  // IVideoEncoder::SetClockOrigin for details.
  virtual void SetClockOrigin(std::chrono::steady_clock::time_point origin) = 0;

  virtual const AudioEncoderConfig& GetConfig() const = 0;

  // Returns the encoder's algorithmic lookahead in microseconds (already
  // subtracted from emitted capture_time).
  virtual int64_t GetLookaheadUs() const { return 0; }

  // Returns the expected capture_time of the next contiguous audio frame.
  virtual std::chrono::steady_clock::time_point GetExpectedNextCaptureTime() const { return {}; }
};

class AudioEncoderFactory {
 public:
  static std::unique_ptr<IAudioEncoder> Create(AudioCodec codec = AudioCodec::kOpus);
};

}  // namespace castcore

#endif  // CASTCORE_AUDIO_ENCODER_H_
