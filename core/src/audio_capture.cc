#include "castcore/audio_capture.h"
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
    int samples_per_frame = sample_rate_ / 100;
    auto frame_duration = std::chrono::microseconds(10000);
    double phase = 0.0;
    double freq = 440.0;  // 440 Hz standard A tone (very low volume for testing)
    double phase_increment = 2.0 * M_PI * freq / sample_rate_;

    std::vector<int16_t> pcm_buf(samples_per_frame * channels_);

    while (running_.load()) {
      auto start_time = std::chrono::steady_clock::now();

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
      af.timestamp = start_time;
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

      auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - start_time);
      if (elapsed < frame_duration) {
        std::this_thread::sleep_for(frame_duration - elapsed);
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
constexpr int64_t kMaxPendingFrames = 12;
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
constexpr double kMaxTrackedPpm = 2000.0;
constexpr auto kAnchorLogInterval = std::chrono::seconds(2);

struct PulseSession {
  pa_mainloop* ml = nullptr;
  pa_context* ctx = nullptr;
  int phase = 0;  // 0 connecting, 1 ready, -1 fail

  bool Connect(const char* app_name) {
    ml = pa_mainloop_new();
    if (!ml) return false;
    ctx = pa_context_new(pa_mainloop_get_api(ml), app_name);
    if (!ctx) return false;
    pa_context_set_state_callback(
        ctx,
        [](pa_context* c, void* userdata) {
          auto* s = static_cast<PulseSession*>(userdata);
          switch (pa_context_get_state(c)) {
            case PA_CONTEXT_READY: s->phase = 1; break;
            case PA_CONTEXT_FAILED:
            case PA_CONTEXT_TERMINATED: s->phase = -1; break;
            default: break;
          }
        },
        this);
    if (pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
      phase = -1;
      return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (phase == 0 && std::chrono::steady_clock::now() < deadline) {
      if (pa_mainloop_prepare(ml, 50000) < 0 || pa_mainloop_poll(ml) < 0 ||
          pa_mainloop_dispatch(ml) < 0) {
        phase = -1;
        break;
      }
    }
    return phase == 1;
  }

  void Wait(int* done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (*done == 0 && phase == 1 && std::chrono::steady_clock::now() < deadline) {
      if (pa_mainloop_prepare(ml, 50000) < 0 || pa_mainloop_poll(ml) < 0 ||
          pa_mainloop_dispatch(ml) < 0) {
        break;
      }
    }
  }

  ~PulseSession() {
    if (ctx) {
      pa_context_disconnect(ctx);
      pa_context_unref(ctx);
    }
    if (ml) pa_mainloop_free(ml);
  }
};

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

bool PulseGetSinkPlayback(const std::string& sink, int* mute_out, pa_cvolume* volume_out) {
  if (sink.empty() || !mute_out || !volume_out) return false;
  PulseSession s;
  if (!s.Connect("CastMirror-sink-get")) return false;
  struct Probe {
    int mute = 0;
    pa_cvolume volume{};
    int done = 0;
    bool ok = false;
  } probe;
  pa_operation* op = pa_context_get_sink_info_by_name(
      s.ctx,
      sink.c_str(),
      [](pa_context*, const pa_sink_info* info, int eol, void* userdata) {
        auto* p = static_cast<Probe*>(userdata);
        if (eol || !info) {
          p->done = 1;
          return;
        }
        p->mute = info->mute;
        p->volume = info->volume;
        p->ok = true;
      },
      &probe);
  if (op) {
    s.Wait(&probe.done);
    pa_operation_unref(op);
  }
  if (!probe.ok) return false;
  *mute_out = probe.mute;
  *volume_out = probe.volume;
  return true;
}

bool PulseSetSinkVolume(const std::string& sink, const pa_cvolume& volume) {
  if (sink.empty()) return false;
  PulseSession s;
  if (!s.Connect("CastMirror-vol-set")) return false;
  struct Result {
    int done = 0;
    int success = 0;
  } result;
  pa_operation* op = pa_context_set_sink_volume_by_name(
      s.ctx,
      sink.c_str(),
      &volume,
      [](pa_context*, int success, void* userdata) {
        auto* r = static_cast<Result*>(userdata);
        r->success = success;
        r->done = 1;
      },
      &result);
  if (op) {
    s.Wait(&result.done);
    pa_operation_unref(op);
  }
  return result.done == 1 && result.success != 0;
}

bool PulseSetSinkMute(const std::string& sink, int mute) {
  if (sink.empty()) return false;
  PulseSession s;
  if (!s.Connect("CastMirror-mute-set")) return false;
  struct Result {
    int done = 0;
    int success = 0;
  } result;
  pa_operation* op = pa_context_set_sink_mute_by_name(
      s.ctx,
      sink.c_str(),
      mute,
      [](pa_context*, int success, void* userdata) {
        auto* r = static_cast<Result*>(userdata);
        r->success = success;
        r->done = 1;
      },
      &result);
  if (op) {
    s.Wait(&result.done);
    pa_operation_unref(op);
  }
  return result.done == 1 && result.success != 0;
}

}  // namespace

class PulseAudioCapture : public IAudioCapture {
 public:
  PulseAudioCapture() = default;
  ~PulseAudioCapture() override { Stop(); }

  void SetHostSilence(bool silence) override { silence_host_ = silence; }

  bool Start(int sample_rate, int channels) override {
    Stop();
    sample_rate_ = sample_rate > 0 ? std::max(sample_rate, 100) : 48000;
    channels_ = channels > 0 ? channels : 2;
    timeline_.Invalidate();
    rate_tracker_.Reset();
    cumulative_bytes_ = 0;
    last_step_ns_ = 1000000000LL * (sample_rate_ / 100) / sample_rate_;
    last_rate_tune_us_ = 0;
    last_rate_log_us_ = 0;
    last_logged_ppm_ = 0.0;
    have_rate_log_ = false;
    warned_high_latency_ = false;
    last_anchor_log_us_ = 0;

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
    record_device_ = sink_name + ".monitor";

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16LE;
    ss.rate = static_cast<uint32_t>(sample_rate_);
    ss.channels = static_cast<uint8_t>(channels_);

    uint32_t frag = static_cast<uint32_t>((sample_rate_ / 100) * channels_ * sizeof(int16_t));
    pa_buffer_attr ba{};
    ba.fragsize = frag;
    ba.maxlength = frag * 3;
    ba.tlength = static_cast<uint32_t>(-1);
    ba.prebuf = static_cast<uint32_t>(-1);
    ba.minreq = static_cast<uint32_t>(-1);

    stream_ = pa_stream_new(ctx_, "System Audio Loopback", &ss, nullptr);
    if (!stream_) {
      CleanupPulse();
      return false;
    }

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

    pa_stream_flags_t flags = static_cast<pa_stream_flags_t>(
        PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_INTERPOLATE_TIMING);
    const char* dev = record_device_.empty() ? nullptr : record_device_.c_str();
    if (pa_stream_connect_record(stream_, dev, &ba, flags) < 0) {
      LOG_WARN << "PulseAudio record connect failed, falling back to Synthetic Audio";
      CleanupPulse();
      return false;
    }
    auto rec_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (stream_phase == 0 && std::chrono::steady_clock::now() < rec_deadline) {
      if (pa_mainloop_iterate(ml_, 1, nullptr) < 0) {
        stream_phase = -1;
        break;
      }
    }
    if (stream_phase != 1) {
      LOG_WARN << "PulseAudio record stream not ready, falling back to Synthetic Audio";
      pa_stream_set_state_callback(stream_, nullptr, nullptr);
      CleanupPulse();
      return false;
    }
    pa_stream_set_state_callback(stream_, nullptr, nullptr);
    if (silence_host_) {
      int prev_mute = 0;
      pa_cvolume prev_volume{};
      if (PulseGetSinkPlayback(sink_name, &prev_mute, &prev_volume)) {
        pa_cvolume silent{};
        unsigned ch = prev_volume.channels > 0 ? prev_volume.channels : 2;
        pa_cvolume_set(&silent, ch, PA_VOLUME_MUTED);
        // Record the pre-cast state *before* mutating anything. Each call below
        // opens its own connection and can fail on its own, so the restore
        // record must not depend on all of them succeeding: a volume that was
        // zeroed and then never put back leaves the user's sink silent for the
        // rest of the login session.
        muted_sink_ = sink_name;
        saved_sink_mute_ = prev_mute;
        saved_sink_volume_ = prev_volume;
        have_saved_volume_ = true;
        // Track which sub-state actually changed, so Stop() undoes exactly
        // those and nothing more.
        sink_volume_zeroed_ = PulseSetSinkVolume(sink_name, silent);
        sink_unmuted_ = prev_mute ? PulseSetSinkMute(sink_name, 0) : false;
        if (sink_volume_zeroed_) {
          LOG_INFO << "Silenced local playback on " << sink_name
                   << " (volume 0, unmuted so monitor keeps running)";
        } else {
          LOG_WARN << "Could not silence local sink " << sink_name
                   << "; host speakers may still play";
        }
        if (!sink_volume_zeroed_ && !sink_unmuted_) {
          muted_sink_.clear();  // nothing changed, so nothing to restore
        }
      } else {
        LOG_WARN << "Could not read local sink " << sink_name << "; host speakers may still play";
      }
    }

    running_ = true;
    capture_thread_ = std::thread(&PulseAudioCapture::CaptureLoop, this);
    LOG_INFO << "Started PulseAudio Loopback Capture (" << sample_rate_ << " Hz, " << channels_
             << " channels, device=" << (dev ? dev : "default") << ")";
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
    if (!muted_sink_.empty()) {
      // Restore the mute first: the volume is what was zeroed, so putting the
      // volume back while the sink is still unmuted would briefly play the
      // stream the user asked to silence.
      if (sink_unmuted_) {
        PulseSetSinkMute(muted_sink_, saved_sink_mute_);
      }
      if (sink_volume_zeroed_ && have_saved_volume_) {
        PulseSetSinkVolume(muted_sink_, saved_sink_volume_);
      }
      LOG_INFO << "Restored local playback on " << muted_sink_;
      muted_sink_.clear();
      have_saved_volume_ = false;
      sink_volume_zeroed_ = false;
      sink_unmuted_ = false;
    }
  }

  bool IsCapturing() const override { return running_.load(); }

  void SetAudioCallback(AudioCallback callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(callback);
  }

 private:
  void CleanupPulse() {
    if (stream_) {
      pa_stream_set_state_callback(stream_, nullptr, nullptr);
      pa_stream_disconnect(stream_);
      pa_stream_unref(stream_);
      stream_ = nullptr;
    }
    if (ctx_) {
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

  // Projects the content instant of the oldest buffered 10 ms frame from the
  // PulseAudio record latency. Used to anchor the fixed-step timeline.
  std::chrono::steady_clock::time_point MeasuredFrameTime(std::chrono::steady_clock::time_point now,
                                                          size_t pending_frames,
                                                          int samples_per_frame) {
    int64_t latency_us = 0;
    if (stream_) {
      pa_usec_t pa_latency = 0;
      int negative = 0;
      if (pa_stream_get_latency(stream_, &pa_latency, &negative) >= 0 && !negative) {
        latency_us = static_cast<int64_t>(pa_latency);
      }
    }
    if (latency_us > 250000 && !warned_high_latency_) {
      warned_high_latency_ = true;
      LOG_INFO << "PulseAudio sink latency is " << (latency_us / 1000)
               << " ms; audio is anchored to the sink's playout instant";
    }
    const size_t remaining_frames = std::max<size_t>(pending_frames, 1);
    const int64_t frame_duration_us =
        static_cast<int64_t>(samples_per_frame) * 1000000 / sample_rate_;
    const int64_t age_us = static_cast<int64_t>(remaining_frames - 1) * frame_duration_us;
    const int64_t max_age_us = kMaxAnchorAgeMs * 1000;
    const int64_t projected_age_us = std::clamp<int64_t>(latency_us + age_us, 0, max_age_us);
    return now - std::chrono::microseconds(projected_age_us);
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

    // A fast card produces the same 480 samples in less than 10 ms, so the
    // timestamp step is the nominal duration divided by the rate ratio.
    const int64_t nominal_step_ns = 1000000000LL * samples_per_frame / sample_rate_;
    const int64_t adjusted_step_ns = TimelineStepNsForClockPpm(nominal_step_ns, ppm);
    last_step_ns_ = adjusted_step_ns;
    if (timeline_.valid()) {
      timeline_.SetStepNanoseconds(adjusted_step_ns);
    }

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
    std::vector<uint8_t> pending;
    std::vector<uint8_t> silence(frame_bytes, 0);
    auto last_cork_warn = std::chrono::steady_clock::now() - std::chrono::seconds(10);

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

      if (stream_) {
        const pa_stream_state_t stream_state = pa_stream_get_state(stream_);
        if (stream_state == PA_STREAM_TERMINATED || stream_state == PA_STREAM_FAILED) {
          LOG_WARN << "PulseAudio record stream terminated; stopping capture";
          running_ = false;
          break;
        }
      }

      bool pulled = false;
      if (stream_ && pa_stream_get_state(stream_) == PA_STREAM_READY) {
        if (pa_stream_is_corked(stream_)) {
          auto now = std::chrono::steady_clock::now();
          if (now - last_cork_warn >= std::chrono::seconds(2)) {
            LOG_WARN << "PulseAudio record stream corked/suspended; emitting silence keepalive";
            last_cork_warn = now;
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
          cumulative_bytes_ += static_cast<int64_t>(nbytes);
          pulled = true;
          pa_stream_drop(stream_);
        }
      }

      const auto now = std::chrono::steady_clock::now();
      if (pulled) {
        rate_tracker_.AddSample(now, cumulative_bytes_);
      }
      TuneTimelineRate(now, samples_per_frame);
      const auto anchor_bounds = std::chrono::milliseconds(kMaxAnchorAgeMs);
      const auto anchor_from = [&] {
        return std::clamp(MeasuredFrameTime(now, pending.size() / frame_bytes, samples_per_frame),
                          now - anchor_bounds,
                          now);
      };

      // Anchor on the first real PCM frame, not on the loop's first tick. A
      // monitor stream has capture latency that is only visible once data
      // arrives; anchoring earlier stamps that data late by the whole latency.
      if (!timeline_.valid()) {
        if (pending.size() < frame_bytes) continue;
        timeline_.Reset(anchor_from(), std::chrono::microseconds(kFrameDurationUs));
        timeline_.SetStepNanoseconds(last_step_ns_);
      }

      const int64_t emit = timeline_.FramesToEmit(now, kMaxCatchUpFrames);
      for (int64_t i = 0; i < emit; ++i) {
        if (pending.size() >= frame_bytes) {
          EmitPcm(pending.data(), frame_bytes, samples_per_frame, timeline_.Next());
          pending.erase(pending.begin(),
                        pending.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
        } else {
          EmitPcm(silence.data(), silence.size(), samples_per_frame, timeline_.Next());
        }
      }

      if (timeline_.NeedsReanchor(now, kReanchorThresholdFrames)) {
        WarnRateLimited(now, "PulseAudio capture fell behind; re-anchoring audio timeline");
        timeline_.Reset(std::clamp(anchor_from(), now - anchor_bounds, now),
                        std::chrono::microseconds(kFrameDurationUs));
        timeline_.SetStepNanoseconds(last_step_ns_);
      }

      const size_t pending_frames = pending.size() / frame_bytes;
      if (pending_frames > static_cast<size_t>(kMaxPendingFrames)) {
        WarnRateLimited(now, "PulseAudio buffer backlog; dropping stale audio");
        const size_t excess_bytes =
            (pending_frames - static_cast<size_t>(kMaxPendingFrames)) * frame_bytes;
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(excess_bytes));
      }
    }
  }

  pa_mainloop* ml_ = nullptr;
  pa_context* ctx_ = nullptr;
  pa_stream* stream_ = nullptr;
  std::string record_device_;
  int sample_rate_ = 48000;
  MediaTimeline timeline_;
  AudioRateTracker rate_tracker_;
  int64_t cumulative_bytes_ = 0;
  int64_t last_step_ns_ = 10000000;
  int64_t last_rate_tune_us_ = 0;
  int64_t last_rate_log_us_ = 0;
  bool have_rate_log_ = false;
  bool warned_high_latency_ = false;
  double last_logged_ppm_ = 0.0;
  int64_t last_anchor_log_us_ = 0;
  int channels_ = 2;
  std::atomic<bool> running_{false};
  // Off by default: zeroing the user's default sink is a side effect only the
  // casting path asks for, explicitly, through SetHostSilence(). A caller that
  // never sets it (tools/poc-encode) used to silence the developer's speakers
  // on the first frame and only restore them on Stop().
  std::atomic<bool> silence_host_{false};
  std::thread capture_thread_;
  std::mutex mutex_;
  AudioCallback callback_;
  std::string muted_sink_;
  int saved_sink_mute_ = 0;
  pa_cvolume saved_sink_volume_{};
  bool have_saved_volume_ = false;
  // What the sink silencing actually changed, so Stop() restores only that.
  bool sink_volume_zeroed_ = false;
  bool sink_unmuted_ = false;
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
