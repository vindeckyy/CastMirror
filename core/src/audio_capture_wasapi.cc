#include "castcore/audio_capture_wasapi.h"
#include "castcore/config.h"
#include "castcore/logger.h"
#include "castcore/win_time.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cmath>

#if defined(_WIN32)
#include <functiondiscoverykeys_devpkey.h>
#include <mmsystem.h>
#endif

namespace castcore {

#if defined(_WIN32)
namespace {
// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, defined locally so we don't need ksuser.lib.
const GUID kSubformatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// Idle wake cadence of the capture loop. When the audio endpoint is idle no
// capture event arrives, so the loop wakes on this timeout and emits the
// silence that has actually elapsed since the last real capture, keeping the
// audio RTP timeline on wall time. (Windows' default timer granularity makes
// the wake itself late by a few ms; the emitted silence follows the clock,
// not the wake count.)
//
// This is only a poll interval, never the engine's period: the device picks
// that during Initialize and it is logged from GetStreamLatency(). A period
// longer than this timeout is harmless, because the idle branch measures
// silence from the clock and emits nothing while the last buffer's stamp is
// still ahead of "now" (the normal case right after a real capture).
constexpr DWORD kIdleWakeMs = 10;

// Process loopback (Windows 10 version 2004+). The SDK header for these types is not
// in every toolchain, so they are declared here; the layout is fixed by Windows.
enum AudioClientActivationType { kActivationDefault = 0, kActivationProcessLoopback = 1 };
enum ProcessLoopbackMode { kIncludeTargetProcessTree = 0, kExcludeTargetProcessTree = 1 };
struct ProcessLoopbackParams {
  DWORD target_process_id;
  int mode;
};
struct AudioClientActivationParams {
  int activation_type;
  ProcessLoopbackParams process_loopback;
};
constexpr const wchar_t* kVirtualProcessLoopbackDevice = L"VAD\\Process_Loopback";

// Completion handler for ActivateAudioInterfaceAsync. It must be agile: Windows
// calls it from a thread of its own.
class ActivationHandler : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
 public:
  explicit ActivationHandler(HANDLE done) : done_(done) {}
  ~ActivationHandler() { CloseHandle(done_); }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
      *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
    } else if (iid == __uuidof(IAgileObject)) {
      *out = static_cast<IAgileObject*>(this);
    } else {
      *out = nullptr;
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
    SetEvent(done_);
    return S_OK;
  }

 private:
  HANDLE done_;
  std::atomic<ULONG> refs_{1};
};

// Flags the capture loop when the default playback device changes. Runs on an
// MMDevice thread, so it only sets an atomic.
class DefaultDeviceNotifier : public IMMNotificationClient {
 public:
  explicit DefaultDeviceNotifier(std::atomic<bool>* flag) : flag_(flag) {}

  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
      *out = static_cast<IMMNotificationClient*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
    if (flow == eRender && role == eConsole) flag_->store(true);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
    return S_OK;
  }

 private:
  std::atomic<bool>* flag_;
  std::atomic<ULONG> refs_{1};
};
}  // namespace
#endif

WasapiAudioCapture::WasapiAudioCapture() = default;

WasapiAudioCapture::~WasapiAudioCapture() {
  Stop();
}

void WasapiAudioCapture::SetAudioCallback(AudioCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  callback_ = std::move(callback);
}

void WasapiAudioCapture::SetHostSilence(bool silence) {
  // Many Windows audio drivers implement loopback as a copy of the audio
  // engine output *after* the endpoint volume stage, so zeroing the volume
  // would make the capture stream pure silence. The option is therefore not
  // implemented here: capture stays faithful to what the system is playing,
  // and the caller is told instead of being silently ignored.
  if (silence) {
    LOG_WARN << "Host speaker silencing ignored on Windows: it can mute WASAPI loopback capture";
  }
}

void WasapiAudioCapture::SetAudioSyncOffsetMs(int offset_ms) {
  has_sync_offset_override_.store(true);
  audio_sync_offset_ms_.store(std::clamp(offset_ms, -500, 500));
}

void WasapiAudioCapture::SetCompensateHostSinkLatency(bool compensate) {
  has_compensate_override_.store(true);
  compensate_host_sink_latency_.store(compensate);
}

bool WasapiAudioCapture::Start(int sample_rate, int channels) {
  Stop();
  if (!has_sync_offset_override_.load()) {
    audio_sync_offset_ms_.store(
        std::clamp(ConfigStore::Instance().Get().audio_sync_offset_ms, -500, 500));
  }
  if (!has_compensate_override_.load()) {
    compensate_host_sink_latency_.store(ConfigStore::Instance().Get().compensate_host_sink_latency);
  }
  output_rate_ = sample_rate > 0 ? std::max(sample_rate, 100) : 48000;
  output_channels_ = channels > 0 ? channels : 2;
  // The converters always produce interleaved L/R pairs; any other count would
  // consume two source values per output value and speed the audio up.
  if (output_channels_ != 2) {
    LOG_ERROR << "WASAPI capture supports stereo output only";
    return false;
  }

#if !defined(_WIN32)
  LOG_ERROR << "WasapiAudioCapture is only available on Windows";
  return false;
#else
  stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!stop_event_) return false;
  init_done_ = false;
  init_ok_ = false;
  running_ = true;
  worker_thread_ = std::thread(&WasapiAudioCapture::CaptureThreadMain, this);

  // Wait for the worker to finish WASAPI init so Start() reports real success.
  // Generous cap: device activation can block briefly on a busy audio engine.
  for (int i = 0; i < 200 && !init_done_.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!init_done_.load() || !init_ok_) {
    running_ = false;
    SetEvent(stop_event_);
    if (worker_thread_.joinable()) worker_thread_.join();
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
    return false;
  }
  LOG_INFO << "Started WASAPI Loopback Audio Capture (device " << src_rate_ << " Hz/"
           << src_channels_ << "ch -> " << output_rate_ << " Hz/" << output_channels_ << "ch s16)";
  return true;
#endif
}

void WasapiAudioCapture::Stop() {
  running_ = false;
#if defined(_WIN32)
  if (stop_event_) SetEvent(stop_event_);
#endif
  if (worker_thread_.joinable()) {
    worker_thread_.join();
  }
#if defined(_WIN32)
  if (stop_event_) {
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }
#endif
}

bool WasapiAudioCapture::IsCapturing() const {
  return running_.load();
}

#if defined(_WIN32)
void WasapiAudioCapture::EnsureDeviceNotifierOnThread() {
  if (enumerator_) return;
  const HRESULT hr = CoCreateInstance(
      __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator_));
  if (FAILED(hr)) {
    LOG_WARN << "WASAPI: MMDeviceEnumerator failed: hr=0x" << std::hex << hr << std::dec;
    return;
  }
  notifier_.Attach(new DefaultDeviceNotifier(&device_changed_));
  enumerator_->RegisterEndpointNotificationCallback(notifier_.Get());
}

bool WasapiAudioCapture::InitProcessLoopback() {
  EnsureDeviceNotifierOnThread();
  using ActivateFn = HRESULT(WINAPI*)(LPCWSTR,
                                      REFIID,
                                      PROPVARIANT*,
                                      IActivateAudioInterfaceCompletionHandler*,
                                      IActivateAudioInterfaceAsyncOperation**);
  HMODULE mmdevapi = LoadLibraryW(L"Mmdevapi.dll");
  struct ModuleGuard {
    HMODULE mod;
    ~ModuleGuard() {
      if (mod) FreeLibrary(mod);
    }
  } mmdevapi_guard{mmdevapi};
  auto activate =
      mmdevapi
          ? reinterpret_cast<ActivateFn>(GetProcAddress(mmdevapi, "ActivateAudioInterfaceAsync"))
          : nullptr;
  if (!activate) {
    LOG_ERROR << "WASAPI: per-app audio needs Windows 10 version 2004 or later";
    return false;
  }

  // Heap-owned because activation can still be in flight when the wait below
  // times out; Windows may read this blob after InitProcessLoopback returns.
  auto params = std::make_unique<AudioClientActivationParams>();
  params->activation_type = kActivationProcessLoopback;
  params->process_loopback.target_process_id = target_pid_;
  params->process_loopback.mode = kIncludeTargetProcessTree;
  PROPVARIANT variant{};
  variant.vt = VT_BLOB;
  variant.blob.cbSize = sizeof(*params);
  variant.blob.pBlobData = reinterpret_cast<BYTE*>(params.get());

  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!done) return false;
  // The handler owns the event, and Windows holds its own reference until
  // ActivateCompleted runs, so dropping ours cannot close an event the API
  // still intends to signal.
  Microsoft::WRL::ComPtr<IActivateAudioInterfaceCompletionHandler> handler;
  handler.Attach(new ActivationHandler(done));
  Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
  HRESULT hr = activate(
      kVirtualProcessLoopbackDevice, __uuidof(IAudioClient), &variant, handler.Get(), &operation);
  if (FAILED(hr)) {
    LOG_ERROR << "WASAPI: process loopback activation failed: hr=0x" << std::hex << hr << std::dec;
    return false;
  }
  if (WaitForSingleObject(done, 5000) != WAIT_OBJECT_0) {
    LOG_ERROR << "WASAPI: process loopback activation timed out";
    params.release();  // Deliberate: the in-flight activation still owns the blob.
    return false;
  }

  HRESULT activate_hr = E_FAIL;
  Microsoft::WRL::ComPtr<IUnknown> unknown;
  if (FAILED(operation->GetActivateResult(&activate_hr, &unknown)) || FAILED(activate_hr) ||
      !unknown) {
    LOG_ERROR << "WASAPI: process " << target_pid_ << " could not be captured: hr=0x" << std::hex
              << activate_hr << std::dec;
    return false;
  }
  Microsoft::WRL::ComPtr<IAudioClient> audio_client;
  if (FAILED(unknown.As(&audio_client))) return false;

  // This virtual device has no mix format to ask for, so the format is chosen here
  // and the engine converts to it: 48 kHz, 16-bit, stereo.
  WAVEFORMATEX format{};
  format.wFormatTag = WAVE_FORMAT_PCM;
  format.nChannels = 2;
  format.nSamplesPerSec = 48000;
  format.wBitsPerSample = 16;
  format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
  format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;

  capture_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!capture_event_) return false;
  hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                0,
                                0,
                                &format,
                                nullptr);
  if (FAILED(hr) || FAILED(audio_client->SetEventHandle(capture_event_))) {
    LOG_ERROR << "WASAPI: process loopback Initialize failed: hr=0x" << std::hex << hr << std::dec;
    CloseHandle(capture_event_);
    capture_event_ = nullptr;
    return false;
  }
  Microsoft::WRL::ComPtr<IAudioCaptureClient> capture_client;
  if (FAILED(audio_client->GetService(IID_PPV_ARGS(&capture_client)))) {
    CloseHandle(capture_event_);
    capture_event_ = nullptr;
    return false;
  }

  observed_period_us_ = 10000;
  REFERENCE_TIME default_period = 0;
  if (SUCCEEDED(audio_client->GetDevicePeriod(&default_period, nullptr)) && default_period > 0) {
    observed_period_us_ = std::clamp<int64_t>(default_period / 10LL, 10000LL, 100000LL);
  }
  stream_latency_us_ = 0;
  REFERENCE_TIME stream_latency = 0;
  if (SUCCEEDED(audio_client->GetStreamLatency(&stream_latency)) && stream_latency > 0) {
    stream_latency_us_ = stream_latency / 10LL;
    LOG_INFO << "WASAPI: process loopback latency " << (stream_latency / 10000.0) << " ms, period "
             << (observed_period_us_ / 1000.0) << " ms";
  }

  src_rate_ = 48000;
  src_channels_ = 2;
  src_is_float_ = false;
  src_format_ = SrcFormat::kInt16;
  audio_client_ = audio_client;
  capture_client_ = capture_client;
  LOG_INFO << "WASAPI: capturing audio from process " << target_pid_ << " only";
  return true;
}

bool WasapiAudioCapture::InitOnThread() {
  if (target_pid_ != 0) return InitProcessLoopback();
  EnsureDeviceNotifierOnThread();
  if (!enumerator_) {
    return false;
  }
  HRESULT hr = S_OK;
  Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator = enumerator_;

  Microsoft::WRL::ComPtr<IMMDevice> device;
  hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
  if (FAILED(hr)) {
    LOG_ERROR << "WASAPI: no default render endpoint: hr=0x" << std::hex << hr << std::dec;
    return false;
  }

  Microsoft::WRL::ComPtr<IAudioClient> audio_client;
  hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &audio_client);
  if (FAILED(hr)) {
    LOG_ERROR << "WASAPI: IAudioClient activation failed: hr=0x" << std::hex << hr << std::dec;
    return false;
  }

  // Shared-mode loopback only accepts the device's own mix format —
  // requesting a custom PCM format fails with AUDCLNT_E_UNSUPPORTED_FORMAT.
  WAVEFORMATEX* mix = nullptr;
  hr = audio_client->GetMixFormat(&mix);
  if (FAILED(hr) || !mix) {
    LOG_ERROR << "WASAPI: GetMixFormat failed: hr=0x" << std::hex << hr << std::dec;
    return false;
  }

  src_rate_ = mix->nSamplesPerSec;
  src_channels_ = mix->nChannels;
  src_is_float_ = (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
  if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) {
    auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix);
    src_is_float_ = IsEqualGUID(ext->SubFormat, kSubformatIeeeFloat);
  }
  if (src_is_float_ && mix->wBitsPerSample == 32) {
    src_format_ = SrcFormat::kFloat32;
  } else if (!src_is_float_ && mix->wBitsPerSample == 16) {
    src_format_ = SrcFormat::kInt16;
  } else if (!src_is_float_ && mix->wBitsPerSample == 24) {
    src_format_ = SrcFormat::kInt24;
  } else if (!src_is_float_ && mix->wBitsPerSample == 32) {
    src_format_ = SrcFormat::kInt32;
  } else {
    // Reading these as 16-bit would produce loud noise; refuse instead.
    LOG_ERROR << "WASAPI: unsupported mix format tag=" << mix->wFormatTag
              << " bits=" << mix->wBitsPerSample;
    CoTaskMemFree(mix);
    return false;
  }
  LOG_INFO << "WASAPI loopback format: src " << src_rate_ << "Hz/" << src_channels_ << "ch/"
           << mix->wBitsPerSample << (src_is_float_ ? "-bit float" : "-bit int") << " -> out "
           << output_rate_ << "Hz/" << output_channels_ << "ch s16";

  capture_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!capture_event_) {
    CoTaskMemFree(mix);
    return false;
  }

  // hnsBufferDuration is only a suggestion in shared mode (0 lets the engine
  // pick the period), so passing a fixed 50 ms would not guarantee the ~10 ms
  // event cadence the capture loop wakes on. Ask for the engine default and
  // log the period it actually chose below.
  hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                0,
                                0,
                                mix,
                                nullptr);
  CoTaskMemFree(mix);
  if (FAILED(hr)) {
    LOG_ERROR << "WASAPI: loopback Initialize failed: hr=0x" << std::hex << hr << std::dec;
    CloseHandle(capture_event_);
    capture_event_ = nullptr;
    return false;
  }

  observed_period_us_ = 10000;
  REFERENCE_TIME default_period = 0;
  if (SUCCEEDED(audio_client->GetDevicePeriod(&default_period, nullptr)) && default_period > 0) {
    observed_period_us_ = std::clamp<int64_t>(default_period / 10LL, 10000LL, 100000LL);
  }

  // Report the period and latency the engine settled on. The idle silence
  // grace follows observed_period_us_ rather than racing kIdleWakeMs.
  stream_latency_us_ = 0;
  REFERENCE_TIME stream_latency = 0;
  if (SUCCEEDED(audio_client->GetStreamLatency(&stream_latency)) && stream_latency > 0) {
    stream_latency_us_ = stream_latency / 10LL;
  }
  LOG_INFO << "WASAPI: engine stream latency " << (stream_latency / 10000.0)
           << " ms, device period " << (observed_period_us_ / 1000.0) << " ms (idle wake poll "
           << kIdleWakeMs << " ms)";

  hr = audio_client->SetEventHandle(capture_event_);
  if (FAILED(hr)) {
    LOG_ERROR << "WASAPI: SetEventHandle failed: hr=0x" << std::hex << hr << std::dec;
    CloseHandle(capture_event_);
    capture_event_ = nullptr;
    return false;
  }

  Microsoft::WRL::ComPtr<IAudioCaptureClient> capture_client;
  hr = audio_client->GetService(IID_PPV_ARGS(&capture_client));
  if (FAILED(hr)) {
    LOG_ERROR << "WASAPI: IAudioCaptureClient failed: hr=0x" << std::hex << hr << std::dec;
    CloseHandle(capture_event_);
    capture_event_ = nullptr;
    return false;
  }

  // Stash the client objects as member state so the capture loop can use them;
  // both are only ever touched on this thread.
  audio_client_ = audio_client;
  capture_client_ = capture_client;
  return true;
}

void WasapiAudioCapture::AnchorOrSteerPendingStart(
    std::chrono::steady_clock::time_point implied_start, bool has_valid_qpc, bool discontinuity) {
  if (!pending_has_start_ || discontinuity) {
    pending_start_ts_ = implied_start;
    pending_has_start_ = true;
    return;
  }
  if (!has_valid_qpc) {
    return;
  }
  const int64_t err_us =
      std::chrono::duration_cast<std::chrono::microseconds>(implied_start - pending_start_ts_)
          .count();
  if (std::llabs(err_us) > 20000) {
    pending_start_ts_ = implied_start;
  } else {
    const int64_t step_us = std::llround(0.03 * static_cast<double>(err_us));
    pending_start_ts_ += std::chrono::microseconds(step_us);
  }
}

void WasapiAudioCapture::EmitSilenceFrames(int samples,
                                           std::chrono::steady_clock::time_point buffer_ts,
                                           bool has_valid_qpc, bool discontinuity) {
  if (samples <= 0) return;
  const size_t queued_frames_before = pending_.size() / static_cast<size_t>(output_channels_);
  const int64_t queued_us = (static_cast<int64_t>(queued_frames_before) * 1000000LL) / output_rate_;
  const auto implied_start = buffer_ts - std::chrono::microseconds(queued_us);
  AnchorOrSteerPendingStart(implied_start, has_valid_qpc, discontinuity);
  pending_.insert(pending_.end(), static_cast<size_t>(samples) * output_channels_, 0);
  FlushPending();
}

void WasapiAudioCapture::FlushPending() {
  const size_t frame_samples = static_cast<size_t>(FrameSamples());  // 10 ms
  const size_t frame_values = frame_samples * output_channels_;
  // A frame's duration must equal its sample count over the output rate; do
  // not integer-divide the rate first (1000000 / 48000 * 480 truncates to
  // 9600 us, making the timeline 4% slow whenever the pending queue is not
  // re-anchored by fresh capture stamps).
  const auto frame_duration = FrameDuration();
  while (pending_.size() >= frame_values) {
    CapturedAudioFrame frame;
    frame.sample_rate = output_rate_;
    frame.channels = output_channels_;
    frame.samples_per_channel = static_cast<int>(frame_samples);
    if (!pending_has_start_) {
      pending_start_ts_ = std::chrono::steady_clock::now();
      pending_has_start_ = true;
    }
    auto emit_ts = pending_start_ts_;
    if (has_emitted_ts_) {
      const auto prev_us = std::chrono::duration_cast<std::chrono::microseconds>(
          last_emitted_ts_.time_since_epoch());
      const auto cur_us =
          std::chrono::duration_cast<std::chrono::microseconds>(emit_ts.time_since_epoch());
      if (cur_us <= prev_us) {
        emit_ts = std::chrono::steady_clock::time_point(prev_us + std::chrono::microseconds(1));
      }
    }
    frame.timestamp = emit_ts;
    last_emitted_ts_ = emit_ts;
    has_emitted_ts_ = true;
    // Advance the timeline by exactly one frame so audio RTP timestamps track
    // the capture clock sample-for-sample (avoids per-frame jitter of ~10ms
    // that would otherwise show up as A/V sync wobble).
    pending_start_ts_ += frame_duration;
    frame.pcm_data.resize(frame_values * sizeof(int16_t));
    std::memcpy(frame.pcm_data.data(), pending_.data(), frame_values * sizeof(int16_t));
    pending_.erase(pending_.begin(), pending_.begin() + frame_values);
    frames_window_++;

    AudioCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cb = callback_;
    }
    if (cb) cb(frame);
  }
  if (pending_.empty()) {
    pending_has_start_ = false;
  }
}

void WasapiAudioCapture::TrackLevel(float peak_s16, double buffer_age_ms) {
  peak_window_ = std::max(peak_window_, peak_s16);
  age_sum_ms_ += buffer_age_ms;
  age_samples_++;
  LogLevelWindow(std::chrono::steady_clock::now());
}

void WasapiAudioCapture::LogLevelWindow(std::chrono::steady_clock::time_point now) {
  if (last_level_log_.time_since_epoch().count() == 0) {
    last_level_log_ = now;
    return;
  }
  if (now - last_level_log_ < std::chrono::seconds(5)) {
    return;
  }
  const double elapsed_s = std::max(
      0.001,
      std::chrono::duration_cast<std::chrono::duration<double>>(now - last_level_log_).count());
  LOG_DEBUG << "WASAPI loopback audio peak (last 5s, s16 scale): " << static_cast<int>(peak_window_)
            << ", buffer age avg: " << (age_sum_ms_ / std::max(1, age_samples_)) << " ms"
            << ", frames/s: " << (frames_window_ / elapsed_s)
            << ", capture buffers/s: " << (buffers_window_ / elapsed_s)
            << ", pending: " << pending_.size() << " values";
  peak_window_ = 0.0f;
  age_sum_ms_ = 0.0;
  age_samples_ = 0;
  frames_window_ = 0;
  buffers_window_ = 0;
  last_level_log_ = now;
}

float WasapiAudioCapture::ReadSample(const BYTE* data, size_t index) const {
  switch (src_format_) {
    case SrcFormat::kFloat32: return reinterpret_cast<const float*>(data)[index];
    case SrcFormat::kInt16: return reinterpret_cast<const int16_t*>(data)[index] / 32768.0f;
    case SrcFormat::kInt24: {
      const BYTE* b = data + index * 3;
      const int32_t v = static_cast<int32_t>((static_cast<uint32_t>(b[0]) << 8) |
                                             (static_cast<uint32_t>(b[1]) << 16) |
                                             (static_cast<uint32_t>(b[2]) << 24)) >>
                        8;
      return static_cast<float>(v) / 8388608.0f;
    }
    case SrcFormat::kInt32:
      return static_cast<float>(reinterpret_cast<const int32_t*>(data)[index] / 2147483648.0);
  }
  return 0.0f;
}

void WasapiAudioCapture::ConvertAndEmit(const BYTE* data, UINT32 frames, bool silent,
                                        std::chrono::steady_clock::time_point buffer_ts,
                                        std::chrono::steady_clock::time_point raw_buffer_ts,
                                        bool has_valid_qpc, bool discontinuity) {
  if (frames == 0) return;
  buffers_window_++;
  const auto now = std::chrono::steady_clock::now();
  const int64_t raw_age_us =
      std::chrono::duration_cast<std::chrono::microseconds>(now - raw_buffer_ts).count();
  if (has_valid_qpc) {
    const double clamped_age = static_cast<double>(std::clamp<int64_t>(raw_age_us, -50000, 300000));
    if (!have_buffer_age_ema_) {
      raw_buffer_age_us_ema_ = clamped_age;
      have_buffer_age_ema_ = true;
    } else {
      raw_buffer_age_us_ema_ = 0.9 * raw_buffer_age_us_ema_ + 0.1 * clamped_age;
    }
  }
  const double buffer_age_ms = static_cast<double>(raw_age_us) / 1000.0;
  if (discontinuity) {
    carry_ = ResamplerCarry{};
    silent_acc_ = 0;
  }
  if (silent) {
    // Produce the equivalent output-frame count of silence. Report the level
    // too: an endpoint whose sessions are all playing silence (muted app,
    // paused player) keeps delivering packets the loop never sees as data, and
    // that is exactly the case this diagnostic exists for — otherwise the
    // window is never logged and "no audio on the TV" cannot be told from "no
    // audio at the source".
    TrackLevel(0.0f, buffer_age_ms);
    carry_ = ResamplerCarry{};
    silent_acc_ += static_cast<int64_t>(frames) * output_rate_;
    const int out_frames = static_cast<int>(silent_acc_ / src_rate_);
    silent_acc_ %= src_rate_;
    EmitSilenceFrames(out_frames, buffer_ts, has_valid_qpc, discontinuity);
    return;
  }
  if (!data) return;
  silent_acc_ = 0;

  const bool using_resampler =
      !(src_rate_ == output_rate_ && src_channels_ == output_channels_ && output_channels_ == 2 &&
        (src_format_ == SrcFormat::kInt16 || src_format_ == SrcFormat::kFloat32));
  const size_t queued_frames_before = pending_.size() / static_cast<size_t>(output_channels_);
  const int64_t carry_offset_us =
      (using_resampler && carry_.have_tail)
          ? std::llround(carry_.pos * 1000000.0 / static_cast<double>(src_rate_))
          : 0;
  const int64_t queued_us = (static_cast<int64_t>(queued_frames_before) * 1000000LL) / output_rate_;
  const auto implied_start = buffer_ts + std::chrono::microseconds(carry_offset_us - queued_us);
  AnchorOrSteerPendingStart(implied_start, has_valid_qpc, discontinuity);

  // Fold one source frame down to stereo. Mono is duplicated; 5.0/5.1/7.1 use
  // the usual ITU-style fold-down (centre and surrounds at -3 dB, LFE dropped)
  // with headroom so a loud film mix does not clip. Channel order is the
  // standard WAVEFORMATEXTENSIBLE one: FL FR FC LFE BL BR SL SR.
  auto lr_at = [&](UINT32 frame, float& l, float& r) {
    const size_t base = static_cast<size_t>(frame) * src_channels_;
    auto s = [&](int ch) { return ReadSample(data, base + static_cast<size_t>(ch)); };
    constexpr float kMinus3dB = 0.7071f;
    constexpr float kHeadroom = 0.75f;
    switch (src_channels_) {
      case 1: l = r = s(0); return;
      case 2:
        l = s(0);
        r = s(1);
        return;
      case 4:  // quad: FL FR BL BR
        l = (s(0) + kMinus3dB * s(2)) * kHeadroom;
        r = (s(1) + kMinus3dB * s(3)) * kHeadroom;
        return;
      default:
        l = s(0);
        r = s(1);
        if (src_channels_ >= 3) {
          const float c = kMinus3dB * s(2);
          l += c;
          r += c;
        }
        if (src_channels_ == 5) {
          // 5.0 has no LFE: FL FR FC BL BR.
          l += kMinus3dB * s(3);
          r += kMinus3dB * s(4);
        } else if (src_channels_ >= 6) {
          l += kMinus3dB * s(4);
          r += kMinus3dB * s(5);
        }
        if (src_channels_ >= 8) {
          l += kMinus3dB * s(6);
          r += kMinus3dB * s(7);
        }
        l *= kHeadroom;
        r *= kHeadroom;
        return;
    }
  };

  if (src_rate_ == output_rate_ && src_channels_ == output_channels_ && output_channels_ == 2 &&
      (src_format_ == SrcFormat::kInt16 || src_format_ == SrcFormat::kFloat32)) {
    if (src_format_ == SrcFormat::kInt16) {
      // Fast path: device already mixes 48k s16 stereo.
      const int16_t* s16 = reinterpret_cast<const int16_t*>(data);
      const size_t count = static_cast<size_t>(frames) * 2;
      float peak = 0.0f;
      for (size_t i = 0; i < count; ++i) {
        peak = std::max(peak, std::abs(static_cast<float>(s16[i])));
      }
      pending_.insert(pending_.end(), s16, s16 + count);
      carry_ = ResamplerCarry{};
      TrackLevel(peak, buffer_age_ms);
      FlushPending();
      return;
    }
    // Fast path: float32 stereo at the output rate — just clamp and convert.
    const float* f32 = reinterpret_cast<const float*>(data);
    const size_t count = static_cast<size_t>(frames) * 2;
    float peak = 0.0f;
    for (size_t i = 0; i < count; ++i) {
      const float v = std::max(-1.0f, std::min(1.0f, f32[i]));
      peak = std::max(peak, std::abs(v));
      pending_.push_back(static_cast<int16_t>(v * 32767.0f));
    }
    carry_ = ResamplerCarry{};
    TrackLevel(peak * 32767.0f, buffer_age_ms);
    FlushPending();
    return;
  }

  // Linear-interpolation resampler from src_rate_ to output_rate_. The phase
  // walk lives in ResamplePacket so its rate arithmetic is testable without a
  // live endpoint; it carries the fractional read position across packets
  // rather than discarding it at the boundary.
  const size_t before = pending_.size();
  ResamplePacket(src_rate_, output_rate_, static_cast<int>(frames), carry_, lr_at, pending_);
  float peak = 0.0f;
  for (size_t i = before; i < pending_.size(); ++i) {
    peak = std::max(peak, std::abs(static_cast<float>(pending_[i])));
  }
  TrackLevel(peak, buffer_age_ms);
  FlushPending();
}

void WasapiAudioCapture::ReleaseStreamOnThread() {
  if (audio_client_) {
    audio_client_->Stop();
  }
  capture_client_.Reset();
  audio_client_.Reset();
  if (capture_event_) {
    CloseHandle(capture_event_);
    capture_event_ = nullptr;
  }
  pending_.clear();
  pending_start_ts_ = {};
  pending_has_start_ = false;
  carry_ = ResamplerCarry{};
  silent_acc_ = 0;
  stream_latency_us_ = 0;
  observed_period_us_ = 10000;
  raw_buffer_age_us_ema_ = 0.0;
  have_buffer_age_ema_ = false;
}

void WasapiAudioCapture::CleanupOnThread() {
  ReleaseStreamOnThread();
  if (enumerator_) {
    if (notifier_) enumerator_->UnregisterEndpointNotificationCallback(notifier_.Get());
    notifier_.Reset();
    enumerator_.Reset();
  }
  last_emitted_ts_ = {};
  has_emitted_ts_ = false;
  last_packet_wall_ts_ = {};
  peak_window_ = 0.0f;
  age_sum_ms_ = 0.0;
  age_samples_ = 0;
  frames_window_ = 0;
  buffers_window_ = 0;
  last_level_log_ = {};
  last_discontinuity_log_ = {};
}

bool WasapiAudioCapture::RestartOnThread() {
  // A new endpoint can take a moment to appear (USB DAC, Bluetooth), so retry
  // for a few seconds before giving up.
  for (int attempt = 0; attempt < 20 && running_; ++attempt) {
    ReleaseStreamOnThread();
    if (InitOnThread()) {
      const HRESULT hr = audio_client_->Start();
      if (SUCCEEDED(hr)) {
        carry_ = ResamplerCarry{};
        last_packet_wall_ts_ = std::chrono::steady_clock::now();
        LOG_INFO << "WASAPI: capture moved to the new default playback device";
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return false;
}
#endif

void WasapiAudioCapture::CaptureThreadMain() {
#if defined(_WIN32)
  // The worker thread owns COM for the capture client; initializing COM on the
  // caller thread (as before) left capture_client_ calls on an uninitialized
  // apartment.
  HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool com_held = SUCCEEDED(hr);
  struct TimerPeriodGuard {
    bool active = false;
    TimerPeriodGuard() : active(timeBeginPeriod(1) == TIMERR_NOERROR) {}
    ~TimerPeriodGuard() {
      if (active) timeEndPeriod(1);
    }
  } timer_period_guard;

  init_ok_ = InitOnThread();
  // A failed setup publishes right away so Start() doesn't wait out its cap;
  // a successful one is published below, only once Start()'s outcome is
  // known, so the caller never reports success for a stream that never ran.
  if (!init_ok_) init_done_ = true;

  if (init_ok_) {
    // Start() can still fail after GetService succeeded: the endpoint may be
    // invalidated in between (unplugged, switched, reconfigured). Ignoring the
    // HRESULT would leave the loop below waiting on an event that never fires
    // while the idle path keeps emitting silence — a dead stream that looks
    // healthy and never recovers. Leave the loop instead, so CleanupOnThread()
    // runs and the caller sees capture stopped.
    hr = audio_client_->Start();
    const bool started = SUCCEEDED(hr);
    if (!started) {
      LOG_ERROR << "WASAPI: IAudioClient::Start failed: hr=0x" << std::hex << hr
                << (hr == AUDCLNT_E_DEVICE_INVALIDATED ? " (AUDCLNT_E_DEVICE_INVALIDATED)" : "")
                << std::dec;
      // No retry: Start() cannot revive an invalidated client — recovery needs
      // a fresh Activate()/Initialize() against the current endpoint.
      init_ok_ = false;
    } else {
      last_packet_wall_ts_ = std::chrono::steady_clock::now();
    }
    init_done_ = true;

    while (started && running_) {
      if (device_changed_.exchange(false)) {
        LOG_INFO << "WASAPI: default playback device changed";
        if (!RestartOnThread()) {
          LOG_ERROR << "WASAPI: could not reopen loopback capture after a device change";
          break;
        }
      }
      HANDLE wait_handles[2] = {stop_event_, capture_event_};
      DWORD wait = WaitForMultipleObjects(2, wait_handles, FALSE, kIdleWakeMs);
      if (wait == WAIT_OBJECT_0) break;  // stop_event_ signaled
      if (wait == WAIT_TIMEOUT) {
        // Endpoint idle: wait for max(2 * observed_period_us_, 45 ms) since the
        // last real packet before synthesizing silence so 10.16 / 10.67 / 20 ms
        // WASAPI endpoints never race the 10 ms wake timeout.
        const auto now = std::chrono::steady_clock::now();
        const int64_t idle_grace_us = std::max<int64_t>(2 * observed_period_us_, 45000LL);
        const int64_t since_packet_us =
            std::chrono::duration_cast<std::chrono::microseconds>(now - last_packet_wall_ts_)
                .count();
        if (since_packet_us < idle_grace_us) {
          LogLevelWindow(now);
          continue;
        }

        const int64_t age_us = have_buffer_age_ema_ ? std::llround(raw_buffer_age_us_ema_) : 0;
        auto raw_idle_target = now - std::chrono::microseconds(age_us);
        if (raw_idle_target > now) {
          raw_idle_target = now;
        }
        auto idle_target = raw_idle_target;
        if (compensate_host_sink_latency_.load(std::memory_order_relaxed) &&
            stream_latency_us_ > 0) {
          idle_target += std::chrono::microseconds(stream_latency_us_);
        }
        const int offset_ms = audio_sync_offset_ms_.load(std::memory_order_relaxed);
        if (offset_ms != 0) {
          idle_target += std::chrono::milliseconds(offset_ms);
        }

        const int frame_samples = FrameSamples();
        const auto frame_duration = FrameDuration();
        if (!pending_has_start_) {
          if (has_emitted_ts_) {
            pending_start_ts_ =
                std::max(last_emitted_ts_ + frame_duration, idle_target - 4 * frame_duration);
          } else {
            pending_start_ts_ = idle_target;
          }
          pending_has_start_ = true;
        } else if (idle_target - pending_start_ts_ > 5 * frame_duration) {
          pending_start_ts_ = idle_target - 4 * frame_duration;
        }

        int64_t frames = 0;
        if (idle_target >= pending_start_ts_) {
          frames = std::min<int64_t>(
              5,
              std::chrono::duration_cast<std::chrono::microseconds>(idle_target - pending_start_ts_)
                          .count() /
                      frame_duration.count() +
                  1);
        }
        if (frames > 0) {
          pending_.insert(pending_.end(),
                          static_cast<size_t>(frames) * static_cast<size_t>(frame_samples) *
                              static_cast<size_t>(output_channels_),
                          0);
          FlushPending();
        }
        LogLevelWindow(now);
        continue;
      }
      if (wait != WAIT_OBJECT_0 + 1) break;

      UINT32 packet_length = 0;
      {
        const HRESULT size_hr = capture_client_->GetNextPacketSize(&packet_length);
        if (size_hr == AUDCLNT_E_DEVICE_INVALIDATED) {
          device_changed_ = true;  // the endpoint went away; re-open on the next turn
          continue;
        }
        if (FAILED(size_hr)) break;
      }
      while (packet_length > 0) {
        BYTE* data = nullptr;
        UINT32 num_frames = 0;
        DWORD flags = 0;
        UINT64 qpc_position = 0;
        // pu64QPCPosition is the 100-ns QPC time at which the first sample in
        // the buffer was rendered. Using it (instead of "now") makes the audio
        // RTP timestamp reflect the source timeline, matching the video
        // frame's DXGI LastPresentTime.
        hr = capture_client_->GetBuffer(&data, &num_frames, &flags, nullptr, &qpc_position);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
          device_changed_ = true;
          break;
        }
        if (FAILED(hr)) {
          // Breaking the inner loop alone left the outer wait running against a
          // client that will not deliver packets again, so the idle path filled
          // the stream with silence forever while IsCapturing() stayed true.
          // Escalate to a re-open; if that fails too, the capture loop exits and
          // the session sees capture stopped instead of endless silent audio.
          LOG_WARN << "WASAPI: GetBuffer failed: hr=0x" << std::hex << hr << std::dec
                   << "; re-opening loopback capture";
          device_changed_ = true;
          break;
        }
        const auto packet_now = std::chrono::steady_clock::now();
        last_packet_wall_ts_ = packet_now;
        // TIMESTAMP_ERROR means qpc_position cannot be trusted (glitch or
        // resync); projecting the RTP timeline from it would be wrong, so fall
        // back to "now" like the cursor-only video path does.
        const bool ts_bad = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0;
        const bool has_valid_qpc = (qpc_position != 0 && !ts_bad);
        const auto raw_buffer_ts = has_valid_qpc ? Qpc100nsToSteadyClock(qpc_position) : packet_now;
        auto buffer_ts = raw_buffer_ts;
        if (compensate_host_sink_latency_.load(std::memory_order_relaxed) &&
            stream_latency_us_ > 0) {
          buffer_ts += std::chrono::microseconds(stream_latency_us_);
        }
        const int offset_ms = audio_sync_offset_ms_.load(std::memory_order_relaxed);
        if (offset_ms != 0) {
          buffer_ts += std::chrono::milliseconds(offset_ms);
        }
        const bool discontinuity = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
        if (discontinuity) {
          if (last_discontinuity_log_.time_since_epoch().count() == 0 ||
              packet_now - last_discontinuity_log_ >= std::chrono::seconds(5)) {
            LOG_WARN << "WASAPI: loopback data discontinuity — re-anchoring audio timeline";
            last_discontinuity_log_ = packet_now;
          }
        }
        ConvertAndEmit(data,
                       num_frames,
                       (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0,
                       buffer_ts,
                       raw_buffer_ts,
                       has_valid_qpc,
                       discontinuity);
        capture_client_->ReleaseBuffer(num_frames);
        const HRESULT next_hr = capture_client_->GetNextPacketSize(&packet_length);
        if (next_hr == AUDCLNT_E_DEVICE_INVALIDATED) {
          device_changed_ = true;
          break;
        }
        if (FAILED(next_hr)) {
          LOG_WARN << "WASAPI: GetNextPacketSize failed: hr=0x" << std::hex << next_hr << std::dec
                   << "; re-opening loopback capture";
          device_changed_ = true;
          break;
        }
      }
    }
  }

  CleanupOnThread();
  running_ = false;
  if (com_held) CoUninitialize();
#else
  running_ = false;
#endif
}

}  // namespace castcore
