#include <gtest/gtest.h>
#include "castcore/rtp_packetizer.h"
#include "castcore/rtcp_parser.h"
#include "castcore/cast_transport.h"
#include <chrono>
#include <cstdint>
#include <map>
#include <vector>

using namespace castcore;

TEST(RtpPacketizerTest, KeyframesIncludeReferenceFrameIdLikeOpenscreen) {
  RtpPacketizer packetizer(96, 2, 1460);

  EncodedFrame frame;
  frame.dependency = FrameDependency::kKeyFrame;
  frame.frame_id = 1;
  frame.referenced_frame_id = 1;
  frame.rtp_timestamp = 1500;
  frame.playout_delay = std::chrono::milliseconds(400);
  frame.data.resize(64, 0x55);

  auto packets = packetizer.PacketizeFrame(frame);
  ASSERT_FALSE(packets.empty());
  const auto& pkt = packets[0];
  ASSERT_GE(pkt.data.size(), 23u);
  // K=1, R=1, EXT=1 -> 0xC1
  EXPECT_EQ(pkt.data[12], 0xC1);
  EXPECT_EQ(pkt.data[13], 1u);  // frame id
  EXPECT_EQ(pkt.data[18], 1u);  // referenced frame id always present
}

TEST(RtpPacketizerTest, SplitsLargeFramesAcrossPackets) {
  RtpPacketizer packetizer(96, 2, 1000);  // 1000 byte MTU

  EncodedFrame frame;
  frame.dependency = FrameDependency::kKeyFrame;
  frame.frame_id = 10;
  frame.referenced_frame_id = 10;
  frame.rtp_timestamp = 90000;
  frame.playout_delay = std::chrono::milliseconds(400);
  frame.data.resize(2500, 0x55);  // 2500 bytes payload -> should split into ~3 packets

  auto packets = packetizer.PacketizeFrame(frame);
  EXPECT_GE(packets.size(), 3u);

  for (size_t i = 0; i < packets.size(); ++i) {
    const auto& pkt = packets[i];
    EXPECT_LE(pkt.data.size(), 1000u);
    EXPECT_EQ(pkt.frame_id, 10u);
    EXPECT_EQ(pkt.packet_id, static_cast<uint16_t>(i));
    EXPECT_EQ(pkt.max_packet_id, static_cast<uint16_t>(packets.size() - 1));

    // Verify RTP Version 2 in byte 0
    EXPECT_EQ(pkt.data[0], 0x80);

    // Verify Marker bit only on last packet
    if (i == packets.size() - 1) {
      EXPECT_EQ(pkt.data[1] & 0x80, 0x80);
    } else {
      EXPECT_EQ(pkt.data[1] & 0x80, 0x00);
    }
  }
}

TEST(RtcpParserTest, ParseCastFeedbackAndLossFields) {
  // Construct simulated Cast RTCP feedback packet
  std::vector<uint8_t> rtcp(36, 0);

  // Common Header: V=2, Subtype=15, PT=206 (Payload Specific), Length = 8 words
  rtcp[0] = 0x8F;
  rtcp[1] = 206;
  rtcp[2] = 0x00;
  rtcp[3] = 0x08;

  // Receiver SSRC
  rtcp[4] = 0x00;
  rtcp[5] = 0x00;
  rtcp[6] = 0x27;
  rtcp[7] = 0x12;  // 10002
  // Sender SSRC
  rtcp[8] = 0x00;
  rtcp[9] = 0x00;
  rtcp[10] = 0x00;
  rtcp[11] = 0x02;  // 2

  // Magic 'CAST'
  rtcp[12] = 'C';
  rtcp[13] = 'A';
  rtcp[14] = 'S';
  rtcp[15] = 'T';

  // Checkpoint Frame ID = 15, Loss fields count = 1, Playout Delay = 400ms
  rtcp[16] = 15;
  rtcp[17] = 1;
  rtcp[18] = 0x01;
  rtcp[19] = 0x90;  // 400

  // Loss field 0: Frame ID = 16, Lost Packet ID = 3, Bit vector = 0
  rtcp[20] = 16;
  rtcp[21] = 0x00;
  rtcp[22] = 0x03;
  rtcp[23] = 0x00;

  RtcpFeedback fb;
  EXPECT_TRUE(RtcpParser::ParseCompoundPacket(rtcp.data(), rtcp.size(), 20, fb));
  EXPECT_EQ(fb.receiver_ssrc, 10002u);
  EXPECT_EQ(fb.sender_ssrc, 2u);
  EXPECT_EQ(fb.checkpoint_frame_id, 15u);
  EXPECT_EQ(fb.current_playout_delay_ms, 400);
  ASSERT_EQ(fb.nacks.size(), 1u);
  EXPECT_EQ(fb.nacks[0].frame_id, 16u);
  EXPECT_EQ(fb.nacks[0].packet_id, 3u);
}

TEST(RtcpParserTest, ExpandsCheckpointAgainstMatchingSsrc) {
  std::vector<uint8_t> rtcp(36, 0);
  rtcp[0] = 0x8F;
  rtcp[1] = 206;
  rtcp[2] = 0x00;
  rtcp[3] = 0x08;
  rtcp[8] = 0x00;
  rtcp[9] = 0x00;
  rtcp[10] = 0x00;
  rtcp[11] = 0x02;  // media SSRC 2
  rtcp[12] = 'C';
  rtcp[13] = 'A';
  rtcp[14] = 'S';
  rtcp[15] = 'T';
  rtcp[16] = 20;  // truncated checkpoint
  rtcp[17] = 0;
  rtcp[18] = 0x00;
  rtcp[19] = 0xC8;

  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[1] = 2000;  // audio far ahead
  last_by_ssrc[2] = 50;  // video

  RtcpFeedback fb;
  EXPECT_TRUE(RtcpParser::ParseCompoundPacket(rtcp.data(), rtcp.size(), last_by_ssrc, fb));
  EXPECT_EQ(fb.sender_ssrc, 2u);
  EXPECT_EQ(fb.checkpoint_frame_id, 20u);
}

TEST(RtcpCacheTest, IgnoresTruncatedCheckpointAheadOfLastSent) {
  EXPECT_EQ(CastTransport::SafeCacheEraseLimit(0, 250), 0u);
  // 33 frames ahead: beyond the truncation window, keep the whole cache.
  EXPECT_EQ(CastTransport::SafeCacheEraseLimit(283, 250), 0u);
  EXPECT_EQ(CastTransport::SafeCacheEraseLimit(10, 250), 10u);
  // Any checkpoint ahead of the last frame sent is impossible and must not
  // erase anything a lagging receiver may still NACK.
  EXPECT_EQ(CastTransport::SafeCacheEraseLimit(270, 250), 0u);
  EXPECT_EQ(CastTransport::SafeCacheEraseLimit(251, 250), 0u);
}

namespace {

// Middle 32 bits of the NTP timestamp offset_ms from now, i.e. the value a
// receiver echoes back in LSR. Uses the same +2208988800 s epoch offset as the
// RTCP Sender Report path.
constexpr uint64_t kNtpUnixEpochOffset = 2208988800ULL;

uint32_t NtpMid32OffsetMs(int64_t offset_ms) {
  const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const int64_t target_us = now_us + offset_ms * 1000;
  const uint32_t seconds = static_cast<uint32_t>(target_us / 1000000);
  const uint32_t fraction = static_cast<uint32_t>(((target_us % 1000000) * 65536) / 1000000);
  return ((seconds + static_cast<uint32_t>(kNtpUnixEpochOffset)) << 16) | (fraction & 0xFFFFu);
}

void WriteBe32(std::vector<uint8_t>& buf, size_t off, uint32_t value) {
  buf[off] = static_cast<uint8_t>((value >> 24) & 0xFF);
  buf[off + 1] = static_cast<uint8_t>((value >> 16) & 0xFF);
  buf[off + 2] = static_cast<uint8_t>((value >> 8) & 0xFF);
  buf[off + 3] = static_cast<uint8_t>(value & 0xFF);
}

}  // namespace

TEST(RtcpParserTest, ReceiverReportComputesRoundTripTimeFromLsrAndDlsr) {
  // 32-byte RR: header + sender SSRC + one 24-byte report block.
  std::vector<uint8_t> rr(32, 0);
  rr[0] = 0x81;  // V=2, RC=1
  rr[1] = 201;  // PT=201 Receiver Report
  rr[2] = 0x00;
  rr[3] = 0x07;  // length = 7 words -> 32 bytes
  WriteBe32(rr, 4, 10002);  // SSRC of packet sender (the receiver)
  WriteBe32(rr, 8, 2);  // SSRC_1 (our video stream)
  // LSR: our last SR was 250 ms ago. DLSR: receiver held it 100 ms.
  WriteBe32(rr, 24, NtpMid32OffsetMs(-250));
  WriteBe32(rr, 28, 6553);  // 100 ms in 1/65536 s units

  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rr.data(), rr.size(), 20, fb));
  EXPECT_EQ(fb.receiver_ssrc, 10002u);
  // rtt = 250 ms - 100 ms = 150 ms. A parser that ignored DLSR would report
  // ~250 ms, and the old code reported 0.
  EXPECT_NE(fb.rtt_ms, 0.0);
  EXPECT_GT(fb.rtt_ms, 100.0);
  EXPECT_LT(fb.rtt_ms, 220.0);
}

TEST(RtcpParserTest, ReceiverReportWithZeroLsrLeavesRttAtZero) {
  std::vector<uint8_t> rr(32, 0);
  rr[0] = 0x81;
  rr[1] = 201;
  rr[2] = 0x00;
  rr[3] = 0x07;
  WriteBe32(rr, 4, 10002);
  WriteBe32(rr, 8, 2);
  // LSR stays 0: the receiver has never seen an SR from us.
  WriteBe32(rr, 28, 6553);

  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rr.data(), rr.size(), 20, fb));
  EXPECT_EQ(fb.rtt_ms, 0.0);
}

TEST(RtcpParserTest, KeepsAllLossFieldsUpToThe255FieldSpecLimit) {
  constexpr int kLossFields = 200;
  constexpr size_t kHeaderBytes = 20;
  const size_t message_len = kHeaderBytes + static_cast<size_t>(kLossFields) * 4;
  std::vector<uint8_t> rtcp(message_len, 0);

  rtcp[0] = 0x8F;  // V=2, FMT=15
  rtcp[1] = 206;  // PT=206 Payload-Specific Feedback
  const uint16_t words = static_cast<uint16_t>(message_len / 4 - 1);
  rtcp[2] = static_cast<uint8_t>(words >> 8);
  rtcp[3] = static_cast<uint8_t>(words & 0xFF);
  WriteBe32(rtcp, 4, 10002);  // receiver SSRC
  WriteBe32(rtcp, 8, 2);  // media SSRC
  rtcp[12] = 'C';
  rtcp[13] = 'A';
  rtcp[14] = 'S';
  rtcp[15] = 'T';
  rtcp[16] = 10;  // checkpoint frame id
  rtcp[17] = static_cast<uint8_t>(kLossFields);
  rtcp[18] = 0x00;
  rtcp[19] = 0xC8;  // 200 ms playout delay

  for (int i = 0; i < kLossFields; ++i) {
    const size_t off = kHeaderBytes + static_cast<size_t>(i) * 4;
    rtcp[off] = 11;  // frame id
    rtcp[off + 1] = static_cast<uint8_t>((i >> 8) & 0xFF);
    rtcp[off + 2] = static_cast<uint8_t>(i & 0xFF);
    rtcp[off + 3] = 0;  // no follow-up bit vector
  }

  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[2] = 20;
  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rtcp.data(), rtcp.size(), last_by_ssrc, fb));
  EXPECT_EQ(fb.nacks.size(), static_cast<size_t>(kLossFields))
      << "NACK loss fields beyond 32 must not be dropped";
  EXPECT_TRUE(fb.has_playout_delay);
  EXPECT_EQ(fb.current_playout_delay_ms, 200);
}

TEST(RtcpParserTest, ApplicationDefinedSubtype1IsNotAPictureLossIndicator) {
  // PT 204 (Application-Defined) with FMT 1 is NOT a PLI; only PT 206 is.
  std::vector<uint8_t> pkt(12, 0);
  pkt[0] = 0x81;  // V=2, FMT=1
  pkt[1] = 204;  // Application-Defined
  pkt[2] = 0x00;
  pkt[3] = 0x02;
  WriteBe32(pkt, 4, 10002);
  WriteBe32(pkt, 8, 2);

  RtcpFeedback fb;
  RtcpParser::ParseCompoundPacket(pkt.data(), pkt.size(), 20, fb);
  EXPECT_FALSE(fb.picture_loss_indicator)
      << "PT 204/FMT 1 must not be parsed as a Picture Loss Indication";
}

TEST(RtcpParserTest, PayloadSpecificSubtype1IsStillAPictureLossIndicator) {
  std::vector<uint8_t> pkt(12, 0);
  pkt[0] = 0x81;  // V=2, FMT=1
  pkt[1] = 206;  // Payload-Specific Feedback
  pkt[2] = 0x00;
  pkt[3] = 0x02;
  WriteBe32(pkt, 4, 10002);
  WriteBe32(pkt, 8, 2);

  RtcpFeedback fb;
  EXPECT_TRUE(RtcpParser::ParseCompoundPacket(pkt.data(), pkt.size(), 20, fb));
  EXPECT_TRUE(fb.picture_loss_indicator);
}

TEST(RtcpParserTest, ExtendedReportBlockTypeIsReadFromTheRightOffset) {
  // XR layout: header[0..3], report author SSRC[4..7], first block BT at [8].
  std::vector<uint8_t> xr(16, 0);
  xr[0] = 0x80;
  xr[1] = 207;  // Extended Report
  xr[2] = 0x00;
  xr[3] = 0x03;  // length 3 -> 16 bytes
  WriteBe32(xr, 4, 10002);  // report author SSRC
  xr[8] = 4;  // BT 4 = Receiver Reference Time Report
  xr[9] = 0;
  xr[10] = 0x00;
  xr[11] = 0x01;
  WriteBe32(xr, 12, NtpMid32OffsetMs(0));

  RtcpFeedback fb;
  EXPECT_TRUE(RtcpParser::ParseCompoundPacket(xr.data(), xr.size(), 20, fb))
      << "XR block type must be read from block[8]";

  // Same packet with the author SSRC equal to 4 and BT 0 at [8]: the old code
  // read block[4] and would have wrongly accepted it.
  std::vector<uint8_t> xr_bogus = xr;
  WriteBe32(xr_bogus, 4, 4);
  xr_bogus[8] = 0;  // BT 0 = not a Receiver Reference Time Report

  RtcpFeedback fb2;
  EXPECT_FALSE(RtcpParser::ParseCompoundPacket(xr_bogus.data(), xr_bogus.size(), 20, fb2))
      << "A report author SSRC of 4 must not be mistaken for the block type";
}

TEST(RtpPacketizerTest, ClampsTinyMtuAndLargePlayoutDelay) {
  RtpPacketizer packetizer(96, 2, 10);  // below header size -> must clamp safely
  EXPECT_GE(packetizer.GetMaxPacketSize(), 64);

  EncodedFrame frame;
  frame.dependency = FrameDependency::kKeyFrame;
  frame.frame_id = 3;
  frame.referenced_frame_id = 3;
  frame.rtp_timestamp = 9000;
  frame.playout_delay = std::chrono::milliseconds(100000);  // > uint16_t max
  frame.data.resize(200, 0xAB);

  auto packets = packetizer.PacketizeFrame(frame);
  ASSERT_GE(packets.size(), 2u);
  ASSERT_GE(packets[0].data.size(), 23u);
  const uint16_t encoded_delay =
      (static_cast<uint16_t>(packets[0].data[21]) << 8) | packets[0].data[22];
  EXPECT_EQ(encoded_delay, 65535u);
}

TEST(RtcpParserTest, ResetsOutputFeedbackBetweenCalls) {
  std::vector<uint8_t> pli(12, 0);
  pli[0] = 0x81;
  pli[1] = 206;
  pli[2] = 0x00;
  pli[3] = 0x02;
  WriteBe32(pli, 4, 10002);
  WriteBe32(pli, 8, 2);

  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(pli.data(), pli.size(), 20, fb));
  EXPECT_TRUE(fb.picture_loss_indicator);

  // Reusing the same RtcpFeedback on an RR-only packet must clear PLI.
  std::vector<uint8_t> rr(32, 0);
  rr[0] = 0x81;
  rr[1] = 201;
  rr[2] = 0x00;
  rr[3] = 0x07;
  WriteBe32(rr, 4, 10002);
  WriteBe32(rr, 8, 2);
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rr.data(), rr.size(), 20, fb));
  EXPECT_FALSE(fb.picture_loss_indicator);
  EXPECT_TRUE(fb.nacks.empty());
  EXPECT_TRUE(fb.has_report_block);
}

TEST(RtcpParserTest, ExpandsCheckpointOfReceiverLaggingMoreThan128Frames) {
  // Reproduces a real freeze: the receiver lost frame 178 in a Wi-Fi dropout
  // and kept reporting checkpoint 177 (truncated 0xB1) and NACKing 178 while
  // the sender moved on to frame 318. Expanding to the nearest id within 128
  // read that as 433/434, frames never sent.
  std::vector<uint8_t> rtcp(24, 0);
  rtcp[0] = 0x8F;
  rtcp[1] = 206;
  rtcp[2] = 0x00;
  rtcp[3] = 0x05;
  WriteBe32(rtcp, 4, 10002);
  WriteBe32(rtcp, 8, 2);
  rtcp[12] = 'C';
  rtcp[13] = 'A';
  rtcp[14] = 'S';
  rtcp[15] = 'T';
  rtcp[16] = 177;  // truncated checkpoint
  rtcp[17] = 1;  // one loss field
  rtcp[18] = 0x01;
  rtcp[19] = 0x90;  // 400 ms
  rtcp[20] = 178;  // truncated frame id
  rtcp[21] = 0xFF;
  rtcp[22] = 0xFF;  // whole frame
  rtcp[23] = 0x00;

  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[2] = 318;
  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rtcp.data(), rtcp.size(), last_by_ssrc, fb));
  EXPECT_EQ(fb.checkpoint_frame_id, 177u);
  ASSERT_EQ(fb.nacks.size(), 1u);
  EXPECT_EQ(fb.nacks[0].frame_id, 178u);
  // The cache keeps everything after the real checkpoint.
  EXPECT_EQ(CastTransport::SafeCacheEraseLimit(fb.checkpoint_frame_id, 318), 177u);
}

TEST(RtcpParserTest, ExpandsCheckpointEqualToLastSent) {
  std::vector<uint8_t> rtcp(20, 0);
  rtcp[0] = 0x8F;
  rtcp[1] = 206;
  rtcp[3] = 0x04;
  WriteBe32(rtcp, 8, 2);
  rtcp[12] = 'C';
  rtcp[13] = 'A';
  rtcp[14] = 'S';
  rtcp[15] = 'T';
  rtcp[16] = 0x3E;  // 318 & 0xFF
  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[2] = 318;
  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rtcp.data(), rtcp.size(), last_by_ssrc, fb));
  EXPECT_EQ(fb.checkpoint_frame_id, 318u);
}

TEST(RtcpParserTest, ExpandsFrameIdNearUint32MaxWithoutOverflow) {
  std::vector<uint8_t> rtcp(20, 0);
  rtcp[0] = 0x8F;
  rtcp[1] = 206;
  rtcp[2] = 0x00;
  rtcp[3] = 0x04;
  WriteBe32(rtcp, 4, 10002);
  WriteBe32(rtcp, 8, 2);
  rtcp[12] = 'C';
  rtcp[13] = 'A';
  rtcp[14] = 'S';
  rtcp[15] = 'T';
  rtcp[16] = 0xFD;
  rtcp[17] = 0;
  rtcp[18] = 0x00;
  rtcp[19] = 0xC8;

  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[2] = 0xFFFFFFFEu;
  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rtcp.data(), rtcp.size(), last_by_ssrc, fb));
  EXPECT_EQ(fb.checkpoint_frame_id, 0xFFFFFFFDu);
}

TEST(RtcpParserTest, CompoundPacketPreservesBothAudioAndVideoCastBlocks) {
  // Block 0: audio SSRC 1, checkpoint 42, 0 loss fields, delay 180 ms (20 bytes).
  std::vector<uint8_t> audio_cast(20, 0);
  audio_cast[0] = 0x8F;
  audio_cast[1] = 206;
  audio_cast[2] = 0x00;
  audio_cast[3] = 0x04;
  WriteBe32(audio_cast, 4, 10001);
  WriteBe32(audio_cast, 8, 1);
  audio_cast[12] = 'C';
  audio_cast[13] = 'A';
  audio_cast[14] = 'S';
  audio_cast[15] = 'T';
  audio_cast[16] = 42;
  audio_cast[17] = 0;
  audio_cast[18] = 0x00;
  audio_cast[19] = 180;

  // Block 1: video SSRC 2, checkpoint 17, 1 loss field, delay 250 ms (24 bytes).
  std::vector<uint8_t> video_cast(24, 0);
  video_cast[0] = 0x8F;
  video_cast[1] = 206;
  video_cast[2] = 0x00;
  video_cast[3] = 0x05;
  WriteBe32(video_cast, 4, 10002);
  WriteBe32(video_cast, 8, 2);
  video_cast[12] = 'C';
  video_cast[13] = 'A';
  video_cast[14] = 'S';
  video_cast[15] = 'T';
  video_cast[16] = 17;
  video_cast[17] = 1;
  video_cast[18] = 0x00;
  video_cast[19] = 250;
  video_cast[20] = 18;  // NACK frame 18, packet 4
  video_cast[21] = 0x00;
  video_cast[22] = 0x04;
  video_cast[23] = 0x00;

  std::vector<uint8_t> compound = audio_cast;
  compound.insert(compound.end(), video_cast.begin(), video_cast.end());

  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[1] = 45;
  last_by_ssrc[2] = 20;

  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(compound.data(), compound.size(), last_by_ssrc, fb));
  ASSERT_EQ(fb.cast_blocks.size(), 2u);

  EXPECT_EQ(fb.cast_blocks[0].sender_ssrc, 1u);
  EXPECT_EQ(fb.cast_blocks[0].checkpoint_frame_id, 42u);
  EXPECT_TRUE(fb.cast_blocks[0].has_playout_delay);
  EXPECT_EQ(fb.cast_blocks[0].current_playout_delay_ms, 180);

  EXPECT_EQ(fb.cast_blocks[1].sender_ssrc, 2u);
  EXPECT_EQ(fb.cast_blocks[1].checkpoint_frame_id, 17u);
  EXPECT_TRUE(fb.cast_blocks[1].has_playout_delay);
  EXPECT_EQ(fb.cast_blocks[1].current_playout_delay_ms, 250);

  ASSERT_EQ(fb.nacks.size(), 1u);
  EXPECT_EQ(fb.nacks[0].ssrc, 2u);
  EXPECT_EQ(fb.nacks[0].frame_id, 18u);
  EXPECT_EQ(fb.nacks[0].packet_id, 4u);
}

TEST(RtcpParserTest, ParsesCst2AckBitvectorInsidePt206AndSkipsPt204) {
  std::map<uint32_t, uint32_t> last_by_ssrc;
  last_by_ssrc[2] = 130;

  // Valid PT 206 CAST + 1 loss field + 'CST2' 2-byte ACK bitvector (32 bytes).
  std::vector<uint8_t> pkt(32, 0);
  pkt[0] = 0x8F;
  pkt[1] = 206;
  pkt[2] = 0x00;
  pkt[3] = 0x07;  // 8 words -> 32 bytes
  WriteBe32(pkt, 4, 10002);
  WriteBe32(pkt, 8, 2);
  pkt[12] = 'C';
  pkt[13] = 'A';
  pkt[14] = 'S';
  pkt[15] = 'T';
  pkt[16] = 10;  // checkpoint_fid
  pkt[17] = 1;  // 1 loss field
  pkt[18] = 0x00;
  pkt[19] = 200;
  pkt[20] = 11;  // frame 11, pid 2, bv 0x01 -> pid 2 and 3
  pkt[21] = 0x00;
  pkt[22] = 0x02;
  pkt[23] = 0x01;
  pkt[24] = 'C';
  pkt[25] = 'S';
  pkt[26] = 'T';
  pkt[27] = '2';
  pkt[28] = 1;  // feedback_count
  pkt[29] = 2;  // ack_bitvector_octets
  pkt[30] = 0x05;  // bits 0, 2 -> frames 12, 14
  pkt[31] = 0x81;  // bits 0, 7 -> frames 20, 27

  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(pkt.data(), pkt.size(), last_by_ssrc, fb));
  ASSERT_EQ(fb.cast_blocks.size(), 1u);
  const std::vector<uint32_t> expected_acks = {12u, 14u, 20u, 27u};
  EXPECT_EQ(fb.cast_blocks[0].acked_frame_ids, expected_acks);
  ASSERT_EQ(fb.nacks.size(), 2u);
  EXPECT_EQ(fb.nacks[0].packet_id, 2u);
  EXPECT_EQ(fb.nacks[1].packet_id, 3u);

  // Valid 4-byte 'CST2' bitvector with 0 loss fields (32 bytes padded).
  std::vector<uint8_t> pkt4(32, 0);
  pkt4[0] = 0x8F;
  pkt4[1] = 206;
  pkt4[2] = 0x00;
  pkt4[3] = 0x07;
  WriteBe32(pkt4, 4, 10002);
  WriteBe32(pkt4, 8, 2);
  pkt4[12] = 'C';
  pkt4[13] = 'A';
  pkt4[14] = 'S';
  pkt4[15] = 'T';
  pkt4[16] = 100;
  pkt4[17] = 0;
  pkt4[18] = 0x00;
  pkt4[19] = 200;
  pkt4[20] = 'C';
  pkt4[21] = 'S';
  pkt4[22] = 'T';
  pkt4[23] = '2';
  pkt4[24] = 2;  // feedback_count
  pkt4[25] = 4;  // ack_bitvector_octets
  pkt4[27] = 0x01;  // oct 1 bit 0 -> 100 + 2 + 8 = 110
  pkt4[29] = 0x02;  // oct 3 bit 1 -> 100 + 2 + 24 + 1 = 127

  RtcpFeedback fb4;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(pkt4.data(), pkt4.size(), last_by_ssrc, fb4));
  ASSERT_EQ(fb4.cast_blocks.size(), 1u);
  const std::vector<uint32_t> expected_acks4 = {110u, 127u};
  EXPECT_EQ(fb4.cast_blocks[0].acked_frame_ids, expected_acks4);

  // Malformed/truncated CST2 length bounds must be ignored safely without OOB.
  for (uint8_t bad_octets : {uint8_t{1}, uint8_t{64}, uint8_t{255}}) {
    std::vector<uint8_t> bad = pkt;
    bad[29] = bad_octets;
    RtcpFeedback fb_bad;
    ASSERT_TRUE(RtcpParser::ParseCompoundPacket(bad.data(), bad.size(), last_by_ssrc, fb_bad));
    ASSERT_EQ(fb_bad.cast_blocks.size(), 1u);
    EXPECT_TRUE(fb_bad.cast_blocks[0].acked_frame_ids.empty());
  }

  // Truncated CST2 header (< 8 bytes remaining) must not read past block_len.
  std::vector<uint8_t> trunc = pkt;
  trunc.resize(28);
  trunc[3] = 0x06;  // 7 words -> 28 bytes
  RtcpFeedback fb_trunc;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(trunc.data(), trunc.size(), last_by_ssrc, fb_trunc));
  ASSERT_EQ(fb_trunc.cast_blocks.size(), 1u);
  EXPECT_TRUE(fb_trunc.cast_blocks[0].acked_frame_ids.empty());

  // PT 204 carrying 'CAST'/'CST2' payload must still be ignored.
  std::vector<uint8_t> pt204 = pkt;
  pt204[1] = 204;
  RtcpFeedback fb_204;
  EXPECT_FALSE(RtcpParser::ParseCompoundPacket(pt204.data(), pt204.size(), last_by_ssrc, fb_204));
  EXPECT_TRUE(fb_204.cast_blocks.empty());
  EXPECT_TRUE(fb_204.nacks.empty());
  EXPECT_FALSE(fb_204.picture_loss_indicator);
}

TEST(RtcpParserTest, ReceiverReportAttributesMultipleReportBlocksBySsrc) {
  // 56-byte RR: header(4) + sender SSRC(4) + 2 x 24-byte report blocks.
  std::vector<uint8_t> rr(56, 0);
  rr[0] = 0x82;  // V=2, RC=2
  rr[1] = 201;  // PT=201 Receiver Report
  rr[2] = 0x00;
  rr[3] = 0x0D;  // length = 13 words -> 56 bytes
  WriteBe32(rr, 4, 10002);

  // Block 0 (offset 8): audio SSRC 1, loss 26/256, jitter 480.
  WriteBe32(rr, 8, 1);
  rr[12] = 26;
  WriteBe32(rr, 20, 480);
  WriteBe32(rr, 24, NtpMid32OffsetMs(-200));
  WriteBe32(rr, 28, 6554);  // 100 ms

  // Block 1 (offset 32): video SSRC 2, loss 5/256, jitter 1800.
  WriteBe32(rr, 32, 2);
  rr[36] = 5;
  WriteBe32(rr, 44, 1800);
  WriteBe32(rr, 48, NtpMid32OffsetMs(-150));
  WriteBe32(rr, 52, 3277);  // 50 ms

  RtcpFeedback fb;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rr.data(), rr.size(), 20, fb));
  EXPECT_TRUE(fb.has_report_block);
  EXPECT_EQ(fb.report_ssrc, 1u);
  EXPECT_EQ(fb.jitter, 480u);
  EXPECT_DOUBLE_EQ(fb.fraction_lost, 26.0 / 256.0);

  ASSERT_EQ(fb.report_blocks.size(), 2u);
  EXPECT_EQ(fb.report_blocks[0].ssrc, 1u);
  EXPECT_EQ(fb.report_blocks[0].jitter, 480u);
  EXPECT_DOUBLE_EQ(fb.report_blocks[0].fraction_lost, 26.0 / 256.0);
  EXPECT_TRUE(fb.report_blocks[0].has_rtt);
  EXPECT_GT(fb.report_blocks[0].rtt_ms, 50.0);
  EXPECT_LT(fb.report_blocks[0].rtt_ms, 150.0);

  EXPECT_EQ(fb.report_blocks[1].ssrc, 2u);
  EXPECT_EQ(fb.report_blocks[1].jitter, 1800u);
  EXPECT_DOUBLE_EQ(fb.report_blocks[1].fraction_lost, 5.0 / 256.0);
  EXPECT_TRUE(fb.report_blocks[1].has_rtt);
  EXPECT_GT(fb.report_blocks[1].rtt_ms, 50.0);
  EXPECT_LT(fb.report_blocks[1].rtt_ms, 150.0);

  // Explicit ntp_mid32_now override computes exact RTT independently of system_clock.
  WriteBe32(rr, 48, 999u << 16);
  WriteBe32(rr, 52, 16384u);  // 0.25 s in 1/65536 s units
  RtcpFeedback fb_ntp;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rr.data(), rr.size(), 20, 1000u << 16, fb_ntp));
  ASSERT_EQ(fb_ntp.report_blocks.size(), 2u);
  EXPECT_TRUE(fb_ntp.report_blocks[1].has_rtt);
  EXPECT_NEAR(fb_ntp.report_blocks[1].rtt_ms, 750.0, 0.1);

  // Truncated second report block (RC=2, but only 1 complete block fits in 44 bytes).
  std::vector<uint8_t> rr_trunc = rr;
  rr_trunc.resize(44);
  rr_trunc[3] = 0x0A;  // 11 words -> 44 bytes
  RtcpFeedback fb_trunc;
  ASSERT_TRUE(RtcpParser::ParseCompoundPacket(rr_trunc.data(), rr_trunc.size(), 20, fb_trunc));
  EXPECT_EQ(fb_trunc.report_blocks.size(), 1u);
}
