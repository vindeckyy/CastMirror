#include <gtest/gtest.h>
#include "castcore/cast_transport.h"
#include "castcore/cast_channel.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <vector>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <timeapi.h>
#define close closesocket

struct GlobalWinsockInit : public ::testing::Environment {
  void SetUp() override {
    timeBeginPeriod(1);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
  }
  void TearDown() override {
    timeEndPeriod(1);
    WSACleanup();
  }
};
::testing::Environment* const kWinsockEnv =
    ::testing::AddGlobalTestEnvironment(new GlobalWinsockInit);
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#endif

using namespace castcore;

namespace {

std::vector<uint8_t> BuildPliPacket(uint32_t receiver_ssrc, uint32_t sender_ssrc) {
  // RTCP Payload-specific feedback (PT 206), FMT 1 (PLI), length 2 (12 bytes)
  std::vector<uint8_t> pkt(12, 0);
  pkt[0] = 0x81;  // V=2, P=0, FMT=1 (PLI)
  pkt[1] = 206;  // PT=206
  pkt[2] = 0x00;
  pkt[3] = 0x02;  // length = 2 (12 bytes total)
  pkt[4] = static_cast<uint8_t>((receiver_ssrc >> 24) & 0xFF);
  pkt[5] = static_cast<uint8_t>((receiver_ssrc >> 16) & 0xFF);
  pkt[6] = static_cast<uint8_t>((receiver_ssrc >> 8) & 0xFF);
  pkt[7] = static_cast<uint8_t>(receiver_ssrc & 0xFF);
  pkt[8] = static_cast<uint8_t>((sender_ssrc >> 24) & 0xFF);
  pkt[9] = static_cast<uint8_t>((sender_ssrc >> 16) & 0xFF);
  pkt[10] = static_cast<uint8_t>((sender_ssrc >> 8) & 0xFF);
  pkt[11] = static_cast<uint8_t>(sender_ssrc & 0xFF);
  return pkt;
}

std::vector<uint8_t> BuildDuplicateNackPacket(uint32_t receiver_ssrc, uint32_t sender_ssrc,
                                              uint8_t frame_id, uint16_t packet_id) {
  // CAST feedback with two identical loss fields. A receiver may repeat the
  // same NACK while the first retransmit is still in flight.
  std::vector<uint8_t> pkt(28, 0);
  pkt[0] = 0x8F;
  pkt[1] = 206;
  pkt[2] = 0x00;
  pkt[3] = 0x06;
  pkt[4] = static_cast<uint8_t>((receiver_ssrc >> 24) & 0xFF);
  pkt[5] = static_cast<uint8_t>((receiver_ssrc >> 16) & 0xFF);
  pkt[6] = static_cast<uint8_t>((receiver_ssrc >> 8) & 0xFF);
  pkt[7] = static_cast<uint8_t>(receiver_ssrc & 0xFF);
  pkt[8] = static_cast<uint8_t>((sender_ssrc >> 24) & 0xFF);
  pkt[9] = static_cast<uint8_t>((sender_ssrc >> 16) & 0xFF);
  pkt[10] = static_cast<uint8_t>((sender_ssrc >> 8) & 0xFF);
  pkt[11] = static_cast<uint8_t>(sender_ssrc & 0xFF);
  pkt[12] = 'C';
  pkt[13] = 'A';
  pkt[14] = 'S';
  pkt[15] = 'T';
  pkt[16] = static_cast<uint8_t>(frame_id - 1);
  pkt[17] = 2;
  pkt[18] = 0;
  pkt[19] = 200;
  for (size_t off : {size_t{20}, size_t{24}}) {
    pkt[off] = frame_id;
    pkt[off + 1] = static_cast<uint8_t>((packet_id >> 8) & 0xFF);
    pkt[off + 2] = static_cast<uint8_t>(packet_id & 0xFF);
    pkt[off + 3] = 0;
  }
  return pkt;
}

}  // namespace

TEST(CastTransportTest, AcceptsRtcpFromTargetAndFiltersForeignIp) {
  // 1. Setup local receiver UDP socket
  int recv_fd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(recv_fd, 0);

  struct sockaddr_in recv_addr{};
  recv_addr.sin_family = AF_INET;
  recv_addr.sin_port = 0;  // Ephemeral
  inet_pton(AF_INET, "127.0.0.1", &recv_addr.sin_addr);
  ASSERT_EQ(bind(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), sizeof(recv_addr)), 0);

  socklen_t addr_len = sizeof(recv_addr);
  ASSERT_EQ(getsockname(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), &addr_len), 0);
  uint16_t receiver_port = ntohs(recv_addr.sin_port);

  // 2. Start transport pointing to the receiver
  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", receiver_port));

  // 3. Send one RTP packet so receiver discovers sender's ephemeral port
  RtpPacket p;
  p.data = {0x80, 96, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 1, 0x40, 0, 0, 0, 0};
  transport.SendPackets({p});

  uint8_t buf[256];
  struct sockaddr_in sender_addr{};
  socklen_t slen = sizeof(sender_addr);
  ssize_t got = recvfrom(recv_fd,
                         reinterpret_cast<char*>(buf),
                         sizeof(buf),
                         0,
                         reinterpret_cast<struct sockaddr*>(&sender_addr),
                         &slen);
  ASSERT_GT(got, 0);

  // 4. Send PLI RTCP packet from valid 127.0.0.1 address
  auto pli = BuildPliPacket(10001, 1);
  ssize_t sent = sendto(recv_fd,
                        reinterpret_cast<const char*>(pli.data()),
                        pli.size(),
                        0,
                        reinterpret_cast<struct sockaddr*>(&sender_addr),
                        sizeof(sender_addr));
  ASSERT_EQ(sent, static_cast<ssize_t>(pli.size()));

  // Wait up to 300ms for transport receive thread to process
  for (int i = 0; i < 30 && transport.GetStats().pli_received == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(transport.GetStats().pli_received, 1u);
  uint32_t valid_pli_count = transport.GetStats().pli_received;

  // 5. Send from foreign IP 127.0.0.2 (must be dropped by destination filter)
  int foreign_fd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(foreign_fd, 0);
  struct sockaddr_in foreign_addr{};
  foreign_addr.sin_family = AF_INET;
  foreign_addr.sin_port = 0;
  ASSERT_GT(inet_pton(AF_INET, "127.0.0.2", &foreign_addr.sin_addr), 0);
  ASSERT_EQ(
      bind(foreign_fd, reinterpret_cast<struct sockaddr*>(&foreign_addr), sizeof(foreign_addr)), 0);

  sendto(foreign_fd,
         reinterpret_cast<const char*>(pli.data()),
         pli.size(),
         0,
         reinterpret_cast<struct sockaddr*>(&sender_addr),
         sizeof(sender_addr));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(transport.GetStats().pli_received, valid_pli_count);
  close(foreign_fd);

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, ReportsRollingVideoFpsAfterRateChange) {
  int recv_fd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(recv_fd, 0);
  struct sockaddr_in recv_addr{};
  recv_addr.sin_family = AF_INET;
  recv_addr.sin_port = 0;
  inet_pton(AF_INET, "127.0.0.1", &recv_addr.sin_addr);
  ASSERT_EQ(bind(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), sizeof(recv_addr)), 0);
  socklen_t addr_len = sizeof(recv_addr);
  ASSERT_EQ(getsockname(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), &addr_len), 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", ntohs(recv_addr.sin_port)));

  auto send_video_frame = [&](uint32_t frame_id) {
    RtpPacket packet;
    packet.frame_id = frame_id;
    packet.data = {0x80,
                   96,
                   0,
                   0,
                   0,
                   0,
                   0,
                   0,
                   0,
                   0,
                   0,
                   2,
                   0x40,
                   static_cast<uint8_t>(frame_id),
                   0,
                   0,
                   0,
                   0,
                   0};
    ASSERT_TRUE(transport.SendPackets({packet}));
  };

  auto next_time = std::chrono::steady_clock::now();
  for (uint32_t i = 0; i < 30; ++i) {
    send_video_frame(i);
    next_time += std::chrono::milliseconds(16);
    std::this_thread::sleep_until(next_time);
  }
  const double fast_fps = transport.GetStats().current_fps;
  EXPECT_GT(fast_fps, 45.0);
  EXPECT_LT(fast_fps, 75.0);

  next_time = std::chrono::steady_clock::now();
  for (uint32_t i = 30; i < 45; ++i) {
    send_video_frame(i);
    next_time += std::chrono::milliseconds(33);
    std::this_thread::sleep_until(next_time);
  }
  const double slow_fps = transport.GetStats().current_fps;
  EXPECT_GT(slow_fps, 20.0);
  EXPECT_LT(slow_fps, 40.0);

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, SuppressesDuplicateNackRetransmitBurst) {
  int recv_fd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(recv_fd, 0);
  struct sockaddr_in recv_addr{};
  recv_addr.sin_family = AF_INET;
  recv_addr.sin_port = 0;
  inet_pton(AF_INET, "127.0.0.1", &recv_addr.sin_addr);
  ASSERT_EQ(bind(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), sizeof(recv_addr)), 0);
  socklen_t addr_len = sizeof(recv_addr);
  ASSERT_EQ(getsockname(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), &addr_len), 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", ntohs(recv_addr.sin_port)));

  RtpPacket packet;
  packet.frame_id = 10;
  packet.packet_id = 3;
  packet.data = {0x80, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 2, 0x40, 10, 0, 3, 0, 3, 9};
  ASSERT_TRUE(transport.SendPackets({packet}));

#if defined(_WIN32)
  DWORD timeout_ms = 100;
  setsockopt(recv_fd,
             SOL_SOCKET,
             SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
#else
  struct timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = 100000;
  setsockopt(recv_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

  uint8_t buf[256];
  struct sockaddr_in sender_addr{};
  socklen_t sender_len = sizeof(sender_addr);
  ASSERT_GT(recvfrom(recv_fd,
                     reinterpret_cast<char*>(buf),
                     sizeof(buf),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     &sender_len),
            0);
  // Drain an optional sender report emitted beside the initial RTP packet.
  while (recvfrom(recv_fd,
                  reinterpret_cast<char*>(buf),
                  sizeof(buf),
                  0,
                  reinterpret_cast<struct sockaddr*>(&sender_addr),
                  &sender_len) > 0) {}

  auto nack = BuildDuplicateNackPacket(10001, 2, 10, 3);
  ASSERT_EQ(sendto(recv_fd,
                   reinterpret_cast<const char*>(nack.data()),
                   nack.size(),
                   0,
                   reinterpret_cast<struct sockaddr*>(&sender_addr),
                   sizeof(sender_addr)),
            static_cast<ssize_t>(nack.size()));

  ASSERT_GT(recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr), 0);
  EXPECT_LE(recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr), 0)
      << "Duplicate NACK entries retransmitted the same RTP packet twice";

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, PacingSmoothsPacketBursts) {
  int recv_fd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(recv_fd, 0);

  struct sockaddr_in recv_addr{};
  recv_addr.sin_family = AF_INET;
  recv_addr.sin_port = 0;
  inet_pton(AF_INET, "127.0.0.1", &recv_addr.sin_addr);
  ASSERT_EQ(bind(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), sizeof(recv_addr)), 0);

  socklen_t addr_len = sizeof(recv_addr);
  ASSERT_EQ(getsockname(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), &addr_len), 0);
  uint16_t receiver_port = ntohs(recv_addr.sin_port);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", receiver_port));

  // Construct a burst of 25 RTP packets (exceeds kPacingMaxBurst = 10)
  // For 25 packets: 10 sent in initial burst, 15 paced at 5 pkts/ms => ~3.0 ms pacing delay.
  constexpr size_t kBurstCount = 25;
  std::vector<RtpPacket> packets;
  packets.reserve(kBurstCount);
  for (uint16_t pid = 0; pid < kBurstCount; ++pid) {
    RtpPacket pkt;
    pkt.frame_id = 42;
    pkt.packet_id = pid;
    pkt.max_packet_id = static_cast<uint16_t>(kBurstCount - 1);
    pkt.data = {0x80,
                96,
                0,
                static_cast<uint8_t>(pid),
                0,
                0,
                0,
                1,
                0,
                0,
                0,
                2,
                0x40,
                42,
                static_cast<uint8_t>(pid >> 8),
                static_cast<uint8_t>(pid & 0xFF),
                0,
                static_cast<uint8_t>(kBurstCount - 1),
                0};
    packets.push_back(std::move(pkt));
  }

  auto send_start = std::chrono::steady_clock::now();
  ASSERT_TRUE(transport.SendPackets(packets));
  auto send_end = std::chrono::steady_clock::now();

  double send_duration_ms =
      std::chrono::duration<double, std::milli>(send_end - send_start).count();

  // Pacing 15 additional packets at 5 packets/ms requires at least ~2.0 ms.
  EXPECT_GE(send_duration_ms, 2.0);

  // Verify all 25 packets were received at the receiver socket
#if defined(_WIN32)
  DWORD timeout_ms = 500;
  setsockopt(recv_fd,
             SOL_SOCKET,
             SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
#else
  struct timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = 500000;
  setsockopt(recv_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

  size_t received_count = 0;
  uint8_t buf[256];
  while (received_count < kBurstCount) {
    ssize_t got = recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
    if (got <= 0) break;
    // Check if RTP packet (PT 96) or RTCP (PT 200)
    if (got >= 12 && (buf[1] & 0x7F) == 96) {
      received_count++;
    }
  }

  EXPECT_EQ(received_count, kBurstCount);

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, PrioritizesNackRetransmits) {
  int recv_fd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(recv_fd, 0);

  struct sockaddr_in recv_addr{};
  recv_addr.sin_family = AF_INET;
  recv_addr.sin_port = 0;
  inet_pton(AF_INET, "127.0.0.1", &recv_addr.sin_addr);
  ASSERT_EQ(bind(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), sizeof(recv_addr)), 0);

  socklen_t addr_len = sizeof(recv_addr);
  ASSERT_EQ(getsockname(recv_fd, reinterpret_cast<struct sockaddr*>(&recv_addr), &addr_len), 0);
  uint16_t receiver_port = ntohs(recv_addr.sin_port);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", receiver_port));

  auto drain_socket = [&](int fd) {
#if defined(_WIN32)
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
    uint8_t dbuf[512];
    while (recvfrom(fd, reinterpret_cast<char*>(dbuf), sizeof(dbuf), 0, nullptr, nullptr) > 0) {}
    mode = 0;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    uint8_t dbuf[512];
    while (
        recvfrom(fd, reinterpret_cast<char*>(dbuf), sizeof(dbuf), MSG_DONTWAIT, nullptr, nullptr) >
        0) {}
#endif
  };

  auto recv_with_timeout =
      [&](int fd, uint8_t* out_buf, size_t max_len, int timeout_ms) -> ssize_t {
#if defined(_WIN32)
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    int pr = WSAPoll(&pfd, 1, timeout_ms);
    if (pr <= 0 || !(pfd.revents & POLLIN)) return -1;
    return recvfrom(fd, reinterpret_cast<char*>(out_buf), max_len, 0, nullptr, nullptr);
#else
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0 || !(pfd.revents & POLLIN)) return -1;
    return recvfrom(fd, reinterpret_cast<char*>(out_buf), max_len, 0, nullptr, nullptr);
#endif
  };

  // 1. Send Frame 1 (3 packets: 0, 1, 2) to populate retransmit cache
  std::vector<RtpPacket> frame1_packets;
  for (uint16_t pid = 0; pid < 3; ++pid) {
    RtpPacket pkt;
    pkt.frame_id = 1;
    pkt.packet_id = pid;
    pkt.max_packet_id = 2;
    pkt.data = {0x80,
                96,
                0,
                static_cast<uint8_t>(pid + 1),
                0,
                0,
                0,
                1,
                0,
                0,
                0,
                2,
                0x40,
                1,
                static_cast<uint8_t>(pid >> 8),
                static_cast<uint8_t>(pid & 0xFF),
                0,
                2,
                0};
    frame1_packets.push_back(std::move(pkt));
  }
  ASSERT_TRUE(transport.SendPackets(frame1_packets));

  uint8_t buf[256];
  struct sockaddr_in sender_addr{};
  socklen_t sender_len = sizeof(sender_addr);

  // Discover sender address from first packet
  ASSERT_GT(recvfrom(recv_fd,
                     reinterpret_cast<char*>(buf),
                     sizeof(buf),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     &sender_len),
            0);
  drain_socket(recv_fd);

  // 2. Start sending a large Frame 2 (30 packets) in a background thread
  std::vector<RtpPacket> frame2_packets;
  for (uint16_t pid = 0; pid < 30; ++pid) {
    RtpPacket pkt;
    pkt.frame_id = 2;
    pkt.packet_id = pid;
    pkt.max_packet_id = 29;
    pkt.data = {0x80,
                96,
                0,
                static_cast<uint8_t>(pid + 10),
                0,
                0,
                0,
                2,
                0,
                0,
                0,
                2,
                0x40,
                2,
                static_cast<uint8_t>(pid >> 8),
                static_cast<uint8_t>(pid & 0xFF),
                0,
                29,
                0};
    frame2_packets.push_back(std::move(pkt));
  }

  std::atomic<bool> send_started{false};
  std::thread send_thread([&]() {
    send_started = true;
    transport.SendPackets(frame2_packets);
  });

  while (!send_started) {
    std::this_thread::yield();
  }

  // 3. Immediately send NACK for Frame 1, Packet 1
  auto nack = BuildDuplicateNackPacket(10001, 2, 1, 1);
  ssize_t sent_nack = sendto(recv_fd,
                             reinterpret_cast<const char*>(nack.data()),
                             nack.size(),
                             0,
                             reinterpret_cast<struct sockaddr*>(&sender_addr),
                             sizeof(sender_addr));
  ASSERT_EQ(sent_nack, static_cast<ssize_t>(nack.size()));

  // 4. Verify that the retransmitted packet for Frame 1, Packet 1 is received promptly
  bool received_retransmit = false;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (std::chrono::steady_clock::now() < deadline) {
    ssize_t got = recv_with_timeout(recv_fd, buf, sizeof(buf), 50);
    if (got >= 19 && (buf[1] & 0x7F) == 96) {
      uint8_t fid = buf[13];
      uint16_t pid = (static_cast<uint16_t>(buf[14]) << 8) | buf[15];
      if (fid == 1 && pid == 1) {
        received_retransmit = true;
        break;
      }
    }
  }

  send_thread.join();
  EXPECT_TRUE(received_retransmit);

  // 5. Test suppression window: immediate duplicate NACK must be suppressed
  drain_socket(recv_fd);

  sent_nack = sendto(recv_fd,
                     reinterpret_cast<const char*>(nack.data()),
                     nack.size(),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     sizeof(sender_addr));
  ASSERT_EQ(sent_nack, static_cast<ssize_t>(nack.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  bool got_duplicate = false;
  while (true) {
    ssize_t got = recv_with_timeout(recv_fd, buf, sizeof(buf), 10);
    if (got <= 0) break;
    if ((buf[1] & 0x7F) == 96 && buf[13] == 1 && buf[15] == 1) {
      got_duplicate = true;
    }
  }
  EXPECT_FALSE(got_duplicate) << "Duplicate NACK within 80ms must be suppressed";

  // 6. After waiting beyond kRetransmitSuppressMs (80ms), NACK retransmission must succeed
  std::this_thread::sleep_for(std::chrono::milliseconds(90));
  drain_socket(recv_fd);
  sent_nack = sendto(recv_fd,
                     reinterpret_cast<const char*>(nack.data()),
                     nack.size(),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     sizeof(sender_addr));
  ASSERT_EQ(sent_nack, static_cast<ssize_t>(nack.size()));

  bool got_after_suppress = false;
  deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
  while (std::chrono::steady_clock::now() < deadline) {
    ssize_t got = recv_with_timeout(recv_fd, buf, sizeof(buf), 50);
    if (got >= 19 && (buf[1] & 0x7F) == 96 && buf[13] == 1 && buf[15] == 1) {
      got_after_suppress = true;
      break;
    }
  }
  EXPECT_TRUE(got_after_suppress) << "NACK after suppress window must be retransmitted";

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, RetransmitCacheKeepsUnackedFramesUpToCap) {
  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", 34599));

  uint32_t ssrc = 2;  // video SSRC
  for (uint32_t fid = 0; fid < 200; ++fid) {
    RtpPacket pkt;
    pkt.frame_id = fid;
    pkt.packet_id = 0;
    pkt.max_packet_id = 0;
    pkt.data.resize(100, 0);
    pkt.data[1] = 96;  // Video payload type
    // Write RTP timestamp (fid * 1500 ticks @ 90kHz = 16.6ms / frame = 60fps)
    uint32_t ts = fid * 1500;
    pkt.data[4] = (ts >> 24) & 0xFF;
    pkt.data[5] = (ts >> 16) & 0xFF;
    pkt.data[6] = (ts >> 8) & 0xFF;
    pkt.data[7] = ts & 0xFF;
    // Write SSRC
    pkt.data[8] = (ssrc >> 24) & 0xFF;
    pkt.data[9] = (ssrc >> 16) & 0xFF;
    pkt.data[10] = (ssrc >> 8) & 0xFF;
    pkt.data[11] = ssrc & 0xFF;

    transport.SendPackets({pkt});
  }

  // With no acknowledgements the cache holds exactly the cap: enough for a
  // receiver to recover from a dropout of several seconds, but still bounded.
  EXPECT_EQ(transport.GetCachedFrameCount(ssrc), CastTransport::kMaxUnackedFramesCached);
  transport.Stop();
}

namespace {

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

int BindLoopbackReceiver() {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

uint16_t SocketPort(int fd) {
  struct sockaddr_in addr{};
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<struct sockaddr*>(&addr), &len);
  return ntohs(addr.sin_port);
}

// Receives datagrams until an RTCP Sender Report (PT 200, 28 bytes) arrives and
// returns the NTP instant it carries as microseconds since the Unix epoch, or 0
// if none arrives within the timeout. Asserting on the datagram bytes keeps the
// test independent of CastTransport internals.
int64_t ReceiveSenderReportUnixUs(int fd, uint32_t* rtp_timestamp = nullptr) {
#if defined(_WIN32)
  DWORD timeout_ms = 500;
  setsockopt(
      fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
  struct timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = 500000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
  constexpr uint64_t kNtpUnixEpochOffset = 2208988800ULL;
  uint8_t buf[256];
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (std::chrono::steady_clock::now() < deadline) {
    ssize_t got = recvfrom(fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
    if (got != 28) continue;
    if (buf[1] != 200) continue;  // RTCP PT 200 = Sender Report
    const uint64_t ntp_sec = ReadBe32(buf + 8);
    const uint64_t ntp_frac = ReadBe32(buf + 12);
    if (rtp_timestamp) *rtp_timestamp = ReadBe32(buf + 16);
    return static_cast<int64_t>((ntp_sec - kNtpUnixEpochOffset) * 1000000ULL +
                                ((ntp_frac * 1000000ULL) >> 32));
  }
  return 0;
}

// CAST feedback (PT 206, FMT 15) with a checkpoint id and no loss fields. The
// 8-bit checkpoint is expanded by the parser against the last frame id it has
// seen for the media SSRC.
std::vector<uint8_t> BuildCastCheckpointPacket(uint32_t receiver_ssrc, uint32_t sender_ssrc,
                                               uint8_t checkpoint_id_8, uint16_t playout_delay_ms) {
  std::vector<uint8_t> pkt(24, 0);
  pkt[0] = 0x8F;
  pkt[1] = 206;
  pkt[2] = 0x00;
  pkt[3] = 0x05;  // length 5 -> 24 bytes
  pkt[4] = static_cast<uint8_t>((receiver_ssrc >> 24) & 0xFF);
  pkt[5] = static_cast<uint8_t>((receiver_ssrc >> 16) & 0xFF);
  pkt[6] = static_cast<uint8_t>((receiver_ssrc >> 8) & 0xFF);
  pkt[7] = static_cast<uint8_t>(receiver_ssrc & 0xFF);
  pkt[8] = static_cast<uint8_t>((sender_ssrc >> 24) & 0xFF);
  pkt[9] = static_cast<uint8_t>((sender_ssrc >> 16) & 0xFF);
  pkt[10] = static_cast<uint8_t>((sender_ssrc >> 8) & 0xFF);
  pkt[11] = static_cast<uint8_t>(sender_ssrc & 0xFF);
  pkt[12] = 'C';
  pkt[13] = 'A';
  pkt[14] = 'S';
  pkt[15] = 'T';
  pkt[16] = checkpoint_id_8;
  pkt[17] = 0;  // no loss fields
  pkt[18] = static_cast<uint8_t>((playout_delay_ms >> 8) & 0xFF);
  pkt[19] = static_cast<uint8_t>(playout_delay_ms & 0xFF);
  return pkt;
}

}  // namespace

// A Cast receiver measures our clock offset as (SR arrival - SR NTP), per
// stream. The SR must therefore carry the send instant, with the frame's RTP
// timestamp advanced to it; a capture-time NTP would make the receiver play
// each stream late by its own capture-to-send latency and split A/V apart.
TEST(CastTransportTest, SenderReportCarriesSendInstantAndAdvancedRtp) {
  struct Stream {
    uint8_t payload_type;
    uint8_t ssrc_low;
    int timebase;
  };
  for (const Stream s : {Stream{96, 78, 90000}, Stream{127, 79, 48000}}) {
    int recv_fd = BindLoopbackReceiver();
    ASSERT_GE(recv_fd, 0);

    CastTransport transport;
    ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

    // RTP timestamp 42 belongs to a frame captured 250 ms ago.
    RtpPacket pkt;
    pkt.frame_id = 7;
    pkt.capture_time = std::chrono::steady_clock::now() - std::chrono::milliseconds(250);
    pkt.data = {0x80,
                s.payload_type,
                0,
                1,
                0,
                0,
                0x00,
                0x2A,
                12,
                34,
                56,
                s.ssrc_low,
                0x40,
                7,
                0,
                0,
                0,
                0,
                0};

    auto send_start = std::chrono::system_clock::now();
    ASSERT_TRUE(transport.SendPackets({pkt}));
    auto send_end = std::chrono::system_clock::now();

    uint32_t sr_rtp = 0;
    const int64_t sr_unix_us = ReceiveSenderReportUnixUs(recv_fd, &sr_rtp);
    ASSERT_NE(sr_unix_us, 0) << "No RTCP Sender Report received";
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                               (send_start.time_since_epoch() + send_end.time_since_epoch()) / 2)
                               .count();
    EXPECT_NEAR(static_cast<double>(now_us - sr_unix_us), 0.0, 60000.0)
        << "SR NTP is not the send instant (PT " << int{s.payload_type} << ")";

    // 250 ms of RTP clock past the frame, within the same 60 ms slack.
    const double advanced = static_cast<double>(static_cast<int32_t>(sr_rtp - 42u));
    EXPECT_NEAR(advanced, 0.25 * s.timebase, 0.06 * s.timebase)
        << "SR RTP not advanced to the send instant (PT " << int{s.payload_type} << ")";

    transport.Stop();
    close(recv_fd);
  }
}

TEST(CastTransportTest, SenderReportNtpDefaultsToNowWithoutCaptureTime) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  // Default-constructed (zero) capture_time: no capture clock to map, so the
  // SR falls back to the current wall-clock instant.
  RtpPacket pkt;
  pkt.frame_id = 8;
  pkt.data = {0x80, 96, 0, 2, 0, 0, 0x00, 0x2B, 12, 34, 56, 79, 0x40, 8, 0, 0, 0, 0, 0};

  auto send_start = std::chrono::system_clock::now();
  ASSERT_TRUE(transport.SendPackets({pkt}));
  auto send_end = std::chrono::system_clock::now();

  const int64_t sr_unix_us = ReceiveSenderReportUnixUs(recv_fd);
  ASSERT_NE(sr_unix_us, 0) << "No RTCP Sender Report received";
  const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             (send_start.time_since_epoch() + send_end.time_since_epoch()) / 2)
                             .count();
  EXPECT_NEAR(static_cast<double>(now_us - sr_unix_us), 0.0, 60000.0);

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, TruncatedCheckpointCannotEvictInFlightFrame) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  const uint32_t ssrc = 2;
  for (uint32_t fid = 0; fid < 5; ++fid) {
    RtpPacket pkt;
    pkt.frame_id = fid;
    pkt.packet_id = 0;
    pkt.max_packet_id = 0;
    pkt.data.resize(100, 0);
    pkt.data[1] = 96;  // video payload type
    pkt.data[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    pkt.data[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    pkt.data[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    pkt.data[11] = static_cast<uint8_t>(ssrc & 0xFF);
    ASSERT_TRUE(transport.SendPackets({pkt}));
  }
  ASSERT_EQ(transport.GetCachedFrameCount(ssrc), 5u);

  // Learn the transport's source address from the receiver side.
  uint8_t buf[256];
  struct sockaddr_in sender_addr{};
  socklen_t sender_len = sizeof(sender_addr);
  ASSERT_GT(recvfrom(recv_fd,
                     reinterpret_cast<char*>(buf),
                     sizeof(buf),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     &sender_len),
            0);

  // 8-bit checkpoint 24 names a frame 20 ahead of the newest frame sent (4),
  // which the receiver cannot have. It must erase nothing. A valid checkpoint
  // (2) follows so the test can tell when both have been processed: only
  // frames 3 and 4 may remain. The old rule erased up to last_sent - 1 on the
  // bogus one, leaving a single frame.
  for (uint8_t checkpoint : {uint8_t{24}, uint8_t{2}}) {
    auto fb = BuildCastCheckpointPacket(10001, ssrc, checkpoint, 200);
    ASSERT_EQ(sendto(recv_fd,
                     reinterpret_cast<const char*>(fb.data()),
                     fb.size(),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     sizeof(sender_addr)),
              static_cast<ssize_t>(fb.size()));
  }

  // Wait for the receive loop to act on the feedback.
  for (int i = 0; i < 50 && transport.GetCachedFrameCount(ssrc) == 5u; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  EXPECT_EQ(transport.GetCachedFrameCount(ssrc), 2u)
      << "An impossible checkpoint ahead of last_sent erased frames still in flight";

  transport.Stop();
  close(recv_fd);
}

TEST(RedactSecretsTest, HidesAesKeyAndIvMask) {
  const std::string offer =
      R"({"type":"OFFER","supportedStreams":[{"aesKey":"0123456789abcdef","aesIvMask":"fedcba9876543210","ssrc":2}]})";
  const std::string out = castcore::RedactSecrets(offer);
  EXPECT_EQ(out.find("0123456789abcdef"), std::string::npos);
  EXPECT_EQ(out.find("fedcba9876543210"), std::string::npos);
  EXPECT_NE(out.find("\"ssrc\":2"), std::string::npos);
  EXPECT_EQ(castcore::RedactSecrets("no secrets here"), "no secrets here");

  // Non-string values after a secret key must not cause redaction to jump to
  // the next JSON key/value pair.
  const std::string non_string = R"({"aesKey":null,"ssrc":2,"other":"keepme"})";
  const std::string out_ns = castcore::RedactSecrets(non_string);
  EXPECT_NE(out_ns.find("keepme"), std::string::npos);
  EXPECT_NE(out_ns.find("\"other\""), std::string::npos);
}

TEST(CastChannelTest, ReconnectAfterFailedConnectAndDisconnectDoesNotCrash) {
  CastChannel channel;
  EXPECT_FALSE(channel.Connect("127.0.0.1", 1, 100));
  EXPECT_FALSE(channel.IsConnected());
  // Calling Connect again without explicit Disconnect must clean up cleanly.
  EXPECT_FALSE(channel.Connect("127.0.0.1", 1, 100));
  channel.Disconnect();
}

TEST(CastTransportTest, CheckpointNearUint32MaxEvictsCorrectFrames) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  const uint32_t ssrc = 2;
  const uint32_t fids[] = {0xFFFFFFFAu, 0xFFFFFFFBu, 0xFFFFFFFCu, 0xFFFFFFFDu, 0xFFFFFFFEu};
  for (uint32_t fid : fids) {
    RtpPacket pkt;
    pkt.frame_id = fid;
    pkt.packet_id = 0;
    pkt.max_packet_id = 0;
    pkt.data.resize(32, 0);
    pkt.data[1] = 96;
    pkt.data[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    pkt.data[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    pkt.data[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    pkt.data[11] = static_cast<uint8_t>(ssrc & 0xFF);
    ASSERT_TRUE(transport.SendPackets({pkt}));
  }
  ASSERT_EQ(transport.GetCachedFrameCount(ssrc), 5u);

  uint8_t buf[256];
  struct sockaddr_in sender_addr{};
  socklen_t sender_len = sizeof(sender_addr);
  ASSERT_GT(recvfrom(recv_fd,
                     reinterpret_cast<char*>(buf),
                     sizeof(buf),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     &sender_len),
            0);

  // Checkpoint 0xFC (expands to 0xFFFFFFFC against last_sent=0xFFFFFFFE):
  // must drop FA, FB, FC while keeping FD, FE (2 frames).
  auto fb = BuildCastCheckpointPacket(10001, ssrc, /*checkpoint_id_8=*/0xFC, 200);
  ASSERT_EQ(sendto(recv_fd,
                   reinterpret_cast<const char*>(fb.data()),
                   fb.size(),
                   0,
                   reinterpret_cast<struct sockaddr*>(&sender_addr),
                   sizeof(sender_addr)),
            static_cast<ssize_t>(fb.size()));

  for (int i = 0; i < 50 && transport.GetCachedFrameCount(ssrc) == 5u; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(transport.GetCachedFrameCount(ssrc), 2u);

  transport.Stop();
  close(recv_fd);
}

namespace {

struct WireSenderReport {
  int64_t ntp_unix_us = 0;
  uint32_t ntp_mid32 = 0;
  uint32_t rtp_ts = 0;
  uint32_t packet_count = 0;
  uint32_t octet_count = 0;
  bool valid = false;
};

WireSenderReport ReceiveWireSenderReport(int fd, uint32_t expected_ssrc, int timeout_ms = 500) {
#if defined(_WIN32)
  DWORD tv = static_cast<DWORD>(timeout_ms);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
  struct timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
  constexpr uint64_t kNtpUnixEpochOffset = 2208988800ULL;
  uint8_t buf[512];
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    ssize_t got = recvfrom(fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
    if (got != 28 || buf[1] != 200) continue;
    if (ReadBe32(buf + 4) != expected_ssrc) continue;
    const uint64_t ntp_sec = ReadBe32(buf + 8);
    const uint64_t ntp_frac = ReadBe32(buf + 12);
    WireSenderReport sr;
    sr.ntp_unix_us = static_cast<int64_t>((ntp_sec - kNtpUnixEpochOffset) * 1000000ULL +
                                          ((ntp_frac * 1000000ULL) >> 32));
    sr.ntp_mid32 = (static_cast<uint32_t>(ntp_sec & 0xFFFFu) << 16) |
                   static_cast<uint32_t>((ntp_frac >> 16) & 0xFFFFu);
    sr.rtp_ts = ReadBe32(buf + 16);
    sr.packet_count = ReadBe32(buf + 20);
    sr.octet_count = ReadBe32(buf + 24);
    sr.valid = true;
    return sr;
  }
  return {};
}

RtpPacket MakeTransportPacket(uint8_t pt, uint32_t ssrc, uint32_t frame_id, uint16_t packet_id,
                              uint16_t max_packet_id, size_t payload_bytes, bool ext = false) {
  RtpPacket pkt;
  pkt.frame_id = frame_id;
  pkt.packet_id = packet_id;
  pkt.max_packet_id = max_packet_id;
  const size_t header_bytes = ext ? 23u : 19u;
  pkt.data.assign(header_bytes + payload_bytes, 0x5A);
  pkt.data[0] = 0x80;
  pkt.data[1] = static_cast<uint8_t>(pt | (packet_id == max_packet_id ? 0x80 : 0x00));
  pkt.data[2] = static_cast<uint8_t>((packet_id >> 8) & 0xFF);
  pkt.data[3] = static_cast<uint8_t>(packet_id & 0xFF);
  const uint32_t rtp_ts = frame_id * 1500u;
  pkt.data[4] = static_cast<uint8_t>((rtp_ts >> 24) & 0xFF);
  pkt.data[5] = static_cast<uint8_t>((rtp_ts >> 16) & 0xFF);
  pkt.data[6] = static_cast<uint8_t>((rtp_ts >> 8) & 0xFF);
  pkt.data[7] = static_cast<uint8_t>(rtp_ts & 0xFF);
  pkt.data[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
  pkt.data[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
  pkt.data[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
  pkt.data[11] = static_cast<uint8_t>(ssrc & 0xFF);
  pkt.data[12] = ext ? 0x41 : 0x40;
  pkt.data[13] = static_cast<uint8_t>(frame_id & 0xFF);
  pkt.data[14] = static_cast<uint8_t>((packet_id >> 8) & 0xFF);
  pkt.data[15] = static_cast<uint8_t>(packet_id & 0xFF);
  pkt.data[16] = static_cast<uint8_t>((max_packet_id >> 8) & 0xFF);
  pkt.data[17] = static_cast<uint8_t>(max_packet_id & 0xFF);
  pkt.data[18] = static_cast<uint8_t>(frame_id & 0xFF);
  return pkt;
}

}  // namespace

TEST(CastTransportTest, AudioPacketsBypassVideoIdrPacingDelay) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  // 200-packet video burst saturates the 10-packet initial pacing allowance and
  // requires ~38 ms of token refills on the video sender thread.
  constexpr size_t kVideoPackets = 200;
  std::vector<RtpPacket> idr_burst;
  idr_burst.reserve(kVideoPackets);
  for (uint16_t pid = 0; pid < kVideoPackets; ++pid) {
    idr_burst.push_back(
        MakeTransportPacket(96, 2, 1, pid, static_cast<uint16_t>(kVideoPackets - 1), 32));
  }

  std::chrono::steady_clock::time_point video_end{};
  std::thread video_thread([&] {
    EXPECT_TRUE(transport.SendPackets(idr_burst));
    video_end = std::chrono::steady_clock::now();
  });

#if defined(_WIN32)
  DWORD timeout_ms = 500;
  setsockopt(recv_fd,
             SOL_SOCKET,
             SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
#else
  struct timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = 500000;
  setsockopt(recv_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

  // Wait until the initial 10-packet token burst has drained and the video
  // thread is actively pacing inside the sleep loop.
  size_t video_seen = 0;
  size_t audio_seen = 0;
  uint8_t buf[256];
  while (video_seen < 11) {
    ssize_t got = recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
    ASSERT_GT(got, 0);
    if (got >= 12 && (buf[1] & 0x7F) == 96) ++video_seen;
    if (got >= 12 && (buf[1] & 0x7F) == 127) ++audio_seen;
  }

  const auto audio_start = std::chrono::steady_clock::now();
  for (uint32_t fid = 0; fid < 3; ++fid) {
    ASSERT_TRUE(transport.SendPackets({MakeTransportPacket(127, 1, fid, 0, 0, 32)}));
  }
  const auto audio_end = std::chrono::steady_clock::now();

  video_thread.join();
  const double audio_ms =
      std::chrono::duration<double, std::milli>(audio_end - audio_start).count();
  EXPECT_LT(audio_ms, 5.0) << "audio frames stalled behind video IDR pacing";
  EXPECT_LT(audio_end, video_end) << "audio should finish before the 38 ms video burst";

  while (video_seen < kVideoPackets || audio_seen < 3) {
    ssize_t got = recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
    if (got <= 0) break;
    if (got >= 12 && (buf[1] & 0x7F) == 96) ++video_seen;
    if (got >= 12 && (buf[1] & 0x7F) == 127) ++audio_seen;
  }
  EXPECT_EQ(video_seen, kVideoPackets);
  EXPECT_EQ(audio_seen, 3u);

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, SenderReportNtpTracksSteadyClockAnchorAcrossSends) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  struct SrRecord {
    uint32_t ssrc = 0;
    int64_t sr_ntp_unix_us = 0;
    uint32_t sr_rtp = 0;
    int64_t send_steady_us = 0;
  };
  std::vector<SrRecord> records;
  std::mutex rec_mutex;
  transport.SetSenderReportCallback([&](uint32_t ssrc,
                                        int64_t sr_ntp_unix_us,
                                        uint32_t sr_rtp,
                                        uint32_t,
                                        int64_t,
                                        int64_t send_steady_us) {
    std::lock_guard<std::mutex> lock(rec_mutex);
    records.push_back({ssrc, sr_ntp_unix_us, sr_rtp, send_steady_us});
  });

  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  RtpPacket pkt0 = MakeTransportPacket(96, 2, 0, 0, 0, 64);
  pkt0.capture_time = std::chrono::steady_clock::now() - std::chrono::milliseconds(20);
  ASSERT_TRUE(transport.SendPackets({pkt0}));
  const WireSenderReport sr0 = ReceiveWireSenderReport(recv_fd, 2);
  ASSERT_TRUE(sr0.valid);

  // Exceed kSenderReportIntervalMs (500 ms) so the next frame emits a second SR.
  std::this_thread::sleep_for(std::chrono::milliseconds(550));
  RtpPacket pkt1 = MakeTransportPacket(96, 2, 1, 0, 0, 64);
  pkt1.capture_time = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);
  ASSERT_TRUE(transport.SendPackets({pkt1}));
  const WireSenderReport sr1 = ReceiveWireSenderReport(recv_fd, 2);
  ASSERT_TRUE(sr1.valid);

  std::vector<SrRecord> snapshot;
  {
    std::lock_guard<std::mutex> lock(rec_mutex);
    snapshot = records;
  }
  ASSERT_EQ(snapshot.size(), 2u);
  const int64_t ntp_delta_us = snapshot[1].sr_ntp_unix_us - snapshot[0].sr_ntp_unix_us;
  const int64_t steady_delta_us = snapshot[1].send_steady_us - snapshot[0].send_steady_us;
  EXPECT_NEAR(static_cast<double>(ntp_delta_us), static_cast<double>(steady_delta_us), 2.0)
      << "SR NTP must advance identically with steady_clock elapsed time from NtpAnchor";

  const int64_t wire_delta_us = sr1.ntp_unix_us - sr0.ntp_unix_us;
  EXPECT_NEAR(static_cast<double>(wire_delta_us - steady_delta_us), 0.0, 2.0);
  EXPECT_NE(transport.CurrentNtpMid32(), 0u);

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, RetransmitIncrementsSenderReportPacketAndOctetCounts) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  // Frame 0: 19-byte base header (EXT=0) + 100 payload octets -> triggers SR 0.
  RtpPacket pkt0 = MakeTransportPacket(96, 2, 0, 0, 0, 100, /*ext=*/false);
  pkt0.capture_time = std::chrono::steady_clock::now();
  ASSERT_TRUE(transport.SendPackets({pkt0}));

  uint8_t buf[512];
  struct sockaddr_in sender_addr{};
  socklen_t slen = sizeof(sender_addr);
  bool have_addr = false;
  WireSenderReport sr0;
#if defined(_WIN32)
  DWORD timeout_ms = 500;
  setsockopt(recv_fd,
             SOL_SOCKET,
             SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
#else
  struct timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = 500000;
  setsockopt(recv_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
  for (int i = 0; i < 8 && !sr0.valid; ++i) {
    ssize_t got = recvfrom(recv_fd,
                           reinterpret_cast<char*>(buf),
                           sizeof(buf),
                           0,
                           reinterpret_cast<struct sockaddr*>(&sender_addr),
                           &slen);
    ASSERT_GT(got, 0);
    have_addr = true;
    if (got == 28 && buf[1] == 200 && ReadBe32(buf + 4) == 2u) {
      sr0.packet_count = ReadBe32(buf + 20);
      sr0.octet_count = ReadBe32(buf + 24);
      sr0.valid = true;
    }
  }
  ASSERT_TRUE(have_addr && sr0.valid);
  EXPECT_EQ(sr0.packet_count, 1u);
  EXPECT_EQ(sr0.octet_count, 100u);

  // Trigger a NACK retransmission of Frame 0, Packet 0 (+1 packet, +100 octets).
  auto nack = BuildDuplicateNackPacket(10002, 2, 0, 0);
  nack[16] = 0;  // keep frame 0 cached (checkpoint=0 does not erase)
  nack[17] = 1;  // 1 loss field so frame 0 is retransmitted once
  ASSERT_EQ(sendto(recv_fd,
                   reinterpret_cast<const char*>(nack.data()),
                   nack.size(),
                   0,
                   reinterpret_cast<struct sockaddr*>(&sender_addr),
                   sizeof(sender_addr)),
            static_cast<ssize_t>(nack.size()));
  ssize_t rtx_got =
      recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
  ASSERT_EQ(rtx_got, 119);

  // Wait > 500 ms, then send Frame 1 (EXT=1, 23-byte header + 50 payload octets).
  std::this_thread::sleep_for(std::chrono::milliseconds(550));
  RtpPacket pkt1 = MakeTransportPacket(96, 2, 1, 0, 0, 50, /*ext=*/true);
  pkt1.capture_time = std::chrono::steady_clock::now();
  ASSERT_TRUE(transport.SendPackets({pkt1}));

  const WireSenderReport sr1 = ReceiveWireSenderReport(recv_fd, 2);
  ASSERT_TRUE(sr1.valid);
  EXPECT_EQ(sr1.packet_count, 3u);  // Frame 0 + Retransmit Frame 0 + Frame 1
  EXPECT_EQ(sr1.octet_count, 250u);  // 100 + 100 + 50 payload octets (excluding headers/ext)

  transport.Stop();
  close(recv_fd);
}

TEST(CastTransportTest, CompoundMultiCastAndCst2EvictsBothStreamCaches) {
  int recv_fd = BindLoopbackReceiver();
  ASSERT_GE(recv_fd, 0);

  CastTransport transport;
  ASSERT_TRUE(transport.Start("127.0.0.1", SocketPort(recv_fd)));

  for (uint32_t fid = 0; fid < 6; ++fid) {
    ASSERT_TRUE(transport.SendPackets({MakeTransportPacket(127, 1, fid, 0, 0, 32)}));
    ASSERT_TRUE(transport.SendPackets({MakeTransportPacket(96, 2, fid, 0, 0, 32)}));
  }
  ASSERT_EQ(transport.GetCachedFrameCount(1), 6u);
  ASSERT_EQ(transport.GetCachedFrameCount(2), 6u);

#if defined(_WIN32)
  DWORD timeout_ms = 200;
  setsockopt(recv_fd,
             SOL_SOCKET,
             SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
#else
  struct timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = 200000;
  setsockopt(recv_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

  uint8_t buf[512];
  struct sockaddr_in sender_addr{};
  socklen_t slen = sizeof(sender_addr);
  ASSERT_GT(recvfrom(recv_fd,
                     reinterpret_cast<char*>(buf),
                     sizeof(buf),
                     0,
                     reinterpret_cast<struct sockaddr*>(&sender_addr),
                     &slen),
            0);
  while (recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr) > 0) {}

  // Compound RTCP datagram:
  // 1) Audio CAST (ssrc=1, checkpoint=3 -> keeps 4,5)
  auto compound = BuildCastCheckpointPacket(10001, 1, /*checkpoint_id_8=*/3, 200);
  // 2) Video CAST + CST2 (ssrc=2, checkpoint=1, bitvector {0x05, 0x00} -> acks
  //    frames 3 and 5, leaving only frames 2 and 4 in cache).
  std::vector<uint8_t> video_cst2(28, 0);
  video_cst2[0] = 0x8F;
  video_cst2[1] = 206;
  video_cst2[2] = 0x00;
  video_cst2[3] = 0x06;  // 7 words -> 28 bytes
  video_cst2[7] = 2;  // receiver_ssrc = 2
  video_cst2[11] = 2;  // sender_ssrc = 2
  video_cst2[12] = 'C';
  video_cst2[13] = 'A';
  video_cst2[14] = 'S';
  video_cst2[15] = 'T';
  video_cst2[16] = 1;  // checkpoint = 1
  video_cst2[17] = 0;  // 0 loss fields
  video_cst2[18] = 0x00;
  video_cst2[19] = 200;
  video_cst2[20] = 'C';
  video_cst2[21] = 'S';
  video_cst2[22] = 'T';
  video_cst2[23] = '2';
  video_cst2[24] = 1;  // feedback_count
  video_cst2[25] = 2;  // 2 octets
  video_cst2[26] = 0x05;  // bits 0, 2 -> frames 3 and 5
  video_cst2[27] = 0x00;
  compound.insert(compound.end(), video_cst2.begin(), video_cst2.end());

  ASSERT_EQ(sendto(recv_fd,
                   reinterpret_cast<const char*>(compound.data()),
                   compound.size(),
                   0,
                   reinterpret_cast<struct sockaddr*>(&sender_addr),
                   sizeof(sender_addr)),
            static_cast<ssize_t>(compound.size()));

  for (int i = 0;
       i < 50 && (transport.GetCachedFrameCount(1) != 2u || transport.GetCachedFrameCount(2) != 2u);
       ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(transport.GetCachedFrameCount(1), 2u);
  EXPECT_EQ(transport.GetCachedFrameCount(2), 2u);

  // Verify frame 3 (CST2-evicted) is no longer retransmitted, while frame 2 is.
  auto nack3 = BuildDuplicateNackPacket(10002, 2, 3, 0);
  nack3[16] = 1;
  nack3[17] = 1;
  ASSERT_EQ(sendto(recv_fd,
                   reinterpret_cast<const char*>(nack3.data()),
                   nack3.size(),
                   0,
                   reinterpret_cast<struct sockaddr*>(&sender_addr),
                   sizeof(sender_addr)),
            static_cast<ssize_t>(nack3.size()));
  EXPECT_LE(recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr), 0);

  auto nack2 = BuildDuplicateNackPacket(10002, 2, 2, 0);
  nack2[16] = 1;
  nack2[17] = 1;
  ASSERT_EQ(sendto(recv_fd,
                   reinterpret_cast<const char*>(nack2.data()),
                   nack2.size(),
                   0,
                   reinterpret_cast<struct sockaddr*>(&sender_addr),
                   sizeof(sender_addr)),
            static_cast<ssize_t>(nack2.size()));
  ssize_t got2 = recvfrom(recv_fd, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
  ASSERT_GT(got2, 13);
  EXPECT_EQ(buf[13], 2u);

  transport.Stop();
  close(recv_fd);
}