#include "castcore/audio_capture.h"
#include "castcore/config.h"
#include "castcore/logger.h"
#include "castcore/thread_util.h"
#include "castcore/media_timeline.h"
#include "castcore/audio_rate_tracker.h"
#include <thread>
#include <atomic>
#include <mutex>
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif
#include <cmath>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#include <cstddef>

#if !defined(_WIN32)
#include <pulse/pulseaudio.h>
#else
#include "castcore/audio_capture_wasapi.h"
#endif

namespace castcore {

class SyntheticAudioCapture : public IAudioCapture {
 public:
  SyntheticAudioCapture() = default;
  ~SyntheticAudioCapture() override { Stop(); }

  bool Start(int sample_rate, int channels) override {
    Stop();
    sample_rate_ = sample_rate > 0 ? std::max(sample_rate, 100) : 48000;
    channels_ = channels > 0 ? channels : 2;
    running_ = true;
    capture_thread_ = std::thread(&SyntheticAudioCapture::CaptureLoop, this);
    LOG_INFO << "Started Synthetic Audio Capture (" << sample_rate_ << " Hz, " << channels_
             << " channels)";
    return true;
  }

  void Stop() override {
    if (!running_.exchange(false)) return;
    if (capture_thread_.joinable()) {
      capture_thread_.join();
    }
  }

  bool IsCapturing() const override { return running_.load(); }

  void SetAudioCallback(AudioCallback callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(callback);
  }

 private:
  void CaptureLoop() {
    // 10ms frame size = 480 samples @ 48kHz
    const int samples_per_frame = std::max(1, sample_rate_ / 100);
    const auto frame_duration = std::chrono::microseconds(
        std::max<int64_t>(1, (1000000LL * samples_per_frame) / std::max(sample_rate_, 1)));
    double phase = 0.0;
    double freq = 440.0;  // 440 Hz standard A tone (very low volume for testing)
    double phase_increment = 2.0 * M_PI * freq / sample_rate_;

    std::vector<int16_t> pcm_buf(samples_per_frame * channels_);
    auto next_tick = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_emitted_ts{};
    bool has_emitted = false;

    while (running_.load()) {
      const auto now = std::chrono::steady_clock::now();
      if (next_tick > now) {
        std::this_thread::sleep_until(next_tick);
        if (!running_.load()) break;
      } else if (now - next_tick > std::chrono::milliseconds(100)) {
        // Long host stall (>100 ms): re-anchor to wall clock instead of bursting
        // stale frames; AudioEncoder skips RTP cleanly when gaps exceed 30 ms.
        next_tick = now;
      }

      // Stamp the scheduled sample-grid instant so kernel timer-slack overshoots
      // never accumulate drift against AudioEncoder's fixed sample-count RTP.
      auto frame_ts = next_tick;
      if (has_emitted && frame_ts <= last_emitted_ts) {
        frame_ts = last_emitted_ts + std::chrono::microseconds(1);
      }
      last_emitted_ts = frame_ts;
      has_emitted = true;
      next_tick += frame_duration;

      for (int i = 0; i < samples_per_frame; ++i) {
        // Low amplitude ~5% volume
        int16_t sample = static_cast<int16_t>(std::sin(phase) * 1500.0);
        for (int ch = 0; ch < channels_; ++ch) {
          pcm_buf[i * channels_ + ch] = sample;
        }
        phase += phase_increment;
        if (phase >= 2.0 * M_PI) phase -= 2.0 * M_PI;
      }

      CapturedAudioFrame af;
      af.sample_rate = sample_rate_;
      af.channels = channels_;
      af.samples_per_channel = samples_per_frame;
      af.timestamp = frame_ts;
      af.pcm_data.resize(pcm_buf.size() * sizeof(int16_t));
      std::memcpy(af.pcm_data.data(), pcm_buf.data(), af.pcm_data.size());

      AudioCallback cb;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = callback_;
      }
      if (cb) {
        cb(af);
      }
    }
  }

  int sample_rate_ = 48000;
  int channels_ = 2;
  std::atomic<bool> running_{false};
  std::thread capture_thread_;
  std::mutex mutex_;
  AudioCallback callback_;
};

#if !defined(_WIN32)

namespace {

constexpr int64_t kFrameDurationUs = 10000;
constexpr int64_t kMaxCatchUpFrames = 5;
constexpr int64_t kMaxPendingFrames = 24;
// The sink's playout latency is part of the content instant: a Bluetooth or
// network sink can report several hundred milliseconds. The old 250 ms bound
// rejected those projections and stamped the audio at the end of the sink
// latency, which played the sound late against the picture for the session.
constexpr int64_t kMaxAnchorAgeMs = 1000;
// Must exceed the oldest anchor MeasuredFrameTime can project, or a
// high-latency sink re-anchors on every pass: the reset anchor lands behind
// the stamps already emitted and the monotonic guard then hands the encoder
// one timestamp per frame, 1 ns apart.
constexpr int64_t kReanchorThresholdFrames =
    kMaxAnchorAgeMs / (kFrameDurationUs / 1000) + kMaxCatchUpFrames + 1;
constexpr int64_t kRateTuneIntervalUs = 1000000;
constexpr int64_t kRateLogIntervalUs = 10000000;
constexpr int64_t kSinkLatencyQueryIntervalUs = 2000000;
constexpr int64_t kPhaseReanchorThresholdUs = 50000;
constexpr double kMaxTrackedPpm = 2000.0;
constexpr double kMaxPhasePpm = 200.0;
constexpr double kPhaseEmaAlpha = 0.05;
constexpr double kPhaseDeadbandUs = 1000.0;
constexpr double kPhaseTimeConstantSec = 25.0;
constexpr double kLatencyEmaAlpha = 0.1;
constexpr double kLatencyJumpResetUs = 100000.0;
constexpr auto kAnchorLogInterval = std::chrono::seconds(2);

// Reads the server's default sink name over an already-connected context.
// Returns false when the server cannot be asked or has no default sink, which
// the caller must treat as "no system audio": handing libpulse a null device
// name would record the default *source* — the microphone — instead.
bool PulseDefaultSinkName(pa_context* ctx, pa_mainloop* ml, std::string* out) {
  if (!ctx || !ml || !out) return false;
  struct Probe {
    std::string name;
    int done = 0;
  } probe;
  pa_operation* op = pa_context_get_server_info(
      ctx,
      [](pa_context*, const pa_server_info* info, void* userdata) {
        auto* p = static_cast<Probe*>(userdata);
        if (info && info->default_sink_name && info->default_sink_name[0]) {
          p->name = info->default_sink_name;
        }
        p->done = 1;
      },
      &probe);
  if (!op) return false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (probe.done == 0 && std::chrono::steady_clock::now() < deadline) {
    if (pa_mainloop_iterate(ml, 1, nullptr) < 0) break;
  }
  pa_operation_unref(op);
  if (probe.name.empty()) return false;
  *out = probe.name;
  return true;
}

bool PulseQuerySinkLatency(pa_context* ctx, pa_mainloop* ml, const std::string& sink_name,
                           int64_t* latency_us_out) {
  if (!ctx || !ml || sink_name.empty() || !latency_us_out) return false;
  struct Probe {
    int64_t latency_us = 0;
    int done = 0;
    bool ok = false;
  } probe;
  pa_operation* op = pa_context_get_sink_info_by_name(
      ctx,
      sink_name.c_str(),
      [](pa_context*, const pa_sink_info* info, int eol, void* userdata) {
        auto* p = static_cast<Probe*>(userdata);
        if (eol != 0) {
          p->done = 1;
          return;
        }
        if (info) {
          p->latency_us = static_cast<int64_t>(info->latency);
          p->ok = true;
        }
      },
      &probe);
  if (!op) return false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (probe.done == 0 && std::chrono::steady_clock::now() < deadline) {
    if (pa_mainloop_iterate(ml, 1, nullptr) < 0) break;
  }
  pa_operation_unref(op);
  if (!probe.ok) return false;
  *latency_us_out = probe.latency_us;
  return true;
}

// Runs the mainloop until *done is set or two seconds pass.
void PulseWait(pa_mainloop* ml, pa_operation* op, const int* done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (*done == 0 && std::chrono::steady_clock::now() < deadline) {
    if (pa_mainloop_iterate(ml, 1, nullptr) < 0) break;
  }
  pa_operation_unref(op);
}

// True when the server is PipeWire's PulseAudio emulation. There a sink's
// monitor has its own volume and mute (monitorVolumes / monitorMute), separate
// from the speaker volume unless the user turned monitor.channel-volumes on,
// so the speakers can be turned down without silencing what the monitor
// records. On a real PulseAudio server the monitor follows the sink's software
// volume, so doing the same there would send the receiver silence.
bool PulseServerIsPipeWire(pa_context* ctx, pa_mainloop* ml) {
  if (!ctx || !ml) return false;
  struct Probe {
    bool pipewire = false;
    int done = 0;
  } probe;
  pa_operation* op = pa_context_get_server_info(
      ctx,
      [](pa_context*, const pa_server_info* info, void* userdata) {
        auto* p = static_cast<Probe*>(userdata);
        if (info && info->server_name && std::strstr(info->server_name, "PipeWire")) {
          p->pipewire = true;
        }
        p->done = 1;
      },
      &probe);
  if (!op) return false;
  PulseWait(ml, op, &probe.done);
  return probe.pipewire;
}

bool PulseGetSinkVolume(pa_context* ctx, pa_mainloop* ml, const std::string& sink,
                        pa_cvolume* volume_out) {
  if (!ctx || !ml || sink.empty() || !volume_out) return false;
  struct Probe {
    pa_cvolume volume{};
    int done = 0;
    bool ok = false;
  } probe;
  pa_operation* op = pa_context_get_sink_info_by_name(
      ctx,
      sink.c_str(),
      [](pa_context*, const pa_sink_info* info, int eol, void* userdata) {
        auto* p = static_cast<Probe*>(userdata);
        if (eol != 0) {
          p->done = 1;
          return;
        }
        if (info) {
          p->volume = info->volume;
          p->ok = true;
        }
      },
      &probe);
  if (!op) return false;
  PulseWait(ml, op, &probe.done);
  if (!probe.ok) return false;
  *volume_out = probe.volume;
  return true;
}

bool PulseSetSinkVolume(pa_context* ctx, pa_mainloop* ml, const std::string& sink,
                        const pa_cvolume& volume) {
  if (!ctx || !ml || sink.empty()) return false;
  struct Result {
    int done = 0;
    int success = 0;
  } result;
  pa_operation* op = pa_context_set_sink_volume_by_name(
      ctx,
      sink.c_str(),
      &volume,
      [](pa_context*, int success, void* userdata) {
        auto* r = static_cast<Result*>(userdata);
        r->success = success;
        r->done = 1;
      },
      &result);
  if (!op) return false;
  PulseWait(ml, op, &result.done);
  return result.done == 1 && result.success != 0;
}

// Puts a sink back to |saved| over a connection of its own, so it works after
// the capture's context is gone. Leaves the sink alone if its volume is no
// longer the silence we set: the user changed it during the cast.
void PulseRestoreSinkVolume(const std::string& sink, const pa_cvolume& saved) {
  pa_mainloop* ml = pa_mainloop_new();
  if (!ml) return;
  pa_context* ctx = pa_context_new(pa_mainloop_get_api(ml), "CastMirror-restore");
  bool ready = false;
  if (ctx && pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) >= 0) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
      const pa_context_state_t st = pa_context_get_state(ctx);
      if (st == PA_CONTEXT_READY) {
        ready = true;
        break;
      }
      if (!PA_CONTEXT_IS_GOOD(st)) break;
      if (pa_mainloop_iterate(ml, 1, nullptr) < 0) break;
    }
  }
  if (ready) {
    pa_cvolume current{};
    if (!PulseGetSinkVolume(ctx, ml, sink, &current)) {
      LOG_WARN << "Could not read " << sink << " to restore local playback";
    } else if (!pa_cvolume_is_muted(&current)) {
      LOG_INFO << "Local playback on " << sink
               << " was changed during the cast; leaving it as it is";
    } else if (PulseSetSinkVolume(ctx, ml, sink, saved)) {
      LOG_INFO << "Restored local playback on " << sink;
    } else {
      LOG_WARN << "Could not restore local playback on " << sink;
    }
  } else {
    LOG_WARN << "Could not reach PulseAudio to restore local playback on " << sink;
  }
  if (ctx) {
    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
  }
  pa_mainloop_free(ml);
}

}  // namespace

class PulseAudioCapture : public IAudioCapture {
 public:
  PulseAudioCapture() = default;
  ~PulseAudioCapture() override { Stop(); }

  void SetHostSilence(bool silence) override { silence_host_ = silence; }

  void SetAudioSyncOffsetMs(int offset_ms) override {
    has_sync_offset_override_.store(true);
    audio_sync_offset_ms_.store(std::clamp(offset_ms, -500, 500));
  }

  void SetCompensateHostSinkLatency(bool compensate) override {
    has_compensate_override_.store(true);
    compensate_host_sink_latency_.store(compensate);
  }

  bool Start(int sample_rate, int channels) override {
    Stop();
    sample_rate_ = sample_rate > 0 ? std::max(sample_rate, 100) : 48000;
    channels_ = channels > 0 ? channels : 2;
    if (!has_sync_offset_override_.load()) {
      audio_sync_offset_ms_.store(
          std::clamp(ConfigStore::Instance().Get().audio_sync_offset_ms, -500, 500));
    }
    if (!has_compensate_override_.load()) {
      compensate_host_sink_latency_.store(
          ConfigStore::Instance().Get().compensate_host_sink_latency);
    }
    ResetStreamStateForSwitch();
    last_rate_log_us_ = 0;
    last_logged_ppm_ = 0.0;
    have_rate_log_ = false;
    last_anchor_log_us_ = 0;
    sink_event_pending_ = false;
    sink_changed_ = false;
    pending_new_sink_.clear();

    ml_ = pa_mainloop_new();
    if (!ml_) {
      LOG_WARN << "PulseAudio mainloop alloc failed, falling back to Synthetic Audio";
      return false;
    }
    ctx_ = pa_context_new(pa_mainloop_get_api(ml_), "CastMirror");
    if (!ctx_) {
      CleanupPulse();
      return false;
    }

    int ctx_phase = 0;
    pa_context_set_state_callback(
        ctx_,
        [](pa_context* c, void* userdata) {
          int* phase = static_cast<int*>(userdata);
          switch (pa_context_get_state(c)) {
            case PA_CONTEXT_READY: *phase = 1; break;
            case PA_CONTEXT_FAILED:
            case PA_CONTEXT_TERMINATED: *phase = -1; break;
            default: break;
          }
        },
        &ctx_phase);

    if (pa_context_connect(ctx_, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
      CleanupPulse();
      return false;
    }
    auto connect_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (ctx_phase == 0 && std::chrono::steady_clock::now() < connect_deadline) {
      if (pa_mainloop_iterate(ml_, 1, nullptr) < 0) {
        ctx_phase = -1;
        break;
      }
    }
    if (ctx_phase != 1) {
      LOG_WARN << "PulseAudio context failed, falling back to Synthetic Audio";
      pa_context_set_state_callback(ctx_, nullptr, nullptr);
      CleanupPulse();
      return false;
    }
    pa_context_set_state_callback(ctx_, nullptr, nullptr);

    // Subscribe to server/sink events so default-sink switches reopen cleanly
    // onto <new_sink>.monitor without waiting for session reconnect.
    pa_context_set_subscribe_callback(
        ctx_,
        [](pa_context*, pa_subscription_event_type_t t, uint32_t, void* userdata) {
          auto* self = static_cast<PulseAudioCapture*>(userdata);
          const auto fac =
              static_cast<pa_subscription_event_type_t>(t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK);
          if (fac == PA_SUBSCRIPTION_EVENT_SERVER || fac == PA_SUBSCRIPTION_EVENT_SINK) {
            self->sink_event_pending_ = true;
          }
        },
        this);
    if (pa_operation* sub_op =
            pa_context_subscribe(ctx_,
                                 static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SERVER |
                                                                     PA_SUBSCRIPTION_MASK_SINK),
                                 nullptr,
                                 nullptr)) {
      pa_operation_unref(sub_op);
    }

    // Only the default sink's monitor is system audio. If the server cannot
    // name its default sink, refuse the stream: a null device records the
    // default source, which on any machine with a microphone is the
    // microphone, and nothing downstream (UI, docs) would say so.
    std::string sink_name;
    if (!PulseDefaultSinkName(ctx_, ml_, &sink_name)) {
      LOG_WARN << "PulseAudio did not report a default sink; not capturing audio, because a "
                  "default device would record the microphone instead of system audio";
      CleanupPulse();
      return false;
    }
    if (compensate_host_sink_latency_.load()) {
      int64_t sink_lat = 0;
      if (PulseQuerySinkLatency(ctx_, ml_, sink_name, &sink_lat)) {
        host_sink_latency_us_ = sink_lat;
      }
    }

    if (!ConnectMonitorStream(sink_name, /*check_running=*/false)) {
      LOG_WARN << "PulseAudio record connect failed, falling back to Synthetic Audio";
      CleanupPulse();
      return false;
    }

    // Silence the room, not the cast. Only PipeWire keeps the monitor's
    // volume separate from the speakers (see PulseServerIsPipeWire); on a real
    // PulseAudio server the monitor follows the sink volume, so the speakers
    // keep playing there rather than sending the receiver silence. Turn the
    // volume down but leave mute alone: unmuting would be a change the user
    // never asked for. Users who set monitor.channel-volumes can switch
    // "Silence host speakers" off in Settings.
    if (silence_host_) {
      if (PulseServerIsPipeWire(ctx_, ml_)) {
        pa_cvolume saved{};
        if (PulseGetSinkVolume(ctx_, ml_, sink_name, &saved)) {
          pa_cvolume silent{};
          pa_cvolume_set(&silent, saved.channels > 0 ? saved.channels : 2, PA_VOLUME_MUTED);
          if (pa_cvolume_is_muted(&saved)) {
            LOG_INFO << "Local playback on " << sink_name << " is already at zero volume";
          } else if (PulseSetSinkVolume(ctx_, ml_, sink_name, silent)) {
            silenced_sink_ = sink_name;
            saved_sink_volume_ = saved;
            LOG_INFO << "Silenced local playback on " << sink_name
                     << " (volume 0; the PipeWire monitor keeps its own volume)";
          } else {
            LOG_WARN << "Could not silence " << sink_name << "; host speakers will play";
          }
        } else {
          LOG_WARN << "Could not read " << sink_name << "; host speakers will play";
        }
      } else {
        LOG_INFO << "Host speakers play during a cast: on PulseAudio the monitor is tapped after "
                    "the sink volume, so muting the sink would also silence the TV stream";
      }
    }

    running_ = true;
    capture_thread_ = std::thread(&PulseAudioCapture::CaptureLoop, this);
    LOG_INFO << "Started PulseAudio Loopback Capture (" << sample_rate_ << " Hz, " << channels_
             << " channels, device=" << record_device_ << ")";
    return true;
  }

  void Stop() override {
    running_ = false;
    // Joinable also when the capture loop stopped itself (stream terminated);
    // an unjoined std::thread aborts the process in its destructor.
    if (capture_thread_.joinable()) {
      if (ml_) {
        pa_mainloop_wakeup(ml_);
      }
      JoinOrDetach(capture_thread_, 500, "PulseAudio capture");
    }
    CleanupPulse();
    if (!silenced_sink_.empty()) {
      PulseRestoreSinkVolume(silenced_sink_, saved_sink_volume_);
      silenced_sink_.clear();
    }
  }

  bool IsCapturing() const override { return running_.load(); }

  void SetAudioCallback(AudioCallback callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(callback);
  }

 private:
  void ResetPhaseErrorSmoother() {
    smoothed_phase_err_us_ = 0.0;
    have_smoothed_phase_err_ = false;
  }

  void ResetStreamStateForSwitch() {
    timeline_.Invalidate();
    rate_tracker_.Reset();
    cumulative_bytes_ = 0;
    tracked_ppm_ = 0.0;
    last_phase_ppm_ = 0.0;
    last_step_ns_ = 1000000000LL * (sample_rate_ / 100) / sample_rate_;
    last_rate_tune_us_ = 0;
    warned_high_latency_ = false;
    have_smoothed_latency_ = false;
    smoothed_latency_us_ = 0.0;
    ResetPhaseErrorSmoother();
    startup_latency_zero_ = false;
    had_real_pcm_ = false;
    host_sink_latency_us_ = 0;
    pa_has_sink_usec_ = false;
    max_quantum_ms_ = 10;
    last_reanchor_wall_ts_ = {};
    last_sink_query_us_ = 0;
  }

  bool ConnectMonitorStream(const std::string& sink_name, bool check_running) {
    if (!ctx_ || !ml_ || sink_name.empty()) return false;
    if (stream_) {
      pa_stream_set_state_callback(stream_, nullptr, nullptr);
      pa_stream_disconnect(stream_);
      pa_stream_unref(stream_);
      stream_ = nullptr;
    }

    active_sink_ = sink_name;
    record_device_ = sink_name + ".monitor";

    pa_sample_spec ss{};
    ss.format = PA_SAMPLE_S16LE;
    ss.rate = static_cast<uint32_t>(sample_rate_);
    ss.channels = static_cast<uint8_t>(channels_);

    const uint32_t frag = static_cast<uint32_t>((sample_rate_ / 100) * channels_ * sizeof(int16_t));
    pa_buffer_attr ba{};
    ba.fragsize = frag;
    ba.maxlength = frag * 16;  // 160 ms accommodates >=2048 PipeWire quantums & IDR bursts
    ba.tlength = static_cast<uint32_t>(-1);
    ba.prebuf = static_cast<uint32_t>(-1);
    ba.minreq = static_cast<uint32_t>(-1);

    stream_ = pa_stream_new(ctx_, "System Audio Loopback", &ss, nullptr);
    if (!stream_) return false;

    int stream_phase = 0;
    pa_stream_set_state_callback(
        stream_,
        [](pa_stream* s, void* userdata) {
          int* phase = static_cast<int*>(userdata);
          switch (pa_stream_get_state(s)) {
            case PA_STREAM_READY: *phase = 1; break;
            case PA_STREAM_FAILED:
            case PA_STREAM_TERMINATED: *phase = -1; break;
            default: break;
          }
        },
        &stream_phase);

    const pa_stream_flags_t flags = static_cast<pa_stream_flags_t>(
        PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_INTERPOLATE_TIMING);
    if (pa_stream_connect_record(stream_, record_device_.c_str(), &ba, flags) < 0) {
      pa_stream_set_state_callback(stream_, nullptr, nullptr);
      pa_stream_unref(stream_);
      stream_ = nullptr;
      return false;
    }

    const auto rec_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (stream_phase == 0 && std::chrono::steady_clock::now() < rec_deadline) {
      if (check_running && !running_.load()) {
        stream_phase = -1;
        break;
      }
      if (pa_mainloop_iterate(ml_, 1, nullptr) < 0) {
        stream_phase = -1;
        break;
      }
    }
    pa_stream_set_state_callback(stream_, nullptr, nullptr);
    if (stream_phase != 1) {
      pa_stream_disconnect(stream_);
      pa_stream_unref(stream_);
      stream_ = nullptr;
      return false;
    }
    if (!(check_running && !running_.load())) {
      int timing_done = 0;
      if (pa_operation* timing_op = pa_stream_update_timing_info(
              stream_,
              [](pa_stream*, int, void* userdata) { *static_cast<int*>(userdata) = 1; },
              &timing_done)) {
        const auto timing_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
        while (timing_done == 0) {
          if (check_running && !running_.load()) break;
          const auto now = std::chrono::steady_clock::now();
          if (now >= timing_deadline) break;
          const int64_t rem_us =
              std::chrono::duration_cast<std::chrono::microseconds>(timing_deadline - now).count();
          const int timeout_us = static_cast<int>(std::max<int64_t>(rem_us, 1));
          if (pa_mainloop_prepare(ml_, timeout_us) < 0 || pa_mainloop_poll(ml_) < 0 ||
              pa_mainloop_dispatch(ml_) < 0) {
            break;
          }
        }
        if (timing_done == 0) pa_operation_cancel(timing_op);
        pa_operation_unref(timing_op);
      }
    }
    if (check_running && !running_.load()) {
      pa_stream_disconnect(stream_);
      pa_stream_unref(stream_);
      stream_ = nullptr;
      return false;
    }
    pa_usec_t startup_latency = 0;
    int startup_negative = 0;
    startup_latency_zero_ =
        (pa_stream_get_latency(stream_, &startup_latency, &startup_negative) < 0 ||
         startup_latency == 0);
    return true;
  }

  void ScheduleServerInfoQuery() {
    if (!ctx_ || server_info_op_) return;
    server_info_op_ = pa_context_get_server_info(
        ctx_,
        [](pa_context*, const pa_server_info* info, void* userdata) {
          auto* self = static_cast<PulseAudioCapture*>(userdata);
          if (self->server_info_op_) {
            pa_operation_unref(self->server_info_op_);
            self->server_info_op_ = nullptr;
          }
          if (info && info->default_sink_name && info->default_sink_name[0]) {
            const std::string new_sink = info->default_sink_name;
            if (new_sink != self->active_sink_) {
              self->pending_new_sink_ = new_sink;
              self->sink_changed_ = true;
            }
          }
        },
        this);
  }

  void ScheduleSinkLatencyQuery() {
    if (!ctx_ || active_sink_.empty() || sink_info_op_) return;
    sink_info_op_ = pa_context_get_sink_info_by_name(
        ctx_,
        active_sink_.c_str(),
        [](pa_context*, const pa_sink_info* info, int eol, void* userdata) {
          auto* self = static_cast<PulseAudioCapture*>(userdata);
          if (eol != 0) {
            if (self->sink_info_op_) {
              pa_operation_unref(self->sink_info_op_);
              self->sink_info_op_ = nullptr;
            }
            return;
          }
          if (info) {
            self->host_sink_latency_us_ = static_cast<int64_t>(info->latency);
          }
        },
        this);
  }

  void CleanupPulse() {
    if (server_info_op_) {
      pa_operation_cancel(server_info_op_);
      pa_operation_unref(server_info_op_);
      server_info_op_ = nullptr;
    }
    if (sink_info_op_) {
      pa_operation_cancel(sink_info_op_);
      pa_operation_unref(sink_info_op_);
      sink_info_op_ = nullptr;
    }
    if (stream_) {
      pa_stream_set_state_callback(stream_, nullptr, nullptr);
      pa_stream_disconnect(stream_);
      pa_stream_unref(stream_);
      stream_ = nullptr;
    }
    if (ctx_) {
      pa_context_set_subscribe_callback(ctx_, nullptr, nullptr);
      pa_context_set_state_callback(ctx_, nullptr, nullptr);
      pa_context_disconnect(ctx_);
      pa_context_unref(ctx_);
      ctx_ = nullptr;
    }
    if (ml_) {
      pa_mainloop_free(ml_);
      ml_ = nullptr;
    }
  }

  void WarnRateLimited(std::chrono::steady_clock::time_point now, const char* message) {
    const int64_t now_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    const int64_t interval_us =
        std::chrono::duration_cast<std::chrono::microseconds>(kAnchorLogInterval).count();
    if (now_us - last_anchor_log_us_ < interval_us) return;
    last_anchor_log_us_ = now_us;
    LOG_WARN << message;
  }

  void UpdateLatencyEma(bool force_reset) {
    int64_t raw_latency_us = 0;
    bool have_latency = false;
    bool has_sink_usec = false;
    if (stream_) {
      pa_usec_t pa_latency = 0;
      int negative = 0;
      if (pa_stream_get_latency(stream_, &pa_latency, &negative) >= 0) {
        raw_latency_us =
            negative ? -static_cast<int64_t>(pa_latency) : static_cast<int64_t>(pa_latency);
        have_latency = true;
        if (negative) {
          has_sink_usec = true;
        }
      }
      if (const pa_timing_info* ti = pa_stream_get_timing_info(stream_)) {
        if (ti->sink_usec > 0) {
          has_sink_usec = true;
        }
      }
    }
    pa_has_sink_usec_ = has_sink_usec;
    if (!have_latency) return;

    if (compensate_host_sink_latency_.load() && !has_sink_usec) {
      raw_latency_us -= host_sink_latency_us_;
    }

    if (force_reset || !have_smoothed_latency_ ||
        std::abs(static_cast<double>(raw_latency_us) - smoothed_latency_us_) >
            kLatencyJumpResetUs) {
      smoothed_latency_us_ = static_cast<double>(raw_latency_us);
      have_smoothed_latency_ = true;
    } else {
      smoothed_latency_us_ = (1.0 - kLatencyEmaAlpha) * smoothed_latency_us_ +
                             kLatencyEmaAlpha * static_cast<double>(raw_latency_us);
    }
  }

  // Projects the content instant of the oldest buffered byte in |pending| from
  // the smoothed signed PulseAudio latency and optional host sink/sync offset.
  std::chrono::steady_clock::time_point MeasuredFrameTime(std::chrono::steady_clock::time_point now,
                                                          size_t pending_bytes) {
    int64_t latency_us = have_smoothed_latency_ ? std::llround(smoothed_latency_us_) : 0;
    if (!have_smoothed_latency_ && compensate_host_sink_latency_.load() && !pa_has_sink_usec_) {
      latency_us -= host_sink_latency_us_;
    }
    if (latency_us > 250000 && !warned_high_latency_) {
      warned_high_latency_ = true;
      LOG_INFO << "PulseAudio sink latency is " << (latency_us / 1000)
               << " ms; audio is anchored to the sink's playout instant";
    }
    const int64_t bytes_per_sec =
        static_cast<int64_t>(sample_rate_) * channels_ * static_cast<int64_t>(sizeof(int16_t));
    const int64_t rem_pending_us =
        bytes_per_sec > 0 ? (static_cast<int64_t>(pending_bytes) * 1000000LL) / bytes_per_sec : 0;
    const int64_t max_age_us = kMaxAnchorAgeMs * 1000LL;
    const int64_t projected_age_us =
        std::clamp<int64_t>(latency_us + rem_pending_us, -max_age_us, max_age_us);
    const int64_t offset_us = static_cast<int64_t>(audio_sync_offset_ms_.load()) * 1000LL;
    return now - std::chrono::microseconds(projected_age_us) + std::chrono::microseconds(offset_us);
  }

  void ApplyCombinedStep(int samples_per_frame, double phase_ppm) {
    last_phase_ppm_ = phase_ppm;
    const double total_ppm = std::clamp(tracked_ppm_ + phase_ppm, -kMaxTrackedPpm, kMaxTrackedPpm);
    const int64_t nominal_step_ns = 1000000000LL * samples_per_frame / sample_rate_;
    const int64_t adjusted_step_ns = TimelineStepNsForClockPpm(nominal_step_ns, total_ppm);
    last_step_ns_ = adjusted_step_ns;
    if (timeline_.valid()) {
      timeline_.SetStepNanoseconds(adjusted_step_ns);
    }
  }

  // Follows the sound card's clock instead of the nominal 48 kHz grid. The
  // estimate comes from how many bytes the server actually delivered over a
  // multi-second window, so it is independent of the latency-reported phase.
  void TuneTimelineRate(std::chrono::steady_clock::time_point now, int samples_per_frame) {
    const int64_t now_us = SteadyUs(now);
    if (last_rate_tune_us_ != 0 && now_us - last_rate_tune_us_ < kRateTuneIntervalUs) return;
    last_rate_tune_us_ = now_us;

    const int64_t nominal_units_per_second =
        static_cast<int64_t>(sample_rate_) * channels_ * static_cast<int64_t>(sizeof(int16_t));
    double ppm = 0.0;
    if (!rate_tracker_.EstimatePpm(now, nominal_units_per_second, &ppm)) return;
    ppm = std::clamp(ppm, -kMaxTrackedPpm, kMaxTrackedPpm);
    tracked_ppm_ = ppm;
    ApplyCombinedStep(samples_per_frame, last_phase_ppm_);

    if ((!have_rate_log_ || std::abs(ppm - last_logged_ppm_) >= 25.0) &&
        (!have_rate_log_ || now_us - last_rate_log_us_ >= kRateLogIntervalUs)) {
      have_rate_log_ = true;
      last_rate_log_us_ = now_us;
      last_logged_ppm_ = ppm;
      LOG_INFO << "PulseAudio sample clock " << (ppm >= 0 ? "+" : "") << ppm
               << " ppm vs nominal; audio timeline follows the capture clock";
    }
  }

  static int64_t SteadyUs(std::chrono::steady_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
  }

  void EmitPcm(const uint8_t* data, size_t bytes, int samples_per_frame,
               std::chrono::steady_clock::time_point ts) {
    CapturedAudioFrame af;
    af.sample_rate = sample_rate_;
    af.channels = channels_;
    af.samples_per_channel = samples_per_frame;
    af.timestamp = ts;
    af.pcm_data.assign(data, data + bytes);
    AudioCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cb = callback_;
    }
    if (cb) {
      cb(af);
    }
  }

  void CaptureLoop() {
    const int samples_per_frame = sample_rate_ / 100;
    const size_t frame_bytes = static_cast<size_t>(samples_per_frame * channels_ * sizeof(int16_t));
    const auto frame_duration =
        std::chrono::microseconds(1000000LL * samples_per_frame / sample_rate_);
    const int64_t bytes_per_sec =
        static_cast<int64_t>(sample_rate_) * channels_ * static_cast<int64_t>(sizeof(int16_t));
    std::vector<uint8_t> pending;
    std::vector<uint8_t> silence(frame_bytes, 0);
    auto last_pulled_wall_ts = std::chrono::steady_clock::now();
    auto last_cork_warn = last_pulled_wall_ts - std::chrono::seconds(10);

    while (running_.load()) {
      // pa_mainloop_prepare takes microseconds (-1 = block). 5 ms wakes promptly
      // on idle/corked streams for 10 ms silence emission without CPU spin.
      if (pa_mainloop_prepare(ml_, 5000) < 0) {
        break;
      }
      if (pa_mainloop_poll(ml_) < 0) {
        break;
      }
      pa_mainloop_dispatch(ml_);

      if (sink_event_pending_) {
        sink_event_pending_ = false;
        ScheduleServerInfoQuery();
        if (compensate_host_sink_latency_.load()) {
          ScheduleSinkLatencyQuery();
        }
      }

      if (sink_changed_) {
        const std::string new_sink = pending_new_sink_;
        sink_changed_ = false;
        pending.clear();
        ResetStreamStateForSwitch();
        if (ConnectMonitorStream(new_sink, /*check_running=*/true)) {
          LOG_INFO << "PulseAudio default sink changed; switched monitor capture to "
                   << record_device_;
          if (compensate_host_sink_latency_.load()) {
            ScheduleSinkLatencyQuery();
          }
          last_pulled_wall_ts = std::chrono::steady_clock::now();
        } else if (running_.load()) {
          LOG_WARN << "PulseAudio failed to reopen monitor on " << new_sink << "; stopping capture";
          running_ = false;
          break;
        }
      }

      if (stream_) {
        const pa_stream_state_t stream_state = pa_stream_get_state(stream_);
        if (stream_state == PA_STREAM_TERMINATED || stream_state == PA_STREAM_FAILED) {
          std::string fallback_sink;
          if (running_.load() && ctx_ && pa_context_get_state(ctx_) == PA_CONTEXT_READY &&
              PulseDefaultSinkName(ctx_, ml_, &fallback_sink)) {
            pending.clear();
            ResetStreamStateForSwitch();
            if (ConnectMonitorStream(fallback_sink, /*check_running=*/true)) {
              LOG_INFO << "PulseAudio recovered monitor stream on " << record_device_;
              if (compensate_host_sink_latency_.load()) {
                ScheduleSinkLatencyQuery();
              }
              last_pulled_wall_ts = std::chrono::steady_clock::now();
              continue;
            }
          }
          LOG_WARN << "PulseAudio record stream terminated; stopping capture";
          running_ = false;
          break;
        }
      }

      bool pulled = false;
      bool corked = false;
      if (stream_ && pa_stream_get_state(stream_) == PA_STREAM_READY) {
        corked = (pa_stream_is_corked(stream_) != 0);
        if (corked) {
          auto warn_now = std::chrono::steady_clock::now();
          if (warn_now - last_cork_warn >= std::chrono::seconds(2)) {
            LOG_WARN << "PulseAudio record stream corked/suspended; emitting silence keepalive";
            last_cork_warn = warn_now;
          }
        }
        for (int chunks = 0; chunks < 32; ++chunks) {
          const void* data = nullptr;
          size_t nbytes = 0;
          if (pa_stream_peek(stream_, &data, &nbytes) < 0 || nbytes == 0) {
            break;
          }
          // A hole (data == nullptr) is still time in the stream. Dropping it
          // would shorten the audio timeline by the hole's length and step the
          // sound ahead of the picture; a hole is silence.
          if (data) {
            const auto* bytes = static_cast<const uint8_t*>(data);
            pending.insert(pending.end(), bytes, bytes + nbytes);
          } else {
            pending.insert(pending.end(), nbytes, 0);
          }
          if (bytes_per_sec > 0) {
            const int64_t chunk_ms =
                std::clamp<int64_t>(static_cast<int64_t>(nbytes) * 1000LL / bytes_per_sec, 10, 100);
            if (chunk_ms >= max_quantum_ms_) {
              max_quantum_ms_ = chunk_ms;
            } else {
              max_quantum_ms_ =
                  std::clamp<int64_t>((max_quantum_ms_ * 19 + chunk_ms) / 20, 10, 100);
            }
          }
          cumulative_bytes_ += static_cast<int64_t>(nbytes);
          pulled = true;
          pa_stream_drop(stream_);
        }
      }

      const auto now = std::chrono::steady_clock::now();
      const int64_t now_us = SteadyUs(now);
      if (compensate_host_sink_latency_.load() && !pa_has_sink_usec_ &&
          (last_sink_query_us_ == 0 ||
           now_us - last_sink_query_us_ >= kSinkLatencyQueryIntervalUs)) {
        last_sink_query_us_ = now_us;
        ScheduleSinkLatencyQuery();
      }

      if (pulled) {
        last_pulled_wall_ts = now;
        rate_tracker_.AddSample(now, cumulative_bytes_);
        const bool first_real_pcm = !had_real_pcm_;
        had_real_pcm_ = true;
        if (first_real_pcm && stream_) {
          pa_usec_t latency_us = 0;
          int negative = 0;
          if (startup_latency_zero_ || pa_stream_get_latency(stream_, &latency_us, &negative) < 0 ||
              latency_us == 0) {
            if (pa_operation* op = pa_stream_update_timing_info(stream_, nullptr, nullptr)) {
              pa_operation_unref(op);
            }
          }
        }
        UpdateLatencyEma(/*force_reset=*/first_real_pcm);
      } else if (!have_smoothed_latency_) {
        UpdateLatencyEma(/*force_reset=*/true);
      }
      TuneTimelineRate(now, samples_per_frame);

      const auto anchor_bounds =
          std::chrono::milliseconds(kMaxAnchorAgeMs + std::abs(audio_sync_offset_ms_.load()));
      const auto anchor_from = [&] {
        return std::clamp(
            MeasuredFrameTime(now, pending.size()), now - anchor_bounds, now + anchor_bounds);
      };

      const size_t pending_frames = pending.size() / frame_bytes;
      if (pending_frames > static_cast<size_t>(kMaxPendingFrames)) {
        WarnRateLimited(now, "PulseAudio buffer backlog; dropping stale audio");
        const size_t excess_bytes =
            (pending_frames - static_cast<size_t>(kMaxPendingFrames)) * frame_bytes;
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(excess_bytes));
      }

      if (pulled) {
        if (!timeline_.valid()) {
          // Wait until at least one complete 10 ms frame has arrived before
          // anchoring on real PCM (unless idle grace expires below).
          if (pending.size() >= frame_bytes) {
            timeline_.Reset(anchor_from(), frame_duration);
            ResetPhaseErrorSmoother();
            ApplyCombinedStep(samples_per_frame, 0.0);
          }
        } else {
          const auto expected_next = anchor_from();
          const int64_t phase_err_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                           expected_next - timeline_.Peek())
                                           .count();
          if (std::abs(phase_err_us) > kPhaseReanchorThresholdUs) {
            const bool behind_floor = phase_err_us < 0 && timeline_.HasOutput() &&
                                      SteadyUs(expected_next) <= timeline_.LastOutputNs() / 1000;
            const bool cooldown_ok = last_reanchor_wall_ts_.time_since_epoch().count() == 0 ||
                                     now - last_reanchor_wall_ts_ >= std::chrono::milliseconds(200);
            if (!behind_floor || cooldown_ok) {
              WarnRateLimited(now, "PulseAudio audio timeline phase jump; re-anchoring cleanly");
              timeline_.ReanchorPreservingRate(expected_next);
              last_reanchor_wall_ts_ = now;
              ResetPhaseErrorSmoother();
              ApplyCombinedStep(samples_per_frame, 0.0);
            }
          } else {
            smoothed_phase_err_us_ = have_smoothed_phase_err_
                                         ? ((1.0 - kPhaseEmaAlpha) * smoothed_phase_err_us_ +
                                            kPhaseEmaAlpha * static_cast<double>(phase_err_us))
                                         : static_cast<double>(phase_err_us);
            have_smoothed_phase_err_ = true;
            double excess_us = 0.0;
            if (smoothed_phase_err_us_ > kPhaseDeadbandUs) {
              excess_us = smoothed_phase_err_us_ - kPhaseDeadbandUs;
            } else if (smoothed_phase_err_us_ < -kPhaseDeadbandUs) {
              excess_us = smoothed_phase_err_us_ + kPhaseDeadbandUs;
            }
            const double phase_ppm =
                excess_us != 0.0
                    ? std::clamp(-excess_us / kPhaseTimeConstantSec, -kMaxPhasePpm, kMaxPhasePpm)
                    : 0.0;
            ApplyCombinedStep(samples_per_frame, phase_ppm);
          }
        }

        if (timeline_.valid()) {
          while (pending.size() >= frame_bytes) {
            EmitPcm(pending.data(), frame_bytes, samples_per_frame, timeline_.Next());
            pending.erase(pending.begin(),
                          pending.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
          }
        }
        continue;
      }

      // No audio pulled on this mainloop wake: drain any complete queued frames
      // first if already anchored, otherwise apply idle/corked silence grace.
      if (timeline_.valid() && pending.size() >= frame_bytes) {
        while (pending.size() >= frame_bytes) {
          EmitPcm(pending.data(), frame_bytes, samples_per_frame, timeline_.Next());
          pending.erase(pending.begin(),
                        pending.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
        }
      }

      const auto idle_grace = std::chrono::milliseconds(std::max<int64_t>(60, max_quantum_ms_ * 2));
      if (corked || (now - last_pulled_wall_ts >= idle_grace)) {
        // Flush any partial real tail padded with zeros so pending stays clean
        // and idle silence does not sit behind partial buffered audio.
        if (!pending.empty() && pending.size() < frame_bytes) {
          if (!timeline_.valid()) {
            timeline_.Reset(anchor_from(), frame_duration);
            ResetPhaseErrorSmoother();
            ApplyCombinedStep(samples_per_frame, 0.0);
          }
          pending.resize(frame_bytes, 0);
          EmitPcm(pending.data(), frame_bytes, samples_per_frame, timeline_.Next());
          pending.clear();
        }

        const auto target_now = anchor_from();
        if (!timeline_.valid()) {
          timeline_.Reset(target_now - frame_duration, frame_duration);
          ResetPhaseErrorSmoother();
          ApplyCombinedStep(samples_per_frame, 0.0);
        } else if (target_now - timeline_.Peek() > frame_duration * kReanchorThresholdFrames) {
          WarnRateLimited(now, "PulseAudio idle silence fell behind; re-anchoring timeline");
          timeline_.ReanchorPreservingRate(target_now - frame_duration);
          ResetPhaseErrorSmoother();
          ApplyCombinedStep(samples_per_frame, 0.0);
        }

        const int64_t behind = (target_now > timeline_.Peek())
                                   ? ((target_now - timeline_.Peek()) / frame_duration)
                                   : 0;
        const int64_t idle_emit = std::min<int64_t>(behind, kMaxCatchUpFrames);
        for (int64_t i = 0; i < idle_emit; ++i) {
          EmitPcm(silence.data(), silence.size(), samples_per_frame, timeline_.Next());
        }
      }
    }
  }

  pa_mainloop* ml_ = nullptr;
  pa_context* ctx_ = nullptr;
  pa_stream* stream_ = nullptr;
  pa_operation* server_info_op_ = nullptr;
  pa_operation* sink_info_op_ = nullptr;
  std::string active_sink_;
  std::string record_device_;
  // Sink whose volume Start() turned down, and the volume to put back.
  std::string silenced_sink_;
  pa_cvolume saved_sink_volume_{};
  bool sink_event_pending_ = false;
  bool sink_changed_ = false;
  std::string pending_new_sink_;
  int sample_rate_ = 48000;
  MediaTimeline timeline_;
  AudioRateTracker rate_tracker_;
  int64_t cumulative_bytes_ = 0;
  double tracked_ppm_ = 0.0;
  double last_phase_ppm_ = 0.0;
  int64_t last_step_ns_ = 10000000;
  int64_t last_rate_tune_us_ = 0;
  int64_t last_rate_log_us_ = 0;
  bool have_rate_log_ = false;
  bool warned_high_latency_ = false;
  bool have_smoothed_latency_ = false;
  double smoothed_latency_us_ = 0.0;
  bool have_smoothed_phase_err_ = false;
  double smoothed_phase_err_us_ = 0.0;
  bool startup_latency_zero_ = false;
  bool had_real_pcm_ = false;
  int64_t host_sink_latency_us_ = 0;
  bool pa_has_sink_usec_ = false;
  int64_t max_quantum_ms_ = 10;
  int64_t last_sink_query_us_ = 0;
  std::chrono::steady_clock::time_point last_reanchor_wall_ts_{};
  double last_logged_ppm_ = 0.0;
  int64_t last_anchor_log_us_ = 0;
  int channels_ = 2;
  std::atomic<bool> running_{false};
  // What the caller asked for. It no longer changes any sink state: see the
  // monitor-tap note in Start().
  std::atomic<bool> silence_host_{false};
  std::atomic<bool> has_sync_offset_override_{false};
  std::atomic<int> audio_sync_offset_ms_{0};
  std::atomic<bool> has_compensate_override_{false};
  std::atomic<bool> compensate_host_sink_latency_{false};
  std::thread capture_thread_;
  std::mutex mutex_;
  AudioCallback callback_;
};
#endif

std::unique_ptr<IAudioCapture> AudioCaptureFactory::Create() {
#if defined(_WIN32)
  return std::make_unique<WasapiAudioCapture>();
#else
  return std::make_unique<PulseAudioCapture>();
#endif
}

std::unique_ptr<IAudioCapture> AudioCaptureFactory::CreateSynthetic() {
  return std::make_unique<SyntheticAudioCapture>();
}

}  // namespace castcore
