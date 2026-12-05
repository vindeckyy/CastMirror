#include "castcore/cast_session.h"
#include "castcore/cast_app_ids.h"
#include "castcore/audio_sessions.h"
#include "castcore/capability_model.h"
#include "castcore/config.h"
#include "castcore/logger.h"
#include "castcore/net_platform.h"
#include "castcore/thread_util.h"
#include <nlohmann/json.hpp>
#include <cstdint>
#include <chrono>
#include <cstdlib>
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
  display_id_ = display_id;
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

  state_machine_.TransitionTo(SessionState::kConnecting, "Connecting to " + device.name);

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

    if (!capture->Start(source_, 60)) {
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
    disp_fps = 60;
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
  // A synthetic audio frame continues the capture timeline from the last frame
  // emitted, so a session that is stopped and started again must not inherit
  // the previous run's stamp.
  last_audio_emit_us_.store(0);
  last_session_log_ = std::chrono::steady_clock::now();
  // Clear starting_ before announcing kStreaming so state callbacks calling
  // GetStats() observe the live pipeline rather than the reduced startup view.
  starting_ = false;
  state_machine_.TransitionTo(SessionState::kStreaming, "Your display is on " + device.name);
  return true;
}

bool CastSession::NegotiateControlPlane() {
  video_keys_ = MirroringNegotiator::GenerateRandomKeys();
  audio_keys_ = enable_audio_ ? MirroringNegotiator::GenerateRandomKeys() : StreamEncryptionKeys{};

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
  launch_request_id_ = channel->LaunchApp(app_id);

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

  offer_seq_num_ = 1001;
  int audio_bps =
      options_.audio_bitrate_bps > 0 ? static_cast<int>(options_.audio_bitrate_bps) : 192000;
  StreamStats offer_stats;
  {
    std::lock_guard<std::mutex> plock(params_mutex_);
    offer_stats = current_stats_;
  }
  std::string offer_json = MirroringNegotiator::CreateOfferJson(offer_seq_num_,
                                                                offer_stats,
                                                                enable_audio_,
                                                                video_keys_,
                                                                audio_keys_,
                                                                video_codec_,
                                                                offer_stats.target_delay_ms,
                                                                audio_bps);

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

bool CastSession::StartStreamingMedia() {
  // Serialised with StopMediaPipeline(): a Stop() from another thread must not
  // tear the pipeline down while it is still being built.
  std::lock_guard<std::recursive_mutex> pipeline_lock(pipeline_mutex_);
  if (stop_requested_.load()) return false;
  LOG_INFO << "Starting live media capture and encoding pipeline...";
  adaptive_controller_.ResetFeedbackWindow();
  playout_delay_ms_.store(adaptive_controller_.GetPlayoutDelayMs());

  NegotiatedSessionParams params_snapshot;
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    params_snapshot = negotiated_params_;
  }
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
    const bool from_video_or_platform = fb.sender_ssrc == 0 || fb.sender_ssrc == video_ssrc;
    if (from_video_or_platform) {
      // RFC 3550 RR interarrival jitter is in 90 kHz video RTP timestamp units,
      // while AdaptiveController expects milliseconds.
      RtcpFeedback adj = fb;
      if (adj.has_report_block && adj.jitter > 0) {
        adj.jitter = (adj.jitter + 45u) / 90u;
      }
      adaptive_controller_.OnFeedback(adj);
    }
#if !defined(_WIN32)
    // Both streams use one latched delay. A receiver that asks for a change on
    // the audio stream must not be ignored, or it plays the two streams at
    // different buffer depths.
    const bool accepts_delay = from_video_or_platform || fb.sender_ssrc == audio_ssrc;
#else
    (void)audio_ssrc;
    const bool accepts_delay = from_video_or_platform;
#endif
    // Cast adaptive-latency extension: the receiver can request a playout
    // delay. Honour it — the controller value is latched into
    // playout_delay_ms_ once per adaptation tick and stamped onto every
    // encoded frame's latency extension, so this is what actually changes the
    // delay the encoders use.
    if (accepts_delay && fb.has_playout_delay && fb.current_playout_delay_ms > 0) {
      adaptive_controller_.SetPlayoutDelayMs(fb.current_playout_delay_ms);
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

  video_encoder_ = VideoEncoderFactory::Create(video_codec_);
  if (!video_encoder_ || !video_encoder_->Initialize(venc_cfg)) {
    LOG_ERROR << "Failed to initialize video encoder";
    StopMediaPipeline();
    return false;
  }
  if (stop_requested_.load()) {
    StopMediaPipeline();
    return false;
  }
  LOG_INFO << "Video encoder: " << video_encoder_->EncoderName();

  // Share a single clock origin between audio and video so RTP timestamps
  // for both streams reference the same absolute time. Without this, each
  // encoder sets its own origin from its first frame, and if the first audio
  // and video frames arrive at different times the receiver sees them on
  // different timelines, causing persistent A/V desync.
  //
  // The origin is latched slightly in the past because capture timestamps now
  // come from the source (WASAPI QPC position / DXGI LastPresentTime) and can
  // predate this call; encoders clamp negative offsets to zero, which would
  // shift the first frames of one stream and break their relative alignment.
  auto shared_clock_origin = std::chrono::steady_clock::now() - std::chrono::milliseconds(500);
  video_encoder_->SetClockOrigin(shared_clock_origin);

  if (enable_audio_) {
    AudioEncoderConfig aenc_cfg;
    aenc_cfg.sample_rate = 48000;
    aenc_cfg.channels = 2;
    aenc_cfg.bitrate_bps =
        options_.audio_bitrate_bps > 0 ? static_cast<int>(options_.audio_bitrate_bps) : 192000;
    aenc_cfg.codec = AudioCodec::kOpus;
    aenc_cfg.playout_delay_ms =
        stats_snapshot.target_delay_ms > 0 ? stats_snapshot.target_delay_ms : 200;

    audio_encoder_ = AudioEncoderFactory::Create(AudioCodec::kOpus);
    if (!audio_encoder_ || !audio_encoder_->Initialize(aenc_cfg)) {
      LOG_WARN << "Audio encoder initialization failed; continuing without captured audio";
      audio_encoder_.reset();
      std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
      audio_crypto_.reset();
      audio_packetizer_.reset();
    } else {
      audio_encoder_->SetClockOrigin(shared_clock_origin);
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
        audio_capture_ = AudioCaptureFactory::Create();
        if (audio_capture_) {
          audio_capture_->SetTargetProcess(target_pid);
          audio_capture_->SetHostSilence(options_.silence_host_speakers);
          audio_capture_->SetAudioCallback(
              [this](const CapturedAudioFrame& af) { ProcessAudioFrame(af); });
        } else if (SyntheticCaptureAllowed()) {
          LOG_WARN << "Audio capture unavailable; using synthetic audio (test mode)";
          audio_capture_ = AudioCaptureFactory::CreateSynthetic();
          if (audio_capture_) {
            audio_capture_->SetAudioCallback(
                [this](const CapturedAudioFrame& af) { ProcessAudioFrame(af); });
          }
        } else {
          LOG_WARN << "Audio capture unavailable; continuing with silent audio";
        }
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

  if (enable_audio_ && audio_capture_) {
    if (!audio_capture_->Start(48000, 2)) {
      if (SyntheticCaptureAllowed()) {
        LOG_WARN << "Audio capture failed; using synthetic audio (test mode)";
        audio_capture_ = AudioCaptureFactory::CreateSynthetic();
        if (audio_capture_) {
          audio_capture_->SetAudioCallback(
              [this](const CapturedAudioFrame& af) { ProcessAudioFrame(af); });
          audio_capture_->Start(48000, 2);
        }
      } else {
        // Keep the picture going. The adaptation loop already sends silence
        // when no audio arrives, so the receiver stays in sync.
        LOG_WARN << "Audio capture could not start; continuing with silent audio";
        audio_capture_.reset();
      }
    }
  }

  // Always replace the callback. The Wayland pre-OFFER callback captures local
  // size-probe state by reference and must not survive beyond Start().
  capture->SetShowCursor(options_.show_cursor);
  capture->SetFrameCallback([this](const CapturedVideoFrame& vf) { QueueCapturedVideoFrame(vf); });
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
    ProcessVideoFrame(frame);
  }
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
    FailSession(source_.IsWindow() ? "Shared window was closed" : "Capture source was lost");
    return;
  }

  last_video_capture_us_.store(SteadyUs(vf.timestamp));
  SampleAvCaptureOffset();

  // Structured diagnostics: per-frame breadcrumb capture->gpu->encode->crypto->rtp->udp
  // capture stage starts now, gpu is inside Encode (BGRA->YUV), encode measured directly
  auto pipeline_start = std::chrono::steady_clock::now();

  EncodedFrame raw_frame;
  int64_t encode_ms = 0;
  {
    std::lock_guard<std::mutex> elock(video_encoder_mutex_);
    if (!video_encoder_) {
      return;
    }
    auto enc_start = std::chrono::steady_clock::now();
    bool ok = video_encoder_->Encode(vf, raw_frame);
    auto enc_end = std::chrono::steady_clock::now();
    encode_ms = std::chrono::duration_cast<std::chrono::milliseconds>(enc_end - enc_start).count();
    if (!ok) {
      return;
    }
  }

  // Synchronize adaptive playout delay target with video frame emission
  // Use the latched delay (updated once per adaptation tick) so audio and
  // video never advertise different latencies during an adaptation step,
  // which would momentarily desync the two streams.
  int adapted_delay_ms = playout_delay_ms_.load();
  if (adapted_delay_ms > 0) {
    raw_frame.playout_delay = std::chrono::milliseconds(adapted_delay_ms);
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
  if (Logger::Instance().IsVerboseJsonEnabled()) {
    StreamStats st = transport->GetStats();
    // Use steady duration for pipeline if needed, but spec requires encode_ms
    Logger::Instance().LogBreadcrumb(
        raw_frame.frame_id, encode_ms, udp_bytes, st.round_trip_time_ms, st.nacks_received);
    // Also emit detailed extended breadcrumb for debugging (same file, extra context)
    // Keep line-oriented JSON: each line is a JSON object
    (void)pipeline_start;  // suppress unused warning if not used elsewhere
  }
}

void CastSession::ProcessAudioFrame(const CapturedAudioFrame& af) {
  // Thin wrapper: the mute decision belongs here, not in the shared body, so
  // that silence injection does not recurse back through it.
  ProcessAudioFrameInternal(af, /*allow_mute_check=*/true);
}

void CastSession::ProcessAudioFrameInternal(const CapturedAudioFrame& af, bool allow_mute_check) {
  if (allow_mute_check && is_audio_muted_.load() && is_streaming_.load()) {
    InjectSilenceAudioFrame();
    return;
  }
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
  std::lock_guard<std::mutex> audio_lock(audio_mutex_);
  if (!audio_encoder_) {
    return;
  }

  last_audio_capture_us_.store(SteadyUs(af.timestamp));
  SampleAvCaptureOffset();

  // The emitted audio timeline must advance by exactly one frame per frame
  // emitted. Two clocks want to drive it and they do not agree: the capture
  // layer projects from the QPC render position and only advances when the
  // endpoint actually delivers a buffer, while the silence frames sent when the
  // endpoint is quiet (or while muted) are stamped from the wall clock. When the
  // endpoint goes quiet the capture clock falls behind, so the first real frame
  // after the gap is stamped before the last silence frame and the receiver's
  // audio steps backwards, which is the progressive A/V desync.
  //
  // The stamp is corrected on the way *into* the encoder, not on the way out:
  // audio_encoder derives rtp_timestamp from frame.timestamp, and that value is
  // what the packetizer puts on the wire. Clamping the EncodedFrame afterwards
  // would move capture_time while leaving the transmitted timestamp untouched.
  // Frames arrive at the real capture rate, so pinning each stamp to one frame
  // past the last emitted frame keeps the audio timeline locked to video while
  // staying monotonic whichever clock supplied the frame.
  const int64_t rate = af.sample_rate > 0 ? af.sample_rate : 48000;
  const int64_t frame_us = 1000000LL * static_cast<int64_t>(af.samples_per_channel) / rate;
  const int64_t min_capture_us = last_audio_emit_us_.load() + frame_us;
  CapturedAudioFrame stamped = af;
  if (SteadyUs(af.timestamp) < min_capture_us) {
    stamped.timestamp =
        std::chrono::steady_clock::time_point(std::chrono::microseconds(min_capture_us));
  }

  EncodedFrame raw_frame;
  if (!audio_encoder_->Encode(stamped, raw_frame)) {
    return;
  }

  int adapted_delay_ms = playout_delay_ms_.load();
  if (adapted_delay_ms > 0) {
    raw_frame.playout_delay = std::chrono::milliseconds(adapted_delay_ms);
  }

  std::vector<uint8_t> encrypted_payload = crypto->Encrypt(raw_frame.frame_id, raw_frame.data);
  raw_frame.data = std::move(encrypted_payload);

  auto packets = packetizer->PacketizeFrame(raw_frame);
  if (transport->SendPackets(packets)) {
    last_audio_send_ms_.store(SteadyNowMs());
    last_audio_emit_us_.store(SteadyUs(raw_frame.capture_time));
  }
}

// A frame the capture layer is not producing: the endpoint went quiet, or the
// user muted. There is no capture timeline to continue here, so the wall clock
// is the only reference; ProcessAudioFrameInternal pins the stamp to be at
// least one frame past the last emitted frame, which is what keeps the audio
// timeline monotonic and locked to video.
void CastSession::InjectSilenceAudioFrame() {
  CapturedAudioFrame af;
  af.sample_rate = 48000;
  af.channels = 2;
  af.samples_per_channel = 480;
  af.timestamp = std::chrono::steady_clock::now();
  af.pcm_data.assign(static_cast<size_t>(af.samples_per_channel * af.channels * 2), 0);
  ProcessAudioFrameInternal(af, /*allow_mute_check=*/false);
}

void CastSession::SampleAvCaptureOffset() {
  const int64_t audio_us = last_audio_capture_us_.load();
  const int64_t video_us = last_video_capture_us_.load();
  if (audio_us == 0 || video_us == 0) return;
  av_offset_sum_us_.fetch_add(audio_us - video_us);
  av_offset_count_.fetch_add(1);
}

void CastSession::MaybeLogSessionStats() {
  auto now = std::chrono::steady_clock::now();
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
  const int64_t offset_samples = av_offset_count_.exchange(0);
  const int64_t offset_sum = av_offset_sum_us_.exchange(0);
  if (offset_samples > 0) {
    const int64_t offset_us = offset_sum / offset_samples;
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
    LOG_INFO << "A/V capture offset avg: " << offset_us << " us over " << offset_samples
             << " samples" << drift.str();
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
  if (state_machine_.GetState() != SessionState::kFailed) {
    if (state_machine_.CanTransitionTo(SessionState::kFailed)) {
      state_machine_.TransitionTo(SessionState::kFailed, reason);
    } else {
      LOG_WARN << "HandleFatalFailure: unexpected cannot transition to Failed from "
               << SessionStateToString(state_machine_.GetState());
    }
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

      int sleep_sec = std::min(8, 1 << std::max(0, recovery_.GetAttemptCount() - 1));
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
          LOG_WARN << "AdaptationLoop: cannot transition to Streaming from "
                   << SessionStateToString(state_machine_.GetState());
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
      const auto retry_now = std::chrono::steady_clock::now();
      if (retry_now - last_audio_restart_ >= std::chrono::seconds(3)) {
        std::lock_guard<std::mutex> audio_lock(audio_mutex_);
        if (audio_capture_ && !audio_capture_->IsCapturing() && is_streaming_.load() &&
            !stop_requested_.load()) {
          last_audio_restart_ = retry_now;
          if (audio_capture_->Start(48000, 2)) {
            LOG_INFO << "Audio capture restarted";
          } else {
            LOG_WARN << "Audio capture is down; retrying in 3 s";
          }
        }
      }
    }

    MaybeLogSessionStats();

    StreamStats updated;
    bool adapted = false;
    bool reconfigure_failed = false;
    {
      std::lock_guard<std::mutex> session_lock(params_mutex_);
      if (adaptive_controller_.CheckAdaptation(updated)) {
        adapted = true;
        current_stats_.bitrate_kbps = updated.bitrate_kbps;
        current_stats_.target_delay_ms = updated.target_delay_ms;
        current_stats_.current_resolution = updated.current_resolution;
        current_stats_.current_framerate = updated.current_framerate;

        std::lock_guard<std::mutex> elock(video_encoder_mutex_);
        if (video_encoder_) {
          const VideoEncoderConfig enc_cfg = video_encoder_->GetConfig();
          const bool geometry_changed =
              enc_cfg.width != (updated.current_resolution.width & ~1) ||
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
    }
    if (adapted) {
      if (reconfigure_failed) {
        RequestReconnect("Encoder reconfigure failed");
        continue;
      }
      if (auto cap = DisplayCapture()) {
        cap->SetTargetFps(updated.current_framerate);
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
  // Barrier so any concurrent AdaptationLoop audio restart check finishes
  // before audio_capture_->Stop() is invoked (and future checks see
  // is_streaming_ == false).
  { std::lock_guard<std::mutex> audio_lock(audio_mutex_); }
  if (audio_capture_) {
    audio_capture_->Stop();
  }
  if (auto transport = Transport()) {
    transport->Stop();
  }

  std::lock_guard<std::mutex> elock(video_encoder_mutex_);
  std::lock_guard<std::mutex> audio_lock(audio_mutex_);
  std::lock_guard<std::mutex> ptr_lock(pipeline_ptr_mutex_);
  video_encoder_.reset();
  audio_encoder_.reset();
  video_crypto_.reset();
  audio_crypto_.reset();
  video_packetizer_.reset();
  audio_packetizer_.reset();
  transport_.reset();
  // Keep the stopped capture backend for reconnect. StartStreamingMedia()
  // replaces its callback and restarts it; the session destructor releases it.
  audio_capture_.reset();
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
  if (adapt_thread_.joinable()) {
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
  // Phase 0.5: audit FailSession caller — ensure TransitionTo Failed is valid.
  // (Any state can go to Failed, so this should always succeed.)
  if (!state_machine_.CanTransitionTo(SessionState::kFailed)) {
    LOG_WARN << "FailSession: unexpected cannot transition to Failed from "
             << SessionStateToString(state_machine_.GetState());
  }
  Stop();
}

void CastSession::SetLiveVideoBitrateKbps(uint32_t kbps) {
  kbps = std::max<uint32_t>(1000, kbps);

  bool reconfigure_failed = false;
  uint32_t target_kbps = kbps;
  {
    std::lock_guard<std::mutex> lock(params_mutex_);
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

    {
      std::lock_guard<std::mutex> elock(video_encoder_mutex_);
      if (video_encoder_) {
        VideoEncoderConfig new_cfg = video_encoder_->GetConfig();
        new_cfg.bitrate_kbps = target_kbps;
        reconfigure_failed = !video_encoder_->Reconfigure(new_cfg);
        if (!reconfigure_failed) {
          video_encoder_->ForceKeyFrame();
        }
      }
    }
    if (!reconfigure_failed) {
      current_stats_.bitrate_kbps = target_kbps;
    }
  }
  if (reconfigure_failed) {
    RequestReconnect("Encoder bitrate reconfigure failed");
    return;
  }
  LOG_INFO << "Video bitrate cap updated to " << kbps << " kbps; encoder target is " << target_kbps
           << " kbps";
}

void CastSession::SetLiveAudioBitrateBps(uint32_t bps) {
  if (bps == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(params_mutex_);
  options_.audio_bitrate_bps = bps;
  if (!starting_.load()) {
    std::lock_guard<std::mutex> audio_lock(audio_mutex_);
    if (audio_encoder_) {
      audio_encoder_->SetBitrate(static_cast<int>(bps));
    }
  }
}

void CastSession::SetStreamFrozen(bool freeze) {
  is_frozen_.store(freeze);
  LOG_INFO << "[Session] Stream freeze set to " << (freeze ? "ON" : "OFF");
}

bool CastSession::IsStreamFrozen() const {
  return is_frozen_.load();
}

void CastSession::SetAudioMuted(bool muted) {
  is_audio_muted_.store(muted);
  LOG_INFO << "[Session] Live audio mute set to " << (muted ? "MUTED" : "UNMUTED");
}

bool CastSession::IsAudioMuted() const {
  return is_audio_muted_.load();
}

void CastSession::SetPlayoutDelayMs(int delay_ms) {
  adaptive_controller_.SetPlayoutDelayMs(delay_ms);
  LOG_INFO << "[Session] Live playout delay target set to " << delay_ms << " ms";
}

void CastSession::SetAdaptiveResolutionChangeAllowed(bool allow) {
  adaptive_controller_.SetAllowResolutionChange(allow);
  LOG_INFO << "[Session] Live adaptive resolution change allowed: " << (allow ? "YES" : "NO");
}

void CastSession::Stop() {
  std::lock_guard<std::recursive_mutex> stop_lock(stop_mutex_);
  if (stopped_) {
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
    if (state_machine_.CanTransitionTo(SessionState::kStopping)) {
      state_machine_.TransitionTo(SessionState::kStopping, "Stopping");
    } else if (cur_before == SessionState::kFailed) {
      LOG_WARN << "Stop(): cannot transition Failed -> Stopping";
    }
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
      if (state_machine_.CanTransitionTo(SessionState::kFailed)) {
        state_machine_.TransitionTo(
            SessionState::kFailed, reason.empty() ? "Connection lost — tap Cast to retry" : reason);
      } else {
        LOG_WARN << "Stop(): cannot transition Stopping -> Failed, falling back to Idle";
        state_machine_.TransitionTo(SessionState::kIdle, "Cast Stopped (fallback)");
      }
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
        } else if (starting_.load() && !adapt_thread_.joinable()) {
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
    {
      std::lock_guard<std::mutex> lk(cv_mutex_);
      channel_disconnected_ = true;
      if (starting_.load() && !adapt_thread_.joinable()) {
        fail_reason_ = "Cast channel disconnected: " + error_msg;
        fail_requested_ = true;
      }
    }
    cv_.notify_all();
    if (!(starting_.load() && !adapt_thread_.joinable())) {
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
        if (app_id == kMirroringAudioVideoAppId || app_id == kMirroringAudioOnlyAppId ||
            app_id == "85CDB22F" || app_id == "0F5096E8") {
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
      // An ANSWER for some other OFFER (stale, or a duplicate after a
      // reconnect) must not be taken as the reply to the one we just sent.
      if (j.contains("seqNum") && j["seqNum"].is_number_integer() &&
          j["seqNum"].get<int>() != offer_seq_num_) {
        LOG_WARN << "Ignoring ANSWER for seqNum " << j["seqNum"].get<int>() << " (expected "
                 << offer_seq_num_ << ")";
        return;
      }
      NegotiatedSessionParams params;
      const bool ok =
          MirroringNegotiator::ParseAnswerJson(payload, video_keys_, audio_keys_, params);
      std::lock_guard<std::mutex> lk(cv_mutex_);
      if (answer_received_ || answer_failed_) {
        return;
      }
      if (ok) {
        negotiated_params_ = params;
        answer_received_ = true;
      } else {
        answer_failed_ = true;  // fail fast instead of waiting out the answer timeout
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
  }
  s.device_name = target_device_.name;
  s.device_ip = target_device_.ip_address;
  s.display_name = source_.name.empty() ? ("Display " + std::to_string(source_.id)) : source_.name;
  s.source_kind = CaptureSourceKindToString(source_.kind);
  s.adaptive_rung_index = adaptive_controller_.GetCurrentLadderIndex();
  s.adaptive_rung_count = static_cast<int>(adaptive_controller_.GetLadder().size());
  s.adaptive_enabled = adaptive_controller_.IsEnabled();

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
