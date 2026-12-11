#include "castcore/logger.h"
#include "castcore/net_platform.h"
#include "castcore/types.h"
#include "cast_channel.pb.h"
#include <nlohmann/json.hpp>

#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <random>
#include <cstring>
#include <chrono>
#include <csignal>
#include <string>
#include <algorithm>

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

using namespace castcore;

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

  bool Start() {
    if (!EnsureSocketInit()) {
      LOG_ERROR << "Failed to initialize the socket subsystem";
      return false;
    }
    running_ = true;
    is_ready_ = false;
    udp_ready_ = false;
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

 private:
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
                LOG_INFO << "[FakeReceiver] OFFER received! Replying with ANSWER on UDP port "
                         << uport;
                nlohmann::json ans;
                ans["type"] = "ANSWER";
                ans["seqNum"] = seq;
                ans["result"] = "ok";
                ans["answer"]["castMode"] = "mirroring";
                ans["answer"]["udpPort"] = uport;
                ans["answer"]["sendIndexes"] = nlohmann::json::array({0, 1});
                ans["answer"]["ssrcs"] = nlohmann::json::array({10001, 10002});
                ans["answer"]["constraints"]["video"]["maxDimensions"] = {
                    {"width", 1920}, {"height", 1080}, {"frameRate", "60/1"}};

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

  // RTCP Sender Report (PT 200, RFC 3550 layout) riding the media 5-tuple.
  // The sender stamps the NTP field with the send instant and advances the RTP
  // field to match (cast_transport.cc MaybeSendSenderReport). A real receiver
  // takes (arrival - SR NTP) as its clock offset for that stream, so both
  // offsets should sit near 0 here and the delta near 0. A delta of tens of ms
  // means one stream's capture-to-send latency is leaking into its playout.
  // Arrival is sampled on system_clock because the SR's NTP field is Unix-epoch
  // wall time; the audio-minus-video delta cancels this host's residual clock
  // offset, the same way the RTP epoch probe below cancels the boot epoch.
  void HandleSenderReport(const uint8_t* buf) {
    const auto be32 = [](const uint8_t* p) {
      return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
             (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    };
    const uint32_t ssrc = be32(buf + 4);
    const uint32_t ntp_sec = be32(buf + 8);
    const uint32_t ntp_frac = be32(buf + 12);
    (void)be32(buf + 16);  // RTP timestamp: not needed by the offset metric.

    const double sr_ntp_us = (static_cast<double>(ntp_sec) - 2208988800.0) * 1e6 +
                             static_cast<double>(ntp_frac) * 1e6 / 4294967296.0;
    const auto arrival = std::chrono::system_clock::now();
    const double arrival_us = std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(
                                  arrival.time_since_epoch())
                                  .count();

    SrProbe* probe = (ssrc == 1) ? &sr_audio_probe_ : (ssrc == 2) ? &sr_video_probe_ : nullptr;
    if (probe) {
      probe->offset_sum_us += sr_ntp_us - arrival_us;
      probe->count++;
    }

    const auto now = std::chrono::steady_clock::now();
    if (last_sr_log_.time_since_epoch().count() == 0) {
      last_sr_log_ = now;
    } else if (now - last_sr_log_ >= std::chrono::seconds(5)) {
      if (sr_audio_probe_.count > 0 && sr_video_probe_.count > 0) {
        const double audio_ms = sr_audio_probe_.offset_sum_us / sr_audio_probe_.count / 1000.0;
        const double video_ms = sr_video_probe_.offset_sum_us / sr_video_probe_.count / 1000.0;
        std::string regressions =
            ", audio ts regressions: " + std::to_string(audio_ts_regressions_);
        if (audio_ts_regressions_ > 0) {
          regressions += " (largest " +
                         std::to_string(largest_audio_ts_regression_samples_ * 1000.0 / 48000.0) +
                         " ms)";
        }
        LOG_INFO << "SR NTP offset: audio " << audio_ms << " ms over " << sr_audio_probe_.count
                 << " SRs, video " << video_ms << " ms over " << sr_video_probe_.count
                 << " SRs, delta " << (audio_ms - video_ms) << " ms" << regressions;
      }
      sr_audio_probe_ = SrProbe{};
      sr_video_probe_ = SrProbe{};
      last_sr_log_ = now;
    }
  }

  void UdpMediaLoop() {
    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) {
      running_ = false;
      return;
    }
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
        // Audio rides payload type 127, video 96 (mirroring_negotiator.cc).
        const uint8_t payload_type = (r >= 2) ? static_cast<uint8_t>(buf[1] & 0x7F) : 0;
        if (is_rtp) {
          video_packets_received_++;
        }
        // CastTransport expects video RTP on payload type 96, audio on 127.
        // Drop simulation above only triggered NACKs on video (is_rtp).
        // RTCP Sender Reports (PT 200, >= 28 bytes) share the media 5-tuple but
        // never match the RTP test above, so they are handled in their own
        // branch: RTP counters and the loss simulation stay untouched.
        if (r >= 28 && buf[1] == 200) {
          HandleSenderReport(buf);
        }
        if (r >= 12 && (payload_type == 96 || payload_type == 127)) {
          const uint32_t ssrc = (static_cast<uint32_t>(buf[8]) << 24) |
                                (static_cast<uint32_t>(buf[9]) << 16) |
                                (static_cast<uint32_t>(buf[10]) << 8) | buf[11];
          const uint32_t rtp_ts = (static_cast<uint32_t>(buf[4]) << 24) |
                                  (static_cast<uint32_t>(buf[5]) << 16) |
                                  (static_cast<uint32_t>(buf[6]) << 8) | buf[7];
          const bool is_audio = (payload_type == 127);

          // Audio timeline regression check (reported in the SR NTP line).
          if (payload_type == 127 || ssrc == 1) {
            if (audio_ts_valid_) {
              const int32_t step = static_cast<int32_t>(rtp_ts - prev_audio_rtp_ts_);
              if (step < 0) {
                // Genuine backwards step: a drop of more than 2^31 wraps and
                // therefore shows up as a positive step here.
                audio_ts_regressions_++;
                largest_audio_ts_regression_samples_ =
                    std::max(largest_audio_ts_regression_samples_, prev_audio_rtp_ts_ - rtp_ts);
              }
            }
            prev_audio_rtp_ts_ = rtp_ts;
            audio_ts_valid_ = true;
          }

          if (is_audio || ssrc == 2) {
            const double rate = is_audio ? 48000.0 : 90000.0;
            const auto now = std::chrono::steady_clock::now();
            const double arrival_us =
                std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(
                    now.time_since_epoch())
                    .count();
            StreamProbe& probe = is_audio ? audio_probe_ : video_probe_;
            probe.offset_sum_us += arrival_us - (static_cast<double>(rtp_ts) * 1e6 / rate);
            probe.packets++;
            if (last_probe_log_.time_since_epoch().count() == 0) {
              last_probe_log_ = now;
            } else if (now - last_probe_log_ >= std::chrono::seconds(5)) {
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
              last_probe_log_ = now;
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
  }

  std::atomic<uint16_t> tls_port_{8009};
  std::atomic<uint16_t> udp_port_{33533};
  std::string bound_ip_ = "127.0.0.1";
  std::atomic<bool> running_{false};
  std::atomic<bool> is_ready_{false};
  std::atomic<bool> udp_ready_{false};
  // fd of the client the TLS thread is serving, so Stop() can shutdown() it out
  // of a blocking SSL_accept/SSL_read.
  std::atomic<int> current_client_fd_{-1};
  std::atomic<uint32_t> packets_received_{0};
  std::atomic<uint32_t> video_packets_received_{0};
  std::atomic<uint32_t> packets_dropped_{0};
  std::atomic<uint32_t> non_loopback_packets_{0};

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
  uint32_t audio_ts_regressions_ = 0;
  uint32_t largest_audio_ts_regression_samples_ = 0;

  std::mutex sender_mutex_;
  struct sockaddr_in sender_addr_{};
  std::atomic<bool> has_sender_{false};

  std::atomic<int> server_fd_{-1};
  std::atomic<int> udp_fd_{-1};
  std::thread tls_thread_;
  std::thread udp_thread_;
};

int main(int argc, char** argv) {
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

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
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  LOG_INFO << "Shutting down Fake Receiver on signal...";
  receiver.Stop();

  return 0;
}
