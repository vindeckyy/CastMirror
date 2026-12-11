#ifndef CASTCORE_CAST_SESSION_H_
#define CASTCORE_CAST_SESSION_H_

#include "castcore/types.h"
#include "castcore/state_machine.h"
#include "castcore/cast_channel.h"
#include "castcore/mirroring_negotiator.h"
#include "castcore/frame_crypto.h"
#include "castcore/rtp_packetizer.h"
#include "castcore/cast_transport.h"
#include "castcore/display_capture.h"
#include "castcore/audio_capture.h"
#include "castcore/video_encoder.h"
#include "castcore/audio_encoder.h"
#include "castcore/adaptive_controller.h"
#include "castcore/session_recovery.h"

#include <memory>
#include <mutex>
#include <atomic>
#include <array>
#include <thread>
#include <condition_variable>
#include <optional>
#include <chrono>

namespace castcore {

class CastSession {
 public:
  using ErrorCallback = std::function<void(const std::string& error_message)>;
  using DeviceLookupCallback =
      std::function<std::optional<CastDevice>(const std::string& id, const std::string& ip)>;

  CastSession(StateMachine& state_machine);
  ~CastSession();

  void SetDeviceLookup(DeviceLookupCallback callback);
  bool Start(const CastDevice& device, int display_id, QualityPreset preset,
             bool enable_audio = true, VideoCodec video_codec = VideoCodec::kH264,
             uint32_t bitrate_kbps = 0);

  bool Start(const CastDevice& device, int display_id, const SessionOptions& options);

  void Stop();
  bool IsActive() const;

  StreamStats GetStats() const;
  void SetErrorCallback(ErrorCallback callback);
  void SetLiveVideoBitrateKbps(uint32_t kbps);
  void SetLiveAudioBitrateBps(uint32_t bps);
  void SetStreamFrozen(bool freeze);
  bool IsStreamFrozen() const;
  void SetAudioMuted(bool muted);
  bool IsAudioMuted() const;
  void SetPlayoutDelayMs(int delay_ms);
  void SetAdaptiveResolutionChangeAllowed(bool allow);

 private:
  void OnChannelMessage(const std::string& ns, const std::string& payload,
                        const std::string& src_id, const std::string& dest_id);
  void OnChannelStatus(bool is_connected, const std::string& error_msg);

  void HandleReceiverStatus(const std::string& payload);
  void HandleWebrtcMessage(const std::string& payload);

  bool NegotiateControlPlane();
  bool StartStreamingMedia();
  void StopMediaPipeline();
  void RequestReconnect(const std::string& reason);
  void QueueCapturedVideoFrame(CapturedVideoFrame frame);
  void VideoEncodeLoop();
  void ProcessVideoFrame(const CapturedVideoFrame& frame);
  void ProcessAudioFrame(const CapturedAudioFrame& frame);
  // Shared audio-frame body. allow_mute_check is false only for frames built by
  // InjectSilenceAudioFrame(), which breaks the ProcessAudioFrame <->
  // InjectSilenceAudioFrame recursion that otherwise overflows the stack while
  // muted (silence is encoded directly, without re-entering the mute branch).
  void ProcessAudioFrameInternal(const CapturedAudioFrame& frame, bool allow_mute_check);

  void AdaptationLoop();
  void HandleFatalFailure();
  void FailSession(const std::string& reason);
  void InjectSilenceAudioFrame();
  void MaybeLogSessionStats();
  // Feeds the local encode pipeline's p90 frame time and capture-drop ratio to
  // the adaptive controller, so a machine that cannot encode a rung steps down
  // before the picture stutters.
  void EvaluateEncodePressure();
  void RecordVideoPipelineTime(std::chrono::steady_clock::time_point started);
  // Accumulates the difference between the most recent audio and video
  // *capture* timestamps so A/V sync can be observed in the session log.
  void SampleAvCaptureOffset();

  std::shared_ptr<CastChannel> Channel() const;
  std::shared_ptr<IDisplayCapture> DisplayCapture() const;

  DeviceLookupCallback device_lookup_;
  std::atomic<bool> media_stopped_for_reconnect_{false};
  StateMachine& state_machine_;

  CastDevice target_device_;
  CaptureSource source_{CaptureSourceKind::kMonitor, 0, ""};
  SessionOptions options_;
  QualityPreset preset_ = QualityPreset::kAuto;
  bool enable_audio_ = true;
  VideoCodec video_codec_ = VideoCodec::kH264;
  uint32_t bitrate_override_kbps_ = 0;

  mutable std::mutex channel_mutex_;
  std::shared_ptr<CastChannel> cast_channel_;
  // The send-path objects are shared_ptr so the encode/capture/adaptation
  // threads can take a snapshot under pipeline_ptr_mutex_ and keep using it
  // even if StopMediaPipeline() resets the members meanwhile.
  std::shared_ptr<CastTransport> transport_;
  std::shared_ptr<IDisplayCapture> display_capture_;
  std::unique_ptr<IAudioCapture> audio_capture_;
  std::unique_ptr<IVideoEncoder> video_encoder_;
  std::unique_ptr<IAudioEncoder> audio_encoder_;
  std::shared_ptr<FrameCrypto> video_crypto_;
  std::shared_ptr<FrameCrypto> audio_crypto_;
  std::shared_ptr<RtpPacketizer> video_packetizer_;
  std::shared_ptr<RtpPacketizer> audio_packetizer_;
  mutable std::mutex pipeline_ptr_mutex_;
  // Serialises the audio encoder and packetizer: the capture thread and the
  // adaptation thread (silence keepalive) both feed them, and the UI retunes
  // the bitrate.
  std::mutex audio_mutex_;
  std::shared_ptr<CastTransport> Transport() const;
  AdaptiveController adaptive_controller_;
  SessionRecovery recovery_;

  StreamEncryptionKeys video_keys_;
  StreamEncryptionKeys audio_keys_;
  NegotiatedSessionParams negotiated_params_;
  StreamStats current_stats_;

  std::string app_session_id_;
  std::string app_transport_id_;
  int offer_seq_num_ = 1001;

  std::atomic<bool> is_streaming_{false};
  std::atomic<bool> stop_requested_{false};
  // True while Start() is on its way to Streaming; see the note in Start().
  std::atomic<bool> starting_{false};
  std::thread::id start_thread_id_{};

  std::recursive_mutex stop_mutex_;
  bool stopped_ = false;

  mutable std::mutex callbacks_mutex_;
  mutable std::mutex params_mutex_;
  std::mutex cv_mutex_;
  std::condition_variable cv_;
  bool answer_received_ = false;
  bool launch_received_ = false;
  bool answer_failed_ = false;  // guarded by cv_mutex_
  bool channel_disconnected_ = false;  // guarded by cv_mutex_
  std::atomic<bool> launch_sent_{false};
  std::condition_variable* active_probe_cv_ = nullptr;  // guarded by cv_mutex_

  std::mutex adapt_mutex_;
  std::condition_variable adapt_cv_;

  std::mutex video_queue_mutex_;
  std::condition_variable video_queue_cv_;
  std::optional<CapturedVideoFrame> pending_video_frame_;
  std::atomic<uint64_t> video_queue_overruns_{0};
  std::atomic<uint64_t> video_frames_dropped_capture_{0};
  std::thread video_encode_thread_;
  std::mutex video_encoder_mutex_;
  // p90 of the time ProcessVideoFrame takes, over the last four seconds. The
  // adaptation thread reads it to spot a machine that is missing the frame
  // cadence locally, independent of the network.
  std::mutex encode_times_mutex_;
  std::array<int32_t, 240> encode_times_us_{};
  size_t encode_times_count_ = 0;
  size_t encode_times_pos_ = 0;
  uint64_t encoded_frames_at_pressure_eval_ = 0;
  uint64_t dropped_frames_at_pressure_eval_ = 0;
  std::atomic<uint64_t> encoded_frames_total_{0};
  std::chrono::steady_clock::time_point last_pressure_eval_{};
  // Guards pipeline construction/teardown (StartStreamingMedia/StopMediaPipeline).
  std::recursive_mutex pipeline_mutex_;

  std::thread adapt_thread_;
  // Mirrors adapt_thread_'s existence for threads that do not own it:
  // FailSession() asks from the channel and encode threads whether an
  // adaptation loop will run the teardown, and a std::thread cannot be
  // inspected while the start thread is assigning it.
  std::atomic<bool> adapt_loop_running_{false};
  ErrorCallback error_callback_;

  std::atomic<int64_t> last_video_send_ms_{0};
  std::atomic<int64_t> last_audio_send_ms_{0};
  std::atomic<int64_t> last_video_capture_us_{0};
  std::atomic<int64_t> last_audio_capture_us_{0};
  // Capture instant of the most recently emitted audio frame, in steady us.
  // 0 until the first frame is sent.
  std::atomic<int64_t> last_audio_emit_us_{0};
  std::atomic<int64_t> av_offset_sum_us_{0};
  std::atomic<int64_t> av_offset_count_{0};
  // Offset from the previous reporting window, used to log drift. A constant
  // offset is pipeline age asymmetry (audio renders slightly ahead of now,
  // video presents slightly behind it); only a *changing* offset desyncs.
  std::atomic<int64_t> av_offset_prev_us_{0};
  std::atomic<bool> av_offset_have_prev_{false};
  // Playout delay latched once per adaptation tick and used by both streams.
  std::atomic<int> playout_delay_ms_{0};
  std::atomic<bool> fail_requested_{false};
  std::atomic<bool> fatal_fail_{false};
  std::atomic<bool> is_frozen_{false};
  std::atomic<bool> is_audio_muted_{false};
  std::string fail_reason_;  // guarded by cv_mutex_
  std::chrono::steady_clock::time_point last_session_log_{};
  std::chrono::steady_clock::time_point last_video_stall_warn_{};
  std::chrono::steady_clock::time_point last_audio_stall_warn_{};
  std::chrono::steady_clock::time_point last_audio_restart_{};
  std::chrono::steady_clock::time_point video_stall_started_{};
  bool video_stalling_ = false;
};

}  // namespace castcore

#endif  // CASTCORE_CAST_SESSION_H_
