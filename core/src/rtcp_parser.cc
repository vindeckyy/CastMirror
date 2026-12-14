#include "castcore/rtcp_parser.h"
#include "castcore/logger.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>

namespace castcore {

namespace {

inline uint16_t ReadUint16BE(const uint8_t* p) {
  return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

inline uint32_t ReadUint32BE(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// Expands an 8-bit truncated frame ID to the newest 32-bit frame ID that is
// <= reference_id (the last frame sent on that stream). Receiver feedback can
// only name frames we have already sent, so this is the only valid expansion,
// and it stays correct while the receiver lags up to 255 frames behind. The
// earlier nearest-within-128 rule turned a checkpoint stuck more than 128
// frames back (a receiver waiting on a frame lost in a Wi-Fi dropout) into a
// frame up to 128 ahead of anything sent, which made the transport wipe its
// retransmit cache and left the receiver frozen for good.
uint32_t ExpandFrameId(uint8_t truncated_id, uint32_t reference_id) {
  const uint32_t candidate = (reference_id & ~0xFFu) | truncated_id;
  if (candidate <= reference_id) {
    return candidate;
  }
  // Below the first 256 frames there is no earlier window to fall back to; the
  // id names a frame that was never sent, so leave it ahead of reference_id
  // where SafeCacheEraseLimit() ignores it.
  return reference_id >= 256 ? candidate - 256 : candidate;
}

uint32_t ReferenceFrameId(uint32_t media_ssrc, uint32_t fallback,
                          const std::map<uint32_t, uint32_t>* last_frame_by_ssrc) {
  if (last_frame_by_ssrc) {
    auto it = last_frame_by_ssrc->find(media_ssrc);
    if (it != last_frame_by_ssrc->end()) {
      return it->second;
    }
  }
  return fallback;
}

uint32_t ComputeSystemNtpMid32() {
  const auto now_epoch = std::chrono::system_clock::now().time_since_epoch();
  const uint64_t now_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(now_epoch).count());
  const uint32_t unix_seconds = static_cast<uint32_t>(now_us / 1000000ULL);
  const uint32_t fraction = static_cast<uint32_t>(((now_us % 1000000ULL) * 65536ULL) / 1000000ULL);
  return ((unix_seconds + 2208988800u) << 16) | (fraction & 0xFFFFu);
}

bool ParseInternal(const uint8_t* data, size_t length, uint32_t fallback_last_frame_id,
                   const std::map<uint32_t, uint32_t>* last_frame_by_ssrc, uint32_t ntp_mid32_now,
                   RtcpFeedback& out_feedback) {
  out_feedback = RtcpFeedback{};
  // Phase 2 fuzz hardening: empty/truncated/SDES/unknown PT must not crash
  if (!data || length < 4) return false;
  // Limit total blocks to avoid infinite loop on malformed length=0 loops
  constexpr size_t kMaxBlocks = 64;
  size_t blocks_parsed = 0;

  size_t offset = 0;
  bool parsed_any = false;

  while (offset + 4 <= length && blocks_parsed < kMaxBlocks) {
    uint8_t b0 = data[offset];
    uint8_t pt = data[offset + 1];
    // Validate RTCP version (should be 2), but tolerate 0 as fuzz; just skip if not 2?
    uint8_t version = (b0 >> 6) & 0x03;
    // Allow fuzz corpus with version !=2 to be safely skipped, not crash
    if (version != 2) {
      // Try to still parse length to skip, but if length is unreasonable, break
      uint16_t words = ReadUint16BE(&data[offset + 2]);
      size_t block_len = (static_cast<size_t>(words) + 1) * 4;
      if (offset + block_len > length) {
        break;
      }
      offset += block_len;
      ++blocks_parsed;
      continue;
    }
    uint16_t words = ReadUint16BE(&data[offset + 2]);
    size_t block_len = (static_cast<size_t>(words) + 1) * 4;

    if (offset + block_len > length) {
      break;  // Truncated / malformed packet -> stop parsing, return what we have
    }

    uint8_t count_or_subtype = b0 & 0x1F;
    const uint8_t* block = &data[offset];

    if (pt == 201) {  // Receiver Report
      if (block_len >= 8) {
        out_feedback.receiver_ssrc = ReadUint32BE(&block[4]);
        // Report block n starts at 8 + 24*n and is SSRC_n(4), fraction lost(1),
        // cumulative lost(3), extended highest seq(4), jitter(4), LSR(4),
        // DLSR(4). An RR may describe up to 31 sources, so parse every complete
        // block and report it with the SSRC it belongs to; the scalar fields
        // keep their historical meaning (block 0 of the last RR).
        for (int i = 0; i < count_or_subtype; ++i) {
          const size_t rb_offset = 8 + 24 * static_cast<size_t>(i);
          if (rb_offset + 24 > block_len) break;  // truncated report block
          const uint8_t* rb = &block[rb_offset];
          RtcpReportBlock report;
          report.ssrc = ReadUint32BE(&rb[0]);
          report.fraction_lost = static_cast<double>(rb[4]) / 256.0;
          report.jitter = ReadUint32BE(&rb[12]);

          // RFC 3550 6.4.1 round-trip time. LSR (report block bytes 16..19) is
          // the middle 32 bits of the NTP timestamp from our last Sender Report;
          // DLSR (bytes 20..23) is the delay between the receiver receiving that
          // SR and emitting this RR, in 1/65536 s. Therefore
          //   rtt = (now_mid32 - LSR - DLSR) / 65536 s
          // with now_mid32 = ((unix_seconds + 2208988800) << 16) | ntp_fraction.
          const uint32_t lsr = ReadUint32BE(&rb[16]);
          const uint32_t dlsr = ReadUint32BE(&rb[20]);
          if (lsr != 0) {  // 0 => receiver has not seen a Sender Report from us yet
            const uint32_t now_mid32 =
                (ntp_mid32_now != 0) ? ntp_mid32_now : ComputeSystemNtpMid32();
            // Signed modular difference: a negative result is a wrapped or bogus
            // DLSR and is ignored rather than reported as a huge RTT.
            const int32_t delta = static_cast<int32_t>(now_mid32 - lsr - dlsr);
            if (delta > 0) {
              const double rtt_ms = (static_cast<double>(delta) / 65536.0) * 1000.0;
              constexpr double kMaxSaneRttMs = 3000.0;
              if (rtt_ms <= kMaxSaneRttMs) {
                report.rtt_ms = rtt_ms;
                report.has_rtt = true;
              }
            }
          }

          if (i == 0) {
            out_feedback.has_report_block = true;
            out_feedback.report_ssrc = report.ssrc;
            out_feedback.fraction_lost = report.fraction_lost;
            out_feedback.jitter = report.jitter;
            out_feedback.rtt_ms = report.rtt_ms;
            out_feedback.has_rtt = report.has_rtt;
          }
          out_feedback.report_blocks.push_back(report);
        }
        parsed_any = true;
      }
    } else if (pt == 202) {  // SDES - explicitly ignored but counted as parsed for robustness
      // SDES (Source Description) - not used for Cast, but fuzz corpus may contain it.
      // We treat it as successfully skipped, not as feedback. Do not set parsed_any.
      // Ensure we don't misinterpret SDES as CAST.
    } else if (pt == 204) {  // Application defined (RFC 3550 6.7)
      // An APP packet carries SSRC/CSRC at 4..7 and the 4-byte ASCII `name` at
      // 8..11, so the 'CAST' media SSRC this parser keys feedback on is not
      // there at all and the block is laid out differently. Applying the PSFB
      // offsets below to it read the name field as a media SSRC and dropped the
      // rest of the datagram; Cast feedback arrives as PT 206 (AFB, FMT 15), so
      // APP packets are skipped like any other PT this parser does not use.
    } else if (pt == 206) {  // Payload-specific feedback (RFC 4585)
      if (block_len >= 12) {
        out_feedback.receiver_ssrc = ReadUint32BE(&block[4]);
        out_feedback.sender_ssrc = ReadUint32BE(&block[8]);

        if (count_or_subtype == 1) {
          // Picture Loss Indicator (PLI) - PT 206 (Payload-Specific Feedback),
          // FMT 1 per RFC 4585.
          out_feedback.picture_loss_indicator = true;
          parsed_any = true;
        } else if (block_len >= 20) {
          uint32_t magic = ReadUint32BE(&block[12]);
          if (magic == 0x43415354) {  // 'CAST'
            uint32_t media_ssrc = out_feedback.sender_ssrc;
            uint32_t ref_fid =
                ReferenceFrameId(media_ssrc, fallback_last_frame_id, last_frame_by_ssrc);
            uint8_t ckpt_id_8 = block[16];
            // Spec range is 0..255 loss fields. The walk below is bounded by
            // block_len (itself bounded by the datagram length), so all 255 can
            // be consumed without reading past the message.
            const uint8_t loss_fields_count = block[17];
            const int playout_delay_ms = ReadUint16BE(&block[18]);
            const uint32_t checkpoint_fid = ExpandFrameId(ckpt_id_8, ref_fid);
            out_feedback.current_playout_delay_ms = playout_delay_ms;
            out_feedback.has_playout_delay = true;
            out_feedback.checkpoint_frame_id = checkpoint_fid;

            CastStreamFeedback cast_block;
            cast_block.sender_ssrc = media_ssrc;
            cast_block.checkpoint_frame_id = checkpoint_fid;
            cast_block.current_playout_delay_ms = playout_delay_ms;
            cast_block.has_playout_delay = true;

            size_t loss_offset = 20;
            int loss_parsed = 0;
            for (; loss_parsed < loss_fields_count && loss_offset + 4 <= block_len; ++loss_parsed) {
              uint8_t fid_8 = block[loss_offset];
              uint16_t pid = ReadUint16BE(&block[loss_offset + 1]);
              uint8_t bit_vector = block[loss_offset + 3];

              uint32_t full_fid = ExpandFrameId(fid_8, ref_fid);
              out_feedback.nacks.push_back({full_fid, pid, media_ssrc});

              // Check PID bit vector for subsequent missing packets
              for (int b = 0; b < 8; ++b) {
                if ((bit_vector >> b) & 1) {
                  out_feedback.nacks.push_back(
                      {full_fid, static_cast<uint16_t>(pid + b + 1), media_ssrc});
                }
              }
              loss_offset += 4;
            }

            // Optional 'CST2' selective ACK bitvector immediately follows loss_fields.
            if (loss_parsed == loss_fields_count && loss_offset + 8 <= block_len &&
                ReadUint32BE(&block[loss_offset]) == 0x43535432u) {
              // block[loss_offset + 4] is feedback_count.
              const uint8_t ack_bitvector_octets = block[loss_offset + 5];
              if (ack_bitvector_octets >= 2 && ack_bitvector_octets <= 254 &&
                  loss_offset + 6 + static_cast<size_t>(ack_bitvector_octets) <= block_len) {
                const uint8_t* bitvector = &block[loss_offset + 6];
                for (uint8_t oct = 0; oct < ack_bitvector_octets; ++oct) {
                  const uint8_t bits = bitvector[oct];
                  if (bits == 0) continue;
                  for (uint8_t bit = 0; bit < 8; ++bit) {
                    if ((bits >> bit) & 1u) {
                      const uint32_t acked_fid = checkpoint_fid + 2u +
                                                 static_cast<uint32_t>(oct) * 8u +
                                                 static_cast<uint32_t>(bit);
                      cast_block.acked_frame_ids.push_back(acked_fid);
                    }
                  }
                }
              }
            }

            out_feedback.cast_blocks.push_back(std::move(cast_block));
            parsed_any = true;
          }
        }
      }
    } else if (pt == 207) {  // Extended Report
      // block[0..3] is the XR header and block[4..7] the report author SSRC, so
      // the first report block's type (BT) lives at block[8]. BT 4 is the
      // Receiver Reference Time Report (RFC 3611 4.1).
      if (block_len >= 12 && block[8] == 4) {
        parsed_any = true;
      }
    } else {
      // Unknown PT (fuzz corpus) - safely skip block without crashing or marking parsed_any.
      // Unknown PT blocks are counted as processed but not as successful feedback.
    }

    offset += block_len;
    ++blocks_parsed;
  }

  return parsed_any;
}

}  // namespace

bool RtcpParser::ParseCompoundPacket(const uint8_t* data, size_t length,
                                     uint32_t last_sent_frame_id, RtcpFeedback& out_feedback) {
  return ParseInternal(data, length, last_sent_frame_id, nullptr, 0, out_feedback);
}

bool RtcpParser::ParseCompoundPacket(const uint8_t* data, size_t length,
                                     const std::map<uint32_t, uint32_t>& last_frame_by_ssrc,
                                     RtcpFeedback& out_feedback) {
  return ParseInternal(data, length, 0, &last_frame_by_ssrc, 0, out_feedback);
}

bool RtcpParser::ParseCompoundPacket(const uint8_t* data, size_t length,
                                     uint32_t last_sent_frame_id, uint32_t ntp_mid32_now,
                                     RtcpFeedback& out_feedback) {
  return ParseInternal(data, length, last_sent_frame_id, nullptr, ntp_mid32_now, out_feedback);
}

bool RtcpParser::ParseCompoundPacket(const uint8_t* data, size_t length,
                                     const std::map<uint32_t, uint32_t>& last_frame_by_ssrc,
                                     uint32_t ntp_mid32_now, RtcpFeedback& out_feedback) {
  return ParseInternal(data, length, 0, &last_frame_by_ssrc, ntp_mid32_now, out_feedback);
}

}  // namespace castcore
