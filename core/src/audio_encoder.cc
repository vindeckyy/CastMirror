#include "castcore/audio_encoder.h"
#include "castcore/logger.h"
#include <opus/opus.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace castcore {

namespace {
// Matches Chromium media/cast/sender/audio_encoder.cc (3 frames at 10 ms).
constexpr int64_t kUnderrunSkipThresholdUs = 30000;
constexpr opus_int32 kRestrictedLowdelayFallbackLookahead = 120;
}  // namespace

class OpusAudioEncoder : public IAudioEncoder {
 public:
  OpusAudioEncoder() = default;

  ~OpusAudioEncoder() override { Cleanup(); }

  bool Initialize(const AudioEncoderConfig& config) override {
    Cleanup();
    if (config.sample_rate <= 0 || config.channels <= 0 || config.channels > 2) {
      LOG_ERROR << "Invalid Opus audio config: " << config.sample_rate << " Hz, " << config.channels
                << " ch";
      return false;
    }
    config_ = config;
    // Only Opus is implemented (see AudioEncoderFactory::Create), so record
    // what this encoder actually produces: GetConfig() reporting the codec the
    // caller asked for would let anything that picks a mime type from it label
    // Opus bytes as, say, AAC.
    config_.codec = AudioCodec::kOpus;

    int error = 0;
    encoder_ = opus_encoder_create(
        config_.sample_rate, config_.channels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    if (error != OPUS_OK || !encoder_) {
      LOG_ERROR << "Failed to create Opus encoder: " << opus_strerror(error);
      return false;
    }

    opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(config_.bitrate_bps));
    opus_encoder_ctl(encoder_, OPUS_SET_VBR(1));
    opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));

    opus_int32 lookahead = 0;
    if (opus_encoder_ctl(encoder_, OPUS_GET_LOOKAHEAD(&lookahead)) == OPUS_OK && lookahead > 0) {
      lookahead_samples_ = lookahead;
    } else {
      lookahead_samples_ = kRestrictedLowdelayFallbackLookahead;
    }
    lookahead_duration_ = std::chrono::microseconds(
        (static_cast<int64_t>(lookahead_samples_) * 1000000LL) / config_.sample_rate);

    next_frame_id_ = 0;
    rtp_clock_origin_ = {};
    rtp_clock_origin_set_ = false;
    has_emitted_ = false;
    next_rtp_timestamp_ = 0;
    expected_next_capture_time_ = {};

    LOG_INFO << "Initialized Opus Audio Encoder (" << config_.sample_rate << " Hz, "
             << config_.channels << " ch, " << (config_.bitrate_bps / 1000) << " kbps, "
             << "lookahead=" << lookahead_samples_ << " samples / " << lookahead_duration_.count()
             << " us)";

    return true;
  }

  bool Encode(const CapturedAudioFrame& frame, EncodedFrame& out_encoded_frame) override {
    if (!encoder_ || frame.pcm_data.empty() || frame.samples_per_channel <= 0) return false;
    if (frame.channels > 0 && frame.channels != config_.channels) return false;
    if (frame.sample_rate > 0 && frame.sample_rate != config_.sample_rate) return false;

    const size_t required_bytes = static_cast<size_t>(frame.samples_per_channel) *
                                  static_cast<size_t>(config_.channels) * sizeof(int16_t);
    if (frame.pcm_data.size() < required_bytes) {
      return false;
    }

    const int16_t* pcm = reinterpret_cast<const int16_t*>(frame.pcm_data.data());
    int samples_per_channel = frame.samples_per_channel;

    std::vector<uint8_t> encoded_buffer(4000);
    opus_int32 bytes_encoded = opus_encode(encoder_,
                                           pcm,
                                           samples_per_channel,
                                           encoded_buffer.data(),
                                           static_cast<opus_int32>(encoded_buffer.size()));

    if (bytes_encoded < 0) {
      LOG_ERROR << "Opus encode failed: " << opus_strerror(bytes_encoded);
      return false;
    }

    const auto raw_capture = frame.timestamp - lookahead_duration_;
    if (!rtp_clock_origin_set_) {
      rtp_clock_origin_ = raw_capture;
      rtp_clock_origin_set_ = true;
    }
    const auto effective_capture = std::max(raw_capture, rtp_clock_origin_);

    if (!has_emitted_) {
      const int64_t origin_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                    effective_capture - rtp_clock_origin_)
                                    .count();
      const int64_t whole_s = origin_us / 1000000LL;
      const int64_t rem_us = origin_us % 1000000LL;
      const int64_t start_samples =
          whole_s * static_cast<int64_t>(config_.sample_rate) +
          (rem_us * static_cast<int64_t>(config_.sample_rate)) / 1000000LL;
      next_rtp_timestamp_ = static_cast<uint32_t>(static_cast<uint64_t>(start_samples));
      has_emitted_ = true;
    } else {
      const int64_t gap_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                 effective_capture - expected_next_capture_time_)
                                 .count();
      if (gap_us > kUnderrunSkipThresholdUs) {
        const double gap_samples =
            (static_cast<double>(gap_us) * static_cast<double>(config_.sample_rate)) / 1000000.0;
        const int64_t missed_samples = std::llround(gap_samples);
        if (missed_samples > 0) {
          next_rtp_timestamp_ += static_cast<uint32_t>(static_cast<uint64_t>(missed_samples));
        }
      }
    }

    const uint32_t current_fid = next_frame_id_++;
    const uint32_t rtp_ts = next_rtp_timestamp_;
    next_rtp_timestamp_ += static_cast<uint32_t>(samples_per_channel);

    const int64_t frame_dur_us =
        (1000000LL * static_cast<int64_t>(samples_per_channel)) / config_.sample_rate;
    expected_next_capture_time_ = effective_capture + std::chrono::microseconds(frame_dur_us);

    out_encoded_frame.dependency = FrameDependency::kKeyFrame;
    out_encoded_frame.frame_id = current_fid;
    out_encoded_frame.referenced_frame_id = current_fid;
    out_encoded_frame.rtp_timestamp = rtp_ts;
    out_encoded_frame.capture_time = effective_capture;
    int delay_ms = config_.playout_delay_ms > 0 ? config_.playout_delay_ms : 200;
    out_encoded_frame.playout_delay = std::chrono::milliseconds(delay_ms);

    out_encoded_frame.data.assign(encoded_buffer.data(), encoded_buffer.data() + bytes_encoded);

    return true;
  }

  const AudioEncoderConfig& GetConfig() const override { return config_; }

  int64_t GetLookaheadUs() const override { return lookahead_duration_.count(); }

  std::chrono::steady_clock::time_point GetExpectedNextCaptureTime() const override {
    return expected_next_capture_time_;
  }

  void SetBitrate(int bitrate_bps) override {
    if (bitrate_bps <= 0) {
      return;
    }
    config_.bitrate_bps = bitrate_bps;
    if (encoder_) {
      opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(bitrate_bps));
    }
  }

  void SetClockOrigin(std::chrono::steady_clock::time_point origin) override {
    rtp_clock_origin_ = origin;
    rtp_clock_origin_set_ = true;
  }

 private:
  void Cleanup() {
    if (encoder_) {
      opus_encoder_destroy(encoder_);
      encoder_ = nullptr;
    }
    next_frame_id_ = 0;
    rtp_clock_origin_ = {};
    rtp_clock_origin_set_ = false;
    has_emitted_ = false;
    next_rtp_timestamp_ = 0;
    expected_next_capture_time_ = {};
    lookahead_samples_ = 0;
    lookahead_duration_ = {};
  }

  AudioEncoderConfig config_;
  OpusEncoder* encoder_ = nullptr;
  uint32_t next_frame_id_ = 0;
  std::chrono::steady_clock::time_point rtp_clock_origin_{};
  bool rtp_clock_origin_set_ = false;
  bool has_emitted_ = false;
  uint32_t next_rtp_timestamp_ = 0;
  std::chrono::steady_clock::time_point expected_next_capture_time_{};
  opus_int32 lookahead_samples_ = 0;
  std::chrono::microseconds lookahead_duration_{};
};

std::unique_ptr<IAudioEncoder> AudioEncoderFactory::Create(AudioCodec codec) {
  if (codec != AudioCodec::kOpus) {
    LOG_WARN << "Audio codec " << AudioCodecToString(codec)
             << " is not supported; falling back to Opus";
  }
  return std::make_unique<OpusAudioEncoder>();
}

}  // namespace castcore
