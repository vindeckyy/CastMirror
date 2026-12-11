#ifndef CASTCORE_RTCP_PARSER_H_
#define CASTCORE_RTCP_PARSER_H_

#include "castcore/types.h"
#include <vector>
#include <cstdint>
#include <chrono>
#include <map>

namespace castcore {

struct PacketNack {
  uint32_t frame_id = 0;
  uint16_t packet_id = 0;
  // Media SSRC of the CAST block this NACK came from; a compound RTCP packet
  // can carry blocks for several streams.
  uint32_t ssrc = 0;
};

// One report block of an RTCP Receiver Report (RFC 3550 6.4.1). A single RR
// carries up to 31 of them, one per source SSRC, and the metrics are only
// meaningful together with the SSRC they describe: audio and video report their
// own loss, and their interarrival jitter is measured at 48 kHz vs 90 kHz.
struct RtcpReportBlock {
  uint32_t ssrc = 0;
  double fraction_lost = 0.0;
  uint32_t jitter = 0;
  bool has_rtt = false;
  double rtt_ms = 0.0;
};

struct CastStreamFeedback {
  uint32_t sender_ssrc = 0;
  uint32_t checkpoint_frame_id = 0;
  int current_playout_delay_ms = 400;
  bool has_playout_delay = false;
  std::vector<uint32_t> acked_frame_ids;
};

struct RtcpFeedback {
  // SSRC of the sender of the RTCP packet this feedback came from (the
  // receiver's own SSRC). A receiver report never names a media SSRC here, so
  // it says nothing about which stream the report blocks describe; use
  // report_ssrc / report_blocks for that.
  uint32_t receiver_ssrc = 0;
  uint32_t sender_ssrc = 0;
  bool picture_loss_indicator = false;
  uint32_t checkpoint_frame_id = 0;
  int current_playout_delay_ms = 400;
  // True when the receiver actually carried a playout-delay request (a CAST
  // feedback block was parsed). Distinguishes "asked for 400 ms" from the
  // default value on feedback that carried no CAST block at all.
  bool has_playout_delay = false;
  std::vector<PacketNack> nacks;
  // Loss/jitter/RTT come only from a Receiver Report block. A NACK-only or
  // PLI-only packet carries none, so consumers must not treat its zeroes as a
  // measurement (that diluted the RTT average and hid real loss).
  bool has_report_block = false;
  bool has_rtt = false;
  double fraction_lost = 0.0;
  uint32_t jitter = 0;
  double rtt_ms = 0.0;
  // SSRC that fraction_lost/jitter/rtt_ms above describe. They have always been
  // report block 0 of the last Receiver Report in the datagram, and they still
  // are; report_ssrc makes that attribution observable. report_blocks carries
  // every block of every RR, so a consumer that adapts one stream can pick the
  // block for its own SSRC instead of assuming the first one is it.
  uint32_t report_ssrc = 0;
  std::vector<RtcpReportBlock> report_blocks;
  // Per-stream CAST/CST2 feedback blocks parsed from PT 206 in this datagram.
  std::vector<CastStreamFeedback> cast_blocks;
};

class RtcpParser {
 public:
  static bool ParseCompoundPacket(const uint8_t* data, size_t length, uint32_t last_sent_frame_id,
                                  RtcpFeedback& out_feedback);

  static bool ParseCompoundPacket(const uint8_t* data, size_t length,
                                  const std::map<uint32_t, uint32_t>& last_frame_by_ssrc,
                                  RtcpFeedback& out_feedback);

  static bool ParseCompoundPacket(const uint8_t* data, size_t length, uint32_t last_sent_frame_id,
                                  uint32_t ntp_mid32_now, RtcpFeedback& out_feedback);

  static bool ParseCompoundPacket(const uint8_t* data, size_t length,
                                  const std::map<uint32_t, uint32_t>& last_frame_by_ssrc,
                                  uint32_t ntp_mid32_now, RtcpFeedback& out_feedback);
};

}  // namespace castcore

#endif  // CASTCORE_RTCP_PARSER_H_
