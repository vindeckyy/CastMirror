#include "castcore/cast_transport.h"
#include "castcore/logger.h"
#include "castcore/net_platform.h"

#include <cstring>
#include <chrono>
#include <vector>
#include <thread>
#include <cerrno>
#include <algorithm>
#include <cmath>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#ifdef IP_TOS
#include <netinet/ip.h>
#endif
#endif

namespace castcore {

namespace {

#if defined(_WIN32)
constexpr int kDontWait = 0;
#else
constexpr int kDontWait = MSG_DONTWAIT;
#endif

// RFC 3550 6.4.1 defines the Sender Report octet count as payload octets only,
// excluding headers and padding. Every Cast packet carries the 19-byte base
// header, and the first packet of a frame adds a 4-byte adaptive-latency
// extension when its EXT bit is set (see RtpPacketizer).
constexpr size_t kCastBaseHeaderSize = 19;
constexpr size_t kAdaptiveLatencyExtensionSize = 4;

uint32_t PayloadOctetCount(const std::vector<uint8_t>& packet) {
  size_t header_size = kCastBaseHeaderSize;
  if (packet.size() > 12 && (packet[12] & 0x01) != 0) {
    header_size += kAdaptiveLatencyExtensionSize;
  }
  return packet.size() > header_size ? static_cast<uint32_t>(packet.size() - header_size) : 0;
}

}  // namespace

CastTransport::NtpAnchor CastTransport::SampleNtpAnchor() {
  NtpAnchor anchor;
  auto best_span = std::chrono::steady_clock::duration::max();
  for (int i = 0; i < 3; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto sys = std::chrono::system_clock::now();
    const auto t1 = std::chrono::steady_clock::now();
    const auto span = t1 - t0;
    if (span >= std::chrono::steady_clock::duration::zero() && span < best_span) {
      best_span = span;
      anchor.steady_origin = t0 + span / 2;
      anchor.wall_origin_us =
          std::chrono::duration_cast<std::chrono::microseconds>(sys.time_since_epoch()).count();
      anchor.valid = true;
    }
  }
  return anchor;
}

int64_t CastTransport::NtpUnixUsAtLocked(std::chrono::steady_clock::time_point now) const {
  if (ntp_anchor_.valid) {
    const int64_t elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now - ntp_anchor_.steady_origin)
            .count();
    return ntp_anchor_.wall_origin_us + elapsed_us;
  }
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

uint32_t CastTransport::CurrentNtpMid32() const {
  std::lock_guard<std::mutex> lock(send_mutex_);
  const auto now = std::chrono::steady_clock::now();
  const int64_t ntp_unix_us = NtpUnixUsAtLocked(now);
  const uint64_t unix_us = ntp_unix_us > 0 ? static_cast<uint64_t>(ntp_unix_us) : 0ULL;
  const uint32_t unix_seconds = static_cast<uint32_t>(unix_us / 1000000ULL);
  const uint32_t fraction = static_cast<uint32_t>(((unix_us % 1000000ULL) * 65536ULL) / 1000000ULL);
  return ((unix_seconds + 2208988800u) << 16) | (fraction & 0xFFFFu);
}

CastTransport::CastTransport() = default;

CastTransport::~CastTransport() {
  Stop();
}

bool CastTransport::Start(const std::string& receiver_ip, uint16_t receiver_udp_port) {
  Stop();

  receiver_ip_ = receiver_ip;
  session_start_time_ = std::chrono::steady_clock::now();
  last_drop_warn_ = {};
  // Every session-scoped field is cleared here, including the keyframe limiter:
  // restarting within a second of the previous session's last keyframe request
  // used to swallow the new session's first NACK-driven request.
  last_keyframe_request_ = {};
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    fps_sample_time_ = session_start_time_;
    fps_sample_frames_ = 0;
    current_video_fps_ = 0.0;
    total_packets_sent_ = 0;
    total_frames_sent_ = 0;
    total_nacks_received_ = 0;
    total_pli_received_ = 0;
    last_rtt_ms_ = 0.0;
    last_loss_fraction_ = 0.0;
    ewma_rtt_ms_ = 0.0;
    ewma_initialized_ = false;
  }
  // Phase 2: reset pacing token bucket and drop log state
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    pacing_tokens_ = static_cast<double>(kPacingMaxBurst);
    pacing_last_refill_ = std::chrono::steady_clock::now();
    last_udp_drop_log_ = {};
    udp_drops_since_log_ = 0;
  }
  {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    video_ssrc_ = 0;
  }

  LOG_INFO << "Starting Cast Media Transport to UDP " << receiver_ip << ":" << receiver_udp_port
           << "...";

#if defined(_WIN32)
  if (!EnsureSocketInit()) {
    LOG_ERROR << "Socket subsystem initialization failed";
    return false;
  }
#endif

  socket_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
  if (socket_fd_ < 0) {
    LOG_ERROR << "Failed to create media UDP socket";
    return false;
  }

  int opt = 1;
  setsockopt(
      socket_fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

  struct sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_port = 0;
  bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  bind(socket_fd_, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr));

  std::memset(&dest_addr_, 0, sizeof(dest_addr_));
  dest_addr_.sin_family = AF_INET;
  dest_addr_.sin_port = htons(receiver_udp_port);
  if (inet_pton(AF_INET, receiver_ip.c_str(), &dest_addr_.sin_addr) <= 0) {
    LOG_ERROR << "Invalid UDP destination IP: " << receiver_ip;
    CloseSocket(socket_fd_);
    socket_fd_ = -1;
    return false;
  }

  // Socket buffers for high bitrate streaming
  int sndbuf = 4 * 1024 * 1024;
  int rcvbuf = 2 * 1024 * 1024;
  setsockopt(
      socket_fd_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
  setsockopt(
      socket_fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

  // Mark the media packets as real-time traffic (DSCP AF41, class 4).
  //
  // CastMirror's latency is dominated by queueing delay, not by encode time.
  // Without this, a Cast session's UDP is indistinguishable from bulk traffic
  // to a managed switch or a Wi-Fi access point, so media packets queue behind
  // whatever else the link is carrying. AF41 is the standard Expedited
  // Forwarding class for this, and receivers ignore it, so the only effect is
  // on the local network's queue order.
  //
  // Best-effort by design: the kernel doubles SO_SNDBUF/SO_RCVBUF, may clamp or
  // ignore the TOS, and a LAN without QoS simply drops the marking. A failure
  // here must never prevent a session, so it is not treated as an error.
  //
  // IP_TOS takes the whole TOS/DS octet, not the 6-bit codepoint, so AF41
  // (DSCP 34) is written shifted left by 2: 0x88. The previous 0x28 decoded to
  // DSCP 10 = AF11, the lowest assured-forwarding class, which pushed the
  // media to a background queue instead of the video one.
  int dscp_af41_tos = 34 << 2;  // AF41 = DSCP 34 in the TOS byte
  if (setsockopt(socket_fd_,
                 IPPROTO_IP,
                 IP_TOS,
                 reinterpret_cast<const char*>(&dscp_af41_tos),
                 sizeof(dscp_af41_tos)) != 0) {
    LOG_DEBUG << "Could not set IP_TOS (AF41) on the media socket; "
                 "packets will use the default queue: "
              << SocketErrorString();
  }

#if defined(_WIN32)
  u_long non_blocking_mode = 1;
  ioctlsocket(socket_fd_, FIONBIO, &non_blocking_mode);
#else
  int flags = fcntl(socket_fd_, F_GETFL, 0);
  if (flags >= 0) {
    fcntl(socket_fd_, F_SETFL, flags | O_NONBLOCK);
  }
#endif

#if defined(_WIN32)
  if (!timer_period_active_ && timeBeginPeriod(1) == TIMERR_NOERROR) {
    timer_period_active_ = true;
  }
#endif
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    ntp_anchor_ = SampleNtpAnchor();
  }

  running_ = true;
  receive_thread_ = std::thread(&CastTransport::ReceiveLoop, this);
  return true;
}

void CastTransport::Stop() {
  if (!running_.exchange(false)) return;

  LOG_INFO << "Stopping Cast Media Transport...";
  {
    // Read the fd under send_mutex_, the lock that guards it against
    // SendPackets and RetransmitPacket; shutdown() itself only needs to
    // release a sender that is blocked on a full socket buffer.
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (socket_fd_ >= 0) {
#if defined(_WIN32)
      shutdown(socket_fd_, SD_BOTH);
#else
      shutdown(socket_fd_, SHUT_RDWR);
#endif
    }
  }

  // Join before closing: the receive thread reads socket_fd_, and closing first
  // lets the OS hand the same descriptor number to an unrelated socket while
  // that thread is still polling it.
  if (receive_thread_.joinable()) {
    receive_thread_.join();
  }
#if defined(_WIN32)
  if (timer_period_active_) {
    timeEndPeriod(1);
    timer_period_active_ = false;
  }
#endif
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (socket_fd_ >= 0) {
      CloseSocket(socket_fd_);
      socket_fd_ = -1;
    }
    pacing_tokens_ = static_cast<double>(kPacingMaxBurst);
    pacing_last_refill_ = std::chrono::steady_clock::time_point{};
    sr_state_.clear();
    ntp_anchor_ = NtpAnchor{};
  }

  {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    packet_cache_.clear();
    last_sent_frame_id_.clear();
    last_retransmit_time_.clear();
    video_ssrc_ = 0;
  }
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    ewma_initialized_ = false;
    ewma_rtt_ms_ = 0.0;
  }
}

void CastTransport::SetPliCallback(PliCallback callback) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  pli_callback_ = std::move(callback);
}

void CastTransport::SetFeedbackCallback(FeedbackCallback callback) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  feedback_callback_ = std::move(callback);
}

void CastTransport::SetSenderReportCallback(SenderReportCallback callback) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  sr_callback_ = std::move(callback);
}

bool CastTransport::SendPackets(const std::vector<RtpPacket>& packets) {
  // running_ is the only gate that can be read without send_mutex_; the socket
  // descriptor is checked under the lock at every use (Stop() writes it there),
  // so it must not be read here.
  if (!running_.load() || packets.empty()) return false;

  uint32_t current_fid = packets[0].frame_id;

  uint32_t ssrc = 0;
  uint32_t rtp_ts = 0;
  bool is_video_frame = true;
  if (packets[0].data.size() >= 12) {
    const uint8_t* p0 = packets[0].data.data();
    // Cast audio uses payload type 127; report FPS/frames for video only.
    is_video_frame = (p0[1] & 0x7F) != 127;
    rtp_ts = (static_cast<uint32_t>(p0[4]) << 24) | (static_cast<uint32_t>(p0[5]) << 16) |
             (static_cast<uint32_t>(p0[6]) << 8) | static_cast<uint32_t>(p0[7]);
    ssrc = (static_cast<uint32_t>(p0[8]) << 24) | (static_cast<uint32_t>(p0[9]) << 16) |
           (static_cast<uint32_t>(p0[10]) << 8) | static_cast<uint32_t>(p0[11]);
  }

  // Cache first, then send. RetransmitPacket uses the same order so a NACK
  // during a large frame cannot deadlock the capture/encode path.
  {
    std::lock_guard<std::mutex> clock(cache_mutex_);
    last_sent_frame_id_[ssrc] = current_fid;
    if (is_video_frame && ssrc != 0) {
      video_ssrc_ = ssrc;
    }
    auto& frame_cache = packet_cache_[ssrc];
    for (const auto& pkt : packets) {
      frame_cache[current_fid][pkt.packet_id] = pkt;
    }

    // Retransmit cache: frames leave it when the receiver acknowledges them
    // (checkpoint or CST2 ACK in the feedback handler). This cap only bounds
    // memory while the receiver stalls. It matches Chrome's sender, which keeps
    // up to 120 unacknowledged frames: a Wi-Fi dropout longer than the old
    // 30-frame (about 1 s) cap evicted the very frame the receiver was waiting
    // on, and the Chromecast receiver it was tested against kept NACKing that
    // frame instead of skipping it, so the picture froze for the session.
    const size_t max_frames = kMaxUnackedFramesCached;
    auto rtime_ssrc = last_retransmit_time_.find(ssrc);
    while (frame_cache.size() > max_frames) {
      const uint32_t evicted_fid = frame_cache.begin()->first;
      frame_cache.erase(frame_cache.begin());
      if (rtime_ssrc != last_retransmit_time_.end()) {
        rtime_ssrc->second.erase(evicted_fid);
      }
    }
  }

  // wire_bytes_this_frame is what actually crossed the socket (the breadcrumb's
  // udp_bytes); payload_octets_this_frame is the RFC 3550 payload count the
  // Sender Report carries.
  uint32_t wire_bytes_this_frame = 0;
  uint32_t payload_octets_this_frame = 0;
  uint32_t packets_sent_ok = 0;

  for (const auto& pkt : packets) {
    if (!running_.load()) break;

    const bool is_audio_packet =
        !is_video_frame || (pkt.data.size() >= 2 && (pkt.data[1] & 0x7F) == 127);

    // Pace video bursts so they do not exceed kPacingMaxBurst across any 2ms
    // window. Audio frames (PT 127) bypass the token bucket so real-time audio
    // never stalls behind a multi-packet video IDR burst.
    if (!is_audio_packet) {
      while (running_.load()) {
        bool acquired = false;
        double wait_ms = 0.0;
        {
          std::lock_guard<std::mutex> lock(send_mutex_);
          if (!running_.load() || socket_fd_ < 0) {
            return false;
          }
          if (ConsumePacingTokens(1)) {
            acquired = true;
          } else {
            constexpr double refill_rate_per_ms =
                static_cast<double>(kPacingMaxBurst) / static_cast<double>(kPacingIntervalMs);
            wait_ms = (1.0 - pacing_tokens_) / refill_rate_per_ms;
            if (wait_ms < 0.05) wait_ms = 0.05;
          }
        }
        if (acquired) {
          break;
        }
        // Sleep without holding send_mutex_ so prioritized retransmissions and audio can execute
        // immediately
        std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(wait_ms));
      }
    }

    if (!running_.load()) break;

    {
      std::lock_guard<std::mutex> lock(send_mutex_);
      if (!running_.load() || socket_fd_ < 0) {
        return false;
      }
      if (!SendDatagram(pkt.data.data(), pkt.data.size())) {
        continue;
      }
      wire_bytes_this_frame += static_cast<uint32_t>(pkt.data.size());
      payload_octets_this_frame += PayloadOctetCount(pkt.data);
      packets_sent_ok++;
    }
  }

  SentSenderReportInfo sent_sr;
  if (packets_sent_ok > 0) {
    // Audio is negotiated at 1/48000 and video at 1/90000 (mirroring_negotiator).
    const int rtp_timebase = is_video_frame ? 90000 : 48000;
    {
      std::lock_guard<std::mutex> lock(send_mutex_);
      if (running_.load() && socket_fd_ >= 0) {
        sent_sr = MaybeSendSenderReport(ssrc,
                                        rtp_ts,
                                        packets[0].capture_time,
                                        rtp_timebase,
                                        packets_sent_ok,
                                        payload_octets_this_frame);
      }
    }
    if (sent_sr.sent) {
      SenderReportCallback sr_cb;
      {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        sr_cb = sr_callback_;
      }
      if (sr_cb) {
        sr_cb(sent_sr.ssrc,
              sent_sr.sr_ntp_unix_us,
              sent_sr.sr_rtp,
              sent_sr.frame_rtp,
              sent_sr.frame_capture_us,
              sent_sr.send_steady_us);
      }
    }
  }

  {
    std::lock_guard<std::mutex> slock(stats_mutex_);
    total_packets_sent_ += packets_sent_ok;
    if (packets_sent_ok > 0 && is_video_frame) {
      total_frames_sent_++;
    }
  }

  // Structured diagnostics: per-frame breadcrumb for udp stage
  // Only emit for video frames to avoid spamming audio (48kHz)
  if (is_video_frame && Logger::Instance().IsVerboseJsonEnabled()) {
    uint32_t udp_bytes = wire_bytes_this_frame;
    double rtt_ms = 0.0;
    uint32_t nack_cnt = 0;
    {
      std::lock_guard<std::mutex> slock(stats_mutex_);
      rtt_ms = last_rtt_ms_;
      nack_cnt = total_nacks_received_;
    }
    // encode_ms unknown in transport; use 0, but breadcrumb still contains required fields
    // pipeline indicates full path, stage indicates udp
    Logger::Instance().LogBreadcrumbEx(current_fid,
                                       0,
                                       udp_bytes,
                                       rtt_ms,
                                       nack_cnt,
                                       "capture->gpu->encode->crypto->rtp->udp",
                                       "udp");
  }

  return packets_sent_ok > 0;
}

CastTransport::SentSenderReportInfo CastTransport::MaybeSendSenderReport(
    uint32_t ssrc, uint32_t rtp_timestamp, std::chrono::steady_clock::time_point capture_time,
    int rtp_timebase, uint32_t packets_just_sent, uint32_t octets_just_sent) {
  SentSenderReportInfo info;
  if (ssrc == 0 || socket_fd_ < 0) return info;

  auto& st = sr_state_[ssrc];
  st.last_rtp_timestamp = rtp_timestamp;
  st.packets += packets_just_sent;
  st.octets += octets_just_sent;

  auto now = std::chrono::steady_clock::now();
  if (st.last_sr.time_since_epoch().count() != 0 &&
      std::chrono::duration_cast<std::chrono::milliseconds>(now - st.last_sr).count() <
          kSenderReportIntervalMs) {
    return info;
  }
  st.last_sr = now;

  // The receiver estimates our clock offset as (SR arrival - SR NTP instant),
  // separately for each stream, so the NTP field must be the instant the report
  // leaves. The RTP field is then the last frame's timestamp advanced to that
  // instant, which is how Chrome's and Open Screen's senders build it.
  //
  // Stamping NTP with the frame's capture instant instead made each receiver
  // overestimate the offset by that stream's capture-to-send latency and play
  // the stream that much late. Video waits for DXGI, the pacer and the encoder
  // (tens of ms) while WASAPI stamps sit at or ahead of now, so the picture
  // trailed the sound for the whole session.
  //
  // NTP is derived from the session-anchored steady_clock origin (NtpAnchor)
  // so host OS NTP steps or slews never split audio and video SRs.
  const int64_t ntp_unix_us = NtpUnixUsAtLocked(now);
  uint32_t rtp_now = rtp_timestamp;
  if (capture_time.time_since_epoch().count() != 0) {
    // Negative for audio stamped ahead of now; the uint32 wrap subtracts.
    const int64_t age_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now - capture_time).count();
    rtp_now += static_cast<uint32_t>(age_us * rtp_timebase / 1000000);
  }

  const uint64_t unix_us = ntp_unix_us > 0 ? static_cast<uint64_t>(ntp_unix_us) : 0ULL;
  uint32_t ntp_sec = static_cast<uint32_t>((unix_us / 1000000ULL) + 2208988800ULL);
  uint32_t ntp_frac = static_cast<uint32_t>(((unix_us % 1000000ULL) << 32) / 1000000ULL);

  uint8_t sr[28];
  sr[0] = 0x80;  // V=2, P=0, RC=0
  sr[1] = 200;  // Sender Report
  sr[2] = 0x00;
  sr[3] = 0x06;  // length = 6 words after header
  sr[4] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
  sr[5] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
  sr[6] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
  sr[7] = static_cast<uint8_t>(ssrc & 0xFF);
  sr[8] = static_cast<uint8_t>((ntp_sec >> 24) & 0xFF);
  sr[9] = static_cast<uint8_t>((ntp_sec >> 16) & 0xFF);
  sr[10] = static_cast<uint8_t>((ntp_sec >> 8) & 0xFF);
  sr[11] = static_cast<uint8_t>(ntp_sec & 0xFF);
  sr[12] = static_cast<uint8_t>((ntp_frac >> 24) & 0xFF);
  sr[13] = static_cast<uint8_t>((ntp_frac >> 16) & 0xFF);
  sr[14] = static_cast<uint8_t>((ntp_frac >> 8) & 0xFF);
  sr[15] = static_cast<uint8_t>(ntp_frac & 0xFF);
  sr[16] = static_cast<uint8_t>((rtp_now >> 24) & 0xFF);
  sr[17] = static_cast<uint8_t>((rtp_now >> 16) & 0xFF);
  sr[18] = static_cast<uint8_t>((rtp_now >> 8) & 0xFF);
  sr[19] = static_cast<uint8_t>(rtp_now & 0xFF);
  sr[20] = static_cast<uint8_t>((st.packets >> 24) & 0xFF);
  sr[21] = static_cast<uint8_t>((st.packets >> 16) & 0xFF);
  sr[22] = static_cast<uint8_t>((st.packets >> 8) & 0xFF);
  sr[23] = static_cast<uint8_t>(st.packets & 0xFF);
  sr[24] = static_cast<uint8_t>((st.octets >> 24) & 0xFF);
  sr[25] = static_cast<uint8_t>((st.octets >> 16) & 0xFF);
  sr[26] = static_cast<uint8_t>((st.octets >> 8) & 0xFF);
  sr[27] = static_cast<uint8_t>(st.octets & 0xFF);

  const int64_t sent_bytes = sendto(socket_fd_,
                                    reinterpret_cast<const char*>(sr),
                                    sizeof(sr),
                                    kDontWait,
                                    reinterpret_cast<const struct sockaddr*>(&dest_addr_),
                                    sizeof(dest_addr_));
  if (sent_bytes >= 0) {
    info.sent = true;
    info.ssrc = ssrc;
    info.sr_ntp_unix_us = ntp_unix_us;
    info.sr_rtp = rtp_now;
    info.frame_rtp = rtp_timestamp;
    info.frame_capture_us =
        (capture_time.time_since_epoch().count() != 0)
            ? std::chrono::duration_cast<std::chrono::microseconds>(capture_time.time_since_epoch())
                  .count()
            : 0;
    info.send_steady_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
  }
  return info;
}

bool CastTransport::SendDatagram(const uint8_t* data, size_t length) {
  if (socket_fd_ < 0 || !data || length == 0) {
    return false;
  }

  for (;;) {
    ssize_t sent = sendto(socket_fd_,
                          reinterpret_cast<const char*>(data),
                          length,
                          kDontWait,
                          reinterpret_cast<const struct sockaddr*>(&dest_addr_),
                          sizeof(dest_addr_));
    if (sent >= 0) {
      return true;
    }
#if defined(_WIN32)
    int err = WSAGetLastError();
    if (err == WSAEINTR) {
      continue;
    }
    if (err == WSAEWOULDBLOCK) {
#else
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
#endif
      udp_drops_since_log_++;
      auto now = std::chrono::steady_clock::now();
      if (last_udp_drop_log_.time_since_epoch().count() == 0 ||
          std::chrono::duration_cast<std::chrono::seconds>(now - last_udp_drop_log_).count() >= 2) {
        LOG_WARN << "UDP send buffer full, dropped " << udp_drops_since_log_
                 << " datagram(s) (will retransmit on NACK)";
        last_udp_drop_log_ = now;
        udp_drops_since_log_ = 0;
      }
      return false;
    }
    LOG_WARN << "UDP send error";
    return false;
  }
}

void CastTransport::UpdateEwmaRtt(double sample_ms) {
  // EWMA rtt 0.8/0.2
  if (!ewma_initialized_) {
    ewma_rtt_ms_ = sample_ms;
    ewma_initialized_ = true;
  } else {
    ewma_rtt_ms_ = kRttEwmaKeep * ewma_rtt_ms_ + kRttEwmaAlpha * sample_ms;
  }
}

bool CastTransport::ConsumePacingTokens(size_t packet_count) {
  auto now = std::chrono::steady_clock::now();
  if (pacing_last_refill_.time_since_epoch().count() == 0) {
    pacing_tokens_ = static_cast<double>(kPacingMaxBurst);
    pacing_last_refill_ = now;
  } else {
    double elapsed_ms =
        std::chrono::duration<double, std::milli>(now - pacing_last_refill_).count();
    double refill = elapsed_ms *
                    (static_cast<double>(kPacingMaxBurst) / static_cast<double>(kPacingIntervalMs));
    pacing_tokens_ = std::min(static_cast<double>(kPacingMaxBurst), pacing_tokens_ + refill);
    pacing_last_refill_ = now;
  }
  if (pacing_tokens_ >= static_cast<double>(packet_count)) {
    pacing_tokens_ -= static_cast<double>(packet_count);
    return true;
  }
  return false;
}

void CastTransport::RetransmitPacket(uint32_t ssrc, uint32_t frame_id, uint16_t packet_id) {
  std::vector<RtpPacket> to_send;
  bool frame_found = false;
  bool video_ssrc = false;
  const auto now = std::chrono::steady_clock::now();
  constexpr auto kDuplicateNackWindow =
      std::chrono::milliseconds(CastTransport::kRetransmitSuppressMs);
  {
    std::lock_guard<std::mutex> clock(cache_mutex_);
    video_ssrc = (video_ssrc_ != 0 && ssrc == video_ssrc_);
    auto sit = packet_cache_.find(ssrc);
    if (sit != packet_cache_.end() && sit->second.find(frame_id) == sit->second.end()) {
      if (last_cache_miss_log_.time_since_epoch().count() == 0 ||
          now - last_cache_miss_log_ >= std::chrono::seconds(1)) {
        last_cache_miss_log_ = now;
        const auto lit = last_sent_frame_id_.find(ssrc);
        const auto cit = last_checkpoint_frame_id_.find(ssrc);
        LOG_WARN << "NACK cache miss: ssrc=" << ssrc << " frame=" << frame_id
                 << " packet=" << packet_id << " cache=["
                 << (sit->second.empty() ? 0u : sit->second.begin()->first) << ".."
                 << (sit->second.empty() ? 0u : sit->second.rbegin()->first)
                 << "] size=" << sit->second.size()
                 << " last_sent=" << (lit != last_sent_frame_id_.end() ? lit->second : 0u)
                 << " checkpoint=" << (cit != last_checkpoint_frame_id_.end() ? cit->second : 0u);
      }
    }
    if (sit != packet_cache_.end()) {
      auto fit = sit->second.find(frame_id);
      if (fit != sit->second.end()) {
        frame_found = true;
        auto add_if_due = [&](const RtpPacket& packet) {
          auto& last = last_retransmit_time_[ssrc][frame_id][packet.packet_id];
          if (last.time_since_epoch().count() != 0 && now - last < kDuplicateNackWindow) {
            return;
          }
          last = now;
          to_send.push_back(packet);
        };

        if (packet_id == 0xFFFF) {
          for (const auto& kv : fit->second) {
            add_if_due(kv.second);
          }
        } else {
          auto pit = fit->second.find(packet_id);
          if (pit != fit->second.end()) {
            add_if_due(pit->second);
          }
        }
      }
    }
  }

  if (!to_send.empty()) {
    std::lock_guard<std::mutex> slock(send_mutex_);
    if (socket_fd_ >= 0) {
      for (const auto& pkt : to_send) {
        if (SendDatagram(pkt.data.data(), pkt.data.size()) && ssrc != 0) {
          // RFC 3550 6.4.1: Sender's packet/octet counts include retransmissions.
          auto& st = sr_state_[ssrc];
          st.packets += 1;
          st.octets += PayloadOctetCount(pkt.data);
        }
      }
    }
  }
  if (!frame_found && video_ssrc) {
    RequestKeyframe("NACK for a frame outside the retransmit cache");
  }
}

void CastTransport::RequestKeyframe(const char* reason, int suppress_ms) {
  const auto now = std::chrono::steady_clock::now();
  if (last_keyframe_request_.time_since_epoch().count() != 0 &&
      now - last_keyframe_request_ < std::chrono::milliseconds(suppress_ms)) {
    return;
  }
  last_keyframe_request_ = now;
  PliCallback cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    cb = pli_callback_;
  }
  if (cb) {
    LOG_INFO << "Requesting keyframe: " << reason;
    cb();
  }
}

uint32_t CastTransport::SafeCacheEraseLimit(uint32_t checkpoint, uint32_t last_sent) {
  if (checkpoint == 0) {
    return 0;
  }
  // Handle 32-bit wrap: compute signed difference checkpoint - last_sent
  int32_t diff = static_cast<int32_t>(checkpoint - last_sent);
  if (diff > 0) {
    // A checkpoint ahead of the last frame sent names a frame the receiver
    // cannot have, so it carries no information about what to drop. Keep the
    // whole cache: erasing on it threw away exactly the frames a lagging
    // receiver was still asking for.
    return 0;
  }
  // checkpoint <= last_sent (or behind) : safe to erase up to checkpoint
  // Also guard against checkpoint far behind due to wrap (diff < -1000000) is still safe as checkpoint is old
  return checkpoint;
}

void CastTransport::ReceiveLoop() {
  uint8_t buffer[4096];

  while (running_.load()) {
#if defined(_WIN32)
    struct sockaddr_in src_addr{};
    socklen_t slen = sizeof(src_addr);
    ssize_t bytes_read = recvfrom(socket_fd_,
                                  reinterpret_cast<char*>(buffer),
                                  sizeof(buffer),
                                  0,
                                  reinterpret_cast<struct sockaddr*>(&src_addr),
                                  &slen);
    if (bytes_read <= 0) {
      if (!running_.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
#else
    struct pollfd pfd{};
    pfd.fd = socket_fd_;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, 50);
    if (pr <= 0) {
      if (!running_.load()) break;
      continue;
    }
    if (!(pfd.revents & POLLIN)) {
      // A queued socket error (ICMP unreachable) keeps poll() returning
      // POLLERR immediately until a read consumes sk_err. Drain it, then wait
      // instead of re-polling in a spin.
      if (pfd.revents & POLLERR) {
        recvfrom(socket_fd_, reinterpret_cast<char*>(buffer), sizeof(buffer), 0, nullptr, nullptr);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }

    struct sockaddr_in src_addr{};
    socklen_t slen = sizeof(src_addr);
    ssize_t bytes_read = recvfrom(socket_fd_,
                                  reinterpret_cast<char*>(buffer),
                                  sizeof(buffer),
                                  0,
                                  reinterpret_cast<struct sockaddr*>(&src_addr),
                                  &slen);
    if (bytes_read <= 0) {
      if (!running_.load()) break;
      continue;
    }
#endif

    // Drop RTCP packets not originating from the target receiver IP.
    if (src_addr.sin_addr.s_addr != dest_addr_.sin_addr.s_addr) {
      auto now = std::chrono::steady_clock::now();
      if (last_drop_warn_.time_since_epoch().count() == 0 ||
          now - last_drop_warn_ >= std::chrono::seconds(5)) {
        char foreign_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &src_addr.sin_addr, foreign_ip, sizeof(foreign_ip));
        LOG_WARN << "Dropped foreign RTCP packet from " << foreign_ip;
        last_drop_warn_ = now;
      }
      continue;
    }
    std::map<uint32_t, uint32_t> last_by_ssrc;
    {
      std::lock_guard<std::mutex> lock(cache_mutex_);
      last_by_ssrc = last_sent_frame_id_;
    }

    const uint32_t now_mid32 = CurrentNtpMid32();
    RtcpFeedback feedback;
    bool parsed = RtcpParser::ParseCompoundPacket(
        buffer, static_cast<size_t>(bytes_read), last_by_ssrc, now_mid32, feedback);
    if (parsed) {
      {
        std::lock_guard<std::mutex> slock(stats_mutex_);
        if (feedback.has_report_block) {
          last_loss_fraction_ = feedback.fraction_lost;
        }
        if (feedback.has_rtt) {
          UpdateEwmaRtt(feedback.rtt_ms);
          last_rtt_ms_ = ewma_rtt_ms_;
        }
        total_nacks_received_ += static_cast<uint32_t>(feedback.nacks.size());
        if (feedback.picture_loss_indicator) {
          total_pli_received_++;
        }
      }

      auto evict_stream_cache = [&](const CastStreamFeedback& block) {
        if (block.sender_ssrc == 0) return;
        auto lit = last_sent_frame_id_.find(block.sender_ssrc);
        if (lit == last_sent_frame_id_.end()) return;
        const uint32_t last_sent = lit->second;
        last_checkpoint_frame_id_[block.sender_ssrc] = block.checkpoint_frame_id;

        auto sit = packet_cache_.find(block.sender_ssrc);
        auto rit = last_retransmit_time_.find(block.sender_ssrc);

        const uint32_t erase_to = SafeCacheEraseLimit(block.checkpoint_frame_id, last_sent);
        if (erase_to > 0) {
          if (sit != packet_cache_.end()) {
            for (auto it = sit->second.begin(); it != sit->second.end();) {
              if (static_cast<int32_t>(it->first - erase_to) <= 0) {
                it = sit->second.erase(it);
              } else {
                ++it;
              }
            }
          }
          if (rit != last_retransmit_time_.end()) {
            for (auto it = rit->second.begin(); it != rit->second.end();) {
              if (static_cast<int32_t>(it->first - erase_to) <= 0) {
                it = rit->second.erase(it);
              } else {
                ++it;
              }
            }
          }
        }

        // Selectively evict any frames explicitly ACKed via 'CST2' bitvectors,
        // provided the base checkpoint itself is not bogus (>32 ahead).
        if (!block.acked_frame_ids.empty() &&
            static_cast<int32_t>(block.checkpoint_frame_id - last_sent) <= 32) {
          for (uint32_t acked_fid : block.acked_frame_ids) {
            if (static_cast<int32_t>(acked_fid - last_sent) > 0) {
              continue;
            }
            if (sit != packet_cache_.end()) {
              sit->second.erase(acked_fid);
            }
            if (rit != last_retransmit_time_.end()) {
              rit->second.erase(acked_fid);
            }
          }
        }
      };

      if (!feedback.cast_blocks.empty() || feedback.sender_ssrc != 0) {
        std::lock_guard<std::mutex> clock(cache_mutex_);
        if (!feedback.cast_blocks.empty()) {
          for (const auto& block : feedback.cast_blocks) {
            evict_stream_cache(block);
          }
        } else {
          CastStreamFeedback fallback_block;
          fallback_block.sender_ssrc = feedback.sender_ssrc;
          fallback_block.checkpoint_frame_id = feedback.checkpoint_frame_id;
          fallback_block.current_playout_delay_ms = feedback.current_playout_delay_ms;
          fallback_block.has_playout_delay = feedback.has_playout_delay;
          evict_stream_cache(fallback_block);
        }
      }

      // Handle retransmission requests (NACKs)
      for (const auto& nack : feedback.nacks) {
        RetransmitPacket(nack.ssrc, nack.frame_id, nack.packet_id);
      }
      // A burst this large means the receiver is missing dependencies, not
      // just a stray packet. Relying on PLI is not enough: some receivers
      // keep NACKing silently and never ask for an IDR. Count only the video
      // stream: audio NACKs (10 ms Opus frames, 2 packets each) repair nothing
      // by forcing an IDR and would add a video spike to an already lossy
      // link.
      size_t video_nacks = 0;
      {
        std::lock_guard<std::mutex> clock(cache_mutex_);
        if (video_ssrc_ != 0) {
          video_nacks = static_cast<size_t>(std::count_if(
              feedback.nacks.begin(), feedback.nacks.end(), [this](const PacketNack& nack) {
                return nack.ssrc == video_ssrc_;
              }));
        }
      }
      if (video_nacks >= 16) {
        RequestKeyframe("receiver NACK burst");
      }

      FeedbackCallback fb_cb;
      {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        fb_cb = feedback_callback_;
      }

      // Picture Loss Indicator: request new keyframe. This has to go through
      // the limiter too — a receiver that PLIs on every decode failure under
      // congestion used to get one IDR per PLI, and an IDR is many times a
      // P-frame, which is the loss -> IDR spike -> more loss loop the limiter
      // exists to prevent. The window is short so recovery latency stays low.
      if (feedback.picture_loss_indicator) {
        RequestKeyframe("receiver PLI", kPliKeyframeSuppressMs);
      }

      if (fb_cb) {
        fb_cb(feedback);
      }
    }
  }
}

size_t CastTransport::GetCachedFrameCount(uint32_t ssrc) const {
  std::lock_guard<std::mutex> lock(cache_mutex_);
  auto it = packet_cache_.find(ssrc);
  return (it != packet_cache_.end()) ? it->second.size() : 0;
}

StreamStats CastTransport::GetStats() const {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  StreamStats s;
  s.packets_sent = total_packets_sent_;
  s.frames_sent = total_frames_sent_;
  s.nacks_received = total_nacks_received_;
  s.pli_received = total_pli_received_;
  s.packet_loss_fraction = last_loss_fraction_;
  s.round_trip_time_ms = last_rtt_ms_;

  const auto now = std::chrono::steady_clock::now();
  const double sample_seconds = std::chrono::duration<double>(now - fps_sample_time_).count();
  if (sample_seconds >= 0.25) {
    const uint32_t delta_frames = total_frames_sent_ - fps_sample_frames_;
    current_video_fps_ = static_cast<double>(delta_frames) / sample_seconds;
    fps_sample_frames_ = total_frames_sent_;
    fps_sample_time_ = now;
  }
  s.current_fps = current_video_fps_;
  return s;
}

}  // namespace castcore
