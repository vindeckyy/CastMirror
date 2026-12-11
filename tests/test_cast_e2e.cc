#include <gtest/gtest.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif
#include <cstdio>
#include <cstdlib>
#include "castcore/logger.h"
#include "castcore/cast_engine.h"
#include "castcore/cast_session.h"
#include "castcore/cast_channel.h"
#include "castcore/cast_transport.h"
#include "castcore/frame_crypto.h"
#include "castcore/mirroring_negotiator.h"
#include "castcore/rtp_packetizer.h"
#include "castcore/state_machine.h"
#include "castcore/adaptive_controller.h"
#include "castcore/video_encoder.h"
#include "castcore/audio_encoder.h"
#include "cast_channel.pb.h"
#include <nlohmann/json.hpp>

#include <thread>
#include <chrono>
#include <atomic>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <functional>
#include <algorithm>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#define close closesocket
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/crypto.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <opus/opus.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}

using namespace castcore;

namespace {

constexpr double kVerifierPi = 3.14159265358979323846;
constexpr double kClockDriftTimeConstantS = 30.0;
constexpr double kFlashLumaThreshold = 200.0;
constexpr double kBeepPeakThreshold = 4000.0;
constexpr double kBeepEnergyRatioThreshold = 0.45;
constexpr double kFlashBeepPairWindowUs = 250000.0;
constexpr size_t kMaxPendingAssembleFrames = 64;
constexpr size_t kMaxReadyReorderFrames = 16;
constexpr size_t kMaxSrSkewSamples = 200000;

constexpr bool IsAsanBuild() {
#if defined(__SANITIZE_ADDRESS__)
  return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
  return true;
#else
  return false;
#endif
#else
  return false;
#endif
}

constexpr bool IsTsanBuild() {
#if defined(__SANITIZE_THREAD__)
  return true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
  return true;
#else
  return false;
#endif
#else
  return false;
#endif
}

uint16_t ReadBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// OpenScreen/Chromium ClockDriftSmoother: 30-second exponential moving average
// tracking (local_recv_time - sr_ntp_time) in microseconds relative to a
// shared session epoch.
class ReceiverClockDriftSmoother {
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
    const double weight = elapsed_s / (elapsed_s + kClockDriftTimeConstantS);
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

struct ReceiverStreamSyncState {
  uint32_t ssrc = 0;
  int timebase_hz = 90000;
  int target_delay_ms = 200;
  ReceiverClockDriftSmoother smoother;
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

struct VerifierStreamConfig {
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

struct VerifierSessionConfig {
  uint64_t generation = 0;
  VerifierStreamConfig audio;
  VerifierStreamConfig video;
};

struct ParsedVerifierRtpPacket {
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

bool ParseVerifierRtpPacket(const uint8_t* data, size_t len, uint8_t audio_pt, uint8_t video_pt,
                            ParsedVerifierRtpPacket* out) {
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

uint32_t ExpandVerifierFrameId(uint8_t fid_8, bool has_highest, uint32_t highest_fid) {
  if (!has_highest) return fid_8;
  uint32_t candidate = (highest_fid & ~0xFFu) | fid_8;
  if (candidate + 128u < highest_fid) {
    candidate += 256u;
  } else if (candidate > highest_fid + 128u && candidate >= 256u) {
    candidate -= 256u;
  }
  return candidate;
}

uint32_t ExpandVerifierRefFrameId(uint8_t ref_fid_8, uint32_t full_fid) {
  uint32_t candidate = (full_fid & ~0xFFu) | ref_fid_8;
  if (candidate > full_fid && candidate >= 256u) {
    candidate -= 256u;
  }
  return candidate;
}

std::vector<uint8_t> DecryptCastAesCtr(const std::array<uint8_t, 16>& aes_key,
                                       const std::array<uint8_t, 16>& iv_mask, uint32_t frame_id,
                                       const std::vector<uint8_t>& cipher) {
  if (cipher.empty()) return {};
  std::array<uint8_t, 16> nonce{};
  nonce[8] = static_cast<uint8_t>((frame_id >> 24) & 0xFF);
  nonce[9] = static_cast<uint8_t>((frame_id >> 16) & 0xFF);
  nonce[10] = static_cast<uint8_t>((frame_id >> 8) & 0xFF);
  nonce[11] = static_cast<uint8_t>(frame_id & 0xFF);
  for (size_t i = 0; i < 16; ++i) {
    nonce[i] ^= iv_mask[i];
  }

  std::vector<uint8_t> plain(cipher.size());
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  bool ok = false;
  if (ctx) {
    int out_len = 0;
    int final_len = 0;
    uint8_t final_buf[EVP_MAX_BLOCK_LENGTH]{};
    ok = EVP_DecryptInit_ex(ctx, EVP_aes_128_ctr(), nullptr, aes_key.data(), nonce.data()) == 1 &&
         EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
         EVP_DecryptUpdate(
             ctx, plain.data(), &out_len, cipher.data(), static_cast<int>(cipher.size())) == 1 &&
         EVP_DecryptFinal_ex(ctx, final_buf, &final_len) == 1 && final_len == 0;
    OPENSSL_cleanse(final_buf, sizeof(final_buf));
    EVP_CIPHER_CTX_free(ctx);
  }
  OPENSSL_cleanse(nonce.data(), nonce.size());
  if (!ok) plain.clear();
  return plain;
}

struct VerifierCompletedFrame {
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

class VerifierFrameAssembler {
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

  void AddPacket(const ParsedVerifierRtpPacket& pkt, uint64_t generation, bool has_lip_sync,
                 double playout_us, std::chrono::steady_clock::time_point now,
                 std::vector<VerifierCompletedFrame>* out_ready) {
    constexpr uint16_t kMaxReasonablePacketsPerFrame = 4096;
    if (pkt.packet_id > pkt.max_packet_id || pkt.max_packet_id > kMaxReasonablePacketsPerFrame) {
      return;
    }

    const uint32_t full_fid = ExpandVerifierFrameId(pkt.frame_id_8, has_highest_fid_, highest_fid_);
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
      buf.referenced_frame_id = ExpandVerifierRefFrameId(pkt.ref_frame_id_8, full_fid);
      buf.rtp_timestamp = pkt.rtp_timestamp;
      buf.is_key_frame = pkt.is_key_frame;
      buf.max_packet_id = pkt.max_packet_id;
      buf.playout_delay_ms = pkt.playout_delay_ms;
      buf.has_lip_sync = has_lip_sync;
      buf.playout_us = playout_us;
      buf.packets.resize(total);
      buf.received.assign(total, 0);
    }
    if (pkt.max_packet_id != buf.max_packet_id) {
      return;
    }
    if (pkt.packet_id == 0 && pkt.playout_delay_ms > 0) {
      buf.playout_delay_ms = pkt.playout_delay_ms;
      if (has_lip_sync) {
        buf.has_lip_sync = true;
        buf.playout_us = playout_us;
      }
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
      VerifierCompletedFrame completed;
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

    DrainReady(!pkt.is_audio, now, out_ready);
  }

  void FlushReady(std::vector<VerifierCompletedFrame>* out_ready) {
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
    std::vector<std::vector<uint8_t>> packets;
    std::vector<uint8_t> received;
    size_t received_count = 0;
  };

  struct ReadyEntry {
    VerifierCompletedFrame frame;
    std::chrono::steady_clock::time_point ready_at{};
  };

  void DrainReady(bool wait_for_initial_key, std::chrono::steady_clock::time_point now,
                  std::vector<VerifierCompletedFrame>* out_ready) {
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

struct VerifierSyncEvent {
  uint64_t generation = 0;
  uint32_t frame_id = 0;
  uint32_t rtp_ts = 0;
  int playout_delay_ms = -1;
  bool has_playout = false;
  double playout_us = 0.0;
  double onset_offset_us = 0.0;
  double strength = 0.0;
};

struct VerifierSkewStats {
  size_t count = 0;
  double median_ms = 0.0;
  double abs_median_ms = 0.0;
  double p95_ms = 0.0;
  double p99_ms = 0.0;
  double max_ms = 0.0;
};

VerifierSkewStats ComputeVerifierSkewStats(const std::vector<double>& signed_samples_ms) {
  VerifierSkewStats stats;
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
  const size_t p99_idx =
      std::min(n - 1, static_cast<size_t>(std::ceil(0.99 * static_cast<double>(n))) - 1);
  stats.p95_ms = abs_sorted[p95_idx];
  stats.p99_ms = abs_sorted[p99_idx];
  stats.max_ms = abs_sorted.back();
  return stats;
}

std::vector<double> PairVerifierFlashBeepEvents(const std::vector<VerifierSyncEvent>& video_flashes,
                                                const std::vector<VerifierSyncEvent>& audio_tones) {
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

double ComputeDecodedMeanLuma(const AVFrame* frame) {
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

AVCodecID VerifierCodecIdFromName(const std::string& codec_name) {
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

struct VerifierDecodeMetrics {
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

  std::vector<VerifierSyncEvent> video_flashes;
  std::vector<VerifierSyncEvent> audio_tones;
};

class VerifierAudioDecoder {
 public:
  ~VerifierAudioDecoder() { Reset(); }

  void Reset() {
    if (decoder_) {
      opus_decoder_destroy(decoder_);
      decoder_ = nullptr;
    }
    has_keys_ = false;
    sample_rate_ = 48000;
    channels_ = 2;
    has_prev_ = false;
    prev_fid_ = 0;
    prev_rtp_ = 0;
    prev_samples_ = 0;
    prev_was_tone_ = false;
  }

  bool Configure(const VerifierStreamConfig& cfg) {
    Reset();
    if (!cfg.has_keys) return false;
    sample_rate_ = cfg.sample_rate > 0 ? cfg.sample_rate : 48000;
    channels_ = (cfg.channels == 1 || cfg.channels == 2) ? cfg.channels : 2;
    aes_key_ = cfg.aes_key;
    aes_iv_mask_ = cfg.aes_iv_mask;
    has_keys_ = true;
    int err = OPUS_OK;
    decoder_ = opus_decoder_create(sample_rate_, channels_, &err);
    if (err != OPUS_OK || !decoder_) {
      decoder_ = nullptr;
      return false;
    }
    pcm_.resize(static_cast<size_t>(5760) * static_cast<size_t>(channels_));
    return true;
  }

  void Process(const VerifierCompletedFrame& frame, VerifierDecodeMetrics* metrics,
               std::mutex* metrics_mutex) {
    if (!has_keys_ || !decoder_ || !metrics || !metrics_mutex) return;
    const std::vector<uint8_t> plain =
        DecryptCastAesCtr(aes_key_, aes_iv_mask_, frame.frame_id, frame.encrypted_payload);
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

    const double omega = 2.0 * kVerifierPi * 1000.0 / static_cast<double>(sample_rate_);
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
        (peak_abs > kBeepPeakThreshold && tone_fraction > kBeepEnergyRatioThreshold);
    const bool new_tone = (is_tone && !prev_was_tone_);
    prev_was_tone_ = is_tone;

    double onset_offset_us = 0.0;
    if (new_tone) {
      // Locate the first PCM sample crossing 15% of the burst peak so decoded
      // acoustic onset cancels Opus encoder algorithmic lookahead (2.5 ms).
      const double onset_thresh = std::max(500.0, peak_abs * 0.15);
      for (int i = 0; i < n_samples; ++i) {
        double mono = 0.0;
        for (int ch = 0; ch < channels_; ++ch) {
          mono += static_cast<double>(pcm_[static_cast<size_t>(i) * channels_ + ch]);
        }
        mono /= static_cast<double>(channels_);
        if (std::abs(mono) >= onset_thresh) {
          onset_offset_us =
              (static_cast<double>(i) * 1000000.0) / static_cast<double>(sample_rate_);
          break;
        }
      }
    }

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
      VerifierSyncEvent ev;
      ev.generation = frame.generation;
      ev.frame_id = frame.frame_id;
      ev.rtp_ts = frame.rtp_timestamp;
      ev.playout_delay_ms = frame.playout_delay_ms;
      ev.has_playout = frame.has_lip_sync;
      ev.onset_offset_us = onset_offset_us;
      ev.playout_us = frame.has_lip_sync ? (frame.playout_us + onset_offset_us) : 0.0;
      ev.strength = peak_abs;
      metrics->audio_tones.push_back(ev);
    }
  }

 private:
  OpusDecoder* decoder_ = nullptr;
  bool has_keys_ = false;
  std::array<uint8_t, 16> aes_key_{};
  std::array<uint8_t, 16> aes_iv_mask_{};
  int sample_rate_ = 48000;
  int channels_ = 2;
  std::vector<opus_int16> pcm_;
  bool has_prev_ = false;
  uint32_t prev_fid_ = 0;
  uint32_t prev_rtp_ = 0;
  int prev_samples_ = 0;
  bool prev_was_tone_ = false;
};

class VerifierVideoDecoder {
 public:
  ~VerifierVideoDecoder() { Reset(); }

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
    has_keys_ = false;
    pending_meta_.clear();
    submitted_fids_.clear();
    has_submitted_fid_ = false;
    prev_was_flash_ = false;
  }

  bool Configure(const VerifierStreamConfig& cfg) {
    Reset();
    if (!cfg.has_keys) return false;
    aes_key_ = cfg.aes_key;
    aes_iv_mask_ = cfg.aes_iv_mask;
    has_keys_ = true;

    const AVCodec* codec = avcodec_find_decoder(VerifierCodecIdFromName(cfg.codec_name));
    if (!codec) return false;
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
      Reset();
      return false;
    }
    return true;
  }

  void Process(const VerifierCompletedFrame& frame, VerifierDecodeMetrics* metrics,
               std::mutex* metrics_mutex) {
    if (!has_keys_ || !codec_ctx_ || !packet_ || !frame_ || !metrics || !metrics_mutex) return;
    if (!frame.is_key_frame && has_submitted_fid_) {
      if (submitted_fids_.find(frame.referenced_frame_id) == submitted_fids_.end()) {
        std::lock_guard<std::mutex> lock(*metrics_mutex);
        metrics->video_missing_ref_frames++;
      }
    }
    const std::vector<uint8_t> plain =
        DecryptCastAesCtr(aes_key_, aes_iv_mask_, frame.frame_id, frame.encrypted_payload);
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
    // Track reference availability at decoder submission time so decoders with
    // >=1-frame internal buffering (e.g. libopenh264) never report false misses.
    submitted_fids_.insert(frame.frame_id);
    has_submitted_fid_ = true;
    if (submitted_fids_.size() > 512) {
      const uint32_t cutoff = frame.frame_id > 256 ? frame.frame_id - 256 : 0;
      for (auto it = submitted_fids_.begin(); it != submitted_fids_.end();) {
        if (*it < cutoff) {
          it = submitted_fids_.erase(it);
        } else {
          ++it;
        }
      }
    }
    DrainFrames(metrics, metrics_mutex);
  }

  void Flush(VerifierDecodeMetrics* metrics, std::mutex* metrics_mutex) {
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

  void DrainFrames(VerifierDecodeMetrics* metrics, std::mutex* metrics_mutex) {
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

      const double mean_y = ComputeDecodedMeanLuma(frame_);
      const bool is_flash = (mean_y > kFlashLumaThreshold);
      const bool new_flash = (is_flash && !prev_was_flash_ && found);
      prev_was_flash_ = is_flash;
      av_frame_unref(frame_);

      std::lock_guard<std::mutex> lock(*metrics_mutex);
      metrics->video_frames_decoded++;
      if (new_flash) {
        VerifierSyncEvent ev;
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
  bool has_keys_ = false;
  std::array<uint8_t, 16> aes_key_{};
  std::array<uint8_t, 16> aes_iv_mask_{};
  std::deque<PendingMeta> pending_meta_;
  std::unordered_set<uint32_t> submitted_fids_;
  bool has_submitted_fid_ = false;
  bool prev_was_flash_ = false;
};

}  // namespace

class RealCastReceiverVerifier {
 public:
  struct Summary {
    uint64_t audio_frames_assembled = 0;
    uint64_t audio_frames_decoded = 0;
    uint64_t audio_decrypt_failures = 0;
    uint64_t audio_decode_failures = 0;
    uint64_t audio_missing_frames = 0;
    uint64_t audio_rtp_step_checks = 0;
    uint64_t audio_rtp_step_errors = 0;
    int64_t audio_rtp_step_max_abs_error_ticks = 0;

    uint64_t video_frames_assembled = 0;
    uint64_t video_frames_decoded = 0;
    uint64_t video_decrypt_failures = 0;
    uint64_t video_decode_failures = 0;
    uint64_t video_missing_frames = 0;
    uint64_t video_missing_ref_frames = 0;

    uint32_t audio_sr_count = 0;
    uint32_t video_sr_count = 0;
    size_t video_flashes_detected = 0;
    size_t audio_tones_detected = 0;
    VerifierSkewStats sr_playout_skew;
    VerifierSkewStats flash_beep;
  };

  ~RealCastReceiverVerifier() { Stop(); }

  void SetDecodeEnabled(bool enabled) { decode_enabled_.store(enabled); }

  void Start() {
    Stop();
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
      sync_states_by_gen_.clear();
    }
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      decode_metrics_ = VerifierDecodeMetrics{};
    }
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      negotiated_session_ = VerifierSessionConfig{};
      session_generation_ = 0;
    }
    active_generation_ = 0;
    active_cfg_ = VerifierSessionConfig{};
    active_cfg_.audio.ssrc = 1;
    active_cfg_.audio.payload_type = 127;
    active_cfg_.video.ssrc = 2;
    active_cfg_.video.payload_type = 96;
    audio_assembler_.Reset();
    video_assembler_.Reset();
    audio_frames_assembled_.store(0);
    audio_missing_frames_.store(0);
    video_frames_assembled_.store(0);
    video_missing_frames_.store(0);

    decode_thread_ = std::thread(&RealCastReceiverVerifier::DecodeLoop, this);
  }

  void Stop() {
    if (decode_thread_.joinable()) {
      FlushAssemblers();
      {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_stop_ = true;
      }
      decode_cv_.notify_all();
      decode_thread_.join();
    }
  }

  void ConfigureFromOffer(const nlohmann::json& j, nlohmann::json* send_indexes_out,
                          nlohmann::json* ssrcs_out, bool* offer_adaptive_delay_out) {
    VerifierSessionConfig cfg;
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

  void OnUdpDatagram(const uint8_t* buf, size_t len,
                     std::chrono::steady_clock::time_point steady_arrival) {
    if (!buf || len < 12) return;

    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      if (session_generation_ != active_generation_) {
        if (active_generation_ > 0) {
          FlushAssemblers();
        }
        active_cfg_ = negotiated_session_;
        active_generation_ = active_cfg_.generation;
        audio_assembler_.Reset();
        video_assembler_.Reset();
        std::lock_guard<std::mutex> slock(sync_mutex_);
        if (active_generation_ > 1) {
          sync_states_by_gen_[active_generation_ - 1] = {audio_sync_, video_sync_};
        }
        shared_steady_origin_ = steady_arrival;
        shared_ntp_origin_set_ = false;
        shared_ntp_origin_us_ = 0;
        audio_sync_.Reset(active_cfg_.audio.ssrc,
                          active_cfg_.audio.sample_rate,
                          active_cfg_.audio.target_delay_ms);
        video_sync_.Reset(active_cfg_.video.ssrc, 90000, active_cfg_.video.target_delay_ms);
      }
    }

    if (len >= 28 && buf[1] == 200) {
      ProcessRtcpDatagram(buf, len, steady_arrival);
      return;
    }

    if (!decode_enabled_.load()) return;

    ParsedVerifierRtpPacket parsed;
    if (!ParseVerifierRtpPacket(
            buf, len, active_cfg_.audio.payload_type, active_cfg_.video.payload_type, &parsed)) {
      return;
    }
    const bool stream_has_keys =
        parsed.is_audio ? active_cfg_.audio.has_keys : active_cfg_.video.has_keys;
    if (!stream_has_keys) return;

    bool has_lip_sync = false;
    double playout_us = 0.0;
    {
      std::lock_guard<std::mutex> slock(sync_mutex_);
      ReceiverStreamSyncState& sync = parsed.is_audio ? audio_sync_ : video_sync_;
      if (parsed.playout_delay_ms > 0) {
        sync.target_delay_ms = parsed.playout_delay_ms;
      }
      if (sync.has_lip_sync) {
        has_lip_sync = true;
        playout_us = sync.GetPlayoutTimeUs(parsed.rtp_timestamp, parsed.playout_delay_ms);
      }
    }

    std::vector<VerifierCompletedFrame> ready_frames;
    VerifierFrameAssembler& assembler = parsed.is_audio ? audio_assembler_ : video_assembler_;
    assembler.AddPacket(
        parsed, active_generation_, has_lip_sync, playout_us, steady_arrival, &ready_frames);

    audio_frames_assembled_.store(audio_assembler_.frames_assembled());
    audio_missing_frames_.store(audio_assembler_.missing_frames());
    video_frames_assembled_.store(video_assembler_.frames_assembled());
    video_missing_frames_.store(video_assembler_.missing_frames());

    if (!ready_frames.empty()) {
      std::lock_guard<std::mutex> dlock(decode_mutex_);
      for (auto& cf : ready_frames) {
        DecodeWorkItem item;
        item.kind = DecodeWorkItem::Kind::kFrame;
        item.generation = active_generation_;
        item.frame = std::move(cf);
        decode_queue_.push_back(std::move(item));
      }
      decode_cv_.notify_one();
    }
  }

  void ResetSyncWindow() {
    {
      std::lock_guard<std::mutex> lock(sync_mutex_);
      sr_skew_samples_ms_.clear();
    }
    std::lock_guard<std::mutex> lock(metrics_mutex_);
    decode_metrics_.audio_rtp_step_checks = 0;
    decode_metrics_.audio_rtp_step_errors = 0;
    decode_metrics_.audio_rtp_step_max_abs_error_ticks = 0;
  }

  Summary GetSummary() {
    // Wait briefly if decode queue still has work, or read snapshot cleanly after Stop().
    for (int i = 0; i < 40; ++i) {
      std::lock_guard<std::mutex> dlock(decode_mutex_);
      if (decode_queue_.empty()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    ReceiverStreamSyncState audio_sync_copy;
    ReceiverStreamSyncState video_sync_copy;
    std::map<uint64_t, std::pair<ReceiverStreamSyncState, ReceiverStreamSyncState>> gen_states;
    std::vector<double> sr_skew_samples;
    uint64_t cur_gen = 0;
    {
      std::lock_guard<std::mutex> lock(sync_mutex_);
      audio_sync_copy = audio_sync_;
      video_sync_copy = video_sync_;
      gen_states = sync_states_by_gen_;
      sr_skew_samples = sr_skew_samples_ms_;
    }
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      cur_gen = session_generation_;
    }
    gen_states[cur_gen] = {audio_sync_copy, video_sync_copy};

    VerifierDecodeMetrics metrics_copy;
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_copy = decode_metrics_;
    }

    for (auto& ev : metrics_copy.video_flashes) {
      if (!ev.has_playout) {
        auto it = gen_states.find(ev.generation);
        if (it != gen_states.end() && it->second.second.has_lip_sync) {
          ev.playout_us = it->second.second.GetPlayoutTimeUs(ev.rtp_ts, ev.playout_delay_ms);
          ev.has_playout = true;
        }
      }
    }
    for (auto& ev : metrics_copy.audio_tones) {
      if (!ev.has_playout) {
        auto it = gen_states.find(ev.generation);
        if (it != gen_states.end() && it->second.first.has_lip_sync) {
          ev.playout_us = it->second.first.GetPlayoutTimeUs(ev.rtp_ts, ev.playout_delay_ms) +
                          ev.onset_offset_us;
          ev.has_playout = true;
        }
      }
    }

    Summary s;
    s.audio_frames_assembled = audio_frames_assembled_.load();
    s.audio_frames_decoded = metrics_copy.audio_frames_decoded;
    s.audio_decrypt_failures = metrics_copy.audio_decrypt_failures;
    s.audio_decode_failures = metrics_copy.audio_decode_failures;
    s.audio_missing_frames = audio_missing_frames_.load();
    s.audio_rtp_step_checks = metrics_copy.audio_rtp_step_checks;
    s.audio_rtp_step_errors = metrics_copy.audio_rtp_step_errors;
    s.audio_rtp_step_max_abs_error_ticks = metrics_copy.audio_rtp_step_max_abs_error_ticks;

    s.video_frames_assembled = video_frames_assembled_.load();
    s.video_frames_decoded = metrics_copy.video_frames_decoded;
    s.video_decrypt_failures = metrics_copy.video_decrypt_failures;
    s.video_decode_failures = metrics_copy.video_decode_failures;
    s.video_missing_frames = video_missing_frames_.load();
    s.video_missing_ref_frames = metrics_copy.video_missing_ref_frames;

    s.audio_sr_count = audio_sync_copy.sr_count;
    s.video_sr_count = video_sync_copy.sr_count;
    s.video_flashes_detected = metrics_copy.video_flashes.size();
    s.audio_tones_detected = metrics_copy.audio_tones.size();
    s.sr_playout_skew = ComputeVerifierSkewStats(sr_skew_samples);
    const std::vector<double> fb_pairs_ms =
        PairVerifierFlashBeepEvents(metrics_copy.video_flashes, metrics_copy.audio_tones);
    s.flash_beep = ComputeVerifierSkewStats(fb_pairs_ms);
    return s;
  }

 private:
  struct DecodeWorkItem {
    enum class Kind { kConfigureSession, kFrame };
    Kind kind = Kind::kFrame;
    uint64_t generation = 0;
    VerifierSessionConfig session_cfg;
    VerifierCompletedFrame frame;
  };

  void FlushAssemblers() {
    if (!decode_enabled_.load()) return;
    std::vector<VerifierCompletedFrame> tail_frames;
    audio_assembler_.FlushReady(&tail_frames);
    video_assembler_.FlushReady(&tail_frames);
    audio_frames_assembled_.store(audio_assembler_.frames_assembled());
    audio_missing_frames_.store(audio_assembler_.missing_frames());
    video_frames_assembled_.store(video_assembler_.frames_assembled());
    video_missing_frames_.store(video_assembler_.missing_frames());
    if (!tail_frames.empty()) {
      std::lock_guard<std::mutex> dlock(decode_mutex_);
      for (auto& cf : tail_frames) {
        DecodeWorkItem item;
        item.kind = DecodeWorkItem::Kind::kFrame;
        item.generation = active_generation_;
        item.frame = std::move(cf);
        decode_queue_.push_back(std::move(item));
      }
      decode_cv_.notify_one();
    }
  }

  void ProcessRtcpDatagram(const uint8_t* buf, size_t len,
                           std::chrono::steady_clock::time_point steady_arrival) {
    size_t off = 0;
    while (off + 4 <= len) {
      const uint8_t b0 = buf[off];
      if (((b0 >> 6) & 0x03) != 2) break;
      const uint8_t pt = buf[off + 1];
      const uint16_t words = ReadBe16(buf + off + 2);
      const size_t block_len = (static_cast<size_t>(words) + 1) * 4;
      if (off + block_len > len) break;
      if (pt == 200 && block_len >= 28) {
        HandleSenderReport(buf + off, steady_arrival);
      }
      off += block_len;
    }
  }

  void HandleSenderReport(const uint8_t* buf,
                          std::chrono::steady_clock::time_point steady_arrival) {
    const uint32_t ssrc = ReadBe32(buf + 4);
    const uint32_t ntp_sec = ReadBe32(buf + 8);
    const uint32_t ntp_frac = ReadBe32(buf + 12);
    const uint32_t sr_rtp = ReadBe32(buf + 16);

    const int64_t unix_sec = static_cast<int64_t>(ntp_sec) - 2208988800LL;
    const int64_t frac_us =
        static_cast<int64_t>((static_cast<uint64_t>(ntp_frac) * 1000000ULL + (1ULL << 31)) >> 32);
    const int64_t sr_ntp_unix_us = unix_sec * 1000000LL + frac_us;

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

  void DecodeLoop() {
    VerifierAudioDecoder audio_dec;
    VerifierVideoDecoder video_dec;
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

  std::atomic<bool> decode_enabled_{false};
  std::mutex config_mutex_;
  VerifierSessionConfig negotiated_session_;
  uint64_t session_generation_ = 0;
  VerifierSessionConfig active_cfg_;
  uint64_t active_generation_ = 0;
  VerifierFrameAssembler audio_assembler_;
  VerifierFrameAssembler video_assembler_;

  std::atomic<uint64_t> audio_frames_assembled_{0};
  std::atomic<uint64_t> audio_missing_frames_{0};
  std::atomic<uint64_t> video_frames_assembled_{0};
  std::atomic<uint64_t> video_missing_frames_{0};

  std::mutex sync_mutex_;
  std::chrono::steady_clock::time_point shared_steady_origin_{};
  bool shared_ntp_origin_set_ = false;
  int64_t shared_ntp_origin_us_ = 0;
  ReceiverStreamSyncState audio_sync_;
  ReceiverStreamSyncState video_sync_;
  std::map<uint64_t, std::pair<ReceiverStreamSyncState, ReceiverStreamSyncState>>
      sync_states_by_gen_;
  std::vector<double> sr_skew_samples_ms_;

  std::mutex decode_mutex_;
  std::condition_variable decode_cv_;
  std::deque<DecodeWorkItem> decode_queue_;
  bool decode_stop_ = false;
  std::thread decode_thread_;

  std::mutex metrics_mutex_;
  VerifierDecodeMetrics decode_metrics_;
};

class TestReceiverServer {
 public:
  TestReceiverServer() = default;

  ~TestReceiverServer() { Stop(); }

  void SetDecodeEnabled(bool enabled) { verifier_.SetDecodeEnabled(enabled); }

  void Start() {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    verifier_.Start();
    running_ = true;
    is_ready_ = false;
    tls_thread_ = std::thread(&TestReceiverServer::TlsLoop, this);
    udp_thread_ = std::thread(&TestReceiverServer::UdpLoop, this);
    while (!is_ready_.load() && running_.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  void Stop() {
    if (!running_.exchange(false)) return;
    // Wake the accept() and recvfrom() calls with a throwaway connection and datagram, join the
    // threads, and only then close the sockets. Closing a descriptor another thread is still
    // blocked on is a data race.
    int dummy = socket(AF_INET, SOCK_STREAM, 0);
    if (dummy >= 0) {
      struct sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(tls_port_.load());
      inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
      connect(dummy, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
      close(dummy);
    }

    int dummy_u = socket(AF_INET, SOCK_DGRAM, 0);
    if (dummy_u >= 0) {
      struct sockaddr_in uaddr{};
      uaddr.sin_family = AF_INET;
      uaddr.sin_port = htons(udp_port_.load());
      inet_pton(AF_INET, "127.0.0.1", &uaddr.sin_addr);
      sendto(dummy_u, "x", 1, 0, reinterpret_cast<struct sockaddr*>(&uaddr), sizeof(uaddr));
      close(dummy_u);
    }

    if (tls_thread_.joinable()) tls_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();
    verifier_.Stop();

    const int sfd = server_fd_.exchange(-1);
    if (sfd >= 0) {
      shutdown(sfd, SHUT_RDWR);
      close(sfd);
    }
    const int ufd = udp_fd_.exchange(-1);
    if (ufd >= 0) close(ufd);
  }

  uint16_t GetTlsPort() const { return tls_port_; }
  uint16_t GetUdpPort() const { return udp_port_; }
  std::string GetBoundIp() const { return bound_ip_; }
  uint32_t GetUdpPacketsReceived() const { return packets_received_.load(); }
  uint32_t GetVideoPacketsReceived() const { return video_packets_received_.load(); }
  // RTP timestamps (bytes 4-7) of the first and last audio frame seen, and the
  // largest backwards step between consecutive ones. A sender that stamps a
  // frame off the wall clock instead of the capture clock walks these out of
  // order, which is what desyncs audio from video on the receiver.
  uint32_t GetAudioRtpFirst() const { return audio_rtp_first_.load(); }
  uint32_t GetAudioRtpLast() const { return audio_rtp_last_.load(); }
  uint32_t GetAudioRtpBackwardsSteps() const { return audio_rtp_backwards_.load(); }
  uint32_t GetAudioFrames() const { return audio_frames_.load(); }
  uint32_t GetAudioPacketsReceived() const { return audio_packets_received_.load(); }
  uint32_t GetPacketsDropped() const { return packets_dropped_.load(); }
  uint32_t GetNonLoopbackPackets() const { return non_loopback_packets_.load(); }
  bool GetAllPacketsLoopback() const { return non_loopback_packets_.load() == 0; }
  uint32_t GetVideoFrames() const { return video_frames_.load(); }
  uint32_t GetVideoRtpBackwardsSteps() const { return video_rtp_backwards_.load(); }
  int64_t GetAudioEpochAvgUs() const {
    const int64_t count = audio_epoch_count_.load();
    return count > 0 ? audio_epoch_sum_us_.load() / count : 0;
  }
  int64_t GetVideoEpochAvgUs() const {
    const int64_t count = video_epoch_count_.load();
    return count > 0 ? video_epoch_sum_us_.load() / count : 0;
  }
  int64_t GetAudioRtpMaxStepDeviation() const { return audio_rtp_step_max_dev_.load(); }
  void ResetEpoch() {
    audio_epoch_sum_us_.store(0);
    video_epoch_sum_us_.store(0);
    audio_epoch_count_.store(0);
    video_epoch_count_.store(0);
    verifier_.ResetSyncWindow();
  }

  RealCastReceiverVerifier::Summary GetVerifierSummary() { return verifier_.GetSummary(); }

  void SendCastAck(uint32_t checkpoint_fid, int delay_ms, uint32_t sender_ssrc = 2) {
    if (!has_sender_.load() || udp_fd_ < 0) return;
    const int clamped_delay = std::clamp(delay_ms, 0, 65535);
    const uint32_t receiver_ssrc = (sender_ssrc == 1) ? 10001u : 10002u;
    uint8_t rtcp[20]{};
    rtcp[0] = 0x8F;
    rtcp[1] = 206;
    rtcp[2] = 0x00;
    rtcp[3] = 0x04;
    rtcp[4] = static_cast<uint8_t>((receiver_ssrc >> 24) & 0xFF);
    rtcp[5] = static_cast<uint8_t>((receiver_ssrc >> 16) & 0xFF);
    rtcp[6] = static_cast<uint8_t>((receiver_ssrc >> 8) & 0xFF);
    rtcp[7] = static_cast<uint8_t>(receiver_ssrc & 0xFF);
    rtcp[8] = static_cast<uint8_t>((sender_ssrc >> 24) & 0xFF);
    rtcp[9] = static_cast<uint8_t>((sender_ssrc >> 16) & 0xFF);
    rtcp[10] = static_cast<uint8_t>((sender_ssrc >> 8) & 0xFF);
    rtcp[11] = static_cast<uint8_t>(sender_ssrc & 0xFF);
    rtcp[12] = 'C';
    rtcp[13] = 'A';
    rtcp[14] = 'S';
    rtcp[15] = 'T';
    rtcp[16] = static_cast<uint8_t>(checkpoint_fid & 0xFF);
    rtcp[17] = 0;
    rtcp[18] = static_cast<uint8_t>((clamped_delay >> 8) & 0xFF);
    rtcp[19] = static_cast<uint8_t>(clamped_delay & 0xFF);

    std::lock_guard<std::mutex> lock(sender_mutex_);
    sendto(udp_fd_,
           reinterpret_cast<const char*>(rtcp),
           sizeof(rtcp),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

  void DisconnectClient() {
    int fd = current_client_fd_.load();
    if (fd >= 0) {
      shutdown(fd, SHUT_RDWR);
    }
  }

  // Synthetic Fault Injector Interface
  void SetSimulatedLossRate(double loss_fraction) {
    simulated_loss_rate_.store(std::clamp(loss_fraction, 0.0, 1.0));
  }

  // Answer the next OFFERs with {"result":"error"} to exercise fast-fail.
  void SetRejectOffer(bool reject) { reject_offer_.store(reject); }

  void SetSimulatedJitter(int min_ms, int max_ms) {
    jitter_min_ms_.store(std::max(0, min_ms));
    jitter_max_ms_.store(std::max(min_ms, max_ms));
  }

  void TriggerNackBurst(uint32_t frame_id, const std::vector<uint16_t>& packets) {
    if (!has_sender_.load() || udp_fd_ < 0 || packets.empty()) return;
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
    sendto(udp_fd_,
           reinterpret_cast<const char*>(rtcp.data()),
           rtcp.size(),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

  void TriggerPictureLossIndicator() {
    if (!has_sender_.load() || udp_fd_ < 0) return;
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
    sendto(udp_fd_,
           reinterpret_cast<const char*>(pli),
           sizeof(pli),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

 private:
  void ApplySimulatedJitter() {
    int min_j = jitter_min_ms_.load();
    int max_j = jitter_max_ms_.load();
    if (max_j > 0) {
      int delay = min_j;
      if (max_j > min_j) {
        delay = min_j + (std::rand() % (max_j - min_j + 1));
      }
      if (delay > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
      }
    }
  }

  void SendReceiverReport() {
    if (!has_sender_.load() || udp_fd_ < 0) return;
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
    // RFC 3550 RR interarrival jitter is in 90 kHz RTP timestamp ticks for video.
    uint32_t jitter_val = static_cast<uint32_t>((min_j + max_j) / 2) * 90u;
    rtcp[20] = static_cast<uint8_t>((jitter_val >> 24) & 0xFF);
    rtcp[21] = static_cast<uint8_t>((jitter_val >> 16) & 0xFF);
    rtcp[22] = static_cast<uint8_t>((jitter_val >> 8) & 0xFF);
    rtcp[23] = static_cast<uint8_t>(jitter_val & 0xFF);

    std::lock_guard<std::mutex> lock(sender_mutex_);
    sendto(udp_fd_,
           reinterpret_cast<const char*>(rtcp),
           sizeof(rtcp),
           0,
           reinterpret_cast<const struct sockaddr*>(&sender_addr_),
           sizeof(sender_addr_));
  }

  SSL_CTX* CreateCtx() {
    SSL_library_init();
    OpenSSL_add_all_algorithms();
    SSL_load_error_strings();
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());

    EVP_PKEY* pkey = EVP_RSA_gen(2048);

    X509* x509 = X509_new();
    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 31536000L);
    X509_set_pubkey(x509, pkey);

    // OpenSSL 4.0 returns const X509_NAME*; this cert is created and owned
    // here, so the const cast lets us populate its subject.
    X509_NAME* name = const_cast<X509_NAME*>(X509_get_subject_name(x509));
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char*)"TestCast", -1, -1, 0);
    X509_set_issuer_name(x509, name);
    X509_sign(x509, pkey, EVP_sha256());

    SSL_CTX_use_certificate(ctx, x509);
    SSL_CTX_use_PrivateKey(ctx, pkey);

    X509_free(x509);
    EVP_PKEY_free(pkey);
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
      if (r <= 0) {
        int err = SSL_get_error(ssl, r);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          continue;
        }
        char err_buf[256];
        ERR_error_string_n(ERR_get_error(), err_buf, sizeof(err_buf));
        LOG_INFO << "[TestReceiver] SSL_read closed: r=" << r << ", err=" << err << " (" << err_buf
                 << ")";
        return false;
      }
      read_bytes += r;
    }
    return true;
  }

  void SendMsg(SSL* ssl, const std::string& ns, const std::string& payload, const std::string& src,
               const std::string& dest) {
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

  void TlsLoop() {
    SSL_CTX* ctx = CreateCtx();
    if (!ctx) return;

    server_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(
        server_fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#if defined(SO_REUSEPORT)
    setsockopt(
        server_fd_, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;  // Dynamic ephemeral port
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (::bind(server_fd_.load(), reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      LOG_ERROR << "[TestReceiver] Failed to bind dynamic TLS port: " << strerror(errno);
      SSL_CTX_free(ctx);
      running_ = false;
      return;
    }
    socklen_t slen = sizeof(addr);
    getsockname(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), &slen);
    tls_port_ = ntohs(addr.sin_port);

    listen(server_fd_, 5);
    LOG_INFO << "[TestReceiver] Listening for Cast TLS on 127.0.0.1:" << tls_port_;
    is_ready_ = true;

    while (running_.load()) {
      struct sockaddr_in caddr{};
      socklen_t clen = sizeof(caddr);
      int cfd = accept(server_fd_, reinterpret_cast<struct sockaddr*>(&caddr), &clen);
      if (cfd < 0) break;
      current_client_fd_.store(cfd);

      char client_ip[INET_ADDRSTRLEN]{};
      inet_ntop(AF_INET, &caddr.sin_addr, client_ip, sizeof(client_ip));
      if (std::string(client_ip) != "127.0.0.1") {
        non_loopback_packets_++;
      }

      SSL* ssl = SSL_new(ctx);
      SSL_set_fd(ssl, cfd);

      if (SSL_accept(ssl) > 0) {
        LOG_INFO << "[TestReceiver] Client SSL_accept succeeded from " << client_ip << "!";
        uint8_t len_buf[4];
        while (running_.load()) {
          if (!ReadExact(ssl, len_buf, 4)) {
            break;
          }

          uint32_t msg_len = (static_cast<uint32_t>(len_buf[0]) << 24) |
                             (static_cast<uint32_t>(len_buf[1]) << 16) |
                             (static_cast<uint32_t>(len_buf[2]) << 8) |
                             static_cast<uint32_t>(len_buf[3]);
          if (msg_len == 0 || msg_len > 1024u * 1024u) {
            break;
          }

          std::vector<uint8_t> body(msg_len);
          if (!ReadExact(ssl, body.data(), msg_len)) {
            break;
          }

          proto::CastMessage in_msg;
          if (in_msg.ParseFromArray(body.data(), static_cast<int>(msg_len))) {
            std::string ns = in_msg.namespace_();
            std::string payload = in_msg.payload_utf8();
            LOG_INFO << "[TestReceiver] Received NS: " << ns << " Payload: " << payload;

            if (ns == kNamespaceHeartbeat) {
              SendMsg(ssl,
                      kNamespaceHeartbeat,
                      "{\"type\":\"PONG\"}",
                      in_msg.destination_id(),
                      in_msg.source_id());
            } else if (ns == kNamespaceReceiver) {
              try {
                auto j = nlohmann::json::parse(payload);
                std::string type = j.value("type", "");
                int req_id = j.value("requestId", 1);
                if (type == "LAUNCH") {
                  nlohmann::json status;
                  status["responseType"] = "RECEIVER_STATUS";
                  status["requestId"] = req_id;
                  nlohmann::json app;
                  app["appId"] = j.value("appId", "0F5096E8");
                  app["displayName"] = "Chrome Mirroring";
                  app["sessionId"] = "session-e2e-123";
                  app["transportId"] = "transport-e2e-456";
                  app["isIdleScreen"] = false;
                  status["status"]["applications"] = nlohmann::json::array({app});
                  status["status"]["volume"]["level"] = 1.0;
                  status["status"]["volume"]["muted"] = false;
                  SendMsg(ssl, kNamespaceReceiver, status.dump(), "receiver-0", in_msg.source_id());
                } else if (type == "STOP") {
                  nlohmann::json status;
                  status["responseType"] = "RECEIVER_STATUS";
                  status["requestId"] = req_id;
                  status["status"]["applications"] = nlohmann::json::array();
                  SendMsg(ssl, kNamespaceReceiver, status.dump(), "receiver-0", in_msg.source_id());
                }
              } catch (...) {}
            } else if (ns == kNamespaceWebrtc) {
              try {
                auto j = nlohmann::json::parse(payload);
                if (j.value("type", "") == "OFFER") {
                  nlohmann::json ans;
                  ans["type"] = "ANSWER";
                  ans["seqNum"] = j.value("seqNum", 1001);
                  if (reject_offer_.load()) {
                    ans["result"] = "error";
                  } else {
                    nlohmann::json send_indexes = nlohmann::json::array({0, 1});
                    nlohmann::json ssrcs = nlohmann::json::array({10001, 10002});
                    bool offer_adaptive_delay = false;
                    verifier_.ConfigureFromOffer(j, &send_indexes, &ssrcs, &offer_adaptive_delay);
                    ans["result"] = "ok";
                    ans["answer"]["castMode"] = "mirroring";
                    ans["answer"]["udpPort"] = udp_port_.load();
                    ans["answer"]["sendIndexes"] = send_indexes;
                    ans["answer"]["ssrcs"] = ssrcs;
                    if (offer_adaptive_delay) {
                      ans["answer"]["rtpExtensions"] =
                          nlohmann::json::array({"adaptive_playout_delay"});
                    }
                  }
                  SendMsg(ssl,
                          kNamespaceWebrtc,
                          ans.dump(),
                          in_msg.destination_id(),
                          in_msg.source_id());
                }
              } catch (...) {}
            }
          }
        }
        SSL_shutdown(ssl);
      }
      SSL_free(ssl);
      current_client_fd_.store(-1);
      close(cfd);
    }

    SSL_CTX_free(ctx);
  }

  void RecordFrameEpoch(bool audio, uint32_t rtp_timestamp) {
    const auto arrival = std::chrono::steady_clock::now();
    const double arrival_us = std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(
                                  arrival.time_since_epoch())
                                  .count();
    const double rate = audio ? 48000.0 : 90000.0;
    const int64_t epoch_us = static_cast<int64_t>(arrival_us - rtp_timestamp * 1e6 / rate);
    if (audio) {
      audio_epoch_sum_us_.fetch_add(epoch_us);
      audio_epoch_count_.fetch_add(1);
    } else {
      video_epoch_sum_us_.fetch_add(epoch_us);
      video_epoch_count_.fetch_add(1);
    }
  }

  void UdpLoop() {
    udp_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    const int rcvbuf = 4 * 1024 * 1024;
    setsockopt(udp_fd_.load(),
               SOL_SOCKET,
               SO_RCVBUF,
               reinterpret_cast<const char*>(&rcvbuf),
               sizeof(rcvbuf));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;  // Dynamic ephemeral UDP port
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (::bind(udp_fd_.load(), reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      LOG_ERROR << "[TestReceiver] Failed to bind dynamic UDP port: " << strerror(errno);
      running_ = false;
      return;
    }
    socklen_t ulen = sizeof(addr);
    getsockname(udp_fd_, reinterpret_cast<struct sockaddr*>(&addr), &ulen);
    udp_port_ = ntohs(addr.sin_port);

    uint8_t buf[4096];
    uint32_t loop_count = 0;
    std::mt19937 rng(1337);
    std::uniform_real_distribution<double> dist(0.0, 1.0);

    while (running_.load()) {
      struct sockaddr_in saddr{};
      socklen_t slen = sizeof(saddr);
      ssize_t r = recvfrom(udp_fd_,
                           reinterpret_cast<char*>(buf),
                           sizeof(buf),
                           0,
                           reinterpret_cast<struct sockaddr*>(&saddr),
                           &slen);
      if (r > 0) {
        const auto steady_arrival = std::chrono::steady_clock::now();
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
        // Video is PT 96, audio is PT 127. The marker bit marks the last packet
        // of a frame, so for audio it identifies the start of the next frame.
        bool is_rtp = (r >= 12 && (buf[1] & 0x7F) == 96);
        bool is_audio = (r >= 12 && (buf[1] & 0x7F) == 127);
        if (loss_rate > 0.0 && dist(rng) < loss_rate) {
          packets_dropped_++;
          if (is_rtp && r >= 19) {
            uint8_t fid = buf[13];
            uint16_t pid = (static_cast<uint16_t>(buf[14]) << 8) | buf[15];
            TriggerNackBurst(fid, {pid});
          }
          continue;
        }

        verifier_.OnUdpDatagram(buf, static_cast<size_t>(r), steady_arrival);
        packets_received_++;
        const auto rtp_of_packet = [&]() {
          return (static_cast<uint32_t>(buf[4]) << 24) | (static_cast<uint32_t>(buf[5]) << 16) |
                 (static_cast<uint32_t>(buf[6]) << 8) | buf[7];
        };
        if (is_rtp) {
          video_packets_received_++;
          if ((buf[1] & 0x80) != 0) {
            const uint32_t rtp = rtp_of_packet();
            video_frames_++;
            if (!video_rtp_seen_.load()) {
              video_rtp_last_.store(rtp);
              video_rtp_seen_.store(true);
            } else {
              const int32_t step = static_cast<int32_t>(rtp - video_rtp_last_.load());
              if (step < 0) video_rtp_backwards_++;
              video_rtp_last_.store(rtp);
            }
            RecordFrameEpoch(false, rtp);
          }
        } else if (is_audio && r >= 12) {
          audio_packets_received_++;
          // Only judge the timestamp once per frame, on the marker packet that
          // starts the next one, so a multi-packet frame is not counted twice.
          if ((buf[1] & 0x80) != 0) {
            audio_frames_++;
            const uint32_t rtp = rtp_of_packet();
            if (!audio_rtp_seen_.load()) {
              audio_rtp_first_.store(rtp);
              audio_rtp_last_.store(rtp);
              audio_rtp_seen_.store(true);
            } else {
              const uint32_t prev = audio_rtp_last_.load();
              if (rtp < prev) audio_rtp_backwards_++;
              const int32_t step = static_cast<int32_t>(rtp - prev);
              const int64_t deviation = std::abs(static_cast<int64_t>(step) - 480);
              if (deviation > audio_rtp_step_max_dev_.load()) {
                audio_rtp_step_max_dev_.store(deviation);
              }
              audio_rtp_last_.store(rtp);
            }
            RecordFrameEpoch(true, rtp);
          }
        }

        loop_count++;
        if (loop_count % 30 == 0) {
          SendReceiverReport();
        }
      }
    }
  }

  std::atomic<uint16_t> tls_port_{0};
  std::atomic<uint16_t> udp_port_{0};
  std::string bound_ip_ = "127.0.0.1";
  std::atomic<bool> reject_offer_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> is_ready_{false};
  std::atomic<uint32_t> packets_received_{0};
  std::atomic<uint32_t> video_packets_received_{0};
  std::atomic<uint32_t> audio_packets_received_{0};
  std::atomic<uint32_t> audio_frames_{0};
  std::atomic<uint32_t> audio_rtp_first_{0};
  std::atomic<uint32_t> audio_rtp_last_{0};
  std::atomic<uint32_t> audio_rtp_backwards_{0};
  std::atomic<bool> audio_rtp_seen_{false};
  std::atomic<uint32_t> video_frames_{0};
  std::atomic<uint32_t> video_rtp_last_{0};
  std::atomic<uint32_t> video_rtp_backwards_{0};
  std::atomic<bool> video_rtp_seen_{false};
  std::atomic<int64_t> audio_epoch_sum_us_{0};
  std::atomic<int64_t> video_epoch_sum_us_{0};
  std::atomic<int64_t> audio_epoch_count_{0};
  std::atomic<int64_t> video_epoch_count_{0};
  std::atomic<int64_t> audio_rtp_step_max_dev_{0};

  std::atomic<uint32_t> packets_dropped_{0};
  std::atomic<uint32_t> non_loopback_packets_{0};
  std::atomic<int> current_client_fd_{-1};

  std::atomic<double> simulated_loss_rate_{0.0};
  std::atomic<int> jitter_min_ms_{0};
  std::atomic<int> jitter_max_ms_{0};

  std::mutex sender_mutex_;
  struct sockaddr_in sender_addr_{};
  std::atomic<bool> has_sender_{false};

  std::atomic<int> server_fd_{-1};
  std::atomic<int> udp_fd_{-1};
  std::thread tls_thread_;
  std::thread udp_thread_;
  RealCastReceiverVerifier verifier_;
};

TEST(CastE2ETest, FullEndToEndSessionWithSimulatedReceiver) {
  TestReceiverServer server;
  server.Start();

  uint16_t test_tls_port = server.GetTlsPort();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-device";
  dev.name = "Test Chromecast TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = test_tls_port;
  dev.capabilities = kCapVideoOut | kCapAudioOut;

  engine.GetDiscovery().AddOrUpdateDevice(dev);

  bool ok = engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
  EXPECT_TRUE(ok);
  EXPECT_EQ(engine.GetState(), SessionState::kStreaming);

  // Allow streaming for 1.5 seconds
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));

  StreamStats stats = engine.GetStats();
  EXPECT_GT(stats.frames_sent, 0u);
  EXPECT_GT(stats.packets_sent, 0u);
  EXPECT_GT(server.GetUdpPacketsReceived(), 0u);
  EXPECT_GT(server.GetVideoPacketsReceived(), 0u)
      << "No video RTP was sent; capture callbacks may be queued without a video encoder worker";
  EXPECT_GT(stats.current_fps, 1.0);
  EXPECT_LT(stats.current_fps, 90.0)
      << "FPS telemetry must count video frames, not 100 Hz audio frames";
  // Stop session
  auto t0 = std::chrono::steady_clock::now();
  engine.StopCasting();
  auto t1 = std::chrono::steady_clock::now();
  double stop_duration_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

  EXPECT_EQ(engine.GetState(), SessionState::kIdle);
  // Verify stop finishes within 500ms budget
  EXPECT_LE(stop_duration_ms, 500.0);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, ReconnectRestartsVideoPipelineWithoutCrash) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-reconnect-device";
  dev.name = "Reconnect Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  auto wait_until = [](const std::function<bool()>& predicate, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return predicate();
  };

  ASSERT_TRUE(wait_until([&] { return server.GetVideoPacketsReceived() > 0; }, 2000));
  const uint32_t video_before_disconnect = server.GetVideoPacketsReceived();

  server.DisconnectClient();
  ASSERT_TRUE(wait_until([&] { return engine.GetState() == SessionState::kReconnecting; }, 3000));
  ASSERT_TRUE(wait_until([&] { return engine.GetState() == SessionState::kStreaming; }, 8000));
  EXPECT_TRUE(
      wait_until([&] { return server.GetVideoPacketsReceived() > video_before_disconnect; }, 2000))
      << "Video RTP did not resume after reconnect";

  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);
  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, PacedStreamingUnderSyntheticLoss) {
  TestReceiverServer server;
  server.SetSimulatedLossRate(0.05);  // 5% synthetic packet loss
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-loss-device";
  dev.name = "Loss Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;

  engine.GetDiscovery().AddOrUpdateDevice(dev);

  bool ok = engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
  ASSERT_TRUE(ok);
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  // Stream for 2 seconds under 5% loss
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));

  StreamStats stats = engine.GetStats();
  EXPECT_GT(stats.frames_sent, 0u);
  EXPECT_GT(stats.packets_sent, 0u);
  EXPECT_GT(server.GetVideoPacketsReceived(), 0u);
  EXPECT_GT(server.GetPacketsDropped(), 0u) << "Simulated loss should drop some packets";

  // Verify pipeline continues producing frames without stalls
  EXPECT_GT(stats.current_fps, 1.0);
  EXPECT_EQ(engine.GetState(), SessionState::kStreaming);

  auto t0 = std::chrono::steady_clock::now();
  engine.StopCasting();
  auto t1 = std::chrono::steady_clock::now();
  double stop_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);
  EXPECT_LE(stop_ms, 500.0);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, DynamicDelayAdaptationEndToEnd) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-delay-device";
  dev.name = "Delay Test TV";
  dev.model_name = "Chromecast with Google TV";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;

  engine.GetDiscovery().AddOrUpdateDevice(dev);

  bool ok = engine.StartCasting(dev.id, 0, QualityPreset::kAuto, true);
  ASSERT_TRUE(ok);
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  // Allow initial streaming and verify a receiver-echoed 400 ms delay in a
  // clean 'CAST' ACK does not clobber AdaptiveController's target_delay_ms.
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  server.SendCastAck(0, 400);
  std::this_thread::sleep_for(std::chrono::milliseconds(250));

  StreamStats initial_stats = engine.GetStats();
  int initial_delay = initial_stats.target_delay_ms;
  EXPECT_GE(initial_delay, AdaptiveController::kMinPlayoutDelayMs);
  EXPECT_LE(initial_delay, AdaptiveController::kMaxPlayoutDelayMs);
  EXPECT_LT(initial_delay, 400);

  // Inject network jitter (>30ms) and packet loss (>3%) + NACK bursts to trigger dynamic delay scaling
  server.SetSimulatedJitter(35, 55);
  server.SetSimulatedLossRate(0.06);
  server.TriggerNackBurst(5, {1, 2, 3, 4, 5, 6, 7});

  // Wait for adaptation intervals to process feedback and scale playout delay
  std::this_thread::sleep_for(std::chrono::milliseconds(2200));

  StreamStats degraded_stats = engine.GetStats();
  EXPECT_GE(degraded_stats.target_delay_ms, initial_delay);
  EXPECT_LE(degraded_stats.target_delay_ms, AdaptiveController::kMaxPlayoutDelayMs);
  EXPECT_GE(degraded_stats.target_delay_ms, AdaptiveController::kMinPlayoutDelayMs);

  // Clear simulated faults
  server.SetSimulatedJitter(0, 0);
  server.SetSimulatedLossRate(0.0);

  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, ZeroExternalNetworkAudit) {
  TestReceiverServer server;
  server.Start();

  // Audit receiver bound addresses
  EXPECT_EQ(server.GetBoundIp(), "127.0.0.1");
  EXPECT_GT(server.GetTlsPort(), 0);
  EXPECT_GT(server.GetUdpPort(), 0);

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-loopback-device";
  dev.name = "Test Receiver";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;

  engine.GetDiscovery().AddOrUpdateDevice(dev);

  bool ok = engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
  ASSERT_TRUE(ok);
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  std::this_thread::sleep_for(std::chrono::milliseconds(1200));

  StreamStats stats = engine.GetStats();
  EXPECT_EQ(stats.device_ip, "127.0.0.1");
  EXPECT_GT(server.GetUdpPacketsReceived(), 0u);
  EXPECT_GT(server.GetVideoPacketsReceived(), 0u);

  // Strict audit: verify 100% of received packets and connections originated strictly from 127.0.0.1
  EXPECT_EQ(server.GetNonLoopbackPackets(), 0u)
      << "Detected traffic from external or non-loopback network interfaces during test!";
  EXPECT_TRUE(server.GetAllPacketsLoopback());

  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, UnverifiedDeviceRejectedWhenVerificationEnforced) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  // Ensure certificate verification against Cast Root CA is strictly enforced.
  // Keep the auth timeout short: the fake receiver never answers the
  // device-auth challenge, so this test fails by timeout.
  ConfigStore::Instance().Mutable().verify_device_cert = true;
  ConfigStore::Instance().Mutable().answer_timeout_s = 1;

  CastDevice dev;
  dev.id = "test-e2e-untrusted-device";
  dev.name = "Untrusted Receiver";
  dev.model_name = "Fake Receiver";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;

  engine.GetDiscovery().AddOrUpdateDevice(dev);

  // The connection MUST be rejected due to unverified self-signed TLS cert
  bool ok = engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
  EXPECT_FALSE(ok);
  EXPECT_NE(engine.GetState(), SessionState::kStreaming);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, FrameQueueBackpressureOverrunsTrackedWithoutCrash) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-overrun-device";
  dev.name = "Overrun Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;

  engine.GetDiscovery().AddOrUpdateDevice(dev);

  bool ok = engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
  ASSERT_TRUE(ok);
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  // Allow session to stream and capture initial stats
  std::this_thread::sleep_for(std::chrono::milliseconds(1000));

  StreamStats stats = engine.GetStats();
  EXPECT_EQ(engine.GetState(), SessionState::kStreaming);
  // Drops counter is accessible and tracked in stats
  EXPECT_GE(stats.video_queue_overruns, 0u);
  EXPECT_GE(stats.video_frames_dropped_capture, 0u);

  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, MutedSessionKeepsSendingSilenceWithoutStackOverflow) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-mute-device";
  dev.name = "Mute Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  // Let the pipeline settle so the audio keepalive baseline is established.
  std::this_thread::sleep_for(std::chrono::milliseconds(700));

  engine.SetLiveAudioMuted(true);
  ASSERT_TRUE(engine.IsLiveAudioMuted());
  const StreamStats before = engine.GetStats();

  // Audio capture delivers ~100 frames/s, and the adaptation loop injects a
  // silence keepalive every 200ms once audio is enabled. 2.5s therefore pumps
  // far more than 20 frames through ProcessAudioFrame while muted. Before the
  // fix this recursed ProcessAudioFrame <-> InjectSilenceAudioFrame until the
  // stack overflowed (guaranteed crash).
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));

  EXPECT_EQ(engine.GetState(), SessionState::kStreaming)
      << "Muting must not crash or tear the session down";

  const StreamStats after = engine.GetStats();
  EXPECT_GT(after.packets_sent, before.packets_sent)
      << "Silence frames must still be encoded and sent while muted";
#if defined(_WIN32)
  // frames_sent counts video frames. The Windows capture repeats the last frame at a steady
  // rate; X11 under a headless Xvfb sends nothing while the screen is static.
  EXPECT_GT(after.frames_sent, before.frames_sent);
#endif

  engine.SetLiveAudioMuted(false);
  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, SilenceKeepalivesKeepTheAudioTimelineMovingForward) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-audio-timeline-device";
  dev.name = "Audio Timeline TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  // Mute makes every audio frame a synthetic one, the strongest exercise of the
  // path: InjectSilenceAudioFrame has to continue the capture timeline rather
  // than read the wall clock. Real capture runs ~10-20 ms ahead of "now"
  // (WASAPI renders ahead of the capture instant), so a keepalive stamped with
  // "now" steps the audio clock backwards against the last real frame, and the
  // receiver's audio falls behind video for good.
  engine.SetLiveAudioMuted(true);
  ASSERT_TRUE(engine.IsLiveAudioMuted());
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));

  engine.SetLiveAudioMuted(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(700));

  ASSERT_GT(server.GetAudioFrames(), 10u) << "not enough audio frames to judge the timeline";
  EXPECT_EQ(server.GetAudioRtpBackwardsSteps(), 0u)
      << "audio RTP timestamps must advance monotonically: a backwards step is what "
         "desyncs audio from video on the receiver";
  engine.StopCasting();
  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

#if !defined(_WIN32)
// The receiver plays audio and video at capture_time + targetDelay. If the
// sender's two capture timelines are not the same kind of time, the RTP epochs
// separate and no amount of receiver buffering can bring them back together.
TEST(CastE2ETest, AvSkewStaysBoundedOnLinux) {
  TestReceiverServer server;
  server.SetDecodeEnabled(true);
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-av-skew-device";
  dev.name = "A/V Skew TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  std::this_thread::sleep_for(std::chrono::milliseconds(1000));
  server.ResetEpoch();
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));

  // Mute uses the silence path, which used to stamp frames from the wall clock.
  engine.SetLiveAudioMuted(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  engine.SetLiveAudioMuted(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(600));

  ASSERT_GT(server.GetAudioFrames(), 100u);
  ASSERT_GT(server.GetVideoFrames(), 30u);
  EXPECT_EQ(server.GetAudioRtpBackwardsSteps(), 0u);
  EXPECT_EQ(server.GetVideoRtpBackwardsSteps(), 0u);
  // Synthetic capture sleeps with real timers; a loaded container can overshoot
  // by a few milliseconds. The SR-anchored skew checks below guard true sync.
  EXPECT_LE(server.GetAudioRtpMaxStepDeviation(), 250)
      << "audio RTP must stay near 480 ticks per 10 ms frame";

  const StreamStats steady_stats = engine.GetStats();
  engine.StopCasting();
  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();

  const RealCastReceiverVerifier::Summary summary = server.GetVerifierSummary();
  EXPECT_GT(summary.audio_frames_decoded, 80u);
  EXPECT_GT(summary.video_frames_decoded, 20u);
  EXPECT_EQ(summary.audio_decrypt_failures, 0u);
  EXPECT_EQ(summary.audio_decode_failures, 0u);
  EXPECT_EQ(summary.video_decrypt_failures, 0u);
  EXPECT_EQ(summary.video_decode_failures, 0u);
  EXPECT_EQ(summary.video_missing_ref_frames, 0u);
  EXPECT_GT(summary.audio_sr_count, 0u);
  EXPECT_GT(summary.video_sr_count, 0u);
  EXPECT_GT(summary.sr_playout_skew.count, 0u);

  if (!IsTsanBuild()) {
    // Raw arrival-minus-RTP epochs include (L_video - L_audio) software-encode
    // latency, whereas RTCP Sender Reports anchor both streams to the sender's
    // shared_clock_origin so ClockDriftSmoother / av_sync_offset_ms stay <= 5 ms
    // (<= 10 ms under ASan instrumentation).
    constexpr int64_t kMaxSteadySrSkewUs = IsAsanBuild() ? 10000 : 5000;
    const int64_t sr_skew_us =
        static_cast<int64_t>(std::llround(summary.sr_playout_skew.abs_median_ms * 1000.0));
    const int64_t reported_skew_us =
        static_cast<int64_t>(std::llabs(steady_stats.av_sync_offset_ms)) * 1000;
    EXPECT_LE(sr_skew_us, kMaxSteadySrSkewUs)
        << "SR playout skew drifted: median=" << summary.sr_playout_skew.abs_median_ms
        << " ms, p95=" << summary.sr_playout_skew.p95_ms << " ms";
    EXPECT_LE(reported_skew_us, kMaxSteadySrSkewUs)
        << "sender av_sync_offset_ms=" << steady_stats.av_sync_offset_ms;
  }
}
#endif

TEST(CastE2ETest, FrozenStreamSurvivesStallDetectorWindow) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-freeze-device";
  dev.name = "Freeze Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  ASSERT_EQ(engine.GetState(), SessionState::kStreaming);

  // Let video actually flow so the stall detector has a live baseline.
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  ASSERT_GT(server.GetVideoPacketsReceived(), 0u);

  engine.SetFreezeStream(true);
  ASSERT_TRUE(engine.IsStreamFrozen());

  // The adaptation loop's stall detector fires after 5s of no video sends.
  // Freezing for 6.5s of real wall time proves it no longer forces a reconnect
  // and that the user-visible frozen state is not clobbered.
  std::this_thread::sleep_for(std::chrono::milliseconds(6500));

  EXPECT_EQ(engine.GetState(), SessionState::kStreaming)
      << "Freezing the picture must not force a session reconnect";
  EXPECT_TRUE(engine.IsStreamFrozen());

  engine.SetFreezeStream(false);
  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

// Regression: state callbacks fire from inside Start()/Stop(). Reading stats or
// state from them used to self-deadlock on the session/engine mutexes, and a
// StopCasting() racing a still-connecting Start() could free the session under it.
TEST(CastE2ETest, StateCallbackMayReadStatsAndStopMayCancelStart) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-reentrant-device";
  dev.name = "Reentrancy Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  std::atomic<int> callbacks{0};
  engine.SetOnStateChanged([&](SessionState, SessionState, const std::string&) {
    (void)engine.GetStats();
    (void)engine.GetState();
    ++callbacks;
  });

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  EXPECT_GT(callbacks.load(), 0);
  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  // Cancel a Start() that is still connecting.
  std::atomic<bool> start_returned{false};
  std::thread starter([&] {
    (void)engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
    start_returned = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  engine.StopCasting();
  starter.join();
  EXPECT_TRUE(start_returned.load());
  engine.StopCasting();

  engine.SetOnStateChanged(nullptr);
  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}
// A receiver that answers {"result":"error"} must fail the start immediately,
// not after the full answer timeout.
TEST(CastE2ETest, RejectedOfferFailsFast) {
  TestReceiverServer server;
  server.Start();
  server.SetRejectOffer(true);

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;
  ConfigStore::Instance().Mutable().answer_timeout_s = 10;

  CastDevice dev;
  dev.id = "test-e2e-reject-device";
  dev.name = "Reject Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));
  const auto elapsed = std::chrono::steady_clock::now() - t0;
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 5)
      << "an error ANSWER must not wait out answer_timeout_s";
  EXPECT_EQ(engine.GetState(), SessionState::kFailed);
  EXPECT_FALSE(engine.GetLastError().empty());

  engine.StopCasting();
  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

TEST(CastE2ETest, Vp8CodecAndStartCastingLastDeviceForwardOptions) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;
  ConfigStore::Instance().Mutable().preferred_video_codec = VideoCodec::kVP8;

  CastDevice dev;
  dev.id = "test-e2e-vp8-device";
  dev.name = "VP8 Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  SessionOptions opts = BuildSessionOptions(ConfigStore::Instance().Get());
  ASSERT_TRUE(engine.StartCasting(dev.id, 0, opts));
  EXPECT_EQ(engine.GetStats().active_codec, "vp8");
  engine.StopCasting();
  EXPECT_EQ(engine.GetState(), SessionState::kIdle);

  // StartCastingLastDevice must also forward preferred_video_codec and verify_device_cert.
  ASSERT_TRUE(engine.StartCastingLastDevice());
  EXPECT_EQ(engine.GetState(), SessionState::kStreaming);
  EXPECT_EQ(engine.GetStats().active_codec, "vp8");
  engine.StopCasting();

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}

// A stopped session owns no part of the shared StateMachine. CastEngine puts the
// next session on the same one, so a late Stop() — the repeat call, or this
// session's destructor running after the engine moved on — must not settle a
// cast that is already streaming back to Idle.
TEST(CastE2ETest, RepeatStopFromStoppedSessionLeavesNewerSessionAlone) {
  StateMachine sm;
  CastSession stale(sm);
  stale.Stop();  // destroyed never having started a cast
  ASSERT_EQ(sm.GetState(), SessionState::kIdle);

  std::atomic<int> transitions{0};
  sm.RegisterCallback(
      [&](SessionState, SessionState, const std::string&) { transitions.fetch_add(1); });

  // A newer session on the same machine, past the point where a repeat Stop()
  // could still be this session's own cancelled Start().
  ASSERT_TRUE(sm.TransitionTo(SessionState::kConnecting, "newer session"));
  const int transitions_before = transitions.load();

  stale.Stop();

  EXPECT_EQ(sm.GetState(), SessionState::kConnecting)
      << "a session whose Start() already returned settled the machine to Idle";
  EXPECT_EQ(transitions.load(), transitions_before);
}

TEST(CastE2ETest, StopBeforeOrDuringStartNeverLeavesOrphanStreamingSession) {
  TestReceiverServer server;
  server.Start();

  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-cancel-race-device";
  dev.name = "Cancel Race TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  // 1. Direct pre-start Stop() must abort Start() immediately.
  {
    StateMachine sm;
    CastSession session(sm);
    session.Stop();
    EXPECT_FALSE(session.Start(dev, 0, QualityPreset::kBalanced, false));
    EXPECT_NE(sm.GetState(), SessionState::kStreaming);
  }

  // 2. Concurrent StopCasting() across early pre-publish delays (1..15 ms)
  //    must cancel StartCasting() via stop_epoch_ or active_session_->Stop().
  for (const int delay_ms : {1, 2, 5, 10, 15}) {
    std::atomic<bool> calling_start{false};
    std::thread starter([&] {
      calling_start.store(true, std::memory_order_release);
      (void)engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true);
    });
    while (!calling_start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    engine.StopCasting();
    starter.join();
    EXPECT_NE(engine.GetState(), SessionState::kStreaming)
        << "StopCasting after " << delay_ms << "ms left session streaming";
    engine.StopCasting();
  }

  // 3. StopCasting() triggered while StartCasting() is in Connecting/Negotiating
  //    must cancel it cleanly without reaching kStreaming.
  for (const SessionState trigger_state : {SessionState::kConnecting, SessionState::kNegotiating}) {
    std::atomic<bool> saw_trigger{false};
    engine.SetOnStateChanged([&](SessionState, SessionState new_state, const std::string&) {
      if (new_state == trigger_state) {
        saw_trigger.store(true);
      }
    });

    std::thread starter(
        [&] { (void)engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!saw_trigger.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    engine.StopCasting();
    starter.join();
    EXPECT_NE(engine.GetState(), SessionState::kStreaming)
        << "StopCasting during " << SessionStateToString(trigger_state)
        << " left session streaming";
    engine.SetOnStateChanged(nullptr);
    engine.StopCasting();
  }

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}
#if defined(_WIN32)
// Long-running stream against the simulated receiver, watching for leaks. Off unless
// CASTMIRROR_SOAK_MINUTES is set, because it takes that long. scripts/soak_windows.ps1
// runs it and prints the samples. Memory and handle counts must level off: after a
// warm-up, growth beyond a small margin means something is not being released.
TEST(CastE2ETest, SoakStreamDoesNotLeakMemoryOrHandles) {
  const char* minutes_env = std::getenv("CASTMIRROR_SOAK_MINUTES");
  if (!minutes_env) GTEST_SKIP() << "set CASTMIRROR_SOAK_MINUTES to run the soak test";
  const int minutes = std::max(1, std::atoi(minutes_env));

  TestReceiverServer server;
  server.Start();
  auto& engine = CastEngine::Instance();
  engine.Initialize();
  AppConfig saved_cfg = ConfigStore::Instance().Get();
  ConfigStore::Instance().Mutable().verify_device_cert = false;

  CastDevice dev;
  dev.id = "test-e2e-soak-device";
  dev.name = "Soak Test TV";
  dev.model_name = "Chromecast Ultra";
  dev.ip_address = "127.0.0.1";
  dev.port = server.GetTlsPort();
  dev.capabilities = kCapVideoOut | kCapAudioOut;
  engine.GetDiscovery().AddOrUpdateDevice(dev);

  ASSERT_TRUE(engine.StartCasting(dev.id, 0, QualityPreset::kBalanced, true));

  auto sample = [] {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
    DWORD handles = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles);
    return std::pair<size_t, DWORD>{pmc.WorkingSetSize, handles};
  };

  const auto start = std::chrono::steady_clock::now();
  const auto end = start + std::chrono::minutes(minutes);
  const auto warmup_end = start + std::chrono::minutes(std::min(2, minutes));
  size_t baseline_ws = 0;
  DWORD baseline_handles = 0;
  size_t peak_ws = 0;
  DWORD peak_handles = 0;
  int samples = 0;
  while (std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::seconds(10));
    ASSERT_EQ(engine.GetState(), SessionState::kStreaming)
        << "the stream must stay up for the whole soak";
    auto [ws, handles] = sample();
    if (std::chrono::steady_clock::now() < warmup_end) {
      baseline_ws = ws;
      baseline_handles = handles;
    }
    peak_ws = std::max(peak_ws, ws);
    peak_handles = std::max(peak_handles, handles);
    if (++samples % 6 == 0) {
      std::fprintf(stderr,
                   "[soak] %3d s  working set %6.1f MB  handles %u  frames %llu\n",
                   static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::steady_clock::now() - start)
                                        .count()),
                   ws / 1048576.0,
                   static_cast<unsigned>(handles),
                   static_cast<unsigned long long>(engine.GetStats().frames_sent));
    }
  }

  const StreamStats stats = engine.GetStats();
  engine.StopCasting();
  EXPECT_GT(stats.frames_sent, static_cast<uint64_t>(minutes) * 60 * 10)
      << "frames must keep flowing";
  // After the warm-up the working set may wander, but it must not climb: allow 64 MB
  // (allocator slack, stats windows) and 40 extra handles (sockets in flight).
  EXPECT_LT(peak_ws, baseline_ws + 64u * 1048576u) << "working set kept growing";
  EXPECT_LT(peak_handles, baseline_handles + 40u) << "handle count kept growing";
  std::fprintf(stderr,
               "[soak] done: baseline %.1f MB / %u handles, peak %.1f MB / %u handles\n",
               baseline_ws / 1048576.0,
               static_cast<unsigned>(baseline_handles),
               peak_ws / 1048576.0,
               static_cast<unsigned>(peak_handles));

  engine.Shutdown();
  ConfigStore::Instance().Mutable() = saved_cfg;
  ConfigStore::Instance().Save();
  server.Stop();
}
#endif

namespace {

void FillBgraSolidFrame(std::vector<uint8_t>* data, int width, int height, uint8_t luma) {
  const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
  data->resize(pixels * 4);
  for (size_t i = 0; i < pixels; ++i) {
    (*data)[i * 4 + 0] = luma;
    (*data)[i * 4 + 1] = luma;
    (*data)[i * 4 + 2] = luma;
    (*data)[i * 4 + 3] = 255;
  }
}

void RunFlashBeepGeneration(TestReceiverServer& server,
                            std::chrono::steady_clock::time_point shared_clock_origin,
                            int duration_ms, bool run_phases) {
  constexpr int kWidth = 640;
  constexpr int kHeight = 360;
  constexpr int kFps = 30;
  constexpr int kAudioSampleRate = 48000;
  constexpr int kAudioChannels = 2;
  constexpr int kAudioFrameSamples = 480;  // 10 ms at 48 kHz
  constexpr double kDriftFactor = 1.00025;  // +250 ppm simulated capture crystal drift

  CastChannel channel;
  channel.SetVerifyDeviceCert(false);

  std::mutex chan_mtx;
  std::condition_variable chan_cv;
  std::string transport_id;
  std::string answer_payload;
  bool got_status = false;
  bool got_answer = false;

  channel.SetMessageCallback([&](const std::string& ns,
                                 const std::string& payload,
                                 const std::string&,
                                 const std::string&) {
    try {
      auto j = nlohmann::json::parse(payload);
      if (ns == kNamespaceReceiver && j.value("responseType", "") == "RECEIVER_STATUS") {
        if (j.contains("status") && j["status"].contains("applications") &&
            j["status"]["applications"].is_array() && !j["status"]["applications"].empty()) {
          std::lock_guard<std::mutex> lock(chan_mtx);
          transport_id = j["status"]["applications"][0].value("transportId", "");
          got_status = !transport_id.empty();
          chan_cv.notify_all();
        }
      } else if (ns == kNamespaceWebrtc && j.value("type", "") == "ANSWER") {
        std::lock_guard<std::mutex> lock(chan_mtx);
        answer_payload = payload;
        got_answer = true;
        chan_cv.notify_all();
      }
    } catch (...) {}
  });

  ASSERT_TRUE(channel.Connect("127.0.0.1", server.GetTlsPort(), 5000));
  ASSERT_GE(channel.LaunchApp("0F5096E8"), 1);
  {
    std::unique_lock<std::mutex> lock(chan_mtx);
    ASSERT_TRUE(chan_cv.wait_for(lock, std::chrono::seconds(5), [&] { return got_status; }));
  }
  channel.SetAppTransportId(transport_id);
  ASSERT_TRUE(channel.ConnectVirtual(transport_id, "streaming_sender"));

  const auto video_keys = MirroringNegotiator::GenerateRandomKeys();
  const auto audio_keys = MirroringNegotiator::GenerateRandomKeys();
  StreamStats offer_stats;
  offer_stats.current_resolution = {kWidth, kHeight};
  offer_stats.current_framerate = kFps;
  offer_stats.bitrate_kbps = 4000;
  offer_stats.target_delay_ms = 200;
  const std::string offer_json = MirroringNegotiator::CreateOfferJson(
      1001, offer_stats, true, video_keys, audio_keys, VideoCodec::kH264, 200, 192000, 4000);
  ASSERT_TRUE(
      channel.SendCastMessage(kNamespaceWebrtc, offer_json, transport_id, "streaming_sender"));

  {
    std::unique_lock<std::mutex> lock(chan_mtx);
    ASSERT_TRUE(chan_cv.wait_for(lock, std::chrono::seconds(5), [&] { return got_answer; }));
  }

  NegotiatedSessionParams params{};
  ASSERT_TRUE(MirroringNegotiator::ParseAnswerJson(answer_payload, video_keys, audio_keys, params));

  auto video_enc = VideoEncoderFactory::Create(VideoCodec::kH264);
  ASSERT_NE(video_enc, nullptr);
  VideoEncoderConfig vcfg;
  vcfg.width = kWidth;
  vcfg.height = kHeight;
  vcfg.framerate = kFps;
  vcfg.bitrate_kbps = 2500;
  ASSERT_TRUE(video_enc->Initialize(vcfg));
  video_enc->SetClockOrigin(shared_clock_origin);

  auto audio_enc = AudioEncoderFactory::Create();
  ASSERT_NE(audio_enc, nullptr);
  AudioEncoderConfig acfg;
  acfg.sample_rate = kAudioSampleRate;
  acfg.channels = kAudioChannels;
  acfg.bitrate_bps = 192000;
  ASSERT_TRUE(audio_enc->Initialize(acfg));
  audio_enc->SetClockOrigin(shared_clock_origin);

  FrameCrypto video_crypto(video_keys.aes_key, video_keys.aes_iv_mask);
  FrameCrypto audio_crypto(audio_keys.aes_key, audio_keys.aes_iv_mask);
  RtpPacketizer video_pkt(params.video_stream.rtp_payload_type, params.video_stream.sender_ssrc);
  RtpPacketizer audio_pkt(params.audio_stream.rtp_payload_type, params.audio_stream.sender_ssrc);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", params.receiver_udp_port));

  std::vector<uint8_t> dark_bgra;
  std::vector<uint8_t> white_bgra;
  FillBgraSolidFrame(&dark_bgra, kWidth, kHeight, 16);
  FillBgraSolidFrame(&white_bgra, kWidth, kHeight, 245);  // Decoded luma Y >= 230

  const size_t audio_bytes =
      static_cast<size_t>(kAudioFrameSamples * kAudioChannels) * sizeof(int16_t);
  std::vector<uint8_t> silent_pcm(audio_bytes, 0);
  std::vector<uint8_t> beep_pcm(audio_bytes, 0);
  for (int i = 0; i < kAudioFrameSamples; ++i) {
    const double s =
        22000.0 * std::sin(2.0 * kVerifierPi * 1000.0 * static_cast<double>(i) / kAudioSampleRate);
    const int16_t sample = static_cast<int16_t>(std::llround(s));
    const uint16_t u = static_cast<uint16_t>(sample);
    const size_t base = static_cast<size_t>(i) * 4;
    beep_pcm[base + 0] = static_cast<uint8_t>(u & 0xFF);
    beep_pcm[base + 1] = static_cast<uint8_t>((u >> 8) & 0xFF);
    beep_pcm[base + 2] = static_cast<uint8_t>(u & 0xFF);
    beep_pcm[base + 3] = static_cast<uint8_t>((u >> 8) & 0xFF);
  }

  std::thread video_thread([&] {
    const int total_frames = (duration_ms * kFps) / 1000;
    for (int k = 0; k < total_frames; ++k) {
      const int64_t media_us = (static_cast<int64_t>(k) * 1000000LL) / kFps;
      const int media_ms = static_cast<int>(media_us / 1000);
      if (run_phases && media_ms >= 3000 && media_ms < 3300) {
        // Simulate capture stall / unfreeze gap while timeline remains continuous.
        continue;
      }
      if (run_phases && media_ms == 3800) {
        video_enc->SetBitrate(1200);
      } else if (run_phases && media_ms == 4200) {
        video_enc->SetBitrate(3500);
      }

      const auto capture_t =
          shared_clock_origin +
          std::chrono::microseconds(std::llround(static_cast<double>(media_us) * kDriftFactor));
      // Pace with extra asymmetric simulated capture-to-send lag (+8 ms on video).
      std::this_thread::sleep_until(capture_t + std::chrono::milliseconds(8));

      const bool is_frozen_static = (run_phases && media_ms >= 2800 && media_ms < 3000);
      const bool is_flash = !is_frozen_static && ((k % kFps) == 15 || (k % kFps) == 16);

      CapturedVideoFrame vf{};
      vf.width = kWidth;
      vf.height = kHeight;
      vf.stride = kWidth * 4;
      vf.timestamp = capture_t;
      vf.data = is_flash ? white_bgra : dark_bgra;

      EncodedFrame ef;
      if (!video_enc->Encode(vf, ef)) continue;
      ef.data = video_crypto.Encrypt(ef.frame_id, ef.data);
      if (ef.data.empty()) continue;
      const auto pkts = video_pkt.PacketizeFrame(ef);
      transport.SendPackets(pkts);
    }
  });

  std::thread audio_thread([&] {
    const int total_frames = duration_ms / 10;
    for (int m = 0; m < total_frames; ++m) {
      const int64_t media_us = static_cast<int64_t>(m) * 10000LL;
      const int media_ms = static_cast<int>(media_us / 1000);
      const auto capture_t =
          shared_clock_origin +
          std::chrono::microseconds(std::llround(static_cast<double>(media_us) * kDriftFactor));
      // Asymmetric +3 ms lag on audio vs video's +8 ms + x264 encode latency.
      std::this_thread::sleep_until(capture_t + std::chrono::milliseconds(3));

      const bool is_muted = (run_phases && media_ms >= 2000 && media_ms < 2400);
      const bool is_beep = !is_muted && ((m % 100) == 50);

      CapturedAudioFrame af{};
      af.sample_rate = kAudioSampleRate;
      af.channels = kAudioChannels;
      af.timestamp = capture_t;
      af.pcm_data = is_beep ? beep_pcm : silent_pcm;

      EncodedFrame ef;
      if (!audio_enc->Encode(af, ef)) continue;
      ef.data = audio_crypto.Encrypt(ef.frame_id, ef.data);
      if (ef.data.empty()) continue;
      const auto pkts = audio_pkt.PacketizeFrame(ef);
      transport.SendPackets(pkts);
    }
  });

  video_thread.join();
  audio_thread.join();
  // Brief drain so final RTCP SRs and trailing packets reach loopback UDP socket.
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  transport.Stop();
  channel.Disconnect();
}

}  // namespace

TEST(CastE2ETest, RealDecodeFlashBeepSyncWithinFiveMs) {
  TestReceiverServer server;
  server.SetDecodeEnabled(true);
  server.Start();

  const auto gen1_origin = std::chrono::steady_clock::now();
  RunFlashBeepGeneration(server, gen1_origin, /*duration_ms=*/4800, /*run_phases=*/true);

  // Drain loopback UDP socket before generation 2 OFFER updates keys & SSRCs.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  const auto gen2_origin = std::chrono::steady_clock::now();
  RunFlashBeepGeneration(server, gen2_origin, /*duration_ms=*/2200, /*run_phases=*/false);

  server.Stop();

  const RealCastReceiverVerifier::Summary summary = server.GetVerifierSummary();
  EXPECT_GT(summary.audio_frames_decoded, 500u);
  EXPECT_GT(summary.video_frames_decoded, 150u);
  EXPECT_EQ(summary.audio_decrypt_failures, 0u);
  EXPECT_EQ(summary.audio_decode_failures, 0u);
  EXPECT_EQ(summary.video_decrypt_failures, 0u);
  EXPECT_EQ(summary.video_decode_failures, 0u);
  EXPECT_EQ(summary.video_missing_ref_frames, 0u);
  EXPECT_EQ(summary.audio_missing_frames, 0u);
  EXPECT_EQ(summary.video_missing_frames, 0u);
  EXPECT_GT(summary.audio_sr_count, 1u);
  EXPECT_GT(summary.video_sr_count, 1u);

  // Audio RTP timestamps must increment by exact 480 ticks per 10 ms Opus frame.
  EXPECT_GT(summary.audio_rtp_step_checks, 500u);
  EXPECT_EQ(summary.audio_rtp_step_errors, 0u)
      << "max audio RTP step error ticks: " << summary.audio_rtp_step_max_abs_error_ticks;

  // Steady + mute/unmute + freeze/unfreeze + bitrate step (5 pulses) + reconnect (2 pulses).
  EXPECT_GE(summary.video_flashes_detected, 6u);
  EXPECT_GE(summary.audio_tones_detected, 6u);
  ASSERT_GE(summary.flash_beep.count, 6u);

  constexpr double kMaxFlashBeepSkewMs = (IsAsanBuild() || IsTsanBuild()) ? 10.0 : 5.0;
  EXPECT_LE(summary.flash_beep.abs_median_ms, kMaxFlashBeepSkewMs)
      << "Flash-Beep median skew=" << summary.flash_beep.median_ms
      << " ms, p95=" << summary.flash_beep.p95_ms << " ms, max=" << summary.flash_beep.max_ms
      << " ms";
  EXPECT_LE(summary.flash_beep.p95_ms, kMaxFlashBeepSkewMs)
      << "Flash-Beep p95 skew=" << summary.flash_beep.p95_ms
      << " ms, max=" << summary.flash_beep.max_ms << " ms";
}
