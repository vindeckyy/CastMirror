#include "castcore/video_encoder.h"
#include "castcore/logger.h"
#include "castcore/config.h"
#if defined(_WIN32)
#include "castcore/video_encoder_mf.h"
#endif
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/hwcontext.h>
#if !defined(_WIN32)
#include <libavutil/hwcontext_drm.h>
#endif
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}
#if !defined(_WIN32)
#if defined(__has_include)
#if __has_include(<libdrm/drm_fourcc.h>)
#include <libdrm/drm_fourcc.h>
#elif __has_include(<drm/drm_fourcc.h>)
#include <drm/drm_fourcc.h>
#elif __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#endif
#endif

#ifndef DRM_FORMAT_NV12
#define DRM_FORMAT_NV12 0x3231564e
#endif
#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif
#include <unistd.h>
#include <sys/mman.h>
#include <dirent.h>
#endif

namespace castcore {

namespace {
bool SoftwareEncodeForced() {
  const char* env = std::getenv("CASTMIRROR_FORCE_SOFTWARE_ENCODE");
  if (env != nullptr && env[0] != '\0') {
    return std::strcmp(env, "0") != 0;
  }
  return ConfigStore::Instance().Get().force_software_encode;
}

// NVENC is tried before VAAPI when it opens. This env keeps the old AMD/Intel
// preference for machines where the dGPU is slower or must stay asleep.
bool PreferVaapi() {
  const char* env = std::getenv("CASTMIRROR_PREFER_VAAPI");
  return env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

#if !defined(_WIN32)
// Hybrid-graphics machines expose several render nodes, and libva's autodetect
// may pick a decode-only node. A common case is an NVIDIA dGPU (which only has
// VLD entrypoints) sitting alongside an AMD or Intel iGPU that can encode.
// Probing that node can succeed at device creation and only fail when the
// encoder is opened, so the caller must try every candidate through a full
// encoder initialisation. An empty string means "let libva autodetect".
std::vector<std::string> VaapiDeviceCandidates() {
  std::vector<std::string> candidates;
  // Explicit override wins over everything else.
  const char* forced = std::getenv("CASTMIRROR_VAAPI_DEVICE");
  if (forced != nullptr && forced[0] != '\0') {
    candidates.emplace_back(forced);
    return candidates;
  }
  // Autodetect first, to preserve the single-GPU path, then every render node.
  candidates.emplace_back();
  if (DIR* dir = opendir("/dev/dri")) {
    std::vector<std::string> nodes;
    while (struct dirent* entry = readdir(dir)) {
      if (std::strncmp(entry->d_name, "renderD", 7) == 0) {
        nodes.emplace_back(std::string("/dev/dri/") + entry->d_name);
      }
    }
    closedir(dir);
    // readdir order is arbitrary.
    std::sort(nodes.begin(), nodes.end());
    for (std::string& node : nodes) {
      candidates.push_back(std::move(node));
    }
  }
  return candidates;
}
#endif
}  // namespace

class FFmpegVideoEncoder : public IVideoEncoder {
 public:
  FFmpegVideoEncoder() = default;

  ~FFmpegVideoEncoder() override { Cleanup(); }

  bool Initialize(const VideoEncoderConfig& config) override {
    Cleanup();
    // Fresh session: restart the Cast frame id space and RTP clock.
    next_frame_id_ = 0;
    rtp_clock_origin_ = {};
    rtp_clock_origin_set_ = false;
    return InitEncoder(config, /*allow_vaapi=*/!SoftwareEncodeForced());
  }

  bool Reconfigure(const VideoEncoderConfig& config) override {
    // Adaptive ladder size/fps change: frame ids and the RTP clock origin
    // must survive the reopen or the receiver waits on a hole forever.
    const uint32_t saved_frame_id = next_frame_id_;
    const std::chrono::steady_clock::time_point saved_origin = rtp_clock_origin_;
    const bool saved_origin_set = rtp_clock_origin_set_;

    Cleanup();
    bool ok = InitEncoder(config, /*allow_vaapi=*/!SoftwareEncodeForced());
    if (!ok) {
      LOG_WARN << "Encoder reconfigure failed with primary backend; retrying software";
      ok = InitEncoder(config, /*allow_vaapi=*/false);
    }
    if (!ok) {
      return false;
    }
    next_frame_id_ = saved_frame_id;
    rtp_clock_origin_ = saved_origin;
    rtp_clock_origin_set_ = saved_origin_set;
    if (saved_frame_id > 0) {
      force_keyframe_ = true;
    }
    return true;
  }

  bool Encode(const CapturedVideoFrame& frame, EncodedFrame& out_encoded_frame) override {
    if (!codec_ctx_) return false;

    // RTP timestamps must follow capture time, not assumed fps. Encoding
    // 1080p60 can take longer than 16ms; fake 60fps stamps make the TV
    // drain its 200ms buffer and freeze on a still frame.
    if (!rtp_clock_origin_set_) {
      rtp_clock_origin_ = frame.timestamp;
      rtp_clock_origin_set_ = true;
    }
    const auto effective_ts = std::max(frame.timestamp, rtp_clock_origin_);
    const int64_t elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(effective_ts - rtp_clock_origin_)
            .count();
    const int64_t raw_90k = (elapsed_us * 90) / 1000;
    const uint32_t rtp_ts = static_cast<uint32_t>(raw_90k);
    // Strictly monotonic in 90 kHz VBV/RC units so encoder rate control stays accurate:
    const int64_t pts_key = std::max<int64_t>({int64_t{1}, raw_90k, last_submitted_pts_ + 1});

    const bool want_key = force_keyframe_.exchange(false) || next_frame_id_ == 0;

#if !defined(_WIN32)
    if (use_vaapi_) {
      if (!sw_frame_ || !hw_frame_) {
        LOG_ERROR << "VAAPI Encode missing frames";
        if (want_key) force_keyframe_ = true;
        return false;
      }
      // Phase 1.2: DMA-BUF zero-copy path – when PipeWire negotiated DMA-BUF+NV12
      // import the wl_buffer fd directly into AV_HWDEVICE_TYPE_VAAPI hw_frames_ctx_
      // and avoid the BGRA shadow copy. This keeps 0 extra GPU copies (no
      // GpuProcessor BGRx->NV12 + av_hwframe_transfer_data). SW fallback remains
      // via the regular BGRA path below, and cursor plane is handled separately.
      if (!dmabuf_import_failed_ && frame.is_dmabuf && frame.dmabuf_fd >= 0 && frame.width > 0 &&
          frame.height > 0 && frame.dmabuf_stride > 0) {
        bool dmabuf_mapped = false;
        int dmabuf_map_err = AVERROR_UNKNOWN;
        AVFrame* drm_frame = nullptr;
        AVBufferRef* drm_desc_ref = nullptr;
        do {
          drm_frame = av_frame_alloc();
          if (!drm_frame) break;
          drm_frame->width = frame.width;
          drm_frame->height = frame.height;
          drm_frame->format = AV_PIX_FMT_DRM_PRIME;
          auto* desc = static_cast<AVDRMFrameDescriptor*>(av_mallocz(sizeof(AVDRMFrameDescriptor)));
          if (!desc) {
            av_frame_free(&drm_frame);
            break;
          }
          // Single DMA-BUF object – NV12 is 2 planes in 1 object for most
          // PipeWire/GBM allocators. Stride comes from PipeWire chunk stride.
          desc->nb_objects = 1;
          desc->objects[0].fd = dup(frame.dmabuf_fd);
          if (desc->objects[0].fd < 0) {
            av_free(desc);
            av_frame_free(&drm_frame);
            break;
          }
          desc->objects[0].size = static_cast<size_t>(frame.dmabuf_stride) * frame.height * 3 / 2;
          desc->objects[0].format_modifier =
              frame.dmabuf_modifier ? frame.dmabuf_modifier : DRM_FORMAT_MOD_INVALID;
          desc->nb_layers = 1;
          desc->layers[0].format = frame.dmabuf_format ? frame.dmabuf_format : DRM_FORMAT_NV12;
          desc->layers[0].nb_planes = 2;
          // Y plane
          desc->layers[0].planes[0].object_index = 0;
          desc->layers[0].planes[0].offset = frame.dmabuf_offset_y;
          desc->layers[0].planes[0].pitch = frame.dmabuf_stride;
          // UV plane (NV12 interleaved, offset after Y)
          desc->layers[0].planes[1].object_index = 0;
          desc->layers[0].planes[1].offset =
              frame.dmabuf_offset_uv ? frame.dmabuf_offset_uv
                                     : static_cast<ptrdiff_t>(frame.dmabuf_stride * frame.height);
          desc->layers[0].planes[1].pitch = frame.dmabuf_stride;

          drm_desc_ref = av_buffer_create(
              reinterpret_cast<uint8_t*>(desc),
              sizeof(*desc),
              [](void* opaque, uint8_t* data) {
                (void)opaque;
                auto* d = reinterpret_cast<AVDRMFrameDescriptor*>(data);
                if (d) {
                  if (d->nb_objects > 0 && d->objects[0].fd >= 0) {
                    close(d->objects[0].fd);
                  }
                  av_free(d);
                }
              },
              nullptr,
              0);
          if (!drm_desc_ref) {
            close(desc->objects[0].fd);
            av_free(desc);
            av_frame_free(&drm_frame);
            break;
          }
          drm_frame->buf[0] = drm_desc_ref;
          drm_frame->data[0] = reinterpret_cast<uint8_t*>(desc);

          av_frame_unref(hw_frame_);
          // av_frame_unref() resets format to AV_PIX_FMT_NONE, and av_hwframe_map()
          // only dispatches to the VAAPI map_to() callback when the destination
          // format matches the frames context. Leaving it unset made every map
          // return AVERROR(ENOSYS), so this whole branch could never succeed.
          hw_frame_->format = AV_PIX_FMT_VAAPI;
          hw_frame_->width = codec_ctx_->width;
          hw_frame_->height = codec_ctx_->height;
          hw_frame_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
          // Zero-copy map DRM PRIME -> VAAPI (hw_frames_ctx_ is AV_HWDEVICE_TYPE_VAAPI)
          // 0 extra GPU copies when the driver can map directly.
          int map_ret = av_hwframe_map(hw_frame_, drm_frame, AV_HWFRAME_MAP_READ);
          av_frame_free(&drm_frame);
          if (map_ret < 0) {
            dmabuf_map_err = map_ret;
            av_frame_unref(hw_frame_);
            break;
          }
          dmabuf_mapped = true;
          // Cursor plane: if frame has cursor, overlay on the mapped hw frame
          // via software is not possible (0 copy). For now keep cursor plane
          // handling in the PipeWire capturer (it composites on CPU fallback or
          // leaves cursor as separate plane – the VAAPI frame's cursor is handled
          // by the compositor's separate cursor plane, not burnt in).
        } while (false);
        if (dmabuf_mapped) {
          return SubmitAndDrain(hw_frame_,
                                /*unref_frame_after=*/true,
                                pts_key,
                                effective_ts,
                                rtp_ts,
                                want_key,
                                "VAAPI DMA-BUF",
                                out_encoded_frame);
        }
        // The import is not going to work for this context (driver cannot map
        // DRM PRIME, or the descriptor was rejected). Say so once and stop
        // retrying: a per-frame retry used to turn this into a silent 100%
        // frame drop for the whole session.
        if (!dmabuf_import_failed_) {
          dmabuf_import_failed_ = true;
          char err_buf[256];
          av_strerror(dmabuf_map_err, err_buf, sizeof(err_buf));
          if (frame.data.empty()) {
            LOG_ERROR << "VAAPI cannot import the captured DMA-BUF (" << err_buf
                      << ") and the frame carries no CPU copy, so nothing can be encoded "
                         "on this path; disabling the zero-copy import for this session";
          } else {
            LOG_WARN << "VAAPI cannot import the captured DMA-BUF (" << err_buf
                     << "); using the capturer's CPU copy for the rest of the session";
          }
        }
        // SW fallback: dmabuf import failed, try to use BGRA path if data available
        // If frame.data is empty we cannot encode – treat as dropped frame but
        // keep capture pipeline alive.
        if (frame.data.empty()) {
          // Nothing to encode, and no log line per frame: the import failure
          // was already reported above. Keep the keyframe request so the first
          // frame that does arrive starts a fresh dependency chain.
          force_keyframe_ = true;
          return false;
        }
        return EncodeVaapiCpuFrame(
            frame, pts_key, effective_ts, rtp_ts, want_key, "VAAPI fallback", out_encoded_frame);
      }
      return EncodeVaapiCpuFrame(
          frame, pts_key, effective_ts, rtp_ts, want_key, "VAAPI", out_encoded_frame);
    }
#endif

    if (!av_frame_ || av_frame_make_writable(av_frame_) < 0) {
      if (want_key) force_keyframe_ = true;
      return false;
    }
    if (!gpu_processor_.ConvertBgraToYuv420p(frame,
                                             av_frame_->data[0],
                                             av_frame_->linesize[0],
                                             av_frame_->data[1],
                                             av_frame_->linesize[1],
                                             av_frame_->data[2],
                                             av_frame_->linesize[2])) {
      if (want_key) force_keyframe_ = true;
      return false;
    }
    return SubmitAndDrain(av_frame_,
                          /*unref_frame_after=*/false,
                          pts_key,
                          effective_ts,
                          rtp_ts,
                          want_key,
                          "FFmpeg",
                          out_encoded_frame);
  }

  void ForceKeyFrame() override { force_keyframe_ = true; }

  void SetBitrate(uint32_t bitrate_kbps) override {
    const bool requires_reopen = use_vaapi_ || encoder_name_.find("openh264") != std::string::npos;
    if (requires_reopen) {
      // vaapi_encode configures VAEncMiscParameterRateControl in
      // ff_vaapi_encode_init() and libopenh264 copies avctx->bit_rate only
      // during svc_encode_init(); neither dynamically re-reads avctx->bit_rate
      // per frame. Reopening preserves frame ids, clock origin, and
      // cached_vaapi_device_.
      if (codec_ctx_ && config_.bitrate_kbps == bitrate_kbps) {
        return;
      }
      VideoEncoderConfig cfg = config_;
      cfg.bitrate_kbps = bitrate_kbps;
      if (!Reconfigure(cfg)) {
        LOG_ERROR << "Encoder could not retarget to " << bitrate_kbps
                  << " kbps; the video pipeline has no usable encoder left";
      }
      return;
    }
    config_.bitrate_kbps = bitrate_kbps;
    if (codec_ctx_) {
      // libx264, libvpx, and h264_nvenc (nvenc_send_frame() calls
      // reconfig_encoder() -> nvEncReconfigureEncoder()) re-read rate-control
      // fields per frame, so a live session retargets in place with 0 ms stall.
      const int fps = std::max(config_.framerate, 1);
      const int64_t bps = static_cast<int64_t>(bitrate_kbps) * 1000;
      codec_ctx_->bit_rate = bps;
      codec_ctx_->rc_max_rate = bps;
      codec_ctx_->rc_buffer_size = static_cast<int>(std::min<int64_t>(bps * 8 / fps, INT_MAX));
      bitrate_retargeted_ = true;
    }
  }

  void SetFramerate(int fps) override {
    if (fps <= 0 || fps == config_.framerate) return;
    config_.framerate = fps;
    if (codec_ctx_) {
      // Same problem as the bitrate: no backend re-reads avctx->framerate per
      // frame, so a field write would leave the live encoder at its startup
      // rate. Go through the reopen path, which preserves frame ids and the
      // RTP clock origin.
      VideoEncoderConfig cfg = config_;
      if (!Reconfigure(cfg)) {
        LOG_ERROR << "Encoder could not retarget to " << fps << " fps";
      }
    }
  }

  void SetClockOrigin(std::chrono::steady_clock::time_point origin) override {
    rtp_clock_origin_ = origin;
    rtp_clock_origin_set_ = true;
  }

  const VideoEncoderConfig& GetConfig() const override { return config_; }

  std::string EncoderName() const override {
    if (!encoder_name_.empty()) return encoder_name_;
    if (use_vaapi_) return "h264_vaapi";
    if (config_.codec == VideoCodec::kVP8) return "libvpx";
    return "libx264";
  }

 private:
  bool InitEncoder(const VideoEncoderConfig& config, bool allow_vaapi) {
    config_ = config;

#if !defined(_WIN32)
    // Prefer the discrete GPU's NVENC when it is usable. On hybrid laptops the
    // AMD/Intel iGPU is the display engine, but its VCN can miss the 1080p60
    // budget that the Turing/Ampere NVENC clears.
    if (config_.codec == VideoCodec::kH264 && allow_vaapi && !PreferVaapi()) {
      if (TryInitNvenc()) {
        return true;
      }
      Cleanup();
      config_ = config;
    }
#endif
    if (config_.codec == VideoCodec::kH264 && allow_vaapi && TryInitVaapi()) {
      return true;
    }
    if (use_vaapi_) {
      // Half-built VAAPI state must not leak into the software path.
      Cleanup();
      config_ = config;
    }
    // Log whenever hardware encoding was allowed, even if TryInitVaapi() bailed
    // out before setting use_vaapi_. Otherwise a failed probe looks identical to
    // a deliberate software session and there is nothing in the log to act on.
    if (allow_vaapi && config_.codec == VideoCodec::kH264) {
      LOG_INFO << "VAAPI H.264 unavailable, using software encoder";
    }
    return InitSoftware();
  }

#if !defined(_WIN32)
  bool TryInitNvenc() {
    // The FFmpeg build can carry h264_nvenc without an NVIDIA GPU or driver.
    // Check the device first so a machine with only an iGPU is not spammed with
    // a CUDA error every session.
    if (access("/dev/nvidia0", R_OK | W_OK) != 0) {
      return false;
    }
    const AVCodec* codec = avcodec_find_encoder_by_name("h264_nvenc");
    if (!codec) {
      return false;
    }
    codec_ctx_ = avcodec_alloc_context3(codec);
    if (!codec_ctx_) return false;

    codec_ctx_->width = config_.width & ~1;
    codec_ctx_->height = config_.height & ~1;
    codec_ctx_->time_base = {1, 90000};
    codec_ctx_->framerate = {config_.framerate, 1};
    codec_ctx_->pix_fmt = AV_PIX_FMT_YUV420P;
    codec_ctx_->colorspace = AVCOL_SPC_BT709;
    codec_ctx_->color_primaries = AVCOL_PRI_BT709;
    codec_ctx_->color_trc = AVCOL_TRC_BT709;
    codec_ctx_->color_range = AVCOL_RANGE_MPEG;
    codec_ctx_->bit_rate = static_cast<int64_t>(config_.bitrate_kbps) * 1000;
    codec_ctx_->rc_max_rate = codec_ctx_->bit_rate;
    const int fps = std::max(config_.framerate, 1);
    codec_ctx_->rc_buffer_size =
        static_cast<int>(std::min<int64_t>(codec_ctx_->bit_rate * 8 / fps, INT_MAX));
    const int recovery_fps = std::max(config_.framerate, 1);
    codec_ctx_->gop_size = config_.gop_size > 0 ? config_.gop_size : recovery_fps * 2;
    codec_ctx_->max_b_frames = 0;
    codec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec_ctx_->slices = config_.slices > 0 ? config_.slices : 4;
    codec_ctx_->profile = AV_PROFILE_H264_HIGH;
    codec_ctx_->level = 42;
    // profile/level live in the config as strings; h264_nvenc takes both as
    // named ints, so this is the only way a non-default value can reach the
    // encoder. The High/4.2 pair above stays as the fallback if either name
    // does not resolve.
    av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
    av_opt_set(codec_ctx_->priv_data, "level", config_.level.c_str(), 0);

    av_opt_set(codec_ctx_->priv_data, "preset", "p4", 0);
    av_opt_set(codec_ctx_->priv_data, "tune", "ll", 0);
    av_opt_set(codec_ctx_->priv_data, "rc", "cbr", 0);
    av_opt_set_int(codec_ctx_->priv_data, "zerolatency", 1, 0);
    av_opt_set_int(codec_ctx_->priv_data, "delay", 0, 0);
    av_opt_set_int(codec_ctx_->priv_data, "rc-lookahead", 0, 0);
    av_opt_set_int(codec_ctx_->priv_data, "bf", 0, 0);
    av_opt_set_int(codec_ctx_->priv_data, "g", codec_ctx_->gop_size, 0);
    av_opt_set_int(codec_ctx_->priv_data, "forced-idr", 1, 0);
    av_opt_set_int(codec_ctx_->priv_data, "slices", codec_ctx_->slices, 0);
    // h264_nvenc spells the rolling refresh with a dash and therefore did not
    // see the intra_refresh the config asked for (h264_vaapi has no equivalent
    // option at all), so every GOP ended in a real IDR.
    av_opt_set_int(codec_ctx_->priv_data, "intra-refresh", config_.intra_refresh ? 1 : 0, 0);

    int ret = avcodec_open2(codec_ctx_, codec, nullptr);
    if (ret < 0) {
      char err[256];
      av_strerror(ret, err, sizeof(err));
      LOG_WARN << "NVENC unavailable: " << err
               << " (check that the loaded nvidia module matches the userspace driver)";
      Cleanup();
      return false;
    }

    av_frame_ = av_frame_alloc();
    if (!av_frame_) {
      Cleanup();
      return false;
    }
    av_frame_->format = codec_ctx_->pix_fmt;
    av_frame_->width = codec_ctx_->width;
    av_frame_->height = codec_ctx_->height;
    if (av_frame_get_buffer(av_frame_, 32) < 0) {
      Cleanup();
      return false;
    }
    av_packet_ = av_packet_alloc();
    if (!av_packet_) {
      Cleanup();
      return false;
    }
    // The encoder is opened at codec_ctx_->width/height (config rounded down to
    // even), so the converter must letterbox into that same size: at an odd
    // config width the old dst no longer fit the AVFrame's linesize and every
    // frame was rejected by the stride check.
    if (!gpu_processor_.Initialize(
            codec_ctx_->width, codec_ctx_->height, codec_ctx_->width, codec_ctx_->height)) {
      Cleanup();
      return false;
    }

    use_vaapi_ = false;
    use_nvenc_ = true;
    encoder_name_ = "h264_nvenc";
    LOG_INFO << "Initialized Video Encoder: h264_nvenc (" << config_.width << "x" << config_.height
             << " @ " << config_.framerate << "fps, " << config_.bitrate_kbps << " kbps, CBR)";
    return true;
  }
#endif

  bool TryInitVaapi() {
#if defined(_WIN32)
    // VAAPI is Linux-only; probing it here would just log a libva load error.
    // Windows hardware encode is handled by MediaFoundationVideoEncoder.
    return false;
#else
    // A device can open successfully yet still have no H.264 encoder (the
    // NVIDIA VAAPI driver is decode-only). Reuse the cached working device
    // across reopens so we don't re-probe decode-only nodes every time; only
    // re-scan all candidates if the cached device fails to open.
    const char* forced = std::getenv("CASTMIRROR_VAAPI_DEVICE");
    const bool has_forced = forced != nullptr && forced[0] != '\0';
    int attempted = 0;
    bool tried_cached = false;
    std::string failed_cached;
    if (!has_forced && have_cached_vaapi_device_) {
      tried_cached = true;
      ++attempted;
      const char* dev = cached_vaapi_device_.empty() ? nullptr : cached_vaapi_device_.c_str();
      if (TryInitVaapiDevice(dev)) {
        if (!cached_vaapi_device_.empty()) {
          LOG_INFO << "VAAPI using render node " << cached_vaapi_device_;
        }
        return true;
      }
      failed_cached = cached_vaapi_device_;
      cached_vaapi_device_.clear();
      have_cached_vaapi_device_ = false;
      Cleanup();
    }
    for (const std::string& device : VaapiDeviceCandidates()) {
      if (tried_cached && device == failed_cached) continue;
      ++attempted;
      if (TryInitVaapiDevice(device.empty() ? nullptr : device.c_str())) {
        if (!has_forced) {
          cached_vaapi_device_ = device;
          have_cached_vaapi_device_ = true;
        }
        if (!device.empty()) {
          LOG_INFO << "VAAPI using render node " << device;
        }
        return true;
      }
      Cleanup();
    }
    LOG_WARN << "VAAPI: no usable encoder among " << attempted
             << " candidate device(s); falling back to software encoder";
    return false;
#endif
  }

#if !defined(_WIN32)
  bool TryInitVaapiDevice(const char* device) {
    if (av_hwdevice_ctx_create(&hw_device_ctx_, AV_HWDEVICE_TYPE_VAAPI, device, nullptr, 0) < 0) {
      hw_device_ctx_ = nullptr;
      return false;
    }
    const AVCodec* codec = nullptr;
    const char* codec_name = nullptr;
    // TryInitVaapi() is only reached for H.264 today (InitEncoder guards on
    // config_.codec), so the HEVC/VP9/VP8 probes below are scaffolding for
    // extending hardware codec support, not live paths — and they must stay:
    // falling through to h264_vaapi for a non-H.264 config would emit a codec
    // the caller did not ask for.
    if (config_.codec == VideoCodec::kHEVC) {
      codec = avcodec_find_encoder_by_name("hevc_vaapi");
      codec_name = "hevc_vaapi";
    } else if (config_.codec == VideoCodec::kVP9) {
      codec = avcodec_find_encoder_by_name("vp9_vaapi");
      codec_name = "vp9_vaapi";
    } else if (config_.codec == VideoCodec::kVP8) {
      codec = avcodec_find_encoder_by_name("vp8_vaapi");
      codec_name = "vp8_vaapi";
    } else {
      codec = avcodec_find_encoder_by_name("h264_vaapi");
      codec_name = "h264_vaapi";
    }
    if (!codec) {
      av_buffer_unref(&hw_device_ctx_);
      return false;
    }

    hw_frames_ctx_ = av_hwframe_ctx_alloc(hw_device_ctx_);
    if (!hw_frames_ctx_) {
      av_buffer_unref(&hw_device_ctx_);
      return false;
    }
    AVHWFramesContext* frames = reinterpret_cast<AVHWFramesContext*>(hw_frames_ctx_->data);
    frames->format = AV_PIX_FMT_VAAPI;
    frames->sw_format = AV_PIX_FMT_NV12;
    // Same even rounding as codec_ctx_ below: VAAPI surfaces that disagree with
    // the codec size reject every av_hwframe_transfer_data.
    frames->width = config_.width & ~1;
    frames->height = config_.height & ~1;
    frames->initial_pool_size = 8 + 4;  // pool: in-flight + reordering margin
    if (av_hwframe_ctx_init(hw_frames_ctx_) < 0) {
      av_buffer_unref(&hw_frames_ctx_);
      av_buffer_unref(&hw_device_ctx_);
      return false;
    }

    codec_ctx_ = avcodec_alloc_context3(codec);
    if (!codec_ctx_) {
      av_buffer_unref(&hw_frames_ctx_);
      av_buffer_unref(&hw_device_ctx_);
      return false;
    }
    // NV12/YUV420p requires even dimensions — enforce as a safety net.
    codec_ctx_->width = config_.width & ~1;
    codec_ctx_->height = config_.height & ~1;
    codec_ctx_->time_base = {1, 90000};  // Cast video timebase: 90kHz
    codec_ctx_->framerate = {config_.framerate, 1};
    codec_ctx_->pix_fmt = AV_PIX_FMT_VAAPI;
    codec_ctx_->colorspace = AVCOL_SPC_BT709;
    codec_ctx_->color_primaries = AVCOL_PRI_BT709;
    codec_ctx_->color_trc = AVCOL_TRC_BT709;
    codec_ctx_->color_range = AVCOL_RANGE_MPEG;
    codec_ctx_->bit_rate = static_cast<int64_t>(config_.bitrate_kbps) * 1000;
    codec_ctx_->rc_max_rate = codec_ctx_->bit_rate;
    int fps = std::max(config_.framerate, 1);
    codec_ctx_->rc_buffer_size =
        static_cast<int>(std::min<int64_t>(codec_ctx_->bit_rate * 8 / fps, INT_MAX));
    // Cap every GOP at two seconds. h264_vaapi has no intra-refresh switch, so
    // on this backend the cap is a real IDR cadence (libx264 and h264_nvenc use
    // it as the rolling-refresh cycle instead). The previous 10000 frame keyint
    // meant a decoder that lost a reference could show a frozen picture for
    // almost three minutes before the next recoverable frame.
    const int recovery_fps = std::max(config_.framerate, 1);
    codec_ctx_->gop_size = config_.gop_size > 0 ? config_.gop_size : recovery_fps * 2;
    codec_ctx_->max_b_frames = 0;  // 0 B-frames required for Cast display mirroring
    codec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec_ctx_->slices = config_.slices > 0 ? config_.slices : 4;
    if (config_.codec == VideoCodec::kHEVC) {
      codec_ctx_->profile = AV_PROFILE_HEVC_MAIN;
    } else if (config_.codec == VideoCodec::kVP9) {
      codec_ctx_->profile = AV_PROFILE_VP9_0;
    } else if (config_.codec == VideoCodec::kH264) {
      codec_ctx_->profile = AV_PROFILE_H264_HIGH;
      // h264_vaapi resolves both names itself ("high", "4.2"); without this the
      // config fields were dead on this backend.
      av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
      av_opt_set(codec_ctx_->priv_data, "level", config_.level.c_str(), 0);
    }
    codec_ctx_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
    av_opt_set_int(codec_ctx_->priv_data, "slices", codec_ctx_->slices, 0);
    // One in-flight frame. Mesa's VCN can leave vaSyncBuffer waiting forever
    // at teardown with async_depth > 1, which wedges the encode thread and then
    // StopMediaPipeline behind it.
    av_opt_set_int(codec_ctx_->priv_data, "async_depth", 1, 0);
    // 7 is the fastest VAAPI quality level (higher is faster). The iGPU needs
    // it to stay inside 16.7 ms at 1080p60; the bitrate cap, not encoder
    // quality, is the streaming quality limit here.
    av_opt_set_int(codec_ctx_->priv_data, "quality", 7, 0);
    av_opt_set_int(codec_ctx_->priv_data, "rc_mode", 2, 0);  // CBR
    // No intra_refresh option exists on h264_vaapi (its table is idr_interval,
    // b_depth, async_depth, low_power, max_frame_size, rc_mode, blbrc, qp,
    // quality, coder, aud, sei, profile, level), so the previous
    // av_opt_set_int(..., "intra_refresh", ...) was a silent no-op and
    // gop_size alone drives the IDR cadence here.
    if (avcodec_open2(codec_ctx_, codec, nullptr) < 0) {
      Cleanup();
      return false;
    }

    sw_frame_ = av_frame_alloc();
    if (!sw_frame_) {
      Cleanup();
      return false;
    }
    sw_frame_->format = AV_PIX_FMT_NV12;
    sw_frame_->width = codec_ctx_->width;
    sw_frame_->height = codec_ctx_->height;
    if (av_frame_get_buffer(sw_frame_, 32) < 0) {
      Cleanup();
      return false;
    }
    hw_frame_ = av_frame_alloc();
    av_packet_ = av_packet_alloc();
    if (!hw_frame_ || !av_packet_) {
      Cleanup();
      return false;
    }

    // The encoder is opened at codec_ctx_->width/height (config rounded down to
    // even), so the converter must letterbox into that same size: at an odd
    // config width the old dst no longer fit the AVFrame's linesize and every
    // frame was rejected by the stride check.
    if (!gpu_processor_.Initialize(
            codec_ctx_->width, codec_ctx_->height, codec_ctx_->width, codec_ctx_->height)) {
      Cleanup();
      return false;
    }

    use_vaapi_ = true;
    encoder_name_ = codec->name ? codec->name : codec_name;
    LOG_INFO << "Initialized Video Encoder: " << codec_name << " (" << config_.width << "x"
             << config_.height << " @ " << config_.framerate << "fps, " << config_.bitrate_kbps
             << " kbps)";
    return true;
  }
#endif

  bool InitSoftware() {
    const AVCodec* codec = nullptr;
    if (config_.codec == VideoCodec::kVP8) {
      codec = avcodec_find_encoder_by_name("libvpx");
      if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_VP8);
    } else if (config_.codec == VideoCodec::kVP9) {
      codec = avcodec_find_encoder_by_name("libvpx-vp9");
      if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_VP9);
    } else if (config_.codec == VideoCodec::kHEVC) {
      LOG_WARN << "HEVC software encode not supported (HW-only via VAAPI to preserve GPL hygiene).";
      return false;
    } else {
      codec = avcodec_find_encoder_by_name("libx264");
      if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    }

    if (!codec) {
      LOG_ERROR << "Failed to find suitable video encoder codec for "
                << VideoCodecToString(config_.codec);
      return false;
    }

    codec_ctx_ = avcodec_alloc_context3(codec);
    if (!codec_ctx_) {
      LOG_ERROR << "Failed to allocate AVCodecContext";
      return false;
    }

    // NV12/YUV420p requires even dimensions — enforce as a safety net.
    codec_ctx_->width = config_.width & ~1;
    codec_ctx_->height = config_.height & ~1;
    codec_ctx_->time_base = {1, 90000};  // Cast video timebase: 90kHz
    codec_ctx_->framerate = {config_.framerate, 1};
    codec_ctx_->pix_fmt = AV_PIX_FMT_YUV420P;
    // Tell the decoder what the converter produced (BT.709, limited range) so the
    // TV does not have to guess.
    codec_ctx_->colorspace = AVCOL_SPC_BT709;
    codec_ctx_->color_primaries = AVCOL_PRI_BT709;
    codec_ctx_->color_trc = AVCOL_TRC_BT709;
    codec_ctx_->color_range = AVCOL_RANGE_MPEG;
    codec_ctx_->bit_rate = static_cast<int64_t>(config_.bitrate_kbps) * 1000;
    codec_ctx_->rc_max_rate = static_cast<int64_t>(config_.bitrate_kbps) * 1000;
    // See the VAAPI path: two seconds is the recovery ceiling, as either a
    // rolling intra-refresh cycle (x264) or a normal IDR interval.
    const int recovery_fps = std::max(config_.framerate, 1);
    codec_ctx_->gop_size = config_.gop_size > 0 ? config_.gop_size : recovery_fps * 2;
    codec_ctx_->max_b_frames = 0;  // 0 B-frames required for Cast display mirroring
    codec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    // Never allow FF_THREAD_FRAME (1 frame of latency per thread) on any
    // software or fallback encoder; restrict to slice-level threading (1..4).
    codec_ctx_->thread_type = FF_THREAD_SLICE;
    codec_ctx_->thread_count =
        std::min(4, std::max(1, static_cast<int>(std::thread::hardware_concurrency())));
    codec_ctx_->slices = config_.slices > 0 ? config_.slices : 4;
    // ~8 frame VBV (~130ms at 60fps): enough for a real I-frame, still low-latency.
    int fps = std::max(config_.framerate, 1);
    codec_ctx_->rc_buffer_size =
        static_cast<int>(std::min<int64_t>(codec_ctx_->bit_rate * 8 / fps, INT_MAX));

    const std::string cname = codec->name ? codec->name : "";
    if (config_.codec == VideoCodec::kH264) {
      if (cname.rfind("libx264", 0) == 0) {
        // ultrafast forces Constrained Baseline (no CABAC / 8x8), which looks
        // like a bitrate starvation problem at 1080p60. superfast keeps High.
        av_opt_set(codec_ctx_->priv_data, "preset", "superfast", 0);
        if (config_.low_latency_tune) {
          av_opt_set(codec_ctx_->priv_data, "tune", "zerolatency", 0);
        }
        av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
        av_opt_set(codec_ctx_->priv_data, "level", config_.level.c_str(), 0);
        av_opt_set(codec_ctx_->priv_data, "repeat-headers", "1", 0);
        av_opt_set(codec_ctx_->priv_data, "intra-refresh", config_.intra_refresh ? "1" : "0", 0);
        av_opt_set(codec_ctx_->priv_data, "forced-idr", "1", 0);
        std::ostringstream x264p;
        x264p << "keyint=" << codec_ctx_->gop_size << ":min-keyint=" << codec_ctx_->gop_size
              << ":scenecut=0:intra-refresh=" << (config_.intra_refresh ? 1 : 0)
              << ":slices=" << codec_ctx_->slices
              << ":bframes=0:rc-lookahead=0:"
                 "sync-lookahead=0:sliced-threads=1:aud=1";
        av_opt_set(codec_ctx_->priv_data, "x264-params", x264p.str().c_str(), 0);
      } else if (cname.find("qsv") != std::string::npos) {
        av_opt_set(codec_ctx_->priv_data, "preset", "veryfast", 0);
        av_opt_set(codec_ctx_->priv_data, "scenario", "displayremoting", 0);
        av_opt_set_int(codec_ctx_->priv_data, "async_depth", 1, 0);
        av_opt_set_int(codec_ctx_->priv_data, "forced_idr", 1, 0);
        av_opt_set_int(codec_ctx_->priv_data, "low_delay_brc", 1, 0);
        av_opt_set_int(codec_ctx_->priv_data, "look_ahead", 0, 0);
        av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
        av_opt_set(codec_ctx_->priv_data, "level", config_.level.c_str(), 0);
      } else if (cname.find("amf") != std::string::npos) {
        av_opt_set(codec_ctx_->priv_data, "usage", "ultralowlatency", 0);
        av_opt_set(codec_ctx_->priv_data, "quality", "speed", 0);
        av_opt_set(codec_ctx_->priv_data, "rc", "cbr", 0);
        av_opt_set_int(codec_ctx_->priv_data, "async_depth", 1, 0);
        av_opt_set_int(codec_ctx_->priv_data, "bf", 0, 0);
        av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
        av_opt_set(codec_ctx_->priv_data, "level", config_.level.c_str(), 0);
      } else if (cname.find("openh264") != std::string::npos) {
        av_opt_set(codec_ctx_->priv_data, "slice_mode", "fixed", 0);
        av_opt_set_int(codec_ctx_->priv_data, "allow_skip_frames", 0, 0);
        av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
      } else {
        av_opt_set(codec_ctx_->priv_data, "tune", "zerolatency", 0);
        av_opt_set_int(codec_ctx_->priv_data, "async_depth", 1, 0);
        av_opt_set_int(codec_ctx_->priv_data, "bf", 0, 0);
        av_opt_set_int(codec_ctx_->priv_data, "delay", 0, 0);
        av_opt_set_int(codec_ctx_->priv_data, "rc-lookahead", 0, 0);
        av_opt_set(codec_ctx_->priv_data, "profile", config_.profile.c_str(), 0);
        av_opt_set(codec_ctx_->priv_data, "level", config_.level.c_str(), 0);
      }
    } else if (config_.codec == VideoCodec::kVP8 || config_.codec == VideoCodec::kVP9) {
      // VP8/VP9 libvpx real-time low-latency tuning:
      // VP8E_SET_CPUUSED=-5, deadline=realtime, 0 lag, error_resilient=1
      av_opt_set(codec_ctx_->priv_data, "deadline", "realtime", 0);
      av_opt_set(codec_ctx_->priv_data, "quality", "realtime", 0);
      av_opt_set(codec_ctx_->priv_data, "cpu-used", "-5", 0);
      av_opt_set(codec_ctx_->priv_data, "lag-in-frames", "0", 0);
      av_opt_set(codec_ctx_->priv_data, "error-resilient", "1", 0);
      av_opt_set(codec_ctx_->priv_data, "rc_lookahead", "0", 0);
      av_opt_set(codec_ctx_->priv_data, "auto-alt-ref", "0", 0);
    }

    if (avcodec_open2(codec_ctx_, codec, nullptr) < 0) {
      LOG_ERROR << "Failed to open video encoder codec";
      Cleanup();
      return false;
    }

    av_frame_ = av_frame_alloc();
    if (!av_frame_) {
      Cleanup();
      return false;
    }
    av_frame_->format = codec_ctx_->pix_fmt;
    av_frame_->width = codec_ctx_->width;
    av_frame_->height = codec_ctx_->height;
    if (av_frame_get_buffer(av_frame_, 32) < 0) {
      Cleanup();
      return false;
    }

    av_packet_ = av_packet_alloc();
    if (!av_packet_) {
      Cleanup();
      return false;
    }

    // The encoder is opened at codec_ctx_->width/height (config rounded down to
    // even), so the converter must letterbox into that same size: at an odd
    // config width the old dst no longer fit the AVFrame's linesize and every
    // frame was rejected by the stride check.
    if (!gpu_processor_.Initialize(
            codec_ctx_->width, codec_ctx_->height, codec_ctx_->width, codec_ctx_->height)) {
      Cleanup();
      return false;
    }

    use_vaapi_ = false;
    encoder_name_ = codec->name ? codec->name : "";
    LOG_INFO << "Initialized Video Encoder: " << codec->name << " (" << config_.width << "x"
             << config_.height << " @ " << config_.framerate << "fps, " << config_.bitrate_kbps
             << " kbps, vbv=" << (codec_ctx_->rc_buffer_size / 1000) << " kb)";

    return true;
  }

  static void PrepareFrameForEncode(AVFrame* f, int64_t pts_key, bool want_key) {
    f->pts = pts_key;
    f->pict_type = want_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
#if defined(AV_FRAME_FLAG_KEY)
    if (want_key) {
      f->flags |= AV_FRAME_FLAG_KEY;
    } else {
      f->flags &= ~AV_FRAME_FLAG_KEY;
    }
#endif
  }

  bool DrainReceivePacket(EncodedFrame& out_encoded_frame, bool want_key_fallback,
                          std::chrono::steady_clock::time_point fallback_capture_time,
                          uint32_t fallback_rtp_ts) {
    const int ret = avcodec_receive_packet(codec_ctx_, av_packet_);
    if (ret < 0) {
      if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
        char err_buf[256];
        av_strerror(ret, err_buf, sizeof(err_buf));
        LOG_WARN << "avcodec_receive_packet returned " << ret << " (" << err_buf << ")";
      }
      // Do not advance next_frame_id_ or force keyframes on warmup EAGAIN.
      return false;
    }

    const uint32_t current_fid = next_frame_id_++;
    PendingFrameMeta matched{};
    bool found = false;
    if (av_packet_->pts != AV_NOPTS_VALUE) {
      auto it = std::find_if(
          pending_meta_.begin(),
          pending_meta_.end(),
          [pts = av_packet_->pts](const PendingFrameMeta& m) { return m.pts_key == pts; });
      if (it != pending_meta_.end()) {
        matched = *it;
        pending_meta_.erase(pending_meta_.begin(), std::next(it));
        found = true;
      }
    }
    if (!found && !pending_meta_.empty()) {
      // Strictly FIFO fallback when a driver strips or alters packet PTS
      // (all backends enforce max_b_frames = 0).
      matched = pending_meta_.front();
      pending_meta_.pop_front();
      found = true;
    }

    const bool requested_key = found ? matched.requested_key : want_key_fallback;
    const bool is_key = (av_packet_->flags & AV_PKT_FLAG_KEY) != 0;
    if (requested_key && !is_key) {
      LOG_WARN << "Forced IDR/PLI did not produce a keyframe (frame " << current_fid << ")";
    }

    out_encoded_frame.dependency =
        is_key ? FrameDependency::kKeyFrame : FrameDependency::kDependent;
    out_encoded_frame.frame_id = current_fid;
    out_encoded_frame.referenced_frame_id =
        (is_key || current_fid == 0) ? current_fid : (current_fid - 1);
    out_encoded_frame.rtp_timestamp = found ? matched.rtp_timestamp : fallback_rtp_ts;
    out_encoded_frame.capture_time = found ? matched.capture_time : fallback_capture_time;
    const int delay_ms = config_.playout_delay_ms > 0 ? config_.playout_delay_ms : 200;
    out_encoded_frame.playout_delay = std::chrono::milliseconds(delay_ms);

    if (av_packet_->data && av_packet_->size > 0) {
      out_encoded_frame.data.assign(av_packet_->data, av_packet_->data + av_packet_->size);
    } else {
      out_encoded_frame.data.clear();
    }

    av_packet_unref(av_packet_);
    return true;
  }

  bool SubmitAndDrain(AVFrame* frame_ptr, bool unref_frame_after, int64_t pts_key,
                      std::chrono::steady_clock::time_point effective_ts, uint32_t rtp_ts,
                      bool want_key, const char* path_label, EncodedFrame& out_encoded_frame) {
    PrepareFrameForEncode(frame_ptr, pts_key, want_key);

    EncodedFrame drained;
    bool have_drained = false;
    int send_ret = avcodec_send_frame(codec_ctx_, frame_ptr);
    if (send_ret == AVERROR(EAGAIN)) {
      have_drained = DrainReceivePacket(drained, want_key, effective_ts, rtp_ts);
      if (have_drained) {
        send_ret = avcodec_send_frame(codec_ctx_, frame_ptr);
      }
    }
    if (unref_frame_after) {
      av_frame_unref(frame_ptr);
    }

    if (send_ret < 0) {
      char err_buf[256];
      av_strerror(send_ret, err_buf, sizeof(err_buf));
      LOG_ERROR << "avcodec_send_frame error (" << path_label << "): " << err_buf;
      if (bitrate_retargeted_) {
        bitrate_retargeted_ = false;
        LOG_WARN << "In-place SetBitrate rejected by " << EncoderName()
                 << "; falling back to Reconfigure()";
        VideoEncoderConfig cfg = config_;
        if (!Reconfigure(cfg)) {
          LOG_ERROR << "Fallback Reconfigure() after SetBitrate failure failed";
        }
        force_keyframe_ = true;
      } else if (want_key) {
        force_keyframe_ = true;
      }
      if (have_drained) {
        out_encoded_frame = std::move(drained);
        return true;
      }
      return false;
    }

    bitrate_retargeted_ = false;
    last_submitted_pts_ = pts_key;
    if (pending_meta_.size() >= kMaxPendingMeta) {
      LOG_WARN << "Pending video frame metadata queue exceeded " << kMaxPendingMeta
               << " entries; dropping oldest metadata";
      pending_meta_.pop_front();
    }
    pending_meta_.push_back({pts_key, effective_ts, rtp_ts, want_key});

    if (have_drained) {
      out_encoded_frame = std::move(drained);
      return true;
    }
    return DrainReceivePacket(out_encoded_frame, want_key, effective_ts, rtp_ts);
  }

#if !defined(_WIN32)
  bool EncodeVaapiCpuFrame(const CapturedVideoFrame& frame, int64_t pts_key,
                           std::chrono::steady_clock::time_point effective_ts, uint32_t rtp_ts,
                           bool want_key, const char* path_label, EncodedFrame& out_encoded_frame) {
    if (av_frame_make_writable(sw_frame_) < 0) {
      LOG_ERROR << path_label << " sw_frame_ not writable";
      if (want_key) force_keyframe_ = true;
      return false;
    }
    if (!gpu_processor_.ConvertBgraToNv12(frame,
                                          sw_frame_->data[0],
                                          sw_frame_->linesize[0],
                                          sw_frame_->data[1],
                                          sw_frame_->linesize[1])) {
      LOG_ERROR << "ConvertBgraToNv12 failed (" << path_label << ")";
      if (want_key) force_keyframe_ = true;
      return false;
    }
    av_frame_unref(hw_frame_);
    if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
      LOG_ERROR << "av_hwframe_get_buffer error (" << path_label << ")";
      force_keyframe_ = true;
      return false;
    }
    if (av_hwframe_transfer_data(hw_frame_, sw_frame_, 0) < 0) {
      LOG_ERROR << "av_hwframe_transfer_data error (" << path_label << ")";
      force_keyframe_ = true;
      return false;
    }
    return SubmitAndDrain(hw_frame_,
                          /*unref_frame_after=*/true,
                          pts_key,
                          effective_ts,
                          rtp_ts,
                          want_key,
                          path_label,
                          out_encoded_frame);
  }
#endif

  void Cleanup() {
    if (codec_ctx_) {
      avcodec_free_context(&codec_ctx_);
      codec_ctx_ = nullptr;
    }
    if (av_frame_) {
      av_frame_free(&av_frame_);
      av_frame_ = nullptr;
    }
    if (sw_frame_) {
      av_frame_free(&sw_frame_);
      sw_frame_ = nullptr;
    }
    if (hw_frame_) {
      av_frame_free(&hw_frame_);
      hw_frame_ = nullptr;
    }
    if (av_packet_) {
      av_packet_free(&av_packet_);
      av_packet_ = nullptr;
    }
    if (hw_frames_ctx_) {
      av_buffer_unref(&hw_frames_ctx_);
      hw_frames_ctx_ = nullptr;
    }
    if (hw_device_ctx_) {
      av_buffer_unref(&hw_device_ctx_);
      hw_device_ctx_ = nullptr;
    }
    use_vaapi_ = false;
    use_nvenc_ = false;
    dmabuf_import_failed_ = false;
    bitrate_retargeted_ = false;
    encoder_name_.clear();
    pending_meta_.clear();
    last_submitted_pts_ = 0;
  }

  struct PendingFrameMeta {
    int64_t pts_key = 0;  // exact monotonic value assigned to AVFrame::pts
    std::chrono::steady_clock::time_point capture_time{};
    uint32_t rtp_timestamp = 0;
    bool requested_key = false;
  };
  static constexpr size_t kMaxPendingMeta = 64;

  VideoEncoderConfig config_;
  AVCodecContext* codec_ctx_ = nullptr;
  AVFrame* av_frame_ = nullptr;  // software path input (YUV420P)
  AVFrame* sw_frame_ = nullptr;  // VAAPI path staging (NV12, system memory)
  AVFrame* hw_frame_ = nullptr;  // VAAPI path upload target
  AVPacket* av_packet_ = nullptr;
  AVBufferRef* hw_device_ctx_ = nullptr;
  AVBufferRef* hw_frames_ctx_ = nullptr;
  bool use_vaapi_ = false;
  bool use_nvenc_ = false;
  // Set once the VAAPI DRM PRIME import has failed: retrying it per frame only
  // spams the log, and the capturer's CPU copy path still works.
  bool dmabuf_import_failed_ = false;
  bool bitrate_retargeted_ = false;
  std::string encoder_name_;
#if !defined(_WIN32)
  std::string cached_vaapi_device_;
  bool have_cached_vaapi_device_ = false;
#endif
  GpuProcessor gpu_processor_;

  std::deque<PendingFrameMeta> pending_meta_;
  int64_t last_submitted_pts_ = 0;
  uint32_t next_frame_id_ = 0;
  std::atomic<bool> force_keyframe_{false};
  std::chrono::steady_clock::time_point rtp_clock_origin_{};
  bool rtp_clock_origin_set_ = false;
};

#if defined(_WIN32)
// Windows H.264 encoder: prefer a Media Foundation transform (hardware on
// most machines) and fall back to FFmpeg/libx264 when no MFT accepts the
// configuration. The choice is made at Initialize() time so callers don't
// need to know which backend won.
class WindowsVideoEncoder : public IVideoEncoder {
 public:
  bool Initialize(const VideoEncoderConfig& config) override {
    config_ = config;
    mf_failures_ = 0;
    mf_produced_ = false;
    clock_origin_set_ = false;
    frame_id_offset_ = 0;
    last_emitted_frame_id_ = 0;
    have_emitted_frame_ = false;
    if (config.codec == VideoCodec::kH264 && !SoftwareEncodeForced()) {
      auto mf = std::make_unique<MediaFoundationVideoEncoder>();
      if (mf->Initialize(config)) {
        active_ = std::move(mf);
        using_mf_ = true;
        return true;
      }
      LOG_INFO << "Media Foundation H.264 unavailable; using FFmpeg encoder";
    }
    auto ff = std::make_unique<FFmpegVideoEncoder>();
    if (!ff->Initialize(config)) return false;
    active_ = std::move(ff);
    using_mf_ = false;
    return true;
  }

  bool Reconfigure(const VideoEncoderConfig& config) override {
    if (!active_) return Initialize(config);
    config_ = config;
    mf_failures_ = 0;
    if (active_->Reconfigure(config)) return true;
    // Backend can't reopen at the new config (e.g. MF MFT vanished) — preserve
    // monotonic frame_id space and clock origin across a backend switch.
    const uint32_t saved_offset = have_emitted_frame_ ? (last_emitted_frame_id_ + 1) : 0;
    const auto saved_origin = clock_origin_;
    const bool saved_origin_set = clock_origin_set_;
    if (!Initialize(config)) return false;
    frame_id_offset_ = saved_offset;
    if (saved_origin_set) {
      SetClockOrigin(saved_origin);
    }
    return true;
  }

  bool Encode(const CapturedVideoFrame& frame, EncodedFrame& out) override {
    if (!active_) return false;
    const bool ok = active_->Encode(frame, out);
    if (ok) {
      out.frame_id += frame_id_offset_;
      if (out.dependency != FrameDependency::kKeyFrame) {
        out.referenced_frame_id += frame_id_offset_;
      } else {
        out.referenced_frame_id = out.frame_id;
      }
      last_emitted_frame_id_ = out.frame_id;
      have_emitted_frame_ = true;
      if (using_mf_) {
        mf_failures_ = 0;
        mf_produced_ = true;
      }
      return true;
    }
    if (!using_mf_) return false;
    // A hardware MFT that opened but never yields a frame (driver quirk, a
    // transform that stays locked) would otherwise leave the TV on a black
    // screen with no error. Give it a generous warm-up, then move to libx264.
    const int limit = mf_produced_ ? kMfFailuresAfterSuccess : kMfFailuresBeforeFirstFrame;
    if (++mf_failures_ >= limit) {
      LOG_WARN << "Media Foundation encoder produced no output for " << mf_failures_
               << " consecutive frames; switching to the software encoder";
      auto ff = std::make_unique<FFmpegVideoEncoder>();
      if (ff->Initialize(config_)) {
        if (clock_origin_set_) {
          ff->SetClockOrigin(clock_origin_);
        }
        ff->ForceKeyFrame();
        if (have_emitted_frame_) {
          frame_id_offset_ = last_emitted_frame_id_ + 1;
        }
        active_ = std::move(ff);
        using_mf_ = false;
      }
      mf_failures_ = 0;
    }
    return false;
  }
  void ForceKeyFrame() override {
    if (active_) active_->ForceKeyFrame();
  }
  void SetBitrate(uint32_t kbps) override {
    config_.bitrate_kbps = kbps;
    if (active_) active_->SetBitrate(kbps);
  }
  void SetFramerate(int fps) override {
    if (fps > 0) config_.framerate = fps;
    if (active_) active_->SetFramerate(fps);
  }
  void SetClockOrigin(std::chrono::steady_clock::time_point o) override {
    clock_origin_ = o;
    clock_origin_set_ = true;
    if (active_) active_->SetClockOrigin(o);
  }
  std::string EncoderName() const override { return active_ ? active_->EncoderName() : "none"; }
  const VideoEncoderConfig& GetConfig() const override {
    return active_ ? active_->GetConfig() : empty_config_;
  }

 private:
  static constexpr int kMfFailuresBeforeFirstFrame = 90;  // ~1.5 s at 60 fps
  static constexpr int kMfFailuresAfterSuccess = 300;  // ~5 s at 60 fps

  std::unique_ptr<IVideoEncoder> active_;
  VideoEncoderConfig empty_config_{};
  VideoEncoderConfig config_{};
  std::chrono::steady_clock::time_point clock_origin_{};
  bool clock_origin_set_ = false;
  bool using_mf_ = false;
  bool mf_produced_ = false;
  int mf_failures_ = 0;
  uint32_t frame_id_offset_ = 0;
  uint32_t last_emitted_frame_id_ = 0;
  bool have_emitted_frame_ = false;
};
#endif

namespace {

// Rewrites the requested codec to H.264 before it reaches the backend. Used for
// codecs Cast Streaming mirroring cannot carry, so the caller still gets a
// working H.264 stream instead of an OFFER the receiver rejects.
class CodecFallbackEncoder : public IVideoEncoder {
 public:
  explicit CodecFallbackEncoder(std::unique_ptr<IVideoEncoder> inner) : inner_(std::move(inner)) {}

  bool Initialize(const VideoEncoderConfig& config) override {
    return inner_->Initialize(ForceH264(config));
  }
  bool Reconfigure(const VideoEncoderConfig& config) override {
    return inner_->Reconfigure(ForceH264(config));
  }
  bool Encode(const CapturedVideoFrame& frame, EncodedFrame& out) override {
    return inner_->Encode(frame, out);
  }
  void ForceKeyFrame() override { inner_->ForceKeyFrame(); }
  void SetBitrate(uint32_t kbps) override { inner_->SetBitrate(kbps); }
  void SetFramerate(int fps) override { inner_->SetFramerate(fps); }
  void SetClockOrigin(std::chrono::steady_clock::time_point o) override {
    inner_->SetClockOrigin(o);
  }
  std::string EncoderName() const override { return inner_->EncoderName(); }
  const VideoEncoderConfig& GetConfig() const override { return inner_->GetConfig(); }

 private:
  static VideoEncoderConfig ForceH264(VideoEncoderConfig config) {
    config.codec = VideoCodec::kH264;
    return config;
  }

  std::unique_ptr<IVideoEncoder> inner_;
};

std::unique_ptr<IVideoEncoder> MakeH264Backend() {
#if defined(_WIN32)
  return std::make_unique<WindowsVideoEncoder>();
#else
  return std::make_unique<FFmpegVideoEncoder>();
#endif
}

}  // namespace

std::unique_ptr<IVideoEncoder> VideoEncoderFactory::Create(VideoCodec codec) {
  switch (codec) {
    case VideoCodec::kH264: return MakeH264Backend();
    case VideoCodec::kVP8:
      // Cast Streaming mirroring accepts vp8; libvpx is available everywhere.
      return std::make_unique<FFmpegVideoEncoder>();
    case VideoCodec::kVP9:
    case VideoCodec::kHEVC:
    case VideoCodec::kAV1:
      // Cast Streaming mirroring only carries h264 and vp8. Rather than build a
      // backend that would emit a codec the receiver rejects, fall back to
      // H.264 and name the codec we could not honour.
      LOG_WARN << "Video codec " << VideoCodecToString(codec)
               << " is not supported by Cast Streaming mirroring (only h264 and vp8 are); "
                  "falling back to H.264";
      return std::make_unique<CodecFallbackEncoder>(MakeH264Backend());
  }
  return nullptr;
}

namespace {

// One process-lifetime worker, deliberately leaked rather than held in a
// function-local static object: CastEngine is itself a function-local static,
// so a session can be destroyed during static destruction, and posting into a
// queue that was already destroyed would be worse than leaking the queue.
class EncoderReleaseQueue {
 public:
  static EncoderReleaseQueue& Instance() {
    static EncoderReleaseQueue* queue = new EncoderReleaseQueue();
    return *queue;
  }

  void Post(std::unique_ptr<IVideoEncoder> encoder) {
    // Spawned under the lock: two concurrent posts could otherwise both see a
    // non-joinable worker_ and assign over a live thread, and assigning to a
    // joinable std::thread calls std::terminate. The new thread only blocks on
    // mutex_ until this call releases it.
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.push_back(std::move(encoder));
    if (!worker_.joinable()) worker_ = std::thread([this] { Run(); });
    cv_.notify_one();
  }

  void Drain(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    idle_cv_.wait_for(
        lock, std::chrono::milliseconds(timeout_ms), [this] { return pending_.empty() && !busy_; });
  }

 private:
  void Run() {
    for (;;) {
      std::unique_ptr<IVideoEncoder> encoder;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return !pending_.empty(); });
        encoder = std::move(pending_.front());
        pending_.pop_front();
        busy_ = true;
      }
      encoder.reset();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        busy_ = false;
        if (pending_.empty()) idle_cv_.notify_all();
      }
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable idle_cv_;
  std::deque<std::unique_ptr<IVideoEncoder>> pending_;
  std::thread worker_;
  bool busy_ = false;
};

}  // namespace

void ReleaseEncoderLater(std::unique_ptr<IVideoEncoder> encoder) {
  if (!encoder) return;
  EncoderReleaseQueue::Instance().Post(std::move(encoder));
}

void DrainEncoderReleases(int timeout_ms) {
  EncoderReleaseQueue::Instance().Drain(timeout_ms);
}

}  // namespace castcore
