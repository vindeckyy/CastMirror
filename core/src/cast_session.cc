#include "castcore/cast_session.h"
#include "castcore/cast_app_ids.h"
#include "castcore/audio_sessions.h"
#include "castcore/capability_model.h"
#include "castcore/config.h"
#include "castcore/logger.h"
#include "castcore/net_platform.h"
#include "castcore/thread_util.h"
#include "castcore/video_encoder.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#include <objbase.h>
#endif

namespace castcore {

namespace {

int64_t SteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int64_t SteadyUs(std::chrono::steady_clock::time_point tp) {
  return std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
}

// Reports a violated capture/session invariant. types.h cannot include
// logger.h (it would pull this header back in), so the core installs this
// reporter once here and the header's check calls it.
//
// This matters in Release: the check used to be a bare assert(), which
// NDEBUG compiled out, so "capture must not run outside a session" was never
// actually verified in a shipped build.
void ReportCaptureInvariantViolation(bool is_active, bool capture_running, const char* context) {
  LOG_ERROR << "CAPTURE INVARIANT VIOLATED in " << (context ? context : "unknown")
            << ": IsActive()=" << (is_active ? "true" : "false")
            << " capture_running=" << (capture_running ? "true" : "false")
            << " (capture should run if and only if a session is active)";
}

const bool g_reporter_installed = [] {
  SetCaptureInvariantReporter(&ReportCaptureInvariantViolation);
  return true;
}();

}  // namespace

CastSession::CastSession(StateMachine& state_machine)
    : state_machine_(state_machine), recovery_(30) {
  (void)g_reporter_installed;
}

namespace {
// Tests run on machines with no interactive desktop, so they opt in to the
// generated capture backends explicitly. Real sessions never fall back to them.
bool SyntheticCaptureAllowed() {
  const char* v = std::getenv("CASTMIRROR_ALLOW_SYNTHETIC_CAPTURE");
  return v && v[0] != '\0' && std::strcmp(v, "0") != 0;
}
}  // namespace

CastSession::~CastSession() {
  Stop();
  // A Stop() that raced a still-running Start() returns early (the flag was
  // already set) and can precede the pipeline being built; tear down whatever
  // Start() left behind so no joinable thread is destroyed.
  StopMediaPipeline();
  JoinOrDetach(adapt_thread_, 500, "adaptation");
  adapt_loop_running_ = false;
}

bool CastSession::IsActive() const {
  return state_machine_.IsActive();
}

void CastSession::SetDeviceLookup(DeviceLookupCallback callback) {
  std::lock_guard<std::mutex> lock(callbacks_mutex_);
  device_lookup_ = std::move(callback);
}

void CastSession::SetErrorCallback(ErrorCallback callback) {
  std::lock_guard<std::mutex> lock(callbacks_mutex_);
  error_callback_ = std::move(callback);
}

bool CastSession::Start(const CastDevice& device, int display_id, QualityPreset preset,
                        bool enable_audio, VideoCodec video_codec, uint32_t bitrate_kbps) {
  SessionOptions options;
  options.preset = preset;
  options.enable_audio = enable_audio;
  options.video_codec = video_codec;
  options.video_bitrate_kbps = bitrate_kbps;
  return Start(device, display_id, options);
}

bool CastSession::Start(const CastDevice& device, int display_id, const SessionOptions& options) {
  // params_mutex_ guards the runtime parameters GetStats() and the live setters
  // touch. It is held only while Start() writes them, never across the blocking
  // connect/negotiate waits or state callbacks: otherwise a callback (or a UI
  // poll, or GET_STATUS from the receiver) that reads stats would deadlock or
  // stall for the whole connect. While starting_ is set those readers take a
  // reduced view instead of the half-built pipeline.
  std::unique_lock<std::mutex> lock(params_mutex_);

  if (stop_requested_.load()) {
    LOG_INFO << "CastSession::Start aborted: Stop() was already requested";
    return false;
  }
  if (state_machine_.IsActive()) {
    LOG_WARN << "CastSession::Start called while session already active";
    return false;
  }
  starting_ = true;
  start_thread_id_ = std::this_thread::get_id();
  struct StartGuard {
    std::atomic<bool>& flag;
    ~StartGuard() { flag = false; }
  } start_guard{starting_};

  target_device_ = device;
  // Resolve the capture source: explicit options.source wins, else legacy
  // display_id is treated as a Monitor source.
  source_ = options.source.value_or(CaptureSource{CaptureSourceKind::kMonitor, display_id, ""});
  options_ = options;
  preset_ = options.preset;
  enable_audio_ = options.enable_audio;
  video_codec_ = options.video_codec;
  if (video_codec_ != VideoCodec::kH264 && video_codec_ != VideoCodec::kVP8) {
    // Cast mirroring only carries h264 and vp8, and the encoder factory hands back
    // H.264 for anything else. Offer what will actually be sent, or the receiver is
    // told to expect a codec that never arrives.
    LOG_WARN << "Video codec " << VideoCodecToString(video_codec_)
             << " cannot be mirrored; using h264";
    video_codec_ = VideoCodec::kH264;
  }
  bitrate_override_kbps_ = options.video_bitrate_kbps;
  fail_requested_ = false;
  fatal_fail_ = false;
  is_streaming_ = false;
  // Reset the user-visible stream toggles for a brand-new session. They are
  // deliberately NOT cleared in StopMediaPipeline(), which also runs on the
  // mid-session reconnect path (that would silently desync the UI toggles).
  is_frozen_ = false;
  is_audio_muted_ = false;
  video_stalling_ = false;
  last_video_send_ms_ = 0;
  last_audio_send_ms_ = 0;
  {
    std::lock_guard<std::mutex> qlock(video_queue_mutex_);
    pending_video_frame_.reset();
  }
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    answer_received_ = false;
    answer_failed_ = false;
    launch_received_ = false;
    channel_disconnected_ = false;
    fail_reason_.clear();
  }
  {
    std::lock_guard<std::mutex> clock(channel_mutex_);
    app_session_id_.clear();
    app_transport_id_.clear();
  }
  recovery_.SetTimeoutSeconds(options.reconnect_window_s);
  launch_sent_ = false;
  lock.unlock();

  if (stop_requested_.load()) {
    Stop();
    return false;
  }

  if (!state_machine_.TransitionTo(SessionState::kConnecting, "Connecting to " + device.name)) {
    // The only state that refuses kConnecting is Stopping: another thread is
    // already unwinding this cast (IsActive() is false there, so the check
    // above let us in). Fail before the capture backend is created — on
    // Wayland that call raises the screen-share portal prompt.
    return false;
  }

  std::shared_ptr<IDisplayCapture> capture = DisplayCaptureFactory::Create();
  if (!capture) {
    FailSession("No display capture backend available");
    return false;
  }
  {
    // Stop() can run on another thread while a start is still in flight and reads this pointer
    // under pipeline_ptr_mutex_, so publish it under the same lock.
    std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
    display_capture_ = capture;
  }
  int disp_w = 1920, disp_h = 1080, disp_fps = 60;

  if (!capture->SizeKnownBeforeStart()) {
    // Wayland portal: start capture before OFFER to discover negotiated stream size.
    struct ProbeState {
      std::mutex mutex;
      std::condition_variable cv;
      bool got_first_frame = false;
      CapturedVideoFrame first_vf;
    };
    auto probe = std::make_shared<ProbeState>();
    {
      std::lock_guard<std::mutex> lk(cv_mutex_);
      active_probe_cv_ = &probe->cv;
    }
    struct ProbeCvGuard {
      std::mutex& m;
      std::condition_variable*& slot;
      ~ProbeCvGuard() {
        std::lock_guard<std::mutex> lk(m);
        slot = nullptr;
      }
    } probe_guard{cv_mutex_, active_probe_cv_};

    capture->SetShowCursor(options_.show_cursor);
    capture->SetFrameCallback([this, probe](const CapturedVideoFrame& vf) {
      {
        std::lock_guard<std::mutex> lk(probe->mutex);
        if (!probe->got_first_frame) {
          probe->first_vf = vf;
          probe->got_first_frame = true;
          probe->cv.notify_all();
        }
      }
      QueueCapturedVideoFrame(vf);
    });

    const int probe_fps = options_.capture_fps > 0 ? std::min(60, options_.capture_fps) : 60;
    if (!capture->Start(source_, probe_fps)) {
      if (stop_requested_.load()) {
        Stop();
      } else {
        FailSession("Screen share permission denied");
      }
      return false;
    }

    std::unique_lock<std::mutex> wlk(probe->mutex);
    if (!probe->cv.wait_for(wlk, std::chrono::seconds(60), [&] {
          return probe->got_first_frame || stop_requested_.load();
        })) {
      wlk.unlock();
      FailSession("Screen share permission denied or timed out");
      return false;
    }

    if (stop_requested_.load() || !probe->got_first_frame) {
      wlk.unlock();
      Stop();
      return false;
    }

    disp_w = probe->first_vf.width;
    disp_h = probe->first_vf.height;
    disp_fps = probe_fps;
  } else {
    // X11 / Synthetic: geometry is known before start. For a Monitor source
    // we look it up in EnumerateDisplays(); for a Window source we use the
    // geometry carried on the CaptureSource (populated by the UI / backend).
    if (source_.IsWindow() && source_.width > 0 && source_.height > 0) {
      // For window capture, target the standard 1080p encoder resolution so
      // the window content fills the TV without green/black letterbox bars.
      // The GpuProcessor scales the window's actual geometry up to fill this.
      disp_w = 1920;
      disp_h = 1080;
      disp_fps = 60;
    } else {
      auto displays = capture->EnumerateDisplays();
      if (!displays.empty()) {
        for (const auto& d : displays) {
          if (d.id == display_id) {
            if (d.width > 0 && d.height > 0) {
              disp_w = d.width;
              disp_h = d.height;
            }
            if (d.refresh_rate > 0) {
              disp_fps = d.refresh_rate;
            }
            break;
          }
        }
      }
    }
  }

  if (stop_requested_.load()) {
    Stop();
    return false;
  }

  lock.lock();
  current_stats_ = CapabilityModel::GetRecommendedSettings(
      device, preset_, disp_w, disp_h, disp_fps, options_.capture_fps);
  current_stats_.active_codec = VideoCodecToString(video_codec_);
  if (options_.target_delay_ms > 0) {
    current_stats_.target_delay_ms = options_.target_delay_ms;
  }

  uint32_t bitrate_cap_kbps = current_stats_.bitrate_kbps;
  if (bitrate_override_kbps_ > 0) {
    const auto caps = CapabilityModel::Evaluate(device);
    bitrate_cap_kbps = std::min(bitrate_override_kbps_, caps.max_bitrate_kbps);
    bitrate_override_kbps_ = bitrate_cap_kbps;
    // Always start at the preset/device recommendation, not the user's cap.
    // The cap is a ceiling — jumping straight to 15 Mbps over WiFi causes
    // congestion and receiver disconnects before adaptive can react.
    current_stats_.bitrate_kbps = std::min(current_stats_.bitrate_kbps, bitrate_cap_kbps);
    LOG_INFO << "Using video bitrate cap " << bitrate_cap_kbps << " kbps for "
             << QualityPresetToString(preset_) << "; starting at " << current_stats_.bitrate_kbps
             << " kbps";
  }
  adaptive_controller_.Initialize(current_stats_, preset_);
  adaptive_controller_.SetEnabled(options_.adaptive_enabled);
  adaptive_controller_.SetAllowResolutionChange(options_.adaptive_resolution_enabled);
  adaptive_controller_.SetBitrateCapKbps(bitrate_cap_kbps);
  {
    std::lock_guard<std::mutex> elock(encode_times_mutex_);
    encode_times_count_ = 0;
    encode_times_pos_ = 0;
    encoded_frames_at_pressure_eval_ = 0;
    dropped_frames_at_pressure_eval_ = 0;
    encoded_frames_total_.store(0);
    last_pressure_eval_ = {};
  }
  lock.unlock();

  if (!NegotiateControlPlane()) {
    if (stop_requested_.load()) {
      Stop();
      return false;
    }
    std::string reason;
    {
      std::lock_guard<std::mutex> lk(cv_mutex_);
      reason = fail_reason_;
    }
    FailSession(reason.empty() ? ("Initial connection failed to " + device.name) : reason);
    return false;
  }

  if (stop_requested_.load()) {
    Stop();
    return false;
  }

  if (!StartStreamingMedia()) {
    if (stop_requested_.load()) {
      Stop();
      return false;
    }
    std::string reason;
    {
      std::lock_guard<std::mutex> lk(cv_mutex_);
      reason = fail_reason_;
    }
    FailSession(reason.empty() ? "Failed to start the local capture and encoding pipeline"
                               : reason);
    return false;
  }

  if (stop_requested_.load()) {
    Stop();
    return false;
  }

  last_video_send_ms_.store(SteadyNowMs());
  last_audio_send_ms_.store(SteadyNowMs());
  last_session_log_ = std::chrono::steady_clock::now();
  // Clear starting_ before announcing kStreaming so state callbacks calling
  // GetStats() observe the live pipeline rather than the reduced startup view.
  starting_ = false;
  if (stop_requested_.load()) {
    // A Stop() landed between the check above and this point, so the pipeline it
    // tore down cannot stream. Announcing kStreaming here would report a live
    // cast that never sends a frame and would leave the shared state machine in
    // an active state with nobody left to undo it.
    Stop();
    return false;
  }
  if (!state_machine_.TransitionTo(SessionState::kStreaming, "Your display is on " + device.name)) {
    // A Stop() or a fatal failure moved the machine out from under this Start()
    // between the check above and here (Idle/Stopping/Failed refuse
    // kStreaming). Reporting success would leave a live pipeline and a dead
    // state, so unwind instead. kReconnecting is the one refusal that is not a
    // failure: the adaptation loop owns the session and is already bringing it
    // back, so leave that attempt running.
    if (state_machine_.GetState() != SessionState::kReconnecting) {
      Stop();
      return false;
    }
  }
  return true;
}

bool CastSession::NegotiateControlPlane() {
  // Published under cv_mutex_, the lock that already guards the rest of the
  // negotiation record: HandleWebrtcMessage() runs on the channel thread and
  // parses an ANSWER with these keys while a reconnect (this function, on the
  // adaptation thread) is replacing them. StreamEncryptionKeys owns strings, so
  // an unguarded read is not a benign torn integer.
  {
    const StreamEncryptionKeys video_keys = MirroringNegotiator::GenerateRandomKeys();
    const StreamEncryptionKeys audio_keys =
        enable_audio_ ? MirroringNegotiator::GenerateRandomKeys() : StreamEncryptionKeys{};
    std::lock_guard<std::mutex> lk(cv_mutex_);
    video_keys_ = video_keys;
    audio_keys_ = audio_keys;
  }

  std::shared_ptr<CastChannel> channel;
  {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    if (stop_requested_.load()) {
      return false;
    }
    channel = std::make_shared<CastChannel>();
    channel->SetMessageCallback(
        [this](const std::string& ns,
               const std::string& payload,
               const std::string& src,
               const std::string& dest) { OnChannelMessage(ns, payload, src, dest); });
    channel->SetStatusCallback(
        [this](bool connected, const std::string& err) { OnChannelStatus(connected, err); });
    cast_channel_ = channel;
    app_session_id_.clear();
    app_transport_id_.clear();
  }

  const bool reconnecting = state_machine_.GetState() == SessionState::kReconnecting;
  state_machine_.TransitionTo(
      reconnecting ? SessionState::kReconnecting : SessionState::kConnecting,
      "Opening a secure Cast channel to " + target_device_.name + " (" + target_device_.ip_address +
          ":" + std::to_string(target_device_.port) + ")");

  channel->SetVerifyDeviceCert(options_.verify_device_cert);
  if (!channel->Connect(target_device_.ip_address, target_device_.port)) {
    return false;
  }
  if (stop_requested_.load()) {
    return false;
  }

  state_machine_.TransitionTo(
      reconnecting ? SessionState::kReconnecting : SessionState::kConnecting,
      "Authenticating " + target_device_.name);

  {
    int auth_s = ConfigStore::Instance().Get().answer_timeout_s > 0
                     ? ConfigStore::Instance().Get().answer_timeout_s
                     : 5;
    if (!channel->AuthenticateDevice(auth_s * 1000)) {
      LOG_ERROR << "Device authentication failed for " << target_device_.name;
      return false;
    }
  }
  if (stop_requested_.load()) {
    return false;
  }

  state_machine_.TransitionTo(
      reconnecting ? SessionState::kReconnecting : SessionState::kConnecting,
      "Launching the TV's built-in mirroring app on " + target_device_.name);

  const char* app_id = (enable_audio_ && !target_device_.HasVideoOut())
                           ? kCastMirroringAudioOnlyAppId
                           : kCastMirroringAudioVideoAppId;

  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    launch_received_ = false;
    answer_received_ = false;
    answer_failed_ = false;
    channel_disconnected_ = false;
  }
  // Statuses that arrive before our LAUNCH describe whatever was already
  // running on the TV; only ones after this point can confirm our launch.
  launch_sent_ = true;
  // Launch confirmation is driven by launch_received_ + HandleReceiverStatus(),
  // not by correlating this request id, so it is not kept.
  channel->LaunchApp(app_id);

  {
    int launch_s = ConfigStore::Instance().Get().launch_timeout_s > 0
                       ? ConfigStore::Instance().Get().launch_timeout_s
                       : 8;
    std::unique_lock<std::mutex> lk(cv_mutex_);
    if (!cv_.wait_for(lk, std::chrono::seconds(launch_s), [this] {
          return launch_received_ || channel_disconnected_ || stop_requested_.load() ||
                 fail_requested_.load();
        })) {
      LOG_ERROR << "Timed out waiting for RECEIVER_STATUS from " << target_device_.name;
      return false;
    }
    if (channel_disconnected_) {
      return false;
    }
  }

  if (stop_requested_ || fail_requested_) {
    return false;
  }

  state_machine_.TransitionTo(
      reconnecting ? SessionState::kReconnecting : SessionState::kNegotiating,
      "Agreeing picture size, codec, and encryption with the TV");

  std::string transport_id;
  {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    transport_id = app_transport_id_;
  }
  if (transport_id.empty()) {
    LOG_ERROR << "Mirroring app reported empty transportId";
    return false;
  }
  channel->SetAppTransportId(transport_id);
  channel->ConnectVirtual(transport_id, "streaming_sender");

  // HandleWebrtcMessage() rejects an ANSWER whose seqNum is not the one we last
  // offered, so a reconnect must not reuse the previous negotiation's number:
  // a late ANSWER for the pre-reconnect OFFER (which carries fresh-encrypted
  // keys the receiver never saw) would otherwise be taken as the reply to this
  // one. The first negotiation always uses 1001.
  //
  // The number is read on the channel thread, so it is written under cv_mutex_
  // and carried to CreateOfferJson() as a local: a reconnect must not publish a
  // new offer number while the previous ANSWER is still being correlated.
  StreamStats offer_stats;
  {
    std::lock_guard<std::mutex> plock(params_mutex_);
    offer_stats = current_stats_;
  }
  int offer_seq_num;
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    offer_seq_num_ = reconnecting ? offer_seq_num_ + 1 : 1001;
    offer_seq_num = offer_seq_num_;
    offered_video_codec_ = video_codec_;
    offered_target_delay_ms_ = offer_stats.target_delay_ms > 0 ? offer_stats.target_delay_ms : 200;
  }
  int audio_bps =
      options_.audio_bitrate_bps > 0 ? static_cast<int>(options_.audio_bitrate_bps) : 192000;
  int offer_max_kbps = offer_stats.bitrate_kbps;
  if (bitrate_override_kbps_ > 0) {
    const auto caps = CapabilityModel::Evaluate(target_device_);
    offer_max_kbps = std::max(
        offer_max_kbps, static_cast<int>(std::min(bitrate_override_kbps_, caps.max_bitrate_kbps)));
  }
  std::string offer_json = MirroringNegotiator::CreateOfferJson(offer_seq_num,
                                                                offer_stats,
                                                                enable_audio_,
                                                                video_keys_,
                                                                audio_keys_,
                                                                video_codec_,
                                                                offer_stats.target_delay_ms,
                                                                audio_bps,
                                                                offer_max_kbps);

  LOG_INFO << "Sending OFFER to Mirroring App (transportId: " << transport_id << ")...";
  channel->SendCastMessage(kNamespaceWebrtc, offer_json, transport_id, "streaming_sender");

  {
    int answer_s = ConfigStore::Instance().Get().answer_timeout_s > 0
                       ? ConfigStore::Instance().Get().answer_timeout_s
                       : 5;
    std::unique_lock<std::mutex> lk(cv_mutex_);
    if (!cv_.wait_for(lk, std::chrono::seconds(answer_s), [this] {
          return answer_received_ || answer_failed_ || channel_disconnected_ ||
                 stop_requested_.load() || fail_requested_.load();
        })) {
      LOG_ERROR << "Timed out waiting for ANSWER from " << target_device_.name;
      return false;
    }
    if (channel_disconnected_) {
      return false;
    }
    return answer_received_ && !stop_requested_.load() && !fail_requested_.load();
  }
}

void CastSession::ResetAvSyncState() {
  last_audio_emit_us_.store(0);
  last_audio_capture_us_.store(0);
  last_video_capture_us_.store(0);
  recent_audio_lag_us_.store(0);
  av_offset_sum_us_.store(0);
  av_offset_count_.store(0);
  av_offset_prev_us_.store(0);
  av_offset_have_prev_.store(false);
  audio_rtp_step_error_ticks_.store(0);
  last_sr_origin_skew_us_.store(0);
  have_sr_origin_skew_.store(false);
  av_sync_offset_ms_.store(0);
  av_sync_drift_us_per_s_.store(0);

  {
    std::lock_guard<std::mutex> audio_lock(audio_mutex_);
    last_audio_rtp_ts_ = 0;
    have_last_audio_rtp_ts_ = false;
    last_sent_audio_delay_ms_ = -1;
    audio_delay_resync_frames_ = 0;
    audio_delay_resync_until_ = {};
    audio_delay_heartbeat_counter_ = 0;
  }

  last_sent_video_delay_ms_ = -1;
  video_delay_resync_frames_ = 0;
  video_delay_resync_until_ = {};
  delay_mismatch_count_ = 0;
  delay_mismatch_start_ = {};
  last_delay_mismatch_log_ = {};

  {
    std::lock_guard<std::mutex> tlock(av_telemetry_mutex_);
    video_sr_origin_ = SrOriginTracker{};
    audio_sr_origin_ = SrOriginTracker{};
    last_video_trace_frame_id_ = 0;
    last_video_raw_source_us_ = 0;
    last_video_enc_in_us_ = 0;
    last_audio_trace_frame_id_ = 0;
    last_audio_raw_source_us_ = 0;
    last_audio_enc_in_us_ = 0;
  }

  const auto now = std::chrono::steady_clock::now();
  last_av_window_log_ = now;
  prev_av_window_time_ = now;
  prev_sr_window_skew_us_ = 0;
  have_prev_sr_window_skew_ = false;
  prev_capture_window_offset_us_ = 0;
  have_prev_capture_window_offset_ = false;
  session_log_offset_sum_us_ = 0;
  session_log_offset_count_ = 0;
}

void CastSession::EmitTransitionTrace(const char* stream, int64_t capture_steady_us) {
  if (!Logger::Instance().IsVerboseJsonEnabled()) {
    return;
  }
  AvSyncTrace trace;
  trace.stream = stream;
  trace.capture_steady_us = capture_steady_us;
  trace.send_steady_us = SteadyUs(std::chrono::steady_clock::now());
  Logger::Instance().LogAvSyncTrace(trace);
}

bool CastSession::StartStreamingMedia() {
  // Serialised with StopMediaPipeline(): a Stop() from another thread must not
  // tear the pipeline down while it is still being built.
  std::lock_guard<std::recursive_mutex> pipeline_lock(pipeline_mutex_);
  if (stop_requested_.load()) return false;
  LOG_INFO << "Starting live media capture and encoding pipeline...";
  adaptive_controller_.ResetFeedbackWindow();
  playout_delay_ms_.store(adaptive_controller_.GetPlayoutDelayMs());
  ResetAvSyncState();

  NegotiatedSessionParams params_snapshot;
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    params_snapshot = negotiated_params_;
  }
  video_supports_adaptive_delay_.store(
      params_snapshot.video_stream.supports_adaptive_playout_delay);
  audio_supports_adaptive_delay_.store(
      params_snapshot.has_audio ? params_snapshot.audio_stream.supports_adaptive_playout_delay
                                : params_snapshot.video_stream.supports_adaptive_playout_delay);
  StreamStats stats_snapshot;
  {
    std::lock_guard<std::mutex> plock(params_mutex_);
    stats_snapshot = current_stats_;
  }

  auto v_crypto = std::make_shared<FrameCrypto>(video_keys_.aes_key, video_keys_.aes_iv_mask);
  std::shared_ptr<FrameCrypto> a_crypto;
  if (enable_audio_) {
    a_crypto = std::make_shared<FrameCrypto>(audio_keys_.aes_key, audio_keys_.aes_iv_mask);
  }

  auto v_packetizer = std::make_shared<RtpPacketizer>(params_snapshot.video_stream.rtp_payload_type,
                                                      params_snapshot.video_stream.sender_ssrc);

  std::shared_ptr<RtpPacketizer> a_packetizer;
  if (enable_audio_) {
    a_packetizer = std::make_shared<RtpPacketizer>(params_snapshot.audio_stream.rtp_payload_type,
                                                   params_snapshot.audio_stream.sender_ssrc);
  }

  auto transport = std::make_shared<CastTransport>();
  {
    std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
    video_crypto_ = std::move(v_crypto);
    audio_crypto_ = std::move(a_crypto);
    video_packetizer_ = std::move(v_packetizer);
    audio_packetizer_ = std::move(a_packetizer);
    transport_ = transport;
  }
  const uint32_t video_ssrc = params_snapshot.video_stream.sender_ssrc;
  const uint32_t audio_ssrc = params_snapshot.audio_stream.sender_ssrc;
  transport->SetPliCallback([this] {
    std::lock_guard<std::mutex> elock(video_encoder_mutex_);
    if (video_encoder_) {
      video_encoder_->ForceKeyFrame();
    }
  });
  transport->SetFeedbackCallback([this, video_ssrc, audio_ssrc](const RtcpFeedback& fb) {
    // Select the Receiver Report block matching video_ssrc (never feed 48 kHz
    // audio RR jitter/loss into the video AdaptiveController). Only fall back to
    // legacy scalar fields when report_blocks is empty and report_ssrc matches
    // video_ssrc or is unspecified (0).
    RtcpFeedback adj;
    adj.receiver_ssrc = fb.receiver_ssrc;
    adj.sender_ssrc = video_ssrc;
    adj.checkpoint_frame_id = fb.checkpoint_frame_id;
    adj.current_playout_delay_ms = fb.current_playout_delay_ms;
    adj.has_playout_delay = fb.has_playout_delay;

    bool has_video_rr = false;
    if (!fb.report_blocks.empty()) {
      for (const auto& rb : fb.report_blocks) {
        if (rb.ssrc == video_ssrc) {
          adj.has_report_block = true;
          adj.report_ssrc = rb.ssrc;
          adj.fraction_lost = rb.fraction_lost;
          adj.jitter = rb.jitter > 0 ? (rb.jitter + 45u) / 90u : 0u;
          adj.has_rtt = rb.has_rtt;
          adj.rtt_ms = rb.rtt_ms;
          has_video_rr = true;
          break;
        }
      }
    } else if (fb.has_report_block && (fb.report_ssrc == video_ssrc || fb.report_ssrc == 0)) {
      adj.has_report_block = true;
      adj.report_ssrc = fb.report_ssrc;
      adj.fraction_lost = fb.fraction_lost;
      adj.jitter = fb.jitter > 0 ? (fb.jitter + 45u) / 90u : 0u;
      adj.has_rtt = fb.has_rtt;
      adj.rtt_ms = fb.rtt_ms;
      has_video_rr = true;
    }

    for (const auto& nack : fb.nacks) {
      if (nack.ssrc == 0 || nack.ssrc == video_ssrc) {
        adj.nacks.push_back(nack);
      }
    }

    bool has_video_cast = false;
    int rx_delay = 0;
    bool have_rx_delay = false;
    if (!fb.cast_blocks.empty()) {
      for (const auto& cb : fb.cast_blocks) {
        if (cb.sender_ssrc == 0 || cb.sender_ssrc == video_ssrc) {
          has_video_cast = true;
          adj.cast_blocks.push_back(cb);
          if (!have_rx_delay && cb.has_playout_delay && cb.current_playout_delay_ms > 0) {
            rx_delay = cb.current_playout_delay_ms;
            have_rx_delay = true;
          }
        }
      }
    } else if (fb.has_playout_delay && (fb.sender_ssrc == 0 || fb.sender_ssrc == video_ssrc)) {
      has_video_cast = true;
      if (fb.current_playout_delay_ms > 0) {
        rx_delay = fb.current_playout_delay_ms;
        have_rx_delay = true;
      }
    }
    if (!have_rx_delay && fb.has_playout_delay && fb.current_playout_delay_ms > 0 &&
        fb.sender_ssrc == audio_ssrc) {
      rx_delay = fb.current_playout_delay_ms;
      have_rx_delay = true;
    }

    if (fb.picture_loss_indicator &&
        (fb.sender_ssrc == 0 || fb.sender_ssrc == video_ssrc || has_video_cast || has_video_rr)) {
      adj.picture_loss_indicator = true;
    }

    if (has_video_rr || has_video_cast || !adj.nacks.empty() || adj.picture_loss_indicator) {
      adaptive_controller_.OnFeedback(adj);
    }

    // Receiver 'CAST' current_playout_delay_ms is telemetry of the receiver's
    // current buffer depth, not a sender target override. Never overwrite
    // adaptive_controller_'s target delay from it; log only if a mismatch
    // persists (e.g. receiver hardware floor).
    if (have_rx_delay && video_supports_adaptive_delay_.load()) {
      const int target_delay = adaptive_controller_.GetPlayoutDelayMs();
      const auto now = std::chrono::steady_clock::now();
      if (rx_delay != target_delay) {
        if (delay_mismatch_count_ == 0) {
          delay_mismatch_start_ = now;
        }
        ++delay_mismatch_count_;
        if (delay_mismatch_count_ >= 10 &&
            (now - delay_mismatch_start_) >= std::chrono::seconds(5) &&
            (last_delay_mismatch_log_.time_since_epoch().count() == 0 ||
             (now - last_delay_mismatch_log_) >= std::chrono::seconds(10))) {
          last_delay_mismatch_log_ = now;
          LOG_INFO << "Receiver playout delay mismatch persisted: receiver=" << rx_delay
                   << " ms, sender_target=" << target_delay << " ms";
        }
      } else {
        delay_mismatch_count_ = 0;
        delay_mismatch_start_ = {};
      }
    }
  });
  transport->SetSenderReportCallback([this, video_ssrc, audio_ssrc](uint32_t ssrc,
                                                                    int64_t sr_ntp_unix_us,
                                                                    uint32_t sr_rtp,
                                                                    uint32_t frame_rtp,
                                                                    int64_t frame_capture_us,
                                                                    int64_t send_steady_us) {
    if (!is_streaming_.load() || stop_requested_.load()) {
      return;
    }
    const bool is_video = (ssrc == video_ssrc);
    const bool is_audio = (enable_audio_ && ssrc == audio_ssrc);
    if (!is_video && !is_audio) {
      return;
    }

    const int64_t timebase = is_video ? 90000LL : 48000LL;
    int64_t implied_origin_ntp_us = 0;
    int64_t skew_us = 0;
    bool have_both_skew = false;
    uint32_t trace_fid = 0;
    int64_t trace_raw_source_us = 0;
    int64_t trace_enc_in_us = 0;

    {
      std::lock_guard<std::mutex> tlock(av_telemetry_mutex_);
      SrOriginTracker& tracker = is_video ? video_sr_origin_ : audio_sr_origin_;
      if (!tracker.initialized) {
        tracker.initialized = true;
        tracker.first_sr_rtp = sr_rtp;
        tracker.prev_sr_rtp = sr_rtp;
        tracker.accum_rtp_ticks = 0;
      } else {
        const int32_t delta_ticks = static_cast<int32_t>(sr_rtp - tracker.prev_sr_rtp);
        tracker.prev_sr_rtp = sr_rtp;
        tracker.accum_rtp_ticks += static_cast<int64_t>(delta_ticks);
      }
      const int64_t unwrapped_rtp =
          static_cast<int64_t>(tracker.first_sr_rtp) + tracker.accum_rtp_ticks;
      const int64_t whole_s = unwrapped_rtp / timebase;
      const int64_t rem_ticks = unwrapped_rtp % timebase;
      const int64_t rtp_us = whole_s * 1000000LL + (rem_ticks * 1000000LL) / timebase;
      implied_origin_ntp_us = sr_ntp_unix_us - rtp_us;
      tracker.last_implied_origin_ntp_us = implied_origin_ntp_us;

      if (video_sr_origin_.initialized && audio_sr_origin_.initialized) {
        skew_us = audio_sr_origin_.last_implied_origin_ntp_us -
                  video_sr_origin_.last_implied_origin_ntp_us;
        have_both_skew = true;
      }

      if (is_video) {
        trace_fid = last_video_trace_frame_id_;
        trace_raw_source_us = last_video_raw_source_us_;
        trace_enc_in_us = last_video_enc_in_us_;
      } else {
        trace_fid = last_audio_trace_frame_id_;
        trace_raw_source_us = last_audio_raw_source_us_;
        trace_enc_in_us = last_audio_enc_in_us_;
      }
    }

    if (have_both_skew) {
      last_sr_origin_skew_us_.store(skew_us);
      have_sr_origin_skew_.store(true);
      av_sync_offset_ms_.store(
          static_cast<int32_t>(std::llround(static_cast<double>(skew_us) / 1000.0)));
    }

    if (Logger::Instance().IsVerboseJsonEnabled()) {
      AvSyncTrace trace;
      trace.stream = is_video ? "v" : "a";
      trace.frame_id = trace_fid;
      trace.capture_steady_us = frame_capture_us;
      trace.raw_source_ts_us = trace_raw_source_us;
      trace.enc_in_us = trace_enc_in_us;
      trace.enc_out_capture_us = frame_capture_us;
      trace.rtp_ts = frame_rtp;
      trace.send_steady_us = send_steady_us;
      trace.sr_ntp_unix_us = sr_ntp_unix_us;
      trace.sr_rtp = sr_rtp;
      trace.implied_origin_ntp_us = implied_origin_ntp_us;
      Logger::Instance().LogAvSyncTrace(trace);
    }
  });

  if (!transport->Start(target_device_.ip_address, params_snapshot.receiver_udp_port)) {
    LOG_ERROR << "Failed to start media transport UDP socket";
    StopMediaPipeline();
    return false;
  }

  VideoEncoderConfig venc_cfg;
  // NV12/YUV420p requires even dimensions. Window heights can be odd (e.g.
  // 1045px); without this, VAAPI produces chroma corruption on the last row.
  venc_cfg.width = stats_snapshot.current_resolution.width & ~1;
  venc_cfg.height = stats_snapshot.current_resolution.height & ~1;
  venc_cfg.framerate = stats_snapshot.current_framerate;
  venc_cfg.bitrate_kbps = stats_snapshot.bitrate_kbps;
  venc_cfg.codec = video_codec_;
  venc_cfg.playout_delay_ms =
      stats_snapshot.target_delay_ms > 0 ? stats_snapshot.target_delay_ms : 200;

  // Built into a local and published only once it is fully configured: this
  // also runs on the reconnect path (where starting_ is false), so GetStats(),
  // SetLiveVideoBitrateKbps() and the transport's PLI callback read
  // video_encoder_ under video_encoder_mutex_ from other threads.
  // A previous encoder is freed on the release worker (see
  // ReleaseEncoderLater), which takes ~250 ms on h264_nvenc. Opening the new
  // one first would hold two GPU sessions at once on the reconnect path, and
  // NVENC caps concurrent sessions - on the consumer drivers that cap is low
  // enough that Initialize() would fail and the reconnect would be lost. The
  // wait is zero when nothing is pending, and it is on the start path, not the
  // user-visible stop path.
  DrainEncoderReleases();
  auto video_encoder = VideoEncoderFactory::Create(video_codec_);
  if (!video_encoder || !video_encoder->Initialize(venc_cfg)) {
    LOG_ERROR << "Failed to initialize video encoder";
    StopMediaPipeline();
    return false;
  }
  if (stop_requested_.load()) {
    StopMediaPipeline();
    return false;
  }
  const std::string video_encoder_name = video_encoder->EncoderName();
  LOG_INFO << "Video encoder: " << video_encoder_name;
  const bool reopens_on_bitrate_change = video_encoder_name.find("vaapi") != std::string::npos ||
                                         video_encoder_name.find("openh264") != std::string::npos;
  adaptive_controller_.SetBitrateChangeHysteresis(reopens_on_bitrate_change ? 20 : 0,
                                                  reopens_on_bitrate_change ? 15000 : 0);

  // Share a single clock origin between audio and video so RTP timestamps
  // for both streams reference the same absolute time. Without this, each
  // encoder sets its own origin from its first frame, and if the first audio
  // and video frames arrive at different times the receiver sees them on
  // different timelines, causing persistent A/V desync.
  //
  // The origin is latched six seconds in the past because capture timestamps
  // come from the source (WASAPI QPC position / DXGI LastPresentTime /
  // PipeWire SPA_META_Header / PulseAudio sink latency) and can predate this
  // call. Encoders clamp negative offsets to zero, which would shift the first
  // frames of one stream and break their relative alignment. Six seconds covers
  // PipeWire's -5 s acceptance window plus Bluetooth/WASAPI buffering.
  auto shared_clock_origin = std::chrono::steady_clock::now() - std::chrono::seconds(6);
  video_encoder->SetClockOrigin(shared_clock_origin);
  {
    std::lock_guard<std::mutex> elock(video_encoder_mutex_);
    video_encoder_ = std::move(video_encoder);
  }

  if (enable_audio_) {
    AudioEncoderConfig aenc_cfg;
    aenc_cfg.sample_rate = 48000;
    aenc_cfg.channels = 2;
    aenc_cfg.bitrate_bps =
        options_.audio_bitrate_bps > 0 ? static_cast<int>(options_.audio_bitrate_bps) : 192000;
    aenc_cfg.codec = AudioCodec::kOpus;
    aenc_cfg.playout_delay_ms =
        stats_snapshot.target_delay_ms > 0 ? stats_snapshot.target_delay_ms : 200;

    auto audio_encoder = AudioEncoderFactory::Create(AudioCodec::kOpus);
    if (!audio_encoder || !audio_encoder->Initialize(aenc_cfg)) {
      LOG_WARN << "Audio encoder initialization failed; continuing without captured audio";
      {
        std::lock_guard<std::mutex> audio_lock(audio_mutex_);
        audio_encoder_.reset();
      }
      std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
      audio_crypto_.reset();
      audio_packetizer_.reset();
    } else {
      audio_encoder->SetClockOrigin(shared_clock_origin);
      // Same contract as the video encoder above: audio_mutex_ is what the
      // capture thread and SetLiveAudioBitrateBps() take to read this pointer.
      {
        std::lock_guard<std::mutex> audio_lock(audio_mutex_);
        audio_encoder_ = std::move(audio_encoder);
      }
      uint32_t target_pid = 0;
      bool share_no_audio = false;
      if (!options_.audio_process_name.empty()) {
        target_pid = FindAudioProcessByName(options_.audio_process_name);
        if (target_pid == 0) {
          // The user chose one app. Falling back to everything would send sounds
          // they meant to keep private, so share silence and say why.
          LOG_WARN << "Audio app " << options_.audio_process_name
                   << " is not running; no audio is shared. Start it and cast again.";
          share_no_audio = true;
        }
      }
      if (!share_no_audio) {
        const AppConfig cfg = ConfigStore::Instance().Get();
        std::shared_ptr<IAudioCapture> audio_cap = AudioCaptureFactory::Create();
        if (audio_cap) {
          audio_cap->SetTargetProcess(target_pid);
          audio_cap->SetHostSilence(options_.silence_host_speakers);
          audio_cap->SetAudioSyncOffsetMs(cfg.audio_sync_offset_ms);
          audio_cap->SetCompensateHostSinkLatency(cfg.compensate_host_sink_latency);
          audio_cap->SetAudioCallback(
              [this](const CapturedAudioFrame& af) { ProcessAudioFrame(af); });
        } else if (SyntheticCaptureAllowed()) {
          LOG_WARN << "Audio capture unavailable; using synthetic audio (test mode)";
          audio_cap = AudioCaptureFactory::CreateSynthetic();
          if (audio_cap) {
            audio_cap->SetAudioSyncOffsetMs(cfg.audio_sync_offset_ms);
            audio_cap->SetCompensateHostSinkLatency(cfg.compensate_host_sink_latency);
            audio_cap->SetAudioCallback(
                [this](const CapturedAudioFrame& af) { ProcessAudioFrame(af); });
          }
        } else {
          LOG_WARN << "Audio capture unavailable; continuing with silent audio";
        }
        std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
        audio_capture_ = std::move(audio_cap);
      }
    }
  }

  std::shared_ptr<IDisplayCapture> capture = DisplayCapture();
  if (!capture) {
    capture = DisplayCaptureFactory::Create();
    if (capture) {
      std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
      display_capture_ = capture;
    }
  }
  if (!capture) {
    LOG_ERROR << "Failed to create display capture backend";
    StopMediaPipeline();
    return false;
  }

  // The old pipeline never started this worker. Capture callbacks only filled
  // pending_video_frame_, so the receiver got audio RTP and a permanently
  // black video surface.
  is_streaming_ = true;
  video_encode_thread_ = std::thread(&CastSession::VideoEncodeLoop, this);

  if (enable_audio_) {
    std::lock_guard<std::mutex> cap_lock(audio_capture_mutex_);
    auto audio_cap = AudioCapture();
    if (audio_cap && !audio_cap->Start(48000, 2)) {
      if (SyntheticCaptureAllowed()) {
        LOG_WARN << "Audio capture failed; using synthetic audio (test mode)";
        const AppConfig cfg = ConfigStore::Instance().Get();
        std::shared_ptr<IAudioCapture> synth = AudioCaptureFactory::CreateSynthetic();
        if (synth) {
          synth->SetAudioSyncOffsetMs(cfg.audio_sync_offset_ms);
          synth->SetCompensateHostSinkLatency(cfg.compensate_host_sink_latency);
          synth->SetAudioCallback([this](const CapturedAudioFrame& af) { ProcessAudioFrame(af); });
          synth->Start(48000, 2);
        }
        std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
        audio_capture_ = std::move(synth);
      } else {
        // Keep the picture going. The adaptation loop already sends silence
        // when no audio arrives, so the receiver stays in sync.
        LOG_WARN << "Audio capture could not start; continuing with silent audio";
        std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
        audio_capture_.reset();
      }
    }
  }

  // Always replace the callback. The Wayland pre-OFFER callback captures local
  // size-probe state by reference and must not survive beyond Start().
  // Also unconditionally push the negotiated framerate (Wayland may already be
  // capturing from pre-OFFER probing at a different rate, e.g. Cinema 30 fps).
  capture->SetShowCursor(options_.show_cursor);
  capture->SetFrameCallback([this](const CapturedVideoFrame& vf) { QueueCapturedVideoFrame(vf); });
  capture->SetTargetFps(stats_snapshot.current_framerate);
  if (!capture->IsCapturing() && !capture->Start(source_, stats_snapshot.current_framerate)) {
    if (!SyntheticCaptureAllowed()) {
      // Never stream a generated test pattern to someone's TV as if it were
      // their screen. Say what went wrong instead.
      LOG_ERROR << "Screen capture could not start";
      {
        std::lock_guard<std::mutex> lk(cv_mutex_);
        fail_reason_ =
            "Could not capture the screen. Another app may be blocking capture, or the display is "
            "locked.";
      }
      StopMediaPipeline();
      return false;
    }
    LOG_WARN << "Display capture backend failed; using synthetic capture (test mode)";
    capture = DisplayCaptureFactory::CreateSynthetic(stats_snapshot.current_resolution.width,
                                                     stats_snapshot.current_resolution.height);
    if (!capture) {
      LOG_ERROR << "Failed to create synthetic display capture";
      StopMediaPipeline();
      return false;
    }
    {
      std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
      display_capture_ = capture;
    }
    capture->SetShowCursor(options_.show_cursor);
    capture->SetFrameCallback(
        [this](const CapturedVideoFrame& vf) { QueueCapturedVideoFrame(vf); });
    if (!capture->Start(source_, stats_snapshot.current_framerate)) {
      LOG_ERROR << "Failed to start display capture";
      StopMediaPipeline();
      return false;
    }
  }
  // After (re)start, refresh source_ from the capturer so stats reflect the
  // actually-captured source (e.g. the portal may resolve a different kind).
  {
    std::lock_guard<std::mutex> plock(params_mutex_);
    source_ = capture->ActiveSource();
  }

  // On reconnect this method runs inside the existing adaptation thread.
  // Assigning over a joinable std::thread would call std::terminate.
  if (!adapt_thread_.joinable()) {
    adapt_thread_ = std::thread(&CastSession::AdaptationLoop, this);
    adapt_loop_running_ = true;
  }
  if (stop_requested_.load()) {
    StopMediaPipeline();
    return false;
  }
  // Phase 0.5: CHECK(IsActive()==capture_running) after media pipeline is up.
  {
    bool capture_running = capture && capture->IsCapturing();
    bool active = IsActive();
    CheckCaptureInvariant(active, capture_running, "CastSession::Start");
    state_machine_.AssertCaptureInvariant(capture_running, "CastSession::Start");
  }
  return true;
}

void CastSession::QueueCapturedVideoFrame(CapturedVideoFrame frame) {
  if (!is_streaming_.load() || stop_requested_.load()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(video_queue_mutex_);
    if (pending_video_frame_.has_value()) {
      video_queue_overruns_++;
      video_frames_dropped_capture_++;
    }
    pending_video_frame_ = std::move(frame);
  }
  video_queue_cv_.notify_one();
}

void CastSession::VideoEncodeLoop() {
#if defined(_WIN32)
  // Media Foundation transforms and COM-based capture objects are created and
  // used on this thread; it must be in the multithreaded apartment explicitly
  // rather than relying on whatever the process happened to initialise.
  const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  struct ComScope {
    bool owned;
    ~ComScope() {
      if (owned) CoUninitialize();
    }
  } com_scope{SUCCEEDED(com_hr)};
#endif
  while (is_streaming_.load() && !stop_requested_.load()) {
    CapturedVideoFrame frame;
    {
      std::unique_lock<std::mutex> lock(video_queue_mutex_);
      video_queue_cv_.wait(lock, [this] {
        return pending_video_frame_.has_value() || !is_streaming_.load() || stop_requested_.load();
      });
      if (!is_streaming_.load() || stop_requested_.load()) {
        break;
      }
      frame = std::move(*pending_video_frame_);
      pending_video_frame_.reset();
    }
    const auto pipeline_start = std::chrono::steady_clock::now();
    ProcessVideoFrame(frame);
    RecordVideoPipelineTime(pipeline_start);
  }
}

void CastSession::RecordVideoPipelineTime(std::chrono::steady_clock::time_point started) {
  const int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
  const int32_t clamped = static_cast<int32_t>(std::clamp<int64_t>(elapsed_us, 0, 1000000));
  {
    std::lock_guard<std::mutex> lock(encode_times_mutex_);
    encode_times_us_[encode_times_pos_] = clamped;
    encode_times_pos_ = (encode_times_pos_ + 1) % encode_times_us_.size();
    if (encode_times_count_ < encode_times_us_.size()) {
      ++encode_times_count_;
    }
  }
  encoded_frames_total_.fetch_add(1, std::memory_order_relaxed);
}

void CastSession::EvaluateEncodePressure() {
  const auto now = std::chrono::steady_clock::now();
  if (last_pressure_eval_.time_since_epoch().count() != 0 &&
      now - last_pressure_eval_ < std::chrono::seconds(2)) {
    return;
  }
  last_pressure_eval_ = now;

  std::array<int32_t, 240> samples{};
  size_t count = 0;
  {
    std::lock_guard<std::mutex> lock(encode_times_mutex_);
    count = encode_times_count_;
    std::copy_n(encode_times_us_.begin(), count, samples.begin());
  }

  const uint64_t encoded_total = encoded_frames_total_.load(std::memory_order_relaxed);
  const uint64_t encoded_delta = encoded_total - encoded_frames_at_pressure_eval_;
  encoded_frames_at_pressure_eval_ = encoded_total;
  const uint64_t dropped_total = video_frames_dropped_capture_.load(std::memory_order_relaxed);
  const uint64_t dropped_delta = dropped_total - dropped_frames_at_pressure_eval_;
  dropped_frames_at_pressure_eval_ = dropped_total;

  // A frozen stream or a stalled encoder produced no timing evidence in this
  // window; re-reporting the previous p90 would ratchet the ladder down while
  // nothing is being encoded. Dropped captures still count: frames arriving
  // with no encoder consuming them is exactly the pressure this guards.
  if (encoded_delta == 0 && dropped_delta == 0) return;

  if (count < 8) return;

  std::vector<int32_t> sorted(samples.begin(), samples.begin() + count);
  const size_t p90_index = (sorted.size() * 9) / 10;
  std::nth_element(sorted.begin(), sorted.begin() + p90_index, sorted.end());
  const int target_fps = std::max(1, adaptive_controller_.GetCurrentFramerate());
  const double budget_us = 1000000.0 / target_fps;
  const double utilization = static_cast<double>(sorted[p90_index]) / budget_us;

  // A capture source faster than the target (a 120 Hz compositor feeding a
  // 60 fps session) supersedes frames in the mailbox without the encoder being
  // behind. Only the part of the drop count that fills a frame deficit against
  // the window's expected frames is real pressure.
  const uint64_t expected_frames = static_cast<uint64_t>(target_fps) * 2;
  const uint64_t deficit = expected_frames > encoded_delta ? expected_frames - encoded_delta : 0;
  const double dropped_fraction = expected_frames > 0
                                      ? static_cast<double>(std::min(dropped_delta, deficit)) /
                                            static_cast<double>(expected_frames)
                                      : 0.0;

  adaptive_controller_.ReportEncodeUtilization(utilization, dropped_fraction);
}

void CastSession::ProcessVideoFrame(const CapturedVideoFrame& vf) {
  std::shared_ptr<FrameCrypto> crypto;
  std::shared_ptr<RtpPacketizer> packetizer;
  std::shared_ptr<CastTransport> transport;
  {
    std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
    crypto = video_crypto_;
    packetizer = video_packetizer_;
    transport = transport_;
  }
  if (!is_streaming_.load() || !crypto || !packetizer || !transport) {
    return;
  }
  if (is_frozen_.load()) {
    return;
  }

  // The capturer signals that the source disappeared (e.g. the shared window
  // was closed). Fail the session with a clear message instead of stalling.
  if (vf.source_lost) {
    // source_ is written by StartStreamingMedia() on the adaptation thread during
    // a reconnect, so read the flag under its lock rather than racing on the
    // whole struct (which owns a std::string).
    bool window_source;
    {
      std::lock_guard<std::mutex> plock(params_mutex_);
      window_source = source_.IsWindow();
    }
    FailSession(window_source ? "Shared window was closed" : "Capture source was lost");
    return;
  }

  EncodedFrame raw_frame;
  int64_t encode_ms = 0;
  int64_t raw_source_ts_us = SteadyUs(vf.timestamp);
  int64_t enc_in_us = 0;
  {
    std::lock_guard<std::mutex> elock(video_encoder_mutex_);
    if (!video_encoder_) {
      return;
    }
    auto enc_start = std::chrono::steady_clock::now();
    enc_in_us = SteadyUs(enc_start);
    bool ok = video_encoder_->Encode(vf, raw_frame);
    auto enc_end = std::chrono::steady_clock::now();
    encode_ms = std::chrono::duration_cast<std::chrono::milliseconds>(enc_end - enc_start).count();
    if (!ok) {
      return;
    }
  }
  const int64_t enc_out_us = SteadyUs(raw_frame.capture_time);
  last_video_capture_us_.store(enc_out_us);

  // Synchronize adaptive playout delay target with video frame emission.
  // Emit 0x0402 only when negotiated and only on delay changes, during the
  // 5-frame / 500 ms confirmation window after a change, or on keyframes.
  const int adapted_delay_ms = playout_delay_ms_.load();
  if (!video_supports_adaptive_delay_.load() || adapted_delay_ms <= 0) {
    raw_frame.playout_delay = std::chrono::milliseconds(0);
  } else {
    const auto now = std::chrono::steady_clock::now();
    const bool delay_changed = (adapted_delay_ms != last_sent_video_delay_ms_);
    if (delay_changed) {
      last_sent_video_delay_ms_ = adapted_delay_ms;
      video_delay_resync_frames_ = 5;
      video_delay_resync_until_ = now + std::chrono::milliseconds(500);
    }
    if (video_delay_resync_frames_ > 0 && now > video_delay_resync_until_) {
      video_delay_resync_frames_ = 0;
    }
    const bool in_resync_window =
        video_delay_resync_frames_ > 0 && now <= video_delay_resync_until_;
    const bool is_key = (raw_frame.dependency == FrameDependency::kKeyFrame);
    if (delay_changed || in_resync_window || is_key) {
      raw_frame.playout_delay = std::chrono::milliseconds(adapted_delay_ms);
      if (video_delay_resync_frames_ > 0) {
        --video_delay_resync_frames_;
      }
    } else {
      raw_frame.playout_delay = std::chrono::milliseconds(0);
    }
  }

  const bool verbose_json = Logger::Instance().IsVerboseJsonEnabled();
  if (verbose_json) {
    {
      std::lock_guard<std::mutex> tlock(av_telemetry_mutex_);
      last_video_trace_frame_id_ = raw_frame.frame_id;
      last_video_raw_source_us_ = raw_source_ts_us;
      last_video_enc_in_us_ = enc_in_us;
    }
    if (raw_frame.dependency == FrameDependency::kKeyFrame) {
      AvSyncTrace trace;
      trace.stream = "v";
      trace.frame_id = raw_frame.frame_id;
      trace.capture_steady_us = enc_out_us;
      trace.raw_source_ts_us = raw_source_ts_us;
      trace.enc_in_us = enc_in_us;
      trace.enc_out_capture_us = enc_out_us;
      trace.rtp_ts = raw_frame.rtp_timestamp;
      trace.send_steady_us = SteadyUs(std::chrono::steady_clock::now());
      Logger::Instance().LogAvSyncTrace(trace);
    }
  }

  std::vector<uint8_t> encrypted_payload = crypto->Encrypt(raw_frame.frame_id, raw_frame.data);
  raw_frame.data = std::move(encrypted_payload);

  // rtp stage
  auto packets = packetizer->PacketizeFrame(raw_frame);
  uint32_t udp_bytes = 0;
  for (const auto& pkt : packets) {
    udp_bytes += static_cast<uint32_t>(pkt.data.size());
  }

  // udp stage
  bool sent = transport->SendPackets(packets);
  if (sent) {
    last_video_send_ms_.store(SteadyNowMs());
  }

  // Emit JSON sidecar breadcrumb with required fields: frame_id, encode_ms, udp_bytes, rtt_ms, nack_count
  // Pipeline string captures all stages
  if (verbose_json) {
    StreamStats st = transport->GetStats();
    // Use steady duration for pipeline if needed, but spec requires encode_ms
    Logger::Instance().LogBreadcrumb(
        raw_frame.frame_id, encode_ms, udp_bytes, st.round_trip_time_ms, st.nacks_received);
    // Keep line-oriented JSON: each line is a JSON object
  }
}

void CastSession::ProcessAudioFrame(const CapturedAudioFrame& af) {
  // Track recent capture-to-callback lag for stall keepalive anchoring, then
  // enter the shared audio path (post-encode timestamps feed A/V offset).
  const int64_t now_us = SteadyUs(std::chrono::steady_clock::now());
  const int64_t lag_us = std::clamp<int64_t>(now_us - SteadyUs(af.timestamp), 0, 300000);
  recent_audio_lag_us_.store(lag_us);
  ProcessAudioFrameInternal(af, /*allow_mute_check=*/true);
}

void CastSession::ProcessAudioFrameInternal(const CapturedAudioFrame& af, bool allow_mute_check) {
  std::shared_ptr<FrameCrypto> crypto;
  std::shared_ptr<RtpPacketizer> packetizer;
  std::shared_ptr<CastTransport> transport;
  {
    std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
    crypto = audio_crypto_;
    packetizer = audio_packetizer_;
    transport = transport_;
  }
  if (!is_streaming_.load() || !crypto || !packetizer || !transport) {
    return;
  }

  CapturedAudioFrame stamped = af;
  if (allow_mute_check && is_audio_muted_.load()) {
    // Preserve the live device timestamp across mute so unmute resumes on
    // the exact acoustic timeline with zero discontinuity or ramp.
    stamped.pcm_data.assign(stamped.pcm_data.size(), 0);
  }

  std::vector<RtpPacket> packets;
  {
    std::lock_guard<std::mutex> audio_lock(audio_mutex_);
    if (!audio_encoder_ || !is_streaming_.load()) {
      return;
    }

    // Strict 1-us monotonic floor without clamping soundcard rate corrections.
    const int64_t last_capture_us = last_audio_emit_us_.load();
    if (last_capture_us > 0 && SteadyUs(stamped.timestamp) <= last_capture_us) {
      stamped.timestamp =
          std::chrono::steady_clock::time_point(std::chrono::microseconds(last_capture_us + 1));
    }

    const int64_t enc_in_us = SteadyUs(std::chrono::steady_clock::now());
    EncodedFrame raw_frame;
    if (!audio_encoder_->Encode(stamped, raw_frame)) {
      return;
    }

    const int64_t lookahead_us = audio_encoder_->GetLookaheadUs();
    const int64_t emit_us = SteadyUs(raw_frame.capture_time) + lookahead_us;
    const int64_t next_emit_us =
        (last_capture_us > 0) ? std::max(emit_us, last_capture_us + 1) : emit_us;
    last_audio_emit_us_.store(next_emit_us);

    if (have_last_audio_rtp_ts_) {
      const int64_t delta_rtp =
          static_cast<int64_t>(static_cast<int32_t>(raw_frame.rtp_timestamp - last_audio_rtp_ts_));
      const int64_t expected_ticks = (stamped.samples_per_channel > 0)
                                         ? static_cast<int64_t>(stamped.samples_per_channel)
                                         : 480;
      audio_rtp_step_error_ticks_.fetch_add(delta_rtp - expected_ticks, std::memory_order_relaxed);
    }
    last_audio_rtp_ts_ = raw_frame.rtp_timestamp;
    have_last_audio_rtp_ts_ = true;

    if (allow_mute_check) {
      last_audio_capture_us_.store(SteadyUs(raw_frame.capture_time));
      SampleAvCaptureOffset();
    }

    if (Logger::Instance().IsVerboseJsonEnabled()) {
      std::lock_guard<std::mutex> tlock(av_telemetry_mutex_);
      last_audio_trace_frame_id_ = raw_frame.frame_id;
      last_audio_raw_source_us_ = SteadyUs(af.timestamp);
      last_audio_enc_in_us_ = enc_in_us;
    }

    // Conditional 0x0402 extension: only when negotiated and only on delay
    // change, during the 5-frame / 500 ms confirmation window, or every 50th
    // frame (500 ms heartbeat).
    const int adapted_delay_ms = playout_delay_ms_.load();
    if (!audio_supports_adaptive_delay_.load() || adapted_delay_ms <= 0) {
      raw_frame.playout_delay = std::chrono::milliseconds(0);
    } else {
      const auto now = std::chrono::steady_clock::now();
      const bool delay_changed = (adapted_delay_ms != last_sent_audio_delay_ms_);
      if (delay_changed) {
        last_sent_audio_delay_ms_ = adapted_delay_ms;
        audio_delay_resync_frames_ = 5;
        audio_delay_resync_until_ = now + std::chrono::milliseconds(500);
        audio_delay_heartbeat_counter_ = 0;
      }
      if (audio_delay_resync_frames_ > 0 && now > audio_delay_resync_until_) {
        audio_delay_resync_frames_ = 0;
      }
      const bool in_resync_window =
          audio_delay_resync_frames_ > 0 && now <= audio_delay_resync_until_;
      const bool heartbeat_due = (++audio_delay_heartbeat_counter_ >= 50);
      if (heartbeat_due) {
        audio_delay_heartbeat_counter_ = 0;
      }
      if (delay_changed || in_resync_window || heartbeat_due) {
        raw_frame.playout_delay = std::chrono::milliseconds(adapted_delay_ms);
        if (audio_delay_resync_frames_ > 0) {
          --audio_delay_resync_frames_;
        }
      } else {
        raw_frame.playout_delay = std::chrono::milliseconds(0);
      }
    }

    std::vector<uint8_t> encrypted_payload = crypto->Encrypt(raw_frame.frame_id, raw_frame.data);
    raw_frame.data = std::move(encrypted_payload);
    packets = packetizer->PacketizeFrame(raw_frame);
  }

  // Send outside audio_mutex_ so transport pacing never stalls audio callbacks
  // or SetLiveAudioBitrateBps() / StopMediaPipeline().
  if (!packets.empty() && transport->SendPackets(packets)) {
    last_audio_send_ms_.store(SteadyNowMs());
  }
}

// Keepalive silence frame emitted by AdaptationLoop when capture stalls >200 ms.
// Anchored to wall_now - recent_audio_lag_us_ and never behind last_emit + frame_us.
void CastSession::InjectSilenceAudioFrame() {
  CapturedAudioFrame af;
  af.sample_rate = 48000;
  af.channels = 2;
  af.samples_per_channel = 480;
  const int64_t rate = std::max(af.sample_rate, 1);
  const int64_t frame_us = (1000000LL * static_cast<int64_t>(af.samples_per_channel)) / rate;
  const auto wall_now = std::chrono::steady_clock::now();
  const auto target_ts = wall_now - std::chrono::microseconds(recent_audio_lag_us_.load());
  const int64_t last_emit = last_audio_emit_us_.load();
  af.timestamp = (last_emit > 0) ? std::max(std::chrono::steady_clock::time_point(
                                                std::chrono::microseconds(last_emit + frame_us)),
                                            target_ts)
                                 : target_ts;
  af.pcm_data.assign(static_cast<size_t>(af.samples_per_channel * af.channels * 2), 0);
  ProcessAudioFrameInternal(af, /*allow_mute_check=*/false);
}

void CastSession::SampleAvCaptureOffset() {
  // A frozen stream stops stamping last_video_capture_us_ (ProcessVideoFrame
  // returns before it), so sampling here would add the freeze duration to every
  // audio frame and report a drift that is an artefact of the freeze, not a
  // desync. The window restarts from the first frame after unfreeze.
  if (is_frozen_.load()) return;
  const int64_t audio_us = last_audio_capture_us_.load();
  const int64_t video_us = last_video_capture_us_.load();
  if (audio_us == 0 || video_us == 0) return;
  av_offset_sum_us_.fetch_add(audio_us - video_us);
  av_offset_count_.fetch_add(1);
}

void CastSession::MaybeLogSessionStats() {
  const auto now = std::chrono::steady_clock::now();
  if (last_av_window_log_.time_since_epoch().count() == 0) {
    last_av_window_log_ = now;
    prev_av_window_time_ = now;
  } else if (now - last_av_window_log_ >= std::chrono::seconds(2)) {
    const int64_t offset_samples = av_offset_count_.exchange(0);
    const int64_t offset_sum = av_offset_sum_us_.exchange(0);
    const int64_t av_capture_offset_us = (offset_samples > 0) ? (offset_sum / offset_samples) : 0;
    if (offset_samples > 0) {
      session_log_offset_sum_us_ += offset_sum;
      session_log_offset_count_ += offset_samples;
    }

    const bool have_sr_skew = have_sr_origin_skew_.load();
    const int64_t sr_skew_us = have_sr_skew ? last_sr_origin_skew_us_.load() : 0;
    if (have_sr_skew) {
      av_sync_offset_ms_.store(
          static_cast<int32_t>(std::llround(static_cast<double>(sr_skew_us) / 1000.0)));
      if (have_prev_sr_window_skew_) {
        const double dt_s =
            std::max(0.001, std::chrono::duration<double>(now - prev_av_window_time_).count());
        av_sync_drift_us_per_s_.store(static_cast<int32_t>(
            std::llround(static_cast<double>(sr_skew_us - prev_sr_window_skew_us_) / dt_s)));
      }
      prev_sr_window_skew_us_ = sr_skew_us;
      have_prev_sr_window_skew_ = true;
    } else if (offset_samples > 0) {
      if (have_prev_capture_window_offset_) {
        const double dt_s =
            std::max(0.001, std::chrono::duration<double>(now - prev_av_window_time_).count());
        av_sync_drift_us_per_s_.store(static_cast<int32_t>(std::llround(
            static_cast<double>(av_capture_offset_us - prev_capture_window_offset_us_) / dt_s)));
      }
      prev_capture_window_offset_us_ = av_capture_offset_us;
      have_prev_capture_window_offset_ = true;
    }
    prev_av_window_time_ = now;
    last_av_window_log_ = now;

    const int64_t rtp_step_err = audio_rtp_step_error_ticks_.exchange(0);
    if (Logger::Instance().IsVerboseJsonEnabled()) {
      AvSyncWindow win;
      win.av_capture_offset_us = av_capture_offset_us;
      win.av_sr_origin_skew_us = sr_skew_us;
      win.audio_rtp_step_error_ticks = rtp_step_err;
      Logger::Instance().LogAvSyncWindow(win);
    }
  }

  if (last_session_log_.time_since_epoch().count() != 0 &&
      now - last_session_log_ < std::chrono::seconds(10)) {
    return;
  }
  last_session_log_ = now;
  StreamStats s = GetStats();
  LOG_INFO << "Session stats: frames=" << s.frames_sent << " nack=" << s.nacks_received
           << " pli=" << s.pli_received << " loss=" << (s.packet_loss_fraction * 100.0) << "%"
           << " bitrate=" << s.bitrate_kbps << "kbps"
           << " fps=" << s.current_fps << " audio_ok=" << (enable_audio_ ? "yes" : "off");
  if (session_log_offset_count_ > 0) {
    const int64_t offset_us = session_log_offset_sum_us_ / session_log_offset_count_;
    // Both stamps are source-timeline instants, so a steady offset is pipeline
    // age asymmetry — audio's render position sits slightly ahead of now and
    // video's present time slightly behind it — not misalignment. Only the
    // change between windows desyncs the receiver, so report that too.
    std::ostringstream drift;
    if (av_offset_have_prev_.exchange(true)) {
      const int64_t delta_us = offset_us - av_offset_prev_us_.exchange(offset_us);
      drift << ", drift " << delta_us << " us";
    }
    av_offset_prev_us_.store(offset_us);
    LOG_INFO << "A/V capture offset avg: " << offset_us << " us over " << session_log_offset_count_
             << " samples" << drift.str();
    session_log_offset_sum_us_ = 0;
    session_log_offset_count_ = 0;
  }
}

void CastSession::HandleFatalFailure() {
  std::string reason;
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    reason = fail_reason_.empty() ? "Connection lost — tap Cast to retry" : fail_reason_;
  }
  LOG_ERROR << reason;

  StopMediaPipeline();
  {
    auto ch = Channel();
    std::string sid;
    {
      std::lock_guard<std::mutex> lock(channel_mutex_);
      sid = app_session_id_;
      cast_channel_.reset();
    }
    if (ch && ch->IsConnected() && !sid.empty()) {
      ch->StopApp(sid);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      ch->Disconnect();
    } else if (ch) {
      ch->Disconnect();
    }
  }
  recovery_.Reset();

  ErrorCallback cb;
  {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    cb = error_callback_;
  }
  if (cb) {
    cb(reason);
  }
  // The matrix decides kFailed before it ever consults the per-state rows, so
  // this transition cannot be refused.
  if (state_machine_.GetState() != SessionState::kFailed) {
    state_machine_.TransitionTo(SessionState::kFailed, reason);
  }
}

void CastSession::AdaptationLoop() {
  while (!stop_requested_.load()) {
    if (fatal_fail_.load()) {
      HandleFatalFailure();
      return;
    }
    if (!is_streaming_.load() && !recovery_.IsRecovering()) {
      break;
    }

    if (recovery_.IsRecovering() || state_machine_.GetState() == SessionState::kReconnecting) {
      if (!media_stopped_for_reconnect_.exchange(true)) {
        StopMediaPipeline();
        auto ch = Channel();
        std::string sid;
        {
          std::lock_guard<std::mutex> lock(channel_mutex_);
          sid = app_session_id_;
        }
        if (ch) {
          if (ch->IsConnected() && !sid.empty()) {
            ch->StopApp(sid);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
          }
          ch->Disconnect();
        }
      }

      if (recovery_.HasTimedOut()) {
        {
          std::lock_guard<std::mutex> lk(cv_mutex_);
          fail_reason_ = "Reconnect timed out — tap Cast to retry";
        }
        fail_requested_ = true;
        fatal_fail_ = true;
        HandleFatalFailure();
        return;
      }

      recovery_.IncrementAttempt();
      DeviceLookupCallback lookup_cb;
      {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        lookup_cb = device_lookup_;
      }
      CastDevice dev_copy;
      {
        std::lock_guard<std::mutex> plock(params_mutex_);
        dev_copy = target_device_;
      }
      if (lookup_cb) {
        auto d = lookup_cb(dev_copy.id, dev_copy.ip_address);
        if (d.has_value()) {
          std::lock_guard<std::mutex> plock(params_mutex_);
          target_device_ = *d;
          dev_copy = *d;
        }
      }

      // Cap the exponent, not the result: `1 << n` is signed-overflow UB once a
      // long reconnect window lets the attempt count reach 31, and a masked
      // shift would then collapse the backoff to a 1 s retry storm. 1/2/4/8 s
      // is the same schedule this had for the first four attempts.
      const int backoff_exp = std::clamp(recovery_.GetAttemptCount() - 1, 0, 3);
      const int sleep_sec = 1 << backoff_exp;

      // Phase 0.5 audit: verify matrix allows this transition.
      if (state_machine_.CanTransitionTo(SessionState::kReconnecting)) {
        state_machine_.TransitionTo(SessionState::kReconnecting,
                                    "Wi-Fi glitch — retry " +
                                        std::to_string(recovery_.GetAttemptCount()) + " to " +
                                        dev_copy.name + " in " + std::to_string(sleep_sec) + "s");
      } else {
        LOG_WARN << "AdaptationLoop: invalid Reconnecting transition from "
                 << SessionStateToString(state_machine_.GetState());
      }
      {
        std::unique_lock<std::mutex> alk(adapt_mutex_);
        adapt_cv_.wait_for(alk, std::chrono::seconds(sleep_sec), [this] {
          return stop_requested_.load() || fatal_fail_.load();
        });
      }
      if (stop_requested_.load()) return;
      if (fatal_fail_.load()) {
        HandleFatalFailure();
        return;
      }

      LOG_INFO << "Attempting session recovery (attempt #" << recovery_.GetAttemptCount() << ") to "
               << dev_copy.name << " at " << dev_copy.ip_address << "...";

      fail_requested_ = false;
      if (NegotiateControlPlane() && StartStreamingMedia()) {
        recovery_.Reset();
        media_stopped_for_reconnect_ = false;
        video_stalling_ = false;
        last_video_send_ms_.store(SteadyNowMs());
        last_audio_send_ms_.store(SteadyNowMs());
        last_session_log_ = std::chrono::steady_clock::now();
        // Audit: CanTransitionTo check for Streaming after recovery.
        if (state_machine_.CanTransitionTo(SessionState::kStreaming)) {
          state_machine_.TransitionTo(SessionState::kStreaming,
                                      "Your display is on " + dev_copy.name);
        } else {
          // A concurrent Stop() or fatal failure moved the machine out from
          // under the recovery. Keep the pipeline down: streaming with a state
          // that no longer owns it is the orphan session Stop() exists to
          // prevent.
          LOG_WARN << "AdaptationLoop: cannot transition to Streaming from "
                   << SessionStateToString(state_machine_.GetState());
          StopMediaPipeline();
        }
      } else {
        StopMediaPipeline();
        if (auto ch = Channel()) {
          ch->Disconnect();
        }
      }

      continue;
    }

    {
      std::unique_lock<std::mutex> alk(adapt_mutex_);
      adapt_cv_.wait_for(alk, std::chrono::milliseconds(500), [this] {
        return !is_streaming_.load() || stop_requested_.load() || fail_requested_.load() ||
               fatal_fail_.load() || recovery_.IsRecovering();
      });
    }
    if (stop_requested_.load()) break;
    if (fatal_fail_.load()) {
      HandleFatalFailure();
      return;
    }
    if (recovery_.IsRecovering()) continue;

    // Latch the adaptive playout delay once per tick; both the audio and the
    // video packetizer read this single value so their latency extensions
    // always agree.
    playout_delay_ms_.store(adaptive_controller_.GetPlayoutDelayMs());

    if (fail_requested_.load()) {
      std::string reason;
      {
        std::lock_guard<std::mutex> lk(cv_mutex_);
        reason = fail_reason_;
      }
      RequestReconnect(reason.empty() ? "Connection lost" : reason);
      continue;
    }
    if (auto ch = Channel()) {
      if (!ch->IsConnected() || ch->HeartbeatTimedOut()) {
        RequestReconnect("Cast channel lost — reconnecting");
        continue;
      }
    }

    int64_t now_ms = SteadyNowMs();
    // Freezing the picture is a deliberate, user-visible pause: ProcessVideoFrame
    // returns early while frozen, so last_video_send_ms_ stops advancing and the
    // stall detector below would tear down + renegotiate the session after 5s.
    // Treat frozen as healthy: keep the bookkeeping clean and skip the stall /
    // ForceKeyFrame block entirely (never force a keyframe while frozen). The
    // audio keepalive and adaptive check below still run.
    if (is_frozen_.load()) {
      last_video_send_ms_.store(now_ms);
      video_stalling_ = false;
    } else {
      int64_t last_v = last_video_send_ms_.load();
      if (last_v > 0 && (now_ms - last_v) > 400) {
        auto now = std::chrono::steady_clock::now();
        if (last_video_stall_warn_.time_since_epoch().count() == 0 ||
            now - last_video_stall_warn_ >= std::chrono::seconds(2)) {
          LOG_WARN << "Video stall: no frame sent for " << (now_ms - last_v)
                   << "ms; forcing keyframe";
          last_video_stall_warn_ = now;
        }
        if (!video_stalling_) {
          video_stalling_ = true;
          video_stall_started_ = now;
        } else if (now - video_stall_started_ >= std::chrono::seconds(5)) {
          RequestReconnect("Video stalled — reconnecting");
          continue;
        }
        std::lock_guard<std::mutex> elock(video_encoder_mutex_);
        if (video_encoder_) {
          video_encoder_->ForceKeyFrame();
        }
      } else {
        video_stalling_ = false;
      }
    }

    if (enable_audio_) {
      int64_t last_a = last_audio_send_ms_.load();
      if (last_a > 0 && (now_ms - last_a) > 200) {
        auto now = std::chrono::steady_clock::now();
        if (last_audio_stall_warn_.time_since_epoch().count() == 0 ||
            now - last_audio_stall_warn_ >= std::chrono::seconds(2)) {
          LOG_WARN << "Audio stall: injecting silence keepalive (" << (now_ms - last_a) << "ms)";
          last_audio_stall_warn_ = now;
        }
        InjectSilenceAudioFrame();
      }

      // The capture thread ends when its endpoint disappears and cannot be
      // reopened (device removed, driver reset). Keep trying to bring audio
      // back instead of leaving the TV on silence for the rest of the session.
      // Never hold audio_mutex_ across blocking Start().
      const auto retry_now = std::chrono::steady_clock::now();
      if (retry_now - last_audio_restart_ >= std::chrono::seconds(3)) {
        auto audio_cap = AudioCapture();
        if (audio_cap && !audio_cap->IsCapturing() && is_streaming_.load() &&
            !stop_requested_.load()) {
          last_audio_restart_ = retry_now;
          std::lock_guard<std::mutex> cap_lock(audio_capture_mutex_);
          audio_cap = AudioCapture();
          if (audio_cap && !audio_cap->IsCapturing() && is_streaming_.load() &&
              !stop_requested_.load()) {
            if (audio_cap->Start(48000, 2)) {
              if (!is_streaming_.load() || stop_requested_.load()) {
                audio_cap->Stop();
              } else {
                LOG_INFO << "Audio capture restarted";
              }
            } else {
              LOG_WARN << "Audio capture is down; retrying in 3 s";
            }
          }
        }
      }
    }

    EvaluateEncodePressure();
    MaybeLogSessionStats();

    StreamStats updated;
    bool adapted = false;
    bool reconfigure_failed = false;
    {
      std::unique_lock<std::mutex> session_lock(params_mutex_);
      adapted = adaptive_controller_.CheckAdaptation(updated);
      if (adapted) {
        current_stats_.bitrate_kbps = updated.bitrate_kbps;
        current_stats_.target_delay_ms = updated.target_delay_ms;
        current_stats_.current_resolution = updated.current_resolution;
        current_stats_.current_framerate = updated.current_framerate;
      }
      // The codec work below can reopen the encoder, which takes hundreds of
      // milliseconds, so the parameters lock is dropped first: GetStats() takes
      // it on the GUI thread (stats timer) and on the channel thread (the
      // GET_STATUS reply) and must not stall for a whole rebuild.
      session_lock.unlock();

      if (!adapted) continue;

      std::lock_guard<std::mutex> elock(video_encoder_mutex_);
      if (video_encoder_) {
        const VideoEncoderConfig enc_cfg = video_encoder_->GetConfig();
        const bool geometry_changed = enc_cfg.width != (updated.current_resolution.width & ~1) ||
                                      enc_cfg.height != (updated.current_resolution.height & ~1) ||
                                      enc_cfg.framerate != updated.current_framerate;
        const bool bitrate_changed = enc_cfg.bitrate_kbps != updated.bitrate_kbps;
        if (geometry_changed) {
          VideoEncoderConfig new_cfg = enc_cfg;
          new_cfg.width = updated.current_resolution.width & ~1;
          new_cfg.height = updated.current_resolution.height & ~1;
          new_cfg.framerate = updated.current_framerate;
          new_cfg.bitrate_kbps = updated.bitrate_kbps;
          new_cfg.playout_delay_ms = updated.target_delay_ms;
          new_cfg.gop_size = 0;  // let encoder pick (intra_refresh => large GOP)
          reconfigure_failed = !video_encoder_->Reconfigure(new_cfg);
          if (!reconfigure_failed) {
            // A clean IDR prevents decoder artifacts after a VAAPI/x264
            // rate-control change.
            video_encoder_->ForceKeyFrame();
          }
        } else if (bitrate_changed) {
          // Rate is settable in place. Reopening the encoder for a
          // bitrate-only step tore down and rebuilt the codec ~20 times in
          // 4.5 minutes on a healthy link, and each rebuild blocked the
          // encode thread for its duration — a visible picture freeze.
          video_encoder_->SetBitrate(updated.bitrate_kbps);
          video_encoder_->ForceKeyFrame();
        }
      }
    }
    if (adapted) {
      if (reconfigure_failed) {
        RequestReconnect("Encoder reconfigure failed");
        continue;
      }
      if (auto cap = DisplayCapture()) {
        cap->SetTargetFps(updated.current_framerate);
      }
      // The measurements collected for the old geometry must not judge the new
      // one: a run of slow 1080p frames would still sit in the p90 window
      // after a step to 720p and trigger a second, unnecessary downshift.
      {
        std::lock_guard<std::mutex> elock(encode_times_mutex_);
        encode_times_count_ = 0;
        encode_times_pos_ = 0;
      }
      encoded_frames_at_pressure_eval_ = encoded_frames_total_.load(std::memory_order_relaxed);
      dropped_frames_at_pressure_eval_ =
          video_frames_dropped_capture_.load(std::memory_order_relaxed);

      if (!reconfigure_failed) {
        EmitTransitionTrace("v", last_video_capture_us_.load());
      }
      LOG_INFO << "Adaptive encode -> " << updated.current_resolution.width << "x"
               << updated.current_resolution.height << " @" << updated.current_framerate << "fps, "
               << updated.bitrate_kbps << " kbps";
    }
  }
}

void CastSession::RequestReconnect(const std::string& reason) {
  if (stop_requested_.load() || fatal_fail_.load()) return;

  // StartRecovery() is atomic: exactly one of several racing threads opens the
  // window, the rest just check whether it has run out.
  if (!recovery_.StartRecovery(reason)) {
    if (recovery_.HasTimedOut()) {
      FailSession(reason);
    }
    return;
  }
  media_stopped_for_reconnect_ = false;
  fail_requested_ = false;
  std::string device_name;
  {
    std::lock_guard<std::mutex> plock(params_mutex_);
    device_name = target_device_.name;
  }
  // Phase 0.5 audit: ensure TransitionTo caller is valid against matrix.
  if (state_machine_.CanTransitionTo(SessionState::kReconnecting)) {
    state_machine_.TransitionTo(SessionState::kReconnecting, "Reconnecting to " + device_name);
  } else {
    LOG_WARN << "RequestReconnect: Cannot transition "
             << SessionStateToString(state_machine_.GetState()) << " -> Reconnecting (" << reason
             << "); failing session instead";
    // Fall back to Failed if reconnect state invalid (e.g., from Idle)
    FailSession(reason);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    cv_.notify_all();
  }
  adapt_cv_.notify_all();
}

void CastSession::StopMediaPipeline() {
  std::lock_guard<std::recursive_mutex> pipeline_lock(pipeline_mutex_);
  auto pipeline_start = std::chrono::steady_clock::now();
  is_streaming_ = false;
  // NOTE: is_frozen_ / is_audio_muted_ are intentionally NOT reset here.
  // StopMediaPipeline() also runs on the mid-session reconnect path, and
  // clearing them there would silently un-freeze/un-mute the core while the UI
  // still shows the toggles on. They are reset in Start() and Stop(), where the
  // session genuinely begins/ends.
  {
    std::lock_guard<std::mutex> qlock(video_queue_mutex_);
    pending_video_frame_.reset();
  }
  video_queue_cv_.notify_all();

  auto cap = DisplayCapture();
  if (cap) {
    cap->Stop();
  }
  JoinOrDetach(video_encode_thread_, 500, "video encode");
  {
    std::lock_guard<std::mutex> cap_lock(audio_capture_mutex_);
    std::shared_ptr<IAudioCapture> audio_cap;
    {
      std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
      audio_cap = std::move(audio_capture_);
    }
    if (audio_cap) {
      audio_cap->Stop();
    }
  }
  if (auto transport = Transport()) {
    transport->Stop();
  }

  std::unique_ptr<IVideoEncoder> released_encoder;
  {
    std::lock_guard<std::mutex> elock(video_encoder_mutex_);
    std::lock_guard<std::mutex> audio_lock(audio_mutex_);
    std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
    // The capture, encode, adaptation and transport threads are all joined by
    // this point, so this is the last reference and the free observes nothing.
    // h264_nvenc's free alone is ~250 ms of GPU-session teardown, which is not
    // latency the stop path should spend.
    released_encoder = std::move(video_encoder_);
    audio_encoder_.reset();
    video_crypto_.reset();
    audio_crypto_.reset();
    video_packetizer_.reset();
    audio_packetizer_.reset();
    transport_.reset();
    audio_capture_.reset();
  }
  ReleaseEncoderLater(std::move(released_encoder));
  auto pipeline_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - pipeline_start)
                         .count();
  if (pipeline_ms > 400) {
    LOG_WARN << "StopMediaPipeline exceeded budget: " << pipeline_ms << " ms";
  }
  // Invariant: capture must not run when not active
  if (cap && cap->IsCapturing() && !state_machine_.IsActive()) {
    LOG_WARN << "Capture still running while session not active";
  }
}

void CastSession::FailSession(const std::string& reason) {
  if (stop_requested_.load()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    fail_reason_ = reason;
  }
  fail_requested_ = true;
  fatal_fail_ = true;
  is_streaming_ = false;
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    cv_.notify_all();
  }
  video_queue_cv_.notify_all();
  adapt_cv_.notify_all();

  // When the adaptation loop is active, let it perform teardown on its own
  // thread so neither video_encode_thread_, receive_thread_, nor adapt_thread_
  // ever detaches itself via JoinOrDetach.
  if (adapt_loop_running_.load()) {
    return;
  }

  // During Start() before adapt_thread_ exists, a background callback (e.g.
  // CastChannel receive thread) must wake Start() rather than calling Stop()
  // (which would self-detach receive_thread_ inside Disconnect()).
  if (starting_.load() && std::this_thread::get_id() != start_thread_id_) {
    return;
  }

  LOG_ERROR << reason;
  ErrorCallback cb;
  {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    cb = error_callback_;
  }
  if (cb) {
    cb(reason);
  }
  // Phase 0.5: audit FailSession caller — TransitionTo Failed is unconditional,
  // because the matrix decides that target before the per-state rows.
  Stop();
}

void CastSession::SetLiveVideoBitrateKbps(uint32_t kbps) {
  kbps = std::max<uint32_t>(1000, kbps);

  uint32_t target_kbps = kbps;
  {
    std::unique_lock<std::mutex> lock(params_mutex_);
    const auto caps = CapabilityModel::Evaluate(target_device_);
    kbps = std::min(kbps, caps.max_bitrate_kbps);
    bitrate_override_kbps_ = kbps;
    options_.video_bitrate_kbps = kbps;
    if (starting_.load()) {
      return;  // Start() picks the new cap up when it sizes the encoder.
    }
    adaptive_controller_.SetBitrateCapKbps(kbps);
    // Reset the adaptive rung to match the user's new bitrate target so
    // emergency downshifts start from the right place.
    adaptive_controller_.ResetRungForBitrate(kbps);

    target_kbps = options_.adaptive_enabled ? adaptive_controller_.GetCurrentBitrateKbps() : kbps;
    if (target_kbps == current_stats_.bitrate_kbps) {
      LOG_INFO << "Video bitrate cap updated to " << kbps
               << " kbps; encoder remains at adaptive target " << target_kbps << " kbps";
      return;
    }

    // Unlock params_mutex_ before locking video_encoder_mutex_ so GetStats() /
    // GET_STATUS never block behind a VAAPI reopen inside SetBitrate().
    lock.unlock();

    {
      std::lock_guard<std::mutex> elock(video_encoder_mutex_);
      if (video_encoder_) {
        video_encoder_->SetBitrate(target_kbps);
        video_encoder_->ForceKeyFrame();
      }
    }

    lock.lock();
    current_stats_.bitrate_kbps = target_kbps;
  }
  EmitTransitionTrace("v", last_video_capture_us_.load());
  LOG_INFO << "Video bitrate cap updated to " << kbps << " kbps; encoder target is " << target_kbps
           << " kbps";
}

void CastSession::SetLiveAudioBitrateBps(uint32_t bps) {
  if (bps == 0) {
    return;
  }
  std::unique_lock<std::mutex> lock(params_mutex_);
  options_.audio_bitrate_bps = bps;
  if (starting_.load()) {
    return;
  }
  lock.unlock();
  std::lock_guard<std::mutex> audio_lock(audio_mutex_);
  if (audio_encoder_) {
    audio_encoder_->SetBitrate(static_cast<int>(bps));
  }
}

void CastSession::SetStreamFrozen(bool freeze) {
  if (!freeze && is_frozen_.load()) {
    // Clear stale pre-freeze video capture timestamp and offset window while
    // is_frozen_ still gates SampleAvCaptureOffset().
    last_video_capture_us_.store(0);
    av_offset_sum_us_.store(0);
    av_offset_count_.store(0);
    av_offset_prev_us_.store(0);
    av_offset_have_prev_.store(false);
  }
  const bool was_frozen = is_frozen_.exchange(freeze);
  if (was_frozen && !freeze) {
    {
      std::lock_guard<std::mutex> elock(video_encoder_mutex_);
      if (video_encoder_) {
        video_encoder_->ForceKeyFrame();
      }
    }
    EmitTransitionTrace("v", last_video_capture_us_.load());
  } else if (!was_frozen && freeze) {
    EmitTransitionTrace("v", last_video_capture_us_.load());
  }
  LOG_INFO << "[Session] Stream freeze set to " << (freeze ? "ON" : "OFF");
}

bool CastSession::IsStreamFrozen() const {
  return is_frozen_.load();
}

void CastSession::SetAudioMuted(bool muted) {
  const bool was_muted = is_audio_muted_.exchange(muted);
  if (was_muted != muted) {
    EmitTransitionTrace("a", last_audio_capture_us_.load());
  }
  LOG_INFO << "[Session] Live audio mute set to " << (muted ? "MUTED" : "UNMUTED");
}

bool CastSession::IsAudioMuted() const {
  return is_audio_muted_.load();
}

void CastSession::SetPlayoutDelayMs(int delay_ms) {
  adaptive_controller_.SetPlayoutDelayMs(delay_ms);
  playout_delay_ms_.store(adaptive_controller_.GetPlayoutDelayMs());
  LOG_INFO << "[Session] Live playout delay target set to " << delay_ms << " ms";
}

void CastSession::SetAdaptiveResolutionChangeAllowed(bool allow) {
  adaptive_controller_.SetAllowResolutionChange(allow);
  LOG_INFO << "[Session] Live adaptive resolution change allowed: " << (allow ? "YES" : "NO");
}

void CastSession::Stop() {
  std::lock_guard<std::recursive_mutex> stop_lock(stop_mutex_);
  if (stopped_) {
    // A repeat Stop() used to be a pure no-op, but Stop() is the only place in
    // the core that can put the shared StateMachine back to Idle, and a Start()
    // that was cancelled between its last stop_requested_ check and a
    // TransitionTo() has already driven it into an active state that this
    // session will never leave. Every later cast on the engine would then fail
    // its "session already active" check for the life of the process, so settle
    // it here.
    //
    // Only while this object's own Start() is still unwinding (starting_):
    // that is the one case where this session can leave the machine active with
    // nobody to undo it. A session whose Start() has already returned owns no
    // part of the machine any more — CastEngine puts the next session on the
    // same StateMachine, and settling Idle from here would cancel a cast that
    // is already streaming.
    if (starting_.load() && state_machine_.IsActive()) {
      state_machine_.TransitionTo(SessionState::kIdle, "Cast cancelled");
    }
    return;
  }
  auto stop_start = std::chrono::steady_clock::now();
  stop_requested_.store(true);
  stopped_ = true;
  // The session is genuinely ending: clear the user-visible stream toggles here
  // (not in StopMediaPipeline, which the reconnect path also calls).
  is_frozen_ = false;
  is_audio_muted_ = false;
  LOG_INFO << "Stopping Cast Session (hard 500ms budget)...";

  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    cv_.notify_all();
    if (active_probe_cv_) {
      active_probe_cv_->notify_all();
    }
  }
  adapt_cv_.notify_all();

  // Phase 0.5: ensure Failed -> Stopping -> Idle via Stop() works.
  // Transition to Stopping first if possible (Idle stays Idle), unless a
  // fatal failure already placed the session in Failed.
  SessionState cur_before = state_machine_.GetState();
  if (cur_before != SessionState::kIdle && cur_before != SessionState::kStopping &&
      !(cur_before == SessionState::kFailed && fail_requested_.load())) {
    // Stopping is accepted from every state except Idle (the matrix decides that
    // before the per-state rows), so there is no refusal to report here.
    state_machine_.TransitionTo(SessionState::kStopping, "Stopping");
  }

  auto pipeline_start = std::chrono::steady_clock::now();
  StopMediaPipeline();
  auto pipeline_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - pipeline_start)
                         .count();
  if (pipeline_ms > 400) {
    LOG_WARN << "StopMediaPipeline() exceeded 400ms budget in Stop(): " << pipeline_ms
             << "ms (total Stop contract <=500ms)";
  }

  JoinOrDetach(adapt_thread_, 500, "adaptation");
  // Cleared after the join, not before: a FailSession() on the video thread
  // during this Stop() must still hand teardown back instead of blocking on
  // stop_mutex_ while Stop() waits to join that very thread.
  adapt_loop_running_ = false;

  {
    auto ch = Channel();
    std::string sid;
    {
      std::lock_guard<std::mutex> lock(channel_mutex_);
      sid = app_session_id_;
      cast_channel_.reset();
    }
    if (ch && ch->IsConnected() && !sid.empty()) {
      ch->StopApp(sid);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      ch->Disconnect();
    } else if (ch) {
      ch->Disconnect();
    }
  }

  recovery_.Reset();

  // Final transition: Stopping -> Idle (or Stopping -> Failed if error)
  if (fail_requested_.load()) {
    std::string reason;
    {
      std::lock_guard<std::mutex> lk(cv_mutex_);
      reason = fail_reason_;
    }
    SessionState cur = state_machine_.GetState();
    if (cur == SessionState::kFailed) {
      // Already transitioned to Failed (e.g. by HandleFatalFailure).
    } else if (cur == SessionState::kStopping) {
      // The matrix can never refuse a transition to Failed, so there is no
      // fallback arm to report.
      state_machine_.TransitionTo(SessionState::kFailed,
                                  reason.empty() ? "Connection lost — tap Cast to retry" : reason);
    } else {
      state_machine_.TransitionTo(SessionState::kFailed,
                                  reason.empty() ? "Connection lost — tap Cast to retry" : reason);
    }
  } else {
    SessionState cur = state_machine_.GetState();
    if (cur == SessionState::kFailed) {
      // Ensure Failed -> Stopping -> Idle works per Phase 0.5
      if (state_machine_.CanTransitionTo(SessionState::kStopping)) {
        state_machine_.TransitionTo(SessionState::kStopping, "Stopping from Failed");
        state_machine_.TransitionTo(SessionState::kIdle, "Cast Stopped");
      } else if (state_machine_.CanTransitionTo(SessionState::kIdle)) {
        state_machine_.TransitionTo(SessionState::kIdle, "Cast Stopped");
      }
    } else if (cur == SessionState::kStopping) {
      state_machine_.TransitionTo(SessionState::kIdle, "Cast Stopped");
    } else {
      if (state_machine_.CanTransitionTo(SessionState::kIdle)) {
        state_machine_.TransitionTo(SessionState::kIdle, "Cast Stopped");
      } else {
        LOG_WARN << "Stop(): cannot transition " << SessionStateToString(cur) << " -> Idle";
      }
    }
  }

  // Phase 0.5: CHECK(IsActive()==capture_running) after Stop.
  auto cap_after = DisplayCapture();
  bool capture_running_after = cap_after && cap_after->IsCapturing();
  bool active_after = IsActive();
  // CheckCaptureInvariant reports in Release too, so this is not debug-only.
  CheckCaptureInvariant(active_after, capture_running_after, "CastSession::Stop");
  state_machine_.AssertCaptureInvariant(capture_running_after, "CastSession::Stop");

  auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - stop_start)
                      .count();
  if (total_ms > 500) {
    LOG_WARN << "Stop() exceeded 500ms budget: " << total_ms << "ms";
  } else if (total_ms > 400) {
    LOG_WARN << "Stop() near budget limit: " << total_ms << "ms";
  } else {
    LOG_INFO << "Stop() completed in " << total_ms << "ms";
  }
}

void CastSession::OnChannelMessage(const std::string& ns, const std::string& payload,
                                   const std::string& src_id, const std::string& dest_id) {
  (void)dest_id;
  if (ns == kNamespaceReceiver) {
    HandleReceiverStatus(payload);
  } else if (ns == kNamespaceWebrtc) {
    HandleWebrtcMessage(payload);
  } else if (ns == kNamespaceConnection) {
    try {
      auto j = nlohmann::json::parse(payload);
      if (j.value("type", "") == "CLOSE" && !stop_requested_.load()) {
        std::string transport_id;
        {
          std::lock_guard<std::mutex> lock(channel_mutex_);
          transport_id = app_transport_id_;
        }
        if (recovery_.IsRecovering()) {
          // The reconnect path STOPs the mirroring app itself before it
          // relaunches, so the app's CLOSE is our own doing. Reading it as the
          // user pressing Back ended every stall-triggered reconnect for good.
          LOG_INFO << "Receiver closed the mirroring app during reconnect (expected)";
        } else if (!transport_id.empty() && src_id == transport_id) {
          // The mirroring app itself closed (Back on the TV remote, another
          // app took over). Relaunching would fight the user, so end the cast.
          LOG_INFO << "Mirroring app closed on the receiver; ending the session";
          FailSession("The cast was ended on the TV");
        } else if (starting_.load()) {
          // starting_ is the startup window on its own: the adaptation thread
          // is created while Start() is still in flight, and its std::thread is
          // not safe to inspect from this (channel) thread.
          LOG_WARN << "Receiver sent CLOSE during startup";
          {
            std::lock_guard<std::mutex> lk(cv_mutex_);
            channel_disconnected_ = true;
            fail_reason_ = "Receiver closed connection";
            fail_requested_ = true;
          }
          cv_.notify_all();
        } else {
          LOG_WARN << "Receiver sent CLOSE during active session";
          RequestReconnect("Receiver closed connection");
        }
      }
    } catch (...) {}
  }
}

void CastSession::OnChannelStatus(bool is_connected, const std::string& error_msg) {
  if (!is_connected && !stop_requested_.load()) {
    LOG_WARN << "Cast Channel connection lost: " << error_msg;
    // One snapshot of the startup window, taken here so the branch that
    // latches the failure and the branch that starts a reconnect cannot
    // disagree with each other. The adaptation thread is created while Start()
    // is still running, so its std::thread cannot be probed from this thread.
    const bool during_start = starting_.load();
    {
      std::lock_guard<std::mutex> lk(cv_mutex_);
      channel_disconnected_ = true;
      if (during_start) {
        fail_reason_ = "Cast channel disconnected: " + error_msg;
        fail_requested_ = true;
      }
    }
    cv_.notify_all();
    if (!during_start) {
      RequestReconnect("Cast channel disconnected: " + error_msg);
    }
  }
}

void CastSession::HandleReceiverStatus(const std::string& payload) {
  try {
    auto j = nlohmann::json::parse(payload);
    if (!j.contains("status") || !j["status"].contains("applications")) {
      return;
    }

    if (!launch_sent_.load()) {
      return;
    }
    const auto& apps = j["status"]["applications"];
    if (apps.is_array() && !apps.empty()) {
      for (const auto& app : apps) {
        std::string app_id = app.value("appId", "");
        // Same two ids LaunchApp() offers, from the generated header, so a
        // refreshed cast_app_ids.h cannot leave this check accepting the old
        // ones.
        if (app_id == kCastMirroringAudioVideoAppId || app_id == kCastMirroringAudioOnlyAppId) {
          std::string session_id = app.value("sessionId", "");
          std::string transport_id = app.value("transportId", "");
          if (transport_id.empty()) {
            continue;
          }
          {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            app_session_id_ = session_id;
            app_transport_id_ = transport_id;
          }
          LOG_INFO << "Mirroring App confirmed running! appId: " << app_id
                   << ", sessionId: " << session_id << ", transportId: " << transport_id;
          std::lock_guard<std::mutex> lk(cv_mutex_);
          launch_received_ = true;
          cv_.notify_all();
          break;
        }
      }
    }
  } catch (...) {}
}

void CastSession::HandleWebrtcMessage(const std::string& payload) {
  try {
    auto j = nlohmann::json::parse(payload);
    std::string type = j.value("type", "");
    if (type == "ANSWER") {
      NegotiatedSessionParams params;
      {
        // The offer number and the stream keys belong to the same negotiation
        // record as negotiated_params_, and NegotiateControlPlane() rewrites
        // them from the adaptation thread on a reconnect, so the whole record
        // is read under the lock that publishes it.
        std::lock_guard<std::mutex> lk(cv_mutex_);
        if (answer_received_ || answer_failed_) {
          return;
        }
        // An ANSWER for some other OFFER (stale, or a duplicate after a
        // reconnect) must not be taken as the reply to the one we just sent.
        if (j.contains("seqNum") && j["seqNum"].is_number_integer() &&
            j["seqNum"].get<int>() != offer_seq_num_) {
          LOG_WARN << "Ignoring ANSWER for seqNum " << j["seqNum"].get<int>() << " (expected "
                   << offer_seq_num_ << ")";
          return;
        }
        if (MirroringNegotiator::ParseAnswerJson(payload,
                                                 video_keys_,
                                                 audio_keys_,
                                                 params,
                                                 offered_video_codec_,
                                                 offered_target_delay_ms_)) {
          negotiated_params_ = params;
          answer_received_ = true;
        } else {
          answer_failed_ = true;  // fail fast instead of waiting out the answer timeout
        }
      }
      cv_.notify_all();
    } else if (type == "GET_STATUS") {
      int seq = j.value("seqNum", 0);
      std::string status_json = MirroringNegotiator::CreateStatusJson(seq, GetStats());
      auto ch = Channel();
      std::string transport_id;
      {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        transport_id = app_transport_id_;
      }
      if (ch && !transport_id.empty()) {
        ch->SendCastMessage(kNamespaceWebrtc, status_json, transport_id, "streaming_sender");
      }
    }
  } catch (...) {}
}

std::shared_ptr<CastChannel> CastSession::Channel() const {
  std::lock_guard<std::mutex> lock(channel_mutex_);
  return cast_channel_;
}

std::shared_ptr<IDisplayCapture> CastSession::DisplayCapture() const {
  std::lock_guard<std::mutex> lock(pipeline_ptr_mutex_);
  return display_capture_;
}

std::shared_ptr<IAudioCapture> CastSession::AudioCapture() const {
  std::lock_guard<std::mutex> lock(pipeline_ptr_mutex_);
  return audio_capture_;
}

std::shared_ptr<CastTransport> CastSession::Transport() const {
  std::lock_guard<std::mutex> lock(pipeline_ptr_mutex_);
  return transport_;
}

StreamStats CastSession::GetStats() const {
  std::lock_guard<std::mutex> lock(params_mutex_);
  StreamStats s = current_stats_;
  if (starting_.load()) {
    // Start() is still building the pipeline on another thread; only the
    // parameters written under params_mutex_ are safe to read.
    s.device_name = target_device_.name;
    s.device_ip = target_device_.ip_address;
    return s;
  }
  s.video_frames_dropped_capture = video_frames_dropped_capture_.load();
  s.video_queue_overruns = video_queue_overruns_.load();
  s.target_delay_ms = adaptive_controller_.GetPlayoutDelayMs();
  if (auto transport = Transport()) {
    StreamStats t_stats = transport->GetStats();
    s.current_fps =
        t_stats.current_fps > 0 ? t_stats.current_fps : current_stats_.current_framerate;
    s.packets_sent = t_stats.packets_sent;
    s.frames_sent = t_stats.frames_sent;
    s.nacks_received = t_stats.nacks_received;
    s.pli_received = t_stats.pli_received;
    s.packet_loss_fraction = t_stats.packet_loss_fraction;
    s.round_trip_time_ms = t_stats.round_trip_time_ms;
  }

  {
    std::lock_guard<std::mutex> elock(const_cast<std::mutex&>(video_encoder_mutex_));
    if (video_encoder_) {
      s.encoder_name = video_encoder_->EncoderName();
    }
  }
  if (auto cap = DisplayCapture()) {
    s.capture_backend = cap->BackendName();
    s.capture_skipped = cap->GetCaptureSkipped();
  }
  s.device_name = target_device_.name;
  s.device_ip = target_device_.ip_address;
  s.display_name = source_.name.empty() ? ("Display " + std::to_string(source_.id)) : source_.name;
  s.source_kind = CaptureSourceKindToString(source_.kind);
  s.adaptive_rung_index = adaptive_controller_.GetCurrentLadderIndex();
  s.adaptive_rung_count = static_cast<int>(adaptive_controller_.GetLadder().size());
  s.adaptive_enabled = adaptive_controller_.IsEnabled();
  s.av_sync_offset_ms = av_sync_offset_ms_.load();
  s.av_sync_drift_us_per_s = av_sync_drift_us_per_s_.load();

  if (recovery_.IsRecovering()) {
    s.recovery_attempt = recovery_.GetAttemptCount();
    s.recovery_elapsed_s = recovery_.GetElapsedSeconds();
  } else {
    s.recovery_attempt = 0;
    s.recovery_elapsed_s = 0;
  }

  if (s.packet_loss_fraction >= 0.05) {
    s.health_hint =
        "Wi-Fi is dropping packets. Adaptive is lowering quality so the picture stays smooth.";
  } else if (s.round_trip_time_ms >= 80) {
    s.health_hint = "The TV is answering slowly. Try 5 GHz Wi-Fi or move closer to the router.";
  } else if (s.encoder_name == "libx264") {
    s.health_hint = "Using software encode (libx264). The PC CPU is doing the work.";
  } else {
    s.health_hint.clear();
  }

  return s;
}

}  // namespace castcore
