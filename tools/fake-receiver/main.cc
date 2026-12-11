#include "castcore/frame_crypto.h"
#include "castcore/logger.h"
#include "castcore/mirroring_negotiator.h"
#include "castcore/net_platform.h"
#include "castcore/types.h"
#include "cast_channel.pb.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#define close closesocket
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/pem.h>

#include <opus/opus.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}

using namespace castcore;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kClockDriftTimeConstantSeconds = 30.0;
constexpr double kWhiteFlashLumaThreshold = 200.0;
constexpr double kTonePeakThreshold = 4000.0;
constexpr double kToneEnergyRatioThreshold = 0.45;
constexpr double kFlashBeepPairWindowUs = 250000.0;
constexpr size_t kMaxPendingAssembleFrames = 64;
constexpr size_t kMaxReadyReorderFrames = 16;
constexpr size_t kMaxSrSkewSamples = 200000;

uint16_t ReadBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// OpenScreen/Chromium ClockDriftSmoother: 30-second exponential moving average
// tracking (local_recv_time - sr_ntp_time) in microseconds relative to a shared
// session epoch.
class ClockDriftSmoother {
 public:
  void Reset() {
    has_estimate_ = false;
    estimate_us_ = 0.0;
    last_update_ = {};
  }

  void Update(std::chrono::steady_clock::time_point now, double measured_offset_us) {
    if (!has_estimate_) {
      estimate_us_ = measured_offset_us;
      last_update_ = now;
      has_estimate_ = true;
      return;
    }
    const double elapsed_s = std::chrono::duration<double>(now - last_update_).count();
    if (elapsed_s <= 0.0) {
      return;
    }
    const double weight = elapsed_s / (elapsed_s + kClockDriftTimeConstantSeconds);
    estimate_us_ += weight * (measured_offset_us - estimate_us_);
    last_update_ = now;
  }

  bool HasEstimate() const { return has_estimate_; }
  double CurrentOffsetUs() const { return estimate_us_; }

 private:
  bool has_estimate_ = false;
  double estimate_us_ = 0.0;
  std::chrono::steady_clock::time_point last_update_{};
};

struct StreamSyncState {
  uint32_t ssrc = 0;
  int timebase_hz = 90000;
  int target_delay_ms = 200;
  ClockDriftSmoother smoother;
  bool has_lip_sync = false;
  double lip_sync_ref_us = 0.0;
  uint32_t lip_sync_rtp = 0;
  bool has_sr_rtp = false;
  uint32_t last_sr_rtp_32 = 0;
  int64_t unwrapped_sr_rtp = 0;
  uint32_t sr_count = 0;

  void Reset(uint32_t stream_ssrc, int rate_hz, int delay_ms) {
    ssrc = stream_ssrc;
    timebase_hz = rate_hz > 0 ? rate_hz : 90000;
    target_delay_ms = delay_ms > 0 ? delay_ms : 200;
    smoother.Reset();
    has_lip_sync = false;
    lip_sync_ref_us = 0.0;
    lip_sync_rtp = 0;
    has_sr_rtp = false;
    last_sr_rtp_32 = 0;
    unwrapped_sr_rtp = 0;
    sr_count = 0;
  }

  void UpdateFromSr(std::chrono::steady_clock::time_point local_recv, int64_t local_rel_us,
                    int64_t sr_ntp_rel_us, uint32_t sr_rtp) {
    const double measured_offset_us = static_cast<double>(local_rel_us - sr_ntp_rel_us);
    smoother.Update(local_recv, measured_offset_us);
    lip_sync_ref_us = static_cast<double>(sr_ntp_rel_us) + smoother.CurrentOffsetUs();
    lip_sync_rtp = sr_rtp;
    has_lip_sync = true;
    if (!has_sr_rtp) {
      unwrapped_sr_rtp = static_cast<int64_t>(sr_rtp);
      last_sr_rtp_32 = sr_rtp;
      has_sr_rtp = true;
    } else {
      const int32_t delta = static_cast<int32_t>(sr_rtp - last_sr_rtp_32);
      unwrapped_sr_rtp += static_cast<int64_t>(delta);
      last_sr_rtp_32 = sr_rtp;
    }
    sr_count++;
  }

  double GetPlayoutTimeUs(uint32_t rtp_ts, int playout_delay_ms) const {
    const int32_t delta = static_cast<int32_t>(rtp_ts - lip_sync_rtp);
    const double capture_local_us = lip_sync_ref_us + (static_cast<double>(delta) * 1000000.0) /
                                                          static_cast<double>(timebase_hz);
    const int effective_delay_ms = playout_delay_ms > 0 ? playout_delay_ms : target_delay_ms;
    return capture_local_us + static_cast<double>(effective_delay_ms) * 1000.0;
  }

  double GetImpliedOriginPlayoutUs() const {
    const double origin_capture_us =
        lip_sync_ref_us -
        (static_cast<double>(unwrapped_sr_rtp) * 1000000.0) / static_cast<double>(timebase_hz);
    return origin_capture_us + static_cast<double>(target_delay_ms) * 1000.0;
  }
};

struct NegotiatedStreamConfig {
  bool negotiated = false;
  std::string codec_name;
  uint32_t ssrc = 0;
  uint8_t payload_type = 0;
  int sample_rate = 48000;
  int channels = 2;
  int target_delay_ms = 200;
  bool has_keys = false;
  std::array<uint8_t, 16> aes_key{};
  std::array<uint8_t, 16> aes_iv_mask{};
};

struct NegotiatedSessionConfig {
  uint64_t generation = 0;
  NegotiatedStreamConfig audio;
  NegotiatedStreamConfig video;
};

struct ParsedRtpCastPacket {
  bool is_audio = false;
  uint8_t payload_type = 0;
  uint32_t rtp_timestamp = 0;
  uint32_t ssrc = 0;
  bool is_key_frame = false;
  uint8_t frame_id_8 = 0;
  uint8_t ref_frame_id_8 = 0;
  uint16_t packet_id = 0;
  uint16_t max_packet_id = 0;
  int playout_delay_ms = -1;
  const uint8_t* payload = nullptr;
  size_t payload_len = 0;
};

bool ParseRtpCastPacket(const uint8_t* data, size_t len, uint8_t audio_pt, uint8_t video_pt,
                        ParsedRtpCastPacket* out) {
  if (!data || !out || len < 19) return false;
  const uint8_t b0 = data[0];
  if (((b0 >> 6) & 0x03) != 2) return false;

  const bool has_pad = (b0 & 0x20) != 0;
  const bool has_rtp_ext = (b0 & 0x10) != 0;
  const uint8_t cc = b0 & 0x0F;

  const uint8_t pt = data[1] & 0x7F;
  if (pt != audio_pt && pt != video_pt && pt != 127 && pt != 96) {
    return false;
  }

  size_t pos = 12 + static_cast<size_t>(cc) * 4;
  if (has_rtp_ext) {
    if (pos + 4 > len) return false;
    const uint16_t ext_words = ReadBe16(data + pos + 2);
    pos += 4 + static_cast<size_t>(ext_words) * 4;
  }

  size_t end = len;
  if (has_pad && end > pos) {
    const uint8_t pad_len = data[end - 1];
    if (pad_len > 0 && pad_len <= end - pos) {
      end -= pad_len;
    }
  }

  if (pos + 6 > end) return false;
  const uint8_t flags = data[pos];
  const bool is_key = (flags & 0x80) != 0;
  const bool has_ref = (flags & 0x40) != 0;
  const uint8_t cast_ext_count = flags & 0x3F;
  const uint8_t fid_8 = data[pos + 1];
  const uint16_t packet_id = ReadBe16(data + pos + 2);
  const uint16_t max_packet_id = ReadBe16(data + pos + 4);
  pos += 6;

  uint8_t ref_fid_8 = fid_8;
  if (has_ref) {
    if (pos + 1 > end) return false;
    ref_fid_8 = data[pos++];
  }

  int playout_delay_ms = -1;
  for (uint8_t i = 0; i < cast_ext_count; ++i) {
    if (pos + 2 > end) return false;
    const uint16_t ext_hdr = ReadBe16(data + pos);
    pos += 2;
    const uint8_t ext_type = static_cast<uint8_t>(ext_hdr >> 10);
    const uint16_t ext_len = ext_hdr & 0x03FFu;
    if (pos + ext_len > end) return false;
    if (ext_type == 1 && ext_len == 2) {
      playout_delay_ms = static_cast<int>(ReadBe16(data + pos));
    }
    pos += ext_len;
  }

  out->is_audio = (pt == audio_pt || pt == 127);
  out->payload_type = pt;
  out->rtp_timestamp = ReadBe32(data + 4);
  out->ssrc = ReadBe32(data + 8);
  out->is_key_frame = is_key;
  out->frame_id_8 = fid_8;
  out->ref_frame_id_8 = ref_fid_8;
  out->packet_id = packet_id;
  out->max_packet_id = max_packet_id;
  out->playout_delay_ms = playout_delay_ms;
  out->payload = data + pos;
  out->payload_len = end - pos;
  return true;
}

uint32_t ExpandFrameId(uint8_t fid_8, bool has_highest, uint32_t highest_fid) {
  if (!has_highest) return fid_8;
  uint32_t candidate = (highest_fid & ~0xFFu) | fid_8;
  if (candidate + 128u < highest_fid) {
    candidate += 256u;
  } else if (candidate > highest_fid + 128u && candidate >= 256u) {
    candidate -= 256u;
  }
  return candidate;
}

uint32_t ExpandRefFrameId(uint8_t ref_fid_8, uint32_t full_fid) {
  uint32_t candidate = (full_fid & ~0xFFu) | ref_fid_8;
  if (candidate > full_fid && candidate >= 256u) {
    candidate -= 256u;
  }
  return candidate;
}

struct CompletedFrame {
  uint64_t generation = 0;
  bool is_audio = false;
  uint32_t frame_id = 0;
  uint32_t referenced_frame_id = 0;
  uint32_t rtp_timestamp = 0;
  bool is_key_frame = false;
  int playout_delay_ms = -1;
  bool has_lip_sync = false;
  double playout_us = 0.0;
  std::vector<uint8_t> encrypted_payload;
};

class FrameAssembler {
 public:
  void Reset() {
    has_highest_fid_ = false;
    highest_fid_ = 0;
    has_decode_cursor_ = false;
    next_decode_fid_ = 0;
    missing_frames_ = 0;
    frames_assembled_ = 0;
    pending_.clear();
    ready_.clear();
  }

  void AddPacket(const ParsedRtpCastPacket& pkt, uint64_t generation, bool has_lip_sync,
                 double playout_us, std::chrono::steady_clock::time_point now,
                 std::vector<CompletedFrame>* out_ready) {
    constexpr uint16_t kMaxReasonablePacketsPerFrame = 4096;
    if (pkt.packet_id > pkt.max_packet_id || pkt.max_packet_id > kMaxReasonablePacketsPerFrame) {
      return;
    }

    const uint32_t full_fid = ExpandFrameId(pkt.frame_id_8, has_highest_fid_, highest_fid_);
    if (!has_highest_fid_ || full_fid > highest_fid_) {
      has_highest_fid_ = true;
      highest_fid_ = full_fid;
    }
    if (has_decode_cursor_ && full_fid < next_decode_fid_) {
      return;
    }
    if (ready_.find(full_fid) != ready_.end()) {
      return;
    }

    auto& buf = pending_[full_fid];
    if (buf.packets.empty()) {
      const size_t total = static_cast<size_t>(pkt.max_packet_id) + 1;
      buf.generation = generation;
      buf.is_audio = pkt.is_audio;
      buf.frame_id = full_fid;
      buf.referenced_frame_id = ExpandRefFrameId(pkt.ref_frame_id_8, full_fid);
      buf.rtp_timestamp = pkt.rtp_timestamp;
      buf.is_key_frame = pkt.is_key_frame;
      buf.max_packet_id = pkt.max_packet_id;
      buf.playout_delay_ms = pkt.playout_delay_ms;
      buf.has_lip_sync = has_lip_sync;
      buf.playout_us = playout_us;
      buf.created_at = now;
      buf.packets.resize(total);
      buf.received.assign(total, 0);
    }
    if (pkt.max_packet_id != buf.max_packet_id) {
      return;
    }
    if (pkt.packet_id == 0 && pkt.playout_delay_ms > 0) {
      buf.playout_delay_ms = pkt.playout_delay_ms;
    }
    if (!buf.has_lip_sync && has_lip_sync) {
      buf.has_lip_sync = true;
      buf.playout_us = playout_us;
    }
    if (buf.received[pkt.packet_id]) {
      return;
    }

    buf.packets[pkt.packet_id].assign(pkt.payload, pkt.payload + pkt.payload_len);
    buf.received[pkt.packet_id] = 1;
    buf.received_count++;

    if (buf.received_count == buf.packets.size()) {
      CompletedFrame completed;
      completed.generation = buf.generation;
      completed.is_audio = buf.is_audio;
      completed.frame_id = buf.frame_id;
      completed.referenced_frame_id = buf.referenced_frame_id;
      completed.rtp_timestamp = buf.rtp_timestamp;
      completed.is_key_frame = buf.is_key_frame;
      completed.playout_delay_ms = buf.playout_delay_ms;
      completed.has_lip_sync = buf.has_lip_sync;
      completed.playout_us = buf.playout_us;
      size_t total_bytes = 0;
      for (const auto& part : buf.packets) {
        total_bytes += part.size();
      }
      completed.encrypted_payload.reserve(total_bytes);
      for (const auto& part : buf.packets) {
        completed.encrypted_payload.insert(
            completed.encrypted_payload.end(), part.begin(), part.end());
      }
      pending_.erase(full_fid);
      frames_assembled_++;
      ready_[completed.frame_id] = ReadyEntry{std::move(completed), now};
    }

    while (pending_.size() > kMaxPendingAssembleFrames) {
      pending_.erase(pending_.begin());
    }

    DrainReady(pkt.is_audio ? false : true, now, out_ready);
  }

  void FlushReady(std::vector<CompletedFrame>* out_ready) {
    while (!ready_.empty()) {
      if (has_decode_cursor_ && ready_.begin()->first > next_decode_fid_) {
        missing_frames_ += (ready_.begin()->first - next_decode_fid_);
      }
      next_decode_fid_ = ready_.begin()->first + 1;
      has_decode_cursor_ = true;
      out_ready->push_back(std::move(ready_.begin()->second.frame));
      ready_.erase(ready_.begin());
    }
  }

  uint64_t frames_assembled() const { return frames_assembled_; }
  uint64_t missing_frames() const { return missing_frames_; }

 private:
  struct PendingFrame {
    uint64_t generation = 0;
    bool is_audio = false;
    uint32_t frame_id = 0;
    uint32_t referenced_frame_id = 0;
    uint32_t rtp_timestamp = 0;
    bool is_key_frame = false;
    uint16_t max_packet_id = 0;
    int playout_delay_ms = -1;
    bool has_lip_sync = false;
    double playout_us = 0.0;
    std::chrono::steady_clock::time_point created_at{};
    std::vector<std::vector<uint8_t>> packets;
    std::vector<uint8_t> received;
    size_t received_count = 0;
  };

  struct ReadyEntry {
    CompletedFrame frame;
    std::chrono::steady_clock::time_point ready_at{};
  };

  void DrainReady(bool wait_for_initial_key, std::chrono::steady_clock::time_point now,
                  std::vector<CompletedFrame>* out_ready) {
    if (!has_decode_cursor_) {
      if (wait_for_initial_key) {
        auto key_it = std::find_if(ready_.begin(), ready_.end(), [](const auto& kv) {
          return kv.second.frame.is_key_frame || kv.first == 0;
        });
        if (key_it != ready_.end()) {
          if (key_it->first > 0) {
            missing_frames_ += key_it->first;
          }
          next_decode_fid_ = key_it->first;
          has_decode_cursor_ = true;
          ready_.erase(ready_.begin(), key_it);
        } else if (ready_.size() > kMaxReadyReorderFrames) {
          next_decode_fid_ = ready_.begin()->first;
          has_decode_cursor_ = true;
        } else {
          return;
        }
      } else if (!ready_.empty()) {
        if (ready_.begin()->first == 0 || ready_.size() > kMaxReadyReorderFrames) {
          next_decode_fid_ = ready_.begin()->first;
          has_decode_cursor_ = true;
        } else {
          return;
        }
      }
    }

    while (!ready_.empty()) {
      auto it = ready_.begin();
      if (it->first == next_decode_fid_) {
        out_ready->push_back(std::move(it->second.frame));
        ready_.erase(it);
        next_decode_fid_++;
        continue;
      }
      if (it->first > next_decode_fid_) {
        const bool gap_timed_out = (now - it->second.ready_at) > std::chrono::milliseconds(250);
        if (ready_.size() <= kMaxReadyReorderFrames && !gap_timed_out) {
          break;
        }
        missing_frames_ += (it->first - next_decode_fid_);
        next_decode_fid_ = it->first;
        out_ready->push_back(std::move(it->second.frame));
        ready_.erase(it);
        next_decode_fid_++;
      } else {
        ready_.erase(it);
      }
    }
  }

  bool has_highest_fid_ = false;
  uint32_t highest_fid_ = 0;
  bool has_decode_cursor_ = false;
  uint32_t next_decode_fid_ = 0;
  uint64_t missing_frames_ = 0;
  uint64_t frames_assembled_ = 0;
  std::map<uint32_t, PendingFrame> pending_;
  std::map<uint32_t, ReadyEntry> ready_;
};

struct SyncEvent {
  uint64_t generation = 0;
  uint32_t frame_id = 0;
  uint32_t rtp_ts = 0;
  int playout_delay_ms = -1;
  bool has_playout = false;
  double playout_us = 0.0;
  double strength = 0.0;
};

struct SkewStats {
  size_t count = 0;
  double median_ms = 0.0;
  double abs_median_ms = 0.0;
  double p95_ms = 0.0;
  double max_ms = 0.0;
};

SkewStats ComputeSkewStats(const std::vector<double>& signed_samples_ms) {
  SkewStats stats;
  if (signed_samples_ms.empty()) return stats;

  stats.count = signed_samples_ms.size();
  std::vector<double> sorted = signed_samples_ms;
  std::sort(sorted.begin(), sorted.end());
  const size_t n = sorted.size();
  stats.median_ms = (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);

  std::vector<double> abs_sorted;
  abs_sorted.reserve(n);
  for (double v : sorted) {
    abs_sorted.push_back(std::abs(v));
  }
  std::sort(abs_sorted.begin(), abs_sorted.end());
  stats.abs_median_ms =
      (n % 2 == 1) ? abs_sorted[n / 2] : 0.5 * (abs_sorted[n / 2 - 1] + abs_sorted[n / 2]);
  const size_t p95_idx =
      std::min(n - 1, static_cast<size_t>(std::ceil(0.95 * static_cast<double>(n))) - 1);
  stats.p95_ms = abs_sorted[p95_idx];
  stats.max_ms = abs_sorted.back();
  return stats;
}

std::vector<double> PairFlashBeepEvents(const std::vector<SyncEvent>& video_flashes,
                                        const std::vector<SyncEvent>& audio_tones) {
  std::vector<double> pairs_ms;
  size_t ai = 0;
  for (const auto& vf : video_flashes) {
    if (!vf.has_playout) continue;
    while (ai < audio_tones.size() &&
           (audio_tones[ai].generation < vf.generation || !audio_tones[ai].has_playout)) {
      ++ai;
    }
    if (ai >= audio_tones.size()) break;

    while (ai + 1 < audio_tones.size()) {
      if (audio_tones[ai + 1].generation == vf.generation && audio_tones[ai + 1].has_playout &&
          std::abs(audio_tones[ai + 1].playout_us - vf.playout_us) <=
              std::abs(audio_tones[ai].playout_us - vf.playout_us)) {
        ++ai;
      } else {
        break;
      }
    }

    if (audio_tones[ai].generation != vf.generation) {
      continue;
    }
    const double diff_us = audio_tones[ai].playout_us - vf.playout_us;
    if (std::abs(diff_us) <= kFlashBeepPairWindowUs) {
      pairs_ms.push_back(diff_us / 1000.0);
      ++ai;
    }
  }
  return pairs_ms;
}

double ComputeMeanLuma(const AVFrame* frame) {
  if (!frame || frame->width <= 0 || frame->height <= 0 || !frame->data[0] ||
      frame->linesize[0] == 0) {
    return 0.0;
  }
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
  const int depth = (desc && desc->nb_components >= 1) ? desc->comp[0].depth : 8;
  const int step_x = std::max(1, frame->width / 120);
  const int step_y = std::max(1, frame->height / 68);
  double sum = 0.0;
  int64_t count = 0;

  if (depth > 8 && depth <= 16) {
    const double scale = 255.0 / static_cast<double>((1 << depth) - 1);
    for (int y = 0; y < frame->height; y += step_y) {
      const uint8_t* row = frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
      for (int x = 0; x < frame->width; x += step_x) {
        const uint16_t val =
            static_cast<uint16_t>(row[2 * x]) | (static_cast<uint16_t>(row[2 * x + 1]) << 8);
        sum += static_cast<double>(val) * scale;
        ++count;
      }
    }
  } else {
    for (int y = 0; y < frame->height; y += step_y) {
      const uint8_t* row = frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
      for (int x = 0; x < frame->width; x += step_x) {
        sum += static_cast<double>(row[x]);
        ++count;
      }
    }
  }
  return count > 0 ? (sum / static_cast<double>(count)) : 0.0;
}

AVCodecID VideoCodecIdFromName(const std::string& codec_name) {
  const VideoCodec vc = VideoCodecFromString(codec_name);
  switch (vc) {
    case VideoCodec::kVP8: return AV_CODEC_ID_VP8;
    case VideoCodec::kVP9: return AV_CODEC_ID_VP9;
    case VideoCodec::kHEVC: return AV_CODEC_ID_HEVC;
    case VideoCodec::kAV1: return AV_CODEC_ID_AV1;
    case VideoCodec::kH264:
    default: return AV_CODEC_ID_H264;
  }
}

struct DecodeMetrics {
  uint64_t audio_frames_decoded = 0;
  uint64_t audio_decrypt_failures = 0;
  uint64_t audio_decode_failures = 0;
  uint64_t decoded_pcm_samples_per_ch = 0;
  uint64_t audio_rtp_step_checks = 0;
  uint64_t audio_rtp_step_errors = 0;
  int64_t audio_rtp_step_max_abs_error_ticks = 0;

  uint64_t video_frames_decoded = 0;
  uint64_t video_decrypt_failures = 0;
  uint64_t video_decode_failures = 0;
  uint64_t video_missing_ref_frames = 0;

  std::vector<SyncEvent> video_flashes;
  std::vector<SyncEvent> audio_tones;
};

class AudioDecoderEngine {
 public:
  ~AudioDecoderEngine() { Reset(); }

  void Reset() {
    if (decoder_) {
      opus_decoder_destroy(decoder_);
      decoder_ = nullptr;
    }
    crypto_.reset();
    sample_rate_ = 48000;
    channels_ = 2;
    has_prev_ = false;
    prev_fid_ = 0;
    prev_rtp_ = 0;
    prev_samples_ = 0;
    prev_was_tone_ = false;
  }

  bool Configure(const NegotiatedStreamConfig& cfg) {
    Reset();
    if (!cfg.has_keys) return false;
    sample_rate_ = cfg.sample_rate > 0 ? cfg.sample_rate : 48000;
    channels_ = (cfg.channels == 1 || cfg.channels == 2) ? cfg.channels : 2;
    crypto_ = std::make_unique<FrameCrypto>(cfg.aes_key, cfg.aes_iv_mask);
    int err = OPUS_OK;
    decoder_ = opus_decoder_create(sample_rate_, channels_, &err);
    if (err != OPUS_OK || !decoder_) {
      LOG_ERROR << "[FakeReceiver] Failed to create Opus decoder: " << opus_strerror(err);
      decoder_ = nullptr;
      return false;
    }
    pcm_.resize(static_cast<size_t>(5760) * static_cast<size_t>(channels_));
    return true;
  }

  void Process(const CompletedFrame& frame, DecodeMetrics* metrics, std::mutex* metrics_mutex) {
    if (!crypto_ || !decoder_ || !metrics || !metrics_mutex) return;
    if (frame.encrypted_payload.empty()) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->audio_decrypt_failures++;
      return;
    }
    const std::vector<uint8_t> plain = crypto_->Decrypt(frame.frame_id, frame.encrypted_payload);
    if (plain.empty()) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->audio_decrypt_failures++;
      return;
    }

    const int n_samples = opus_decode(
        decoder_, plain.data(), static_cast<opus_int32>(plain.size()), pcm_.data(), 5760, 0);
    if (n_samples <= 0) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->audio_decode_failures++;
      return;
    }

    bool step_checked = false;
    int64_t err_ticks = 0;
    if (has_prev_ && frame.frame_id == prev_fid_ + 1) {
      const int64_t rtp_step = static_cast<int32_t>(frame.rtp_timestamp - prev_rtp_);
      err_ticks = rtp_step - static_cast<int64_t>(prev_samples_);
      step_checked = true;
    }
    prev_fid_ = frame.frame_id;
    prev_rtp_ = frame.rtp_timestamp;
    prev_samples_ = n_samples;
    has_prev_ = true;

    // Goertzel filter at 1000 Hz to detect paired 1 kHz audio tone bursts.
    const double omega = 2.0 * kPi * 1000.0 / static_cast<double>(sample_rate_);
    const double coeff = 2.0 * std::cos(omega);
    double s1 = 0.0;
    double s2 = 0.0;
    double energy = 0.0;
    double peak_abs = 0.0;
    for (int i = 0; i < n_samples; ++i) {
      double mono = 0.0;
      for (int ch = 0; ch < channels_; ++ch) {
        mono += static_cast<double>(pcm_[static_cast<size_t>(i) * channels_ + ch]);
      }
      mono /= static_cast<double>(channels_);
      peak_abs = std::max(peak_abs, std::abs(mono));
      energy += mono * mono;
      const double s0 = mono + coeff * s1 - s2;
      s2 = s1;
      s1 = s0;
    }
    const double tone_power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    const double tone_fraction =
        (energy > 1.0) ? ((2.0 * tone_power) / (static_cast<double>(n_samples) * energy)) : 0.0;
    const bool is_tone =
        (peak_abs > kTonePeakThreshold && tone_fraction > kToneEnergyRatioThreshold);
    const bool new_tone = (is_tone && !prev_was_tone_);
    prev_was_tone_ = is_tone;

    std::lock_guard<std::mutex> lock(*metrics_mutex);
    metrics->audio_frames_decoded++;
    metrics->decoded_pcm_samples_per_ch += static_cast<uint64_t>(n_samples);
    if (step_checked) {
      metrics->audio_rtp_step_checks++;
      if (err_ticks != 0) {
        metrics->audio_rtp_step_errors++;
      }
      metrics->audio_rtp_step_max_abs_error_ticks =
          std::max<int64_t>(metrics->audio_rtp_step_max_abs_error_ticks, std::llabs(err_ticks));
    }
    if (new_tone) {
      SyncEvent ev;
      ev.generation = frame.generation;
      ev.frame_id = frame.frame_id;
      ev.rtp_ts = frame.rtp_timestamp;
      ev.playout_delay_ms = frame.playout_delay_ms;
      ev.has_playout = frame.has_lip_sync;
      ev.playout_us = frame.playout_us;
      ev.strength = peak_abs;
      metrics->audio_tones.push_back(ev);
    }
  }

 private:
  OpusDecoder* decoder_ = nullptr;
  std::unique_ptr<FrameCrypto> crypto_;
  int sample_rate_ = 48000;
  int channels_ = 2;
  std::vector<opus_int16> pcm_;
  bool has_prev_ = false;
  uint32_t prev_fid_ = 0;
  uint32_t prev_rtp_ = 0;
  int prev_samples_ = 0;
  bool prev_was_tone_ = false;
};

class VideoDecoderEngine {
 public:
  ~VideoDecoderEngine() { Reset(); }

  void Reset() {
    if (packet_) {
      av_packet_free(&packet_);
      packet_ = nullptr;
    }
    if (frame_) {
      av_frame_free(&frame_);
      frame_ = nullptr;
    }
    if (codec_ctx_) {
      avcodec_free_context(&codec_ctx_);
      codec_ctx_ = nullptr;
    }
    crypto_.reset();
    pending_meta_.clear();
    decoded_fids_.clear();
    last_decoded_fid_ = 0;
    has_decoded_fid_ = false;
    prev_was_flash_ = false;
  }

  bool Configure(const NegotiatedStreamConfig& cfg) {
    Reset();
    if (!cfg.has_keys) return false;
    crypto_ = std::make_unique<FrameCrypto>(cfg.aes_key, cfg.aes_iv_mask);

    const AVCodecID codec_id = VideoCodecIdFromName(cfg.codec_name);
    const AVCodec* codec = avcodec_find_decoder(codec_id);
    if (!codec) {
      LOG_ERROR << "[FakeReceiver] Failed to find FFmpeg decoder for " << cfg.codec_name;
      return false;
    }
    codec_ctx_ = avcodec_alloc_context3(codec);
    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!codec_ctx_ || !packet_ || !frame_) {
      Reset();
      return false;
    }
    codec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec_ctx_->thread_type = FF_THREAD_SLICE;
    codec_ctx_->thread_count = 2;
    if (avcodec_open2(codec_ctx_, codec, nullptr) < 0) {
      LOG_ERROR << "[FakeReceiver] Failed to open FFmpeg decoder for " << cfg.codec_name;
      Reset();
      return false;
    }
    return true;
  }

  void Process(const CompletedFrame& frame, DecodeMetrics* metrics, std::mutex* metrics_mutex) {
    if (!crypto_ || !codec_ctx_ || !packet_ || !frame_ || !metrics || !metrics_mutex) return;
    if (!frame.is_key_frame && has_decoded_fid_) {
      if (decoded_fids_.find(frame.referenced_frame_id) == decoded_fids_.end()) {
        std::lock_guard<std::mutex> lock(*metrics_mutex);
        metrics->video_missing_ref_frames++;
      }
    }
    if (frame.encrypted_payload.empty()) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->video_decrypt_failures++;
      return;
    }
    const std::vector<uint8_t> plain = crypto_->Decrypt(frame.frame_id, frame.encrypted_payload);
    if (plain.empty()) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->video_decrypt_failures++;
      return;
    }

    av_packet_unref(packet_);
    if (av_new_packet(packet_, static_cast<int>(plain.size())) < 0) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->video_decode_failures++;
      return;
    }
    std::memcpy(packet_->data, plain.data(), plain.size());
    packet_->pts = static_cast<int64_t>(frame.frame_id);

    PendingMeta meta;
    meta.generation = frame.generation;
    meta.frame_id = frame.frame_id;
    meta.rtp_ts = frame.rtp_timestamp;
    meta.playout_delay_ms = frame.playout_delay_ms;
    meta.has_lip_sync = frame.has_lip_sync;
    meta.playout_us = frame.playout_us;
    pending_meta_.push_back(meta);
    if (pending_meta_.size() > 64) {
      pending_meta_.pop_front();
    }

    const int send_ret = avcodec_send_packet(codec_ctx_, packet_);
    av_packet_unref(packet_);
    if (send_ret < 0) {
      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->video_decode_failures++;
      return;
    }

    DrainFrames(metrics, metrics_mutex);
  }

  void Flush(DecodeMetrics* metrics, std::mutex* metrics_mutex) {
    if (!codec_ctx_ || !frame_ || !metrics || !metrics_mutex) return;
    if (avcodec_send_packet(codec_ctx_, nullptr) >= 0) {
      DrainFrames(metrics, metrics_mutex);
    }
  }

 private:
  struct PendingMeta {
    uint64_t generation = 0;
    uint32_t frame_id = 0;
    uint32_t rtp_ts = 0;
    int playout_delay_ms = -1;
    bool has_lip_sync = false;
    double playout_us = 0.0;
  };

  void DrainFrames(DecodeMetrics* metrics, std::mutex* metrics_mutex) {
    while (true) {
      const int ret = avcodec_receive_frame(codec_ctx_, frame_);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        break;
      }
      if (ret < 0) {
        std::lock_guard<std::mutex> lock(*metrics_mutex);
        metrics->video_decode_failures++;
        break;
      }

      PendingMeta matched{};
      bool found = false;
      if (frame_->pts != AV_NOPTS_VALUE) {
        while (!pending_meta_.empty() &&
               static_cast<int64_t>(pending_meta_.front().frame_id) < frame_->pts) {
          pending_meta_.pop_front();
        }
        if (!pending_meta_.empty() &&
            static_cast<int64_t>(pending_meta_.front().frame_id) == frame_->pts) {
          matched = pending_meta_.front();
          pending_meta_.pop_front();
          found = true;
        }
      }
      if (!found && !pending_meta_.empty()) {
        matched = pending_meta_.front();
        pending_meta_.pop_front();
        found = true;
      }

      if (found) {
        decoded_fids_.insert(matched.frame_id);
        last_decoded_fid_ = matched.frame_id;
        has_decoded_fid_ = true;
        if (decoded_fids_.size() > 512) {
          const uint32_t cutoff = matched.frame_id > 256 ? matched.frame_id - 256 : 0;
          for (auto it = decoded_fids_.begin(); it != decoded_fids_.end();) {
            if (*it < cutoff) {
              it = decoded_fids_.erase(it);
            } else {
              ++it;
            }
          }
        }
      }

      const double mean_y = ComputeMeanLuma(frame_);
      const bool is_flash = (mean_y > kWhiteFlashLumaThreshold);
      const bool new_flash = (is_flash && !prev_was_flash_ && found);
      prev_was_flash_ = is_flash;
      av_frame_unref(frame_);

      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->video_frames_decoded++;
      if (new_flash) {
        SyncEvent ev;
        ev.generation = matched.generation;
        ev.frame_id = matched.frame_id;
        ev.rtp_ts = matched.rtp_ts;
        ev.playout_delay_ms = matched.playout_delay_ms;
        ev.has_playout = matched.has_lip_sync;
        ev.playout_us = matched.playout_us;
        ev.strength = mean_y;
        metrics->video_flashes.push_back(ev);
      }
    }
  }

  AVCodecContext* codec_ctx_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVFrame* frame_ = nullptr;
  std::unique_ptr<FrameCrypto> crypto_;
  std::deque<PendingMeta> pending_meta_;
  std::unordered_set<uint32_t> decoded_fids_;
  uint32_t last_decoded_fid_ = 0;
  bool has_decoded_fid_ = false;
  bool prev_was_flash_ = false;
};

}  // namespace

static std::atomic<bool> g_terminate{false};
static void SignalHandler(int) {
  g_terminate = true;
}

// 0 is a valid request for an ephemeral port; anything above 65535 has to be
// rejected instead of wrapping into an unrelated port via uint16_t.
static bool ParsePort(const std::string& text, uint16_t* out) {
  try {
    size_t used = 0;
    const int value = std::stoi(text, &used);
    if (used != text.size() || value < 0 || value > 65535) return false;
    *out = static_cast<uint16_t>(value);
    return true;
  } catch (...) {
    return false;
  }
}

static void PrintHelp(const char* prog) {
  std::cout
      << "Usage: " << prog << " [tls_port] [udp_port] [options]\n"
      << "Fake Cast Receiver for bench and e2e testing\n"
      << "\nPositional:\n"
      << "  tls_port           TLS Cast channel port (default 8009, 0 for dynamic ephemeral)\n"
      << "  udp_port           UDP media port (default 33533, 0 for dynamic ephemeral)\n"
      << "\nOptions:\n"
      << "  --tls-port PORT    same as positional tls_port\n"
      << "  --udp-port PORT    same as positional udp_port\n"
      << "  --loss FRACTION    simulate packet loss rate (e.g. 0.05 for 5%)\n"
      << "  --jitter-min MS    simulate minimum jitter delay in ms\n"
      << "  --jitter-max MS    simulate maximum jitter delay in ms\n"
      << "  --decode-av-sync   decrypt & decode Opus/video and measure A/V sync (default on)\n"
      << "  --no-decode-av-sync disable media decryption and decoding\n"
      << "  --summary-json PATH write receiver summary JSON on shutdown\n"
      << "  --json PATH        alias for --summary-json\n"
      << "  --help, -h         show this help\n"
      << "\nExamples:\n"
      << "  " << prog << " 8009 33533\n"
      << "  " << prog << " 28009 53533   # bench baseline ports\n"
      << "  " << prog << " --tls-port 28009 --udp-port 53533 --loss 0.05\n";
}

class FakeCastReceiver {
 public:
  FakeCastReceiver(uint16_t tls_port = 8009, uint16_t udp_port = 33533)
      : tls_port_(tls_port), udp_port_(udp_port) {}

  ~FakeCastReceiver() { Stop(); }

  void SetDecodeEnabled(bool enabled) { decode_enabled_.store(enabled); }
  void SetSummaryJsonPath(const std::string& path) { summary_json_path_ = path; }

  bool Start() {
    if (!EnsureSocketInit()) {
      LOG_ERROR << "Failed to initialize the socket subsystem";
      return false;
    }
    running_ = true;
    is_ready_ = false;
    udp_ready_ = false;
    summary_finalized_ = false;
    {
      std::lock_guard<std::mutex> lock(decode_mutex_);
      decode_stop_ = false;
      decode_queue_.clear();
    }
    {
      std::lock_guard<std::mutex> lock(sync_mutex_);
      shared_steady_origin_ = std::chrono::steady_clock::now();
      shared_ntp_origin_set_ = false;
      shared_ntp_origin_us_ = 0;
      audio_sync_.Reset(1, 48000, 200);
      video_sync_.Reset(2, 90000, 200);
      sr_skew_samples_ms_.clear();
    }
    decode_thread_ = std::thread(&FakeCastReceiver::DecodeLoop, this);
    tls_thread_ = std::thread(&FakeCastReceiver::TlsServerLoop, this);
    udp_thread_ = std::thread(&FakeCastReceiver::UdpMediaLoop, this);
    while ((!is_ready_.load() || !udp_ready_.load()) && running_.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!is_ready_.load() || !udp_ready_.load() || !running_.load()) {
      LOG_ERROR << "Fake Receiver listener failed before becoming ready";
      Stop();
      return false;
    }
    LOG_INFO << "Fake Cast Receiver running on 127.0.0.1:" << tls_port_.load()
             << " and UDP :" << udp_port_.load();
    return true;
  }

  void Stop() {
    running_ = false;
    is_ready_ = false;
    udp_ready_ = false;
    // Wake the accept() and recvfrom() calls with a throwaway connection and
    // datagram, join the threads, and only then close the sockets. Closing a
    // descriptor another thread is still blocked on is a data race.
    const uint16_t tls_p = tls_port_.load();
    const uint16_t udp_p = udp_port_.load();
    if (tls_thread_.joinable() && tls_p > 0) {
      int dummy = socket(AF_INET, SOCK_STREAM, 0);
      if (dummy >= 0) {
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(tls_p);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        connect(dummy, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        close(dummy);
      }
    }
    if (udp_thread_.joinable() && udp_p > 0) {
      int dummy_u = socket(AF_INET, SOCK_DGRAM, 0);
      if (dummy_u >= 0) {
        struct sockaddr_in uaddr{};
        uaddr.sin_family = AF_INET;
        uaddr.sin_port = htons(udp_p);
        inet_pton(AF_INET, "127.0.0.1", &uaddr.sin_addr);
        sendto(dummy_u, "x", 1, 0, reinterpret_cast<struct sockaddr*>(&uaddr), sizeof(uaddr));
        close(dummy_u);
      }
    }
    // An established client sits in SSL_accept/SSL_read with no timeout, so
    // tearing the connection down is what lets the TLS thread reach its loop
    // condition.
    const int cfd = current_client_fd_.load();
    if (cfd >= 0) {
#if defined(_WIN32)
      shutdown(cfd, SD_BOTH);
#else
      shutdown(cfd, SHUT_RDWR);
#endif
    }
    if (tls_thread_.joinable()) tls_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();

    if (decode_thread_.joinable()) {
      {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_stop_ = true;
      }
      decode_cv_.notify_all();
      decode_thread_.join();
    }

    const int sfd = server_fd_.exchange(-1);
    if (sfd >= 0) {
#if defined(_WIN32)
      shutdown(sfd, SD_BOTH);
#else
      shutdown(sfd, SHUT_RDWR);
#endif
      close(sfd);
    }
    const int ufd = udp_fd_.exchange(-1);
    if (ufd >= 0) {
#if defined(_WIN32)
      shutdown(ufd, SD_BOTH);
#else
      shutdown(ufd, SHUT_RDWR);
#endif
      close(ufd);
    }

    if (!summary_finalized_.exchange(true)) {
      FinalizeAndReportSummary();
    }
    LOG_INFO << "Fake Cast Receiver stopped";
  }

  bool IsReady() const { return is_ready_.load(); }
  uint16_t GetTlsPort() const { return tls_port_.load(); }
  uint16_t GetUdpPort() const { return udp_port_.load(); }
  std::string GetBoundIp() const { return bound_ip_; }
  uint32_t GetUdpPacketsReceived() const { return packets_received_.load(); }
  uint32_t GetVideoPacketsReceived() const { return video_packets_received_.load(); }
  uint32_t GetPacketsDropped() const { return packets_dropped_.load(); }
  uint32_t GetNonLoopbackPackets() const { return non_loopback_packets_.load(); }
  bool GetAllPacketsLoopback() const { return non_loopback_packets_.load() == 0; }

  // Synthetic Fault Injector Interface
  void SetSimulatedLossRate(double loss_fraction) {
    simulated_loss_rate_.store(std::clamp(loss_fraction, 0.0, 1.0));
  }

  void SetSimulatedJitter(int min_ms, int max_ms) {
    jitter_min_ms_.store(std::max(0, min_ms));
    jitter_max_ms_.store(std::max(min_ms, max_ms));
  }

  void TriggerNackBurst(uint32_t frame_id, const std::vector<uint16_t>& packets) {
    const int ufd = udp_fd_.load();
    if (!has_sender_.load() || ufd < 0 || packets.empty()) return;
    ApplySimulatedJitter();

    size_t count = std::min(packets.size(), size_t{32});
    size_t pkt_len = 20 + count * 4;
    std::vector<uint8_t> rtcp(pkt_len, 0);
    rtcp[0] = 0x8F;  // V=2, FMT=15 (CAST)
    rtcp[1] = 206;  // PT=206
    uint16_t words = static_cast<uint16_t>((pkt_len / 4) - 1);
    rtcp[2] = static_cast<uint8_t>((words >> 8) & 0xFF);
    rtcp[3] = static_cast<uint8_t>(words & 0xFF);

    // Receiver SSRC (10002), Sender SSRC (2)
    rtcp[4] = 0x00;
    rtcp[5] = 0x00;
    rtcp[6] = 0x27;
    rtcp[7] = 0x12;
    rtcp[8] = 0x00;
    rtcp[9] = 0x00;
    rtcp[10] = 0x00;
    rtcp[11] = 0x02;

    // 'CAST'
    rtcp[12] = 'C';
    rtcp[13] = 'A';
    rtcp[14] = 'S';
    rtcp[15] = 'T';
    rtcp[16] = static_cast<uint8_t>(frame_id > 0 ? (frame_id - 1) & 0xFF : 0);
    rtcp[17] = static_cast<uint8_t>(count);
    rtcp[18] = 0x01;
    rtcp[19] = 0x90;  // 400ms delay

    for (size_t i = 0; i < count; ++i) {
      size_t off = 20 + i * 4;
      rtcp[off] = static_cast<uint8_t>(frame_id & 0xFF);
      rtcp[off + 1] = static_cast<uint8_t>((packets[i] >> 8) & 0xFF);
      rtcp[off + 2] = static_cast<uint8_t>(packets[i] & 0xFF);
      rtcp[off + 3] = 0x00;
    }

    std::lock_guard<std::mutex> lock(sender_mutex_);
    sendto(ufd,
           reinterpret_cast<const char*>(rtcp.data()),
           rtcp.size(),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

  void TriggerPictureLossIndicator() {
    const int ufd = udp_fd_.load();
    if (!has_sender_.load() || ufd < 0) return;
    ApplySimulatedJitter();

    uint8_t pli[12] = {
        0x81,
        206,
        0x00,
        0x02,
        0x00,
        0x00,
        0x27,
        0x12,  // Receiver SSRC 10002
        0x00,
        0x00,
        0x00,
        0x02  // Sender SSRC 2
    };
    std::lock_guard<std::mutex> lock(sender_mutex_);
    sendto(ufd,
           reinterpret_cast<const char*>(pli),
           sizeof(pli),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

  nlohmann::json BuildSummaryJson() {
    NegotiatedSessionConfig sess_cfg;
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      sess_cfg = negotiated_session_;
    }

    StreamSyncState audio_sync_copy;
    StreamSyncState video_sync_copy;
    std::vector<double> sr_skew_samples;
    {
      std::lock_guard<std::mutex> lock(sync_mutex_);
      audio_sync_copy = audio_sync_;
      video_sync_copy = video_sync_;
      sr_skew_samples = sr_skew_samples_ms_;
    }

    DecodeMetrics metrics_copy;
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_copy = decode_metrics_;
    }

    // Resolve any pre-SR flash/tone events that fired before Frame 0 SR landed.
    for (auto& ev : metrics_copy.video_flashes) {
      if (!ev.has_playout && video_sync_copy.has_lip_sync) {
        ev.playout_us = video_sync_copy.GetPlayoutTimeUs(ev.rtp_ts, ev.playout_delay_ms);
        ev.has_playout = true;
      }
    }
    for (auto& ev : metrics_copy.audio_tones) {
      if (!ev.has_playout && audio_sync_copy.has_lip_sync) {
        ev.playout_us = audio_sync_copy.GetPlayoutTimeUs(ev.rtp_ts, ev.playout_delay_ms);
        ev.has_playout = true;
      }
    }

    const SkewStats sr_stats = ComputeSkewStats(sr_skew_samples);
    const std::vector<double> fb_pairs_ms =
        PairFlashBeepEvents(metrics_copy.video_flashes, metrics_copy.audio_tones);
    const SkewStats fb_stats = ComputeSkewStats(fb_pairs_ms);

    nlohmann::json j;
    j["tls_port"] = tls_port_.load();
    j["udp_port"] = udp_port_.load();
    j["decode_enabled"] = decode_enabled_.load();

    j["negotiated"] = {
        {"audio_codec", sess_cfg.audio.codec_name},
        {"audio_ssrc", sess_cfg.audio.ssrc},
        {"audio_payload_type", sess_cfg.audio.payload_type},
        {"audio_sample_rate", sess_cfg.audio.sample_rate},
        {"audio_channels", sess_cfg.audio.channels},
        {"audio_has_keys", sess_cfg.audio.has_keys},
        {"video_codec", sess_cfg.video.codec_name},
        {"video_ssrc", sess_cfg.video.ssrc},
        {"video_payload_type", sess_cfg.video.payload_type},
        {"video_has_keys", sess_cfg.video.has_keys},
    };

    j["network"] = {
        {"udp_packets_received", packets_received_.load()},
        {"video_packets_received", video_packets_received_.load()},
        {"audio_packets_received", audio_packets_received_.load()},
        {"packets_dropped", packets_dropped_.load()},
        {"non_loopback_packets", non_loopback_packets_.load()},
    };

    j["audio"] = {
        {"frames_assembled", audio_frames_assembled_.load()},
        {"frames_decoded", metrics_copy.audio_frames_decoded},
        {"decrypt_failures", metrics_copy.audio_decrypt_failures},
        {"decode_failures", metrics_copy.audio_decode_failures},
        {"decoded_pcm_samples_per_ch", metrics_copy.decoded_pcm_samples_per_ch},
        {"missing_frames", audio_missing_frames_.load()},
        {"rtp_step_checks", metrics_copy.audio_rtp_step_checks},
        {"rtp_step_errors", metrics_copy.audio_rtp_step_errors},
        {"rtp_step_max_abs_error_ticks", metrics_copy.audio_rtp_step_max_abs_error_ticks},
        {"rtp_regressions", audio_ts_regressions_.load()},
        {"sr_count", audio_sync_copy.sr_count},
        {"playout_delay_ms", audio_sync_copy.target_delay_ms},
    };

    j["video"] = {
        {"frames_assembled", video_frames_assembled_.load()},
        {"frames_decoded", metrics_copy.video_frames_decoded},
        {"decrypt_failures", metrics_copy.video_decrypt_failures},
        {"decode_failures", metrics_copy.video_decode_failures},
        {"missing_frames", video_missing_frames_.load()},
        {"missing_reference_frames", metrics_copy.video_missing_ref_frames},
        {"sr_count", video_sync_copy.sr_count},
        {"playout_delay_ms", video_sync_copy.target_delay_ms},
    };

    j["av_sync"] = {
        {"sr_playout_skew",
         {{"samples", sr_stats.count},
          {"median_ms", sr_stats.median_ms},
          {"abs_median_ms", sr_stats.abs_median_ms},
          {"p95_ms", sr_stats.p95_ms},
          {"max_ms", sr_stats.max_ms}}},
        {"flash_beep",
         {{"video_flashes", metrics_copy.video_flashes.size()},
          {"audio_tones", metrics_copy.audio_tones.size()},
          {"paired_events", fb_stats.count},
          {"median_ms", fb_stats.median_ms},
          {"abs_median_ms", fb_stats.abs_median_ms},
          {"p95_ms", fb_stats.p95_ms},
          {"max_ms", fb_stats.max_ms}}},
    };

    return j;
  }

 private:
  struct DecodeWorkItem {
    enum class Kind { kConfigureSession, kFrame };
    Kind kind = Kind::kFrame;
    uint64_t generation = 0;
    NegotiatedSessionConfig session_cfg;
    CompletedFrame frame;
  };

  void FinalizeAndReportSummary() {
    const nlohmann::json summary = BuildSummaryJson();
    LOG_INFO << "[FakeReceiver] Summary: " << summary.dump();
    if (!summary_json_path_.empty()) {
      try {
        std::ofstream out(summary_json_path_, std::ios::out | std::ios::trunc);
        if (out.is_open()) {
          out << summary.dump(2) << "\n";
          LOG_INFO << "[FakeReceiver] Wrote summary JSON to " << summary_json_path_;
        } else {
          LOG_WARN << "[FakeReceiver] Could not open summary JSON path: " << summary_json_path_;
        }
      } catch (...) {
        LOG_WARN << "[FakeReceiver] Failed writing summary JSON to " << summary_json_path_;
      }
    }
  }

  void ApplySimulatedJitter() {
    int min_j = jitter_min_ms_.load();
    int max_j = jitter_max_ms_.load();
    if (max_j > 0) {
      int delay = min_j;
      if (max_j > min_j) {
        thread_local std::mt19937 jitter_rng(std::random_device{}());
        std::uniform_int_distribution<int> d(min_j, max_j);
        delay = d(jitter_rng);
      }
      if (delay > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
      }
    }
  }

  void SendReceiverReport() {
    const int ufd = udp_fd_.load();
    if (!has_sender_.load() || ufd < 0) return;
    ApplySimulatedJitter();

    uint8_t rtcp[32]{};
    rtcp[0] = 0x81;  // V=2, RC=1
    rtcp[1] = 201;  // RR
    rtcp[2] = 0x00;
    rtcp[3] = 0x07;  // Length = 7 words (32 bytes)
    rtcp[4] = 0x00;
    rtcp[5] = 0x00;
    rtcp[6] = 0x27;
    rtcp[7] = 0x12;  // Receiver SSRC = 10002

    // Report block
    rtcp[8] = 0x00;
    rtcp[9] = 0x00;
    rtcp[10] = 0x00;
    rtcp[11] = 0x02;  // Sender SSRC = 2
    double loss_rate = simulated_loss_rate_.load();
    rtcp[12] = static_cast<uint8_t>(std::clamp(static_cast<int>(loss_rate * 256.0), 0, 255));
    uint32_t dropped = packets_dropped_.load();
    rtcp[13] = static_cast<uint8_t>((dropped >> 16) & 0xFF);
    rtcp[14] = static_cast<uint8_t>((dropped >> 8) & 0xFF);
    rtcp[15] = static_cast<uint8_t>(dropped & 0xFF);

    int max_j = jitter_max_ms_.load();
    int min_j = jitter_min_ms_.load();
    // RFC 3550 RR interarrival jitter is expressed in 90 kHz video RTP timestamp units.
    uint32_t jitter_val = static_cast<uint32_t>((min_j + max_j) / 2) * 90u;
    rtcp[20] = static_cast<uint8_t>((jitter_val >> 24) & 0xFF);
    rtcp[21] = static_cast<uint8_t>((jitter_val >> 16) & 0xFF);
    rtcp[22] = static_cast<uint8_t>((jitter_val >> 8) & 0xFF);
    rtcp[23] = static_cast<uint8_t>(jitter_val & 0xFF);

    std::lock_guard<std::mutex> lock(sender_mutex_);
    sendto(ufd,
           reinterpret_cast<const char*>(rtcp),
           sizeof(rtcp),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

  SSL_CTX* CreateServerContext() {
    SSL_library_init();
    OpenSSL_add_all_algorithms();
    SSL_load_error_strings();

    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return nullptr;

    EVP_PKEY* pkey = EVP_RSA_gen(2048);
    X509* x509 = X509_new();
    if (!pkey || !x509) {
      if (x509) X509_free(x509);
      EVP_PKEY_free(pkey);
      SSL_CTX_free(ctx);
      return nullptr;
    }

    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 31536000L);
    X509_set_pubkey(x509, pkey);

    // OpenSSL 4.0 types this accessor as returning const X509_NAME*. The cert
    // was just created by X509_new() and is owned solely here, so dropping the
    // const to populate the subject is safe.
    X509_NAME* name = const_cast<X509_NAME*>(X509_get_subject_name(x509));
    X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, (unsigned char*)"US", -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (unsigned char*)"Google Inc", -1, -1, 0);
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC, (unsigned char*)"Fake Cast Receiver", -1, -1, 0);
    X509_set_issuer_name(x509, name);

    const bool cert_installed = X509_sign(x509, pkey, EVP_sha256()) > 0 &&
                                SSL_CTX_use_certificate(ctx, x509) > 0 &&
                                SSL_CTX_use_PrivateKey(ctx, pkey) > 0;

    X509_free(x509);
    EVP_PKEY_free(pkey);

    if (!cert_installed) {
      LOG_ERROR << "Fake receiver failed to create its TLS certificate";
      SSL_CTX_free(ctx);
      return nullptr;
    }

    return ctx;
  }

  bool WriteExact(SSL* ssl, const uint8_t* buf, size_t len) {
    size_t written = 0;
    while (written < len) {
      int r = SSL_write(ssl, buf + written, static_cast<int>(len - written));
      if (r <= 0) return false;
      written += r;
    }
    return true;
  }

  bool ReadExact(SSL* ssl, uint8_t* buf, size_t len) {
    size_t read_bytes = 0;
    while (read_bytes < len) {
      int r = SSL_read(ssl, buf + read_bytes, static_cast<int>(len - read_bytes));
      if (r <= 0) return false;
      read_bytes += r;
    }
    return true;
  }

  void SendCastMsg(SSL* ssl, const std::string& ns, const std::string& payload,
                   const std::string& src, const std::string& dest) {
    proto::CastMessage msg;
    msg.set_protocol_version(proto::CastMessage::CASTV2_1_0);
    msg.set_source_id(src);
    msg.set_destination_id(dest);
    msg.set_namespace_(ns);
    msg.set_payload_type(proto::CastMessage::STRING);
    msg.set_payload_utf8(payload);

    std::string s;
    msg.SerializeToString(&s);
    uint32_t len = static_cast<uint32_t>(s.size());
    uint8_t hdr[4];
    hdr[0] = static_cast<uint8_t>((len >> 24) & 0xFF);
    hdr[1] = static_cast<uint8_t>((len >> 16) & 0xFF);
    hdr[2] = static_cast<uint8_t>((len >> 8) & 0xFF);
    hdr[3] = static_cast<uint8_t>(len & 0xFF);
    std::vector<uint8_t> pkt(4 + len);
    std::memcpy(pkt.data(), hdr, 4);
    std::memcpy(pkt.data() + 4, s.data(), len);
    WriteExact(ssl, pkt.data(), pkt.size());
  }

  void HandleOffer(const nlohmann::json& j, nlohmann::json* send_indexes_out,
                   nlohmann::json* ssrcs_out, bool* offer_adaptive_delay_out) {
    NegotiatedSessionConfig cfg;
    cfg.audio.ssrc = 1;
    cfg.audio.payload_type = 127;
    cfg.audio.codec_name = "opus";
    cfg.video.ssrc = 2;
    cfg.video.payload_type = 96;
    cfg.video.codec_name = "h264";

    nlohmann::json send_indexes = nlohmann::json::array();
    nlohmann::json ssrcs = nlohmann::json::array();
    bool saw_adaptive_ext = false;

    if (j.contains("offer") && j["offer"].is_object() && j["offer"].contains("supportedStreams") &&
        j["offer"]["supportedStreams"].is_array()) {
      int stream_num = 0;
      for (const auto& st : j["offer"]["supportedStreams"]) {
        if (!st.is_object()) continue;
        const std::string st_type = st.value("type", "");
        const int idx = st.value("index", stream_num);
        send_indexes.push_back(idx);
        ssrcs.push_back(10001 + stream_num);
        ++stream_num;

        if (st.contains("rtpExtensions") && st["rtpExtensions"].is_array()) {
          for (const auto& ext : st["rtpExtensions"]) {
            if (ext.is_string() && ext.get<std::string>() == "adaptive_playout_delay") {
              saw_adaptive_ext = true;
            }
          }
        }

        const std::string key_hex = st.value("aesKey", "");
        const std::string iv_hex = st.value("aesIvMask", "");
        if (st_type == "audio_source") {
          cfg.audio.negotiated = true;
          cfg.audio.codec_name = st.value("codecName", "opus");
          cfg.audio.ssrc = st.value("ssrc", 1u);
          cfg.audio.payload_type = static_cast<uint8_t>(st.value("rtpPayloadType", 127));
          cfg.audio.sample_rate = st.value("samplingRate", 48000);
          cfg.audio.channels = st.value("channels", 2);
          cfg.audio.target_delay_ms = st.value("targetDelay", 200);
          if (MirroringNegotiator::HexToBytes(
                  key_hex, cfg.audio.aes_key.data(), cfg.audio.aes_key.size()) &&
              MirroringNegotiator::HexToBytes(
                  iv_hex, cfg.audio.aes_iv_mask.data(), cfg.audio.aes_iv_mask.size())) {
            cfg.audio.has_keys = true;
          }
        } else if (st_type == "video_source") {
          cfg.video.negotiated = true;
          cfg.video.codec_name = st.value("codecName", "h264");
          cfg.video.ssrc = st.value("ssrc", 2u);
          cfg.video.payload_type = static_cast<uint8_t>(st.value("rtpPayloadType", 96));
          cfg.video.target_delay_ms = st.value("targetDelay", 200);
          if (MirroringNegotiator::HexToBytes(
                  key_hex, cfg.video.aes_key.data(), cfg.video.aes_key.size()) &&
              MirroringNegotiator::HexToBytes(
                  iv_hex, cfg.video.aes_iv_mask.data(), cfg.video.aes_iv_mask.size())) {
            cfg.video.has_keys = true;
          }
        }
      }
    }

    if (send_indexes.empty()) {
      send_indexes = nlohmann::json::array({0, 1});
      ssrcs = nlohmann::json::array({10001, 10002});
    }
    *send_indexes_out = std::move(send_indexes);
    *ssrcs_out = std::move(ssrcs);
    *offer_adaptive_delay_out = saw_adaptive_ext;

    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      cfg.generation = ++session_generation_;
      negotiated_session_ = cfg;
    }

    if (decode_enabled_.load()) {
      DecodeWorkItem item;
      item.kind = DecodeWorkItem::Kind::kConfigureSession;
      item.generation = cfg.generation;
      item.session_cfg = cfg;
      std::lock_guard<std::mutex> lock(decode_mutex_);
      decode_queue_.push_back(std::move(item));
      decode_cv_.notify_one();
    }
  }

  void TlsServerLoop() {
    SSL_CTX* ctx = CreateServerContext();
    if (!ctx) {
      running_ = false;
      return;
    }

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
      LOG_ERROR << "Fake receiver failed to create TLS socket (" << SocketErrorString() << ")";
      SSL_CTX_free(ctx);
      running_ = false;
      return;
    }
    server_fd_.store(sfd);
    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#if defined(SO_REUSEPORT)
    setsockopt(sfd, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(tls_port_.load());
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(sfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      LOG_ERROR << "Fake receiver failed to bind TLS port " << tls_port_.load() << " ("
                << SocketErrorString() << ")";
      close(sfd);
      server_fd_.store(-1);
      SSL_CTX_free(ctx);
      running_ = false;
      return;
    }

    socklen_t slen = sizeof(addr);
    getsockname(sfd, reinterpret_cast<struct sockaddr*>(&addr), &slen);
    tls_port_.store(ntohs(addr.sin_port));

    listen(sfd, 5);
    is_ready_ = true;

    while (running_.load()) {
      struct sockaddr_in client_addr{};
      socklen_t clen = sizeof(client_addr);
      int client_fd = accept(sfd, reinterpret_cast<struct sockaddr*>(&client_addr), &clen);
      if (client_fd < 0) {
        if (!running_.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      if (!running_.load()) {
        close(client_fd);
        break;
      }

      char client_ip[INET_ADDRSTRLEN]{};
      inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));
      if (std::string(client_ip) != "127.0.0.1") {
        non_loopback_packets_++;
      }

      current_client_fd_.store(client_fd);

      SSL* ssl = SSL_new(ctx);
      if (!ssl || SSL_set_fd(ssl, client_fd) <= 0) {
        if (ssl) SSL_free(ssl);
        current_client_fd_.store(-1);
        close(client_fd);
        continue;
      }

      if (SSL_accept(ssl) <= 0) {
        SSL_free(ssl);
        current_client_fd_.store(-1);
        close(client_fd);
        continue;
      }

      LOG_INFO << "[FakeReceiver] Client connected via TLS from " << client_ip << "!";

      uint8_t len_buf[4];
      while (running_.load()) {
        if (!ReadExact(ssl, len_buf, 4)) break;

        uint32_t msg_len =
            (static_cast<uint32_t>(len_buf[0]) << 24) | (static_cast<uint32_t>(len_buf[1]) << 16) |
            (static_cast<uint32_t>(len_buf[2]) << 8) | static_cast<uint32_t>(len_buf[3]);
        if (msg_len == 0 || msg_len > 1024u * 1024u) {
          LOG_WARN << "[FakeReceiver] Rejecting invalid CastMessage length: " << msg_len;
          break;
        }

        std::vector<uint8_t> body(msg_len);
        if (!ReadExact(ssl, body.data(), msg_len)) break;

        proto::CastMessage in_msg;
        if (in_msg.ParseFromArray(body.data(), static_cast<int>(msg_len))) {
          std::string ns = in_msg.namespace_();
          std::string payload = in_msg.payload_utf8();

          if (ns == kNamespaceHeartbeat) {
            SendCastMsg(ssl,
                        kNamespaceHeartbeat,
                        "{\"type\":\"PONG\"}",
                        in_msg.destination_id(),
                        in_msg.source_id());
          } else if (ns == kNamespaceReceiver) {
            try {
              auto j = nlohmann::json::parse(payload);
              std::string type = j.value("type", "");
              int req_id = j.value("requestId", 1);

              if (type == "GET_STATUS") {
                nlohmann::json status;
                status["responseType"] = "RECEIVER_STATUS";
                status["requestId"] = req_id;
                status["status"]["applications"] = nlohmann::json::array();
                status["status"]["volume"]["level"] = 1.0;
                status["status"]["volume"]["muted"] = false;
                SendCastMsg(
                    ssl, kNamespaceReceiver, status.dump(), "receiver-0", in_msg.source_id());
              } else if (type == "LAUNCH") {
                std::string app_id = j.value("appId", "0F5096E8");
                nlohmann::json status;
                status["responseType"] = "RECEIVER_STATUS";
                status["requestId"] = req_id;
                nlohmann::json app;
                app["appId"] = app_id;
                app["displayName"] = "Chrome Mirroring";
                app["sessionId"] = "fake-session-987654";
                app["transportId"] = "fake-transport-123456";
                app["isIdleScreen"] = false;
                status["status"]["applications"] = nlohmann::json::array({app});
                status["status"]["volume"]["level"] = 1.0;
                status["status"]["volume"]["muted"] = false;

                LOG_INFO << "[FakeReceiver] App " << app_id
                         << " LAUNCHED -> returning RECEIVER_STATUS";
                SendCastMsg(
                    ssl, kNamespaceReceiver, status.dump(), "receiver-0", in_msg.source_id());
              } else if (type == "STOP") {
                nlohmann::json status;
                status["responseType"] = "RECEIVER_STATUS";
                status["requestId"] = req_id;
                status["status"]["applications"] = nlohmann::json::array();
                status["status"]["volume"]["level"] = 1.0;
                status["status"]["volume"]["muted"] = false;

                LOG_INFO << "[FakeReceiver] STOP received -> returning to idle";
                SendCastMsg(
                    ssl, kNamespaceReceiver, status.dump(), "receiver-0", in_msg.source_id());
              }
            } catch (...) {}
          } else if (ns == kNamespaceWebrtc) {
            try {
              auto j = nlohmann::json::parse(payload);
              std::string type = j.value("type", "");
              int seq = j.value("seqNum", 1001);

              if (type == "OFFER") {
                const uint16_t uport = udp_port_.load();
                nlohmann::json send_indexes;
                nlohmann::json ssrcs;
                bool offer_adaptive_delay = false;
                HandleOffer(j, &send_indexes, &ssrcs, &offer_adaptive_delay);

                LOG_INFO << "[FakeReceiver] OFFER received! Replying with ANSWER on UDP port "
                         << uport;
                nlohmann::json ans;
                ans["type"] = "ANSWER";
                ans["seqNum"] = seq;
                ans["result"] = "ok";
                ans["answer"]["castMode"] = "mirroring";
                ans["answer"]["udpPort"] = uport;
                ans["answer"]["sendIndexes"] = send_indexes;
                ans["answer"]["ssrcs"] = ssrcs;
                ans["answer"]["constraints"]["video"]["maxDimensions"] = {
                    {"width", 1920}, {"height", 1080}, {"frameRate", "60/1"}};
                if (offer_adaptive_delay) {
                  ans["answer"]["rtpExtensions"] =
                      nlohmann::json::array({"adaptive_playout_delay"});
                }

                SendCastMsg(
                    ssl, kNamespaceWebrtc, ans.dump(), in_msg.destination_id(), in_msg.source_id());
              }
            } catch (...) {}
          }
        }
      }

      SSL_shutdown(ssl);
      SSL_free(ssl);
      // Cleared before close(): Stop() reads this to interrupt the handshake, and a
      // closed descriptor number can already belong to another thread's socket.
      current_client_fd_.store(-1);
      close(client_fd);
    }

    SSL_CTX_free(ctx);
  }

  void ProcessRtcpDatagram(const uint8_t* buf, size_t len,
                           std::chrono::steady_clock::time_point steady_arrival,
                           std::chrono::system_clock::time_point wall_arrival) {
    size_t off = 0;
    while (off + 4 <= len) {
      const uint8_t b0 = buf[off];
      if (((b0 >> 6) & 0x03) != 2) break;
      const uint8_t pt = buf[off + 1];
      const uint16_t words = ReadBe16(buf + off + 2);
      const size_t block_len = (static_cast<size_t>(words) + 1) * 4;
      if (off + block_len > len) break;
      if (pt == 200 && block_len >= 28) {
        HandleSenderReport(buf + off, steady_arrival, wall_arrival);
      }
      off += block_len;
    }
  }

  // RTCP Sender Report (PT 200, RFC 3550 layout) riding the media 5-tuple.
  // Feeds both the legacy 5-second SR NTP offset probe and per-stream
  // ClockDriftSmoother instances for GetPlayoutTime(rtp_ts) & A/V skew tracking.
  void HandleSenderReport(const uint8_t* buf, std::chrono::steady_clock::time_point steady_arrival,
                          std::chrono::system_clock::time_point wall_arrival) {
    const uint32_t ssrc = ReadBe32(buf + 4);
    const uint32_t ntp_sec = ReadBe32(buf + 8);
    const uint32_t ntp_frac = ReadBe32(buf + 12);
    const uint32_t sr_rtp = ReadBe32(buf + 16);

    const int64_t unix_sec = static_cast<int64_t>(ntp_sec) - 2208988800LL;
    const int64_t frac_us =
        static_cast<int64_t>((static_cast<uint64_t>(ntp_frac) * 1000000ULL + (1ULL << 31)) >> 32);
    const int64_t sr_ntp_unix_us = unix_sec * 1000000LL + frac_us;

    {
      std::lock_guard<std::mutex> lock(sync_mutex_);
      if (!shared_ntp_origin_set_) {
        shared_ntp_origin_us_ = sr_ntp_unix_us;
        shared_steady_origin_ = steady_arrival;
        shared_ntp_origin_set_ = true;
      }
      const int64_t local_rel_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                       steady_arrival - shared_steady_origin_)
                                       .count();
      const int64_t sr_ntp_rel_us = sr_ntp_unix_us - shared_ntp_origin_us_;

      if (ssrc == audio_sync_.ssrc || ssrc == 1) {
        audio_sync_.UpdateFromSr(steady_arrival, local_rel_us, sr_ntp_rel_us, sr_rtp);
      } else if (ssrc == video_sync_.ssrc || ssrc == 2) {
        video_sync_.UpdateFromSr(steady_arrival, local_rel_us, sr_ntp_rel_us, sr_rtp);
      }

      if (audio_sync_.has_lip_sync && video_sync_.has_lip_sync &&
          sr_skew_samples_ms_.size() < kMaxSrSkewSamples) {
        const double skew_ms =
            (audio_sync_.GetImpliedOriginPlayoutUs() - video_sync_.GetImpliedOriginPlayoutUs()) /
            1000.0;
        sr_skew_samples_ms_.push_back(skew_ms);
      }
    }

    const double sr_ntp_us_f = (static_cast<double>(ntp_sec) - 2208988800.0) * 1e6 +
                               static_cast<double>(ntp_frac) * 1e6 / 4294967296.0;
    const double arrival_us = std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(
                                  wall_arrival.time_since_epoch())
                                  .count();

    SrProbe* probe = (ssrc == 1) ? &sr_audio_probe_ : (ssrc == 2) ? &sr_video_probe_ : nullptr;
    if (probe) {
      probe->offset_sum_us += sr_ntp_us_f - arrival_us;
      probe->count++;
    }

    if (last_sr_log_.time_since_epoch().count() == 0) {
      last_sr_log_ = steady_arrival;
    } else if (steady_arrival - last_sr_log_ >= std::chrono::seconds(5)) {
      if (sr_audio_probe_.count > 0 && sr_video_probe_.count > 0) {
        const double audio_ms = sr_audio_probe_.offset_sum_us / sr_audio_probe_.count / 1000.0;
        const double video_ms = sr_video_probe_.offset_sum_us / sr_video_probe_.count / 1000.0;
        std::string regressions =
            ", audio ts regressions: " + std::to_string(audio_ts_regressions_.load());
        const uint32_t largest_reg = largest_audio_ts_regression_samples_.load();
        if (audio_ts_regressions_.load() > 0) {
          regressions += " (largest " + std::to_string(largest_reg * 1000.0 / 48000.0) + " ms)";
        }
        LOG_INFO << "SR NTP offset: audio " << audio_ms << " ms over " << sr_audio_probe_.count
                 << " SRs, video " << video_ms << " ms over " << sr_video_probe_.count
                 << " SRs, delta " << (audio_ms - video_ms) << " ms" << regressions;
      }
      sr_audio_probe_ = SrProbe{};
      sr_video_probe_ = SrProbe{};
      last_sr_log_ = steady_arrival;
    }
  }

  void UdpMediaLoop() {
    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) {
      running_ = false;
      return;
    }
    int rcv_buf = 4 * 1024 * 1024;
    setsockopt(
        ufd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv_buf), sizeof(rcv_buf));
    udp_fd_.store(ufd);
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(udp_port_.load());
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(ufd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      LOG_ERROR << "Fake receiver failed to bind UDP port " << udp_port_.load() << " ("
                << SocketErrorString() << ")";
      close(ufd);
      udp_fd_.store(-1);
      running_ = false;
      return;
    }

    socklen_t ulen = sizeof(addr);
    getsockname(ufd, reinterpret_cast<struct sockaddr*>(&addr), &ulen);
    udp_port_.store(ntohs(addr.sin_port));
    udp_ready_ = true;

    uint8_t buf[4096];
    uint32_t loop_count = 0;
    std::mt19937 rng(1337);
    std::uniform_real_distribution<double> dist(0.0, 1.0);

    NegotiatedSessionConfig active_cfg;
    active_cfg.audio.ssrc = 1;
    active_cfg.audio.payload_type = 127;
    active_cfg.video.ssrc = 2;
    active_cfg.video.payload_type = 96;
    uint64_t active_generation = 0;
    FrameAssembler audio_assembler;
    FrameAssembler video_assembler;

    while (running_.load()) {
      struct sockaddr_in saddr{};
      socklen_t slen = sizeof(saddr);
      ssize_t r = recvfrom(ufd,
                           reinterpret_cast<char*>(buf),
                           sizeof(buf),
                           0,
                           reinterpret_cast<struct sockaddr*>(&saddr),
                           &slen);
      if (r > 0) {
        const auto steady_arrival = std::chrono::steady_clock::now();
        const auto wall_arrival = std::chrono::system_clock::now();

        {
          std::lock_guard<std::mutex> lock(config_mutex_);
          if (session_generation_ != active_generation) {
            active_cfg = negotiated_session_;
            active_generation = active_cfg.generation;
            audio_assembler.Reset();
            video_assembler.Reset();
            std::lock_guard<std::mutex> slock(sync_mutex_);
            shared_steady_origin_ = steady_arrival;
            shared_ntp_origin_set_ = false;
            shared_ntp_origin_us_ = 0;
            audio_sync_.Reset(active_cfg.audio.ssrc,
                              active_cfg.audio.sample_rate,
                              active_cfg.audio.target_delay_ms);
            video_sync_.Reset(active_cfg.video.ssrc, 90000, active_cfg.video.target_delay_ms);
            sr_skew_samples_ms_.clear();
          }
        }

        {
          std::lock_guard<std::mutex> lock(sender_mutex_);
          sender_addr_ = saddr;
          has_sender_ = true;
        }

        char src_ip[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &saddr.sin_addr, src_ip, sizeof(src_ip));
        if (std::string(src_ip) != "127.0.0.1") {
          non_loopback_packets_++;
        }

        double loss_rate = simulated_loss_rate_.load();
        bool is_rtp = (r >= 12 && (buf[1] & 0x7F) == 96);
        if (loss_rate > 0.0 && dist(rng) < loss_rate) {
          packets_dropped_++;
          if (is_rtp && r >= 19) {
            uint8_t fid = buf[13];
            uint16_t pid = (static_cast<uint16_t>(buf[14]) << 8) | buf[15];
            TriggerNackBurst(fid, {pid});
          }
          continue;
        }

        packets_received_++;
        const uint8_t payload_type = (r >= 2) ? static_cast<uint8_t>(buf[1] & 0x7F) : 0;
        const bool is_video_pt =
            (r >= 12) && (payload_type == 96 || (active_cfg.video.negotiated &&
                                                 payload_type == active_cfg.video.payload_type));
        const bool is_audio_pt =
            (r >= 12) && (payload_type == 127 || (active_cfg.audio.negotiated &&
                                                  payload_type == active_cfg.audio.payload_type));
        if (is_video_pt) {
          video_packets_received_++;
        }
        if (is_audio_pt) {
          audio_packets_received_++;
        }

        if (r >= 28 && buf[1] == 200) {
          ProcessRtcpDatagram(buf, static_cast<size_t>(r), steady_arrival, wall_arrival);
        }

        if (r >= 12 && (is_video_pt || is_audio_pt)) {
          const uint32_t ssrc = ReadBe32(buf + 8);
          const uint32_t rtp_ts = ReadBe32(buf + 4);
          const bool is_audio = is_audio_pt;

          // Audio timeline regression check (reported in the SR NTP line).
          if (payload_type == 127 || ssrc == 1) {
            if (audio_ts_valid_) {
              const int32_t step = static_cast<int32_t>(rtp_ts - prev_audio_rtp_ts_);
              if (step < 0) {
                audio_ts_regressions_++;
                const uint32_t reg_samples = prev_audio_rtp_ts_ - rtp_ts;
                uint32_t prev_max = largest_audio_ts_regression_samples_.load();
                while (reg_samples > prev_max &&
                       !largest_audio_ts_regression_samples_.compare_exchange_weak(prev_max,
                                                                                   reg_samples)) {}
              }
            }
            prev_audio_rtp_ts_ = rtp_ts;
            audio_ts_valid_ = true;
          }

          if (is_audio || ssrc == 2) {
            const double rate = is_audio ? 48000.0 : 90000.0;
            const double arrival_us =
                std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(
                    steady_arrival.time_since_epoch())
                    .count();
            StreamProbe& probe = is_audio ? audio_probe_ : video_probe_;
            probe.offset_sum_us += arrival_us - (static_cast<double>(rtp_ts) * 1e6 / rate);
            probe.packets++;
            if (last_probe_log_.time_since_epoch().count() == 0) {
              last_probe_log_ = steady_arrival;
            } else if (steady_arrival - last_probe_log_ >= std::chrono::seconds(5)) {
              if (audio_probe_.packets > 0 && video_probe_.packets > 0) {
                const double audio_ms = audio_probe_.offset_sum_us / audio_probe_.packets / 1000.0;
                const double video_ms = video_probe_.offset_sum_us / video_probe_.packets / 1000.0;
                LOG_INFO << "A/V epoch delta: " << (audio_ms - video_ms) << " ms (audio offset "
                         << audio_ms << " ms over " << audio_probe_.packets
                         << " pkts, video offset " << video_ms << " ms over "
                         << video_probe_.packets << " pkts)";
              }
              audio_probe_ = StreamProbe{};
              video_probe_ = StreamProbe{};
              last_probe_log_ = steady_arrival;
            }
          }

          ParsedRtpCastPacket parsed;
          if (decode_enabled_.load() && ParseRtpCastPacket(buf,
                                                           static_cast<size_t>(r),
                                                           active_cfg.audio.payload_type,
                                                           active_cfg.video.payload_type,
                                                           &parsed)) {
            const bool stream_has_keys =
                parsed.is_audio ? active_cfg.audio.has_keys : active_cfg.video.has_keys;
            if (stream_has_keys) {
              bool has_lip_sync = false;
              double playout_us = 0.0;
              {
                std::lock_guard<std::mutex> slock(sync_mutex_);
                StreamSyncState& sync = parsed.is_audio ? audio_sync_ : video_sync_;
                if (parsed.playout_delay_ms > 0) {
                  sync.target_delay_ms = parsed.playout_delay_ms;
                }
                if (sync.has_lip_sync) {
                  has_lip_sync = true;
                  playout_us = sync.GetPlayoutTimeUs(parsed.rtp_timestamp, parsed.playout_delay_ms);
                }
              }

              std::vector<CompletedFrame> ready_frames;
              FrameAssembler& assembler = parsed.is_audio ? audio_assembler : video_assembler;
              assembler.AddPacket(parsed,
                                  active_generation,
                                  has_lip_sync,
                                  playout_us,
                                  steady_arrival,
                                  &ready_frames);

              audio_frames_assembled_.store(audio_assembler.frames_assembled());
              audio_missing_frames_.store(audio_assembler.missing_frames());
              video_frames_assembled_.store(video_assembler.frames_assembled());
              video_missing_frames_.store(video_assembler.missing_frames());

              if (!ready_frames.empty()) {
                std::lock_guard<std::mutex> dlock(decode_mutex_);
                for (auto& cf : ready_frames) {
                  DecodeWorkItem item;
                  item.kind = DecodeWorkItem::Kind::kFrame;
                  item.generation = active_generation;
                  item.frame = std::move(cf);
                  decode_queue_.push_back(std::move(item));
                }
                decode_cv_.notify_one();
              }
            }
          }
        }

        loop_count++;
        if (loop_count % 30 == 0) {
          SendReceiverReport();
        }
      } else {
        if (!running_.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }

    // Flush any remaining ordered frames waiting in assemblers at UDP shutdown.
    if (decode_enabled_.load()) {
      std::vector<CompletedFrame> tail_frames;
      audio_assembler.FlushReady(&tail_frames);
      video_assembler.FlushReady(&tail_frames);
      audio_frames_assembled_.store(audio_assembler.frames_assembled());
      audio_missing_frames_.store(audio_assembler.missing_frames());
      video_frames_assembled_.store(video_assembler.frames_assembled());
      video_missing_frames_.store(video_assembler.missing_frames());
      if (!tail_frames.empty()) {
        std::lock_guard<std::mutex> dlock(decode_mutex_);
        for (auto& cf : tail_frames) {
          DecodeWorkItem item;
          item.kind = DecodeWorkItem::Kind::kFrame;
          item.generation = active_generation;
          item.frame = std::move(cf);
          decode_queue_.push_back(std::move(item));
        }
        decode_cv_.notify_one();
      }
    }
  }

  void DecodeLoop() {
    AudioDecoderEngine audio_dec;
    VideoDecoderEngine video_dec;
    uint64_t current_gen = 0;

    while (true) {
      DecodeWorkItem item;
      {
        std::unique_lock<std::mutex> lock(decode_mutex_);
        decode_cv_.wait(lock, [this]() { return !decode_queue_.empty() || decode_stop_; });
        if (decode_queue_.empty() && decode_stop_) {
          break;
        }
        item = std::move(decode_queue_.front());
        decode_queue_.pop_front();
      }

      if (item.kind == DecodeWorkItem::Kind::kConfigureSession) {
        video_dec.Flush(&decode_metrics_, &metrics_mutex_);
        current_gen = item.generation;
        if (item.session_cfg.audio.has_keys) {
          audio_dec.Configure(item.session_cfg.audio);
        } else {
          audio_dec.Reset();
        }
        if (item.session_cfg.video.has_keys) {
          video_dec.Configure(item.session_cfg.video);
        } else {
          video_dec.Reset();
        }
        continue;
      }

      if (item.generation != current_gen) {
        continue;
      }
      if (item.frame.is_audio) {
        audio_dec.Process(item.frame, &decode_metrics_, &metrics_mutex_);
      } else {
        video_dec.Process(item.frame, &decode_metrics_, &metrics_mutex_);
      }
    }

    video_dec.Flush(&decode_metrics_, &metrics_mutex_);
  }

  std::atomic<uint16_t> tls_port_{8009};
  std::atomic<uint16_t> udp_port_{33533};
  std::string bound_ip_ = "127.0.0.1";
  std::atomic<bool> running_{false};
  std::atomic<bool> is_ready_{false};
  std::atomic<bool> udp_ready_{false};
  std::atomic<bool> decode_enabled_{true};
  std::atomic<bool> summary_finalized_{false};
  std::string summary_json_path_;
  // fd of the client the TLS thread is serving, so Stop() can shutdown() it out
  // of a blocking SSL_accept/SSL_read.
  std::atomic<int> current_client_fd_{-1};
  std::atomic<uint32_t> packets_received_{0};
  std::atomic<uint32_t> video_packets_received_{0};
  std::atomic<uint32_t> audio_packets_received_{0};
  std::atomic<uint32_t> packets_dropped_{0};
  std::atomic<uint32_t> non_loopback_packets_{0};
  std::atomic<uint64_t> audio_frames_assembled_{0};
  std::atomic<uint64_t> audio_missing_frames_{0};
  std::atomic<uint64_t> video_frames_assembled_{0};
  std::atomic<uint64_t> video_missing_frames_{0};

  std::atomic<double> simulated_loss_rate_{0.0};
  std::atomic<int> jitter_min_ms_{0};
  std::atomic<int> jitter_max_ms_{0};

  // A/V skew probe. RTP timestamps of the audio (SSRC 1) and video (SSRC 2)
  // streams must be stamped from one shared sender clock epoch, so the mean of
  // (arrival - rtp_time) over a window differs between the streams by exactly
  // the A/V offset a receiver would play out. Both means use this process's
  // clock, so transport jitter cancels.
  struct StreamProbe {
    double offset_sum_us = 0.0;
    uint32_t packets = 0;
  };
  StreamProbe audio_probe_;
  StreamProbe video_probe_;
  std::chrono::steady_clock::time_point last_probe_log_{};

  // RTCP Sender Report probe: sum of (SR NTP instant - local arrival instant),
  // i.e. how far in the past the SR's announced instant is when it lands.
  // SSRC 1 = audio, SSRC 2 = video (mirroring_negotiator.cc).
  struct SrProbe {
    double offset_sum_us = 0.0;
    uint32_t count = 0;
  };
  SrProbe sr_audio_probe_;
  SrProbe sr_video_probe_;
  std::chrono::steady_clock::time_point last_sr_log_{};

  // Cumulative audio RTP timestamp regressions (48 kHz samples): a capture-time
  // audio timeline should never step backwards, but an idle->active transition
  // could land a real packet behind the last silence frame's timestamp.
  bool audio_ts_valid_ = false;
  uint32_t prev_audio_rtp_ts_ = 0;
  std::atomic<uint32_t> audio_ts_regressions_{0};
  std::atomic<uint32_t> largest_audio_ts_regression_samples_{0};

  std::mutex config_mutex_;
  NegotiatedSessionConfig negotiated_session_;
  uint64_t session_generation_ = 0;

  std::mutex sync_mutex_;
  std::chrono::steady_clock::time_point shared_steady_origin_{};
  bool shared_ntp_origin_set_ = false;
  int64_t shared_ntp_origin_us_ = 0;
  StreamSyncState audio_sync_;
  StreamSyncState video_sync_;
  std::vector<double> sr_skew_samples_ms_;

  std::mutex decode_mutex_;
  std::condition_variable decode_cv_;
  std::deque<DecodeWorkItem> decode_queue_;
  bool decode_stop_ = false;

  std::mutex metrics_mutex_;
  DecodeMetrics decode_metrics_;

  std::mutex sender_mutex_;
  struct sockaddr_in sender_addr_{};
  std::atomic<bool> has_sender_{false};

  std::atomic<int> server_fd_{-1};
  std::atomic<int> udp_fd_{-1};
  std::thread tls_thread_;
  std::thread udp_thread_;
  std::thread decode_thread_;
};

int main(int argc, char** argv) {
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);
#if !defined(_WIN32)
  std::signal(SIGPIPE, SIG_IGN);
#endif

  LOG_INFO << "===========================================";
  LOG_INFO << "   CastMirror: Standalone Fake Receiver    ";
  LOG_INFO << "===========================================";

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--help" || a == "-h") {
      PrintHelp(argv[0]);
      return 0;
    }
  }

  uint16_t tls_port = 8009;
  uint16_t udp_port = 33533;
  double loss_rate = 0.0;
  int jitter_min = 0;
  int jitter_max = 0;
  bool decode_av_sync = true;
  std::string summary_json_path;
  std::vector<std::string> positionals;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--tls-port" && i + 1 < argc) {
      if (!ParsePort(argv[++i], &tls_port)) {
        LOG_WARN << "Invalid TLS port: " << argv[i];
      }
    } else if (arg == "--udp-port" && i + 1 < argc) {
      if (!ParsePort(argv[++i], &udp_port)) {
        LOG_WARN << "Invalid UDP port: " << argv[i];
      }
    } else if (arg == "--loss" && i + 1 < argc) {
      try {
        loss_rate = std::stod(argv[++i]);
      } catch (...) {}
    } else if (arg == "--jitter-min" && i + 1 < argc) {
      try {
        jitter_min = std::stoi(argv[++i]);
      } catch (...) {}
    } else if (arg == "--jitter-max" && i + 1 < argc) {
      try {
        jitter_max = std::stoi(argv[++i]);
      } catch (...) {}
    } else if (arg == "--decode-av-sync") {
      decode_av_sync = true;
    } else if (arg == "--no-decode-av-sync") {
      decode_av_sync = false;
    } else if ((arg == "--summary-json" || arg == "--json") && i + 1 < argc) {
      summary_json_path = argv[++i];
    } else if (arg.rfind("--", 0) == 0) {
      LOG_WARN << "Unknown option: " << arg;
    } else {
      positionals.push_back(arg);
    }
  }

  if (positionals.size() >= 1 && !ParsePort(positionals[0], &tls_port)) {
    LOG_WARN << "Invalid TLS port: " << positionals[0];
  }
  if (positionals.size() >= 2 && !ParsePort(positionals[1], &udp_port)) {
    LOG_WARN << "Invalid UDP port: " << positionals[1];
  }

  FakeCastReceiver receiver(tls_port, udp_port);
  receiver.SetDecodeEnabled(decode_av_sync);
  if (!summary_json_path.empty()) {
    receiver.SetSummaryJsonPath(summary_json_path);
  }
  if (loss_rate > 0.0) {
    receiver.SetSimulatedLossRate(loss_rate);
  }
  if (jitter_max > 0 || jitter_min > 0) {
    receiver.SetSimulatedJitter(jitter_min, jitter_max);
  }
  if (!receiver.Start()) {
    LOG_ERROR << "Fake Receiver failed to start";
    return 1;
  }

  LOG_INFO << "Fake Receiver ready on 127.0.0.1 (TLS:" << receiver.GetTlsPort()
           << " UDP:" << receiver.GetUdpPort() << "). Press Ctrl+C to terminate.";

  while (!g_terminate.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  LOG_INFO << "Shutting down Fake Receiver on signal...";
  receiver.Stop();

  return 0;
}
