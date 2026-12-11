#ifndef CASTCORE_CAST_CHANNEL_H_
#define CASTCORE_CAST_CHANNEL_H_

#include "castcore/types.h"
#include "cast_channel.pb.h"
#include <string>
#include <functional>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <vector>
#include <openssl/ssl.h>
#include <openssl/err.h>

namespace castcore {

// Returns `json` with the values of "aesKey" and "aesIvMask" replaced, for
// any log line that echoes a Cast payload.
std::string RedactSecrets(const std::string& json);

class CastChannel {
 public:
  using MessageCallback =
      std::function<void(const std::string& ns, const std::string& payload,
                         const std::string& src_id, const std::string& dest_id)>;
  using StatusCallback = std::function<void(bool is_connected, const std::string& error_msg)>;

  CastChannel();
  ~CastChannel();

  bool Connect(const std::string& ip_address, uint16_t port = 8009, int timeout_ms = 5000);
  void Disconnect();
  bool IsConnected() const;

  // Runs the Cast device-authentication challenge/response handshake on the
  // open TLS channel and verifies the receiver's certificate chain against
  // the Cast/Eureka root CAs. Returns false on timeout or verification
  // failure when SetVerifyDeviceCert(true) is in effect; when verification is
  // disabled the exchange is skipped and true is returned.
  bool AuthenticateDevice(int timeout_ms = 5000);

  // DER encoding of the certificate the receiver presented during the TLS
  // handshake (empty when not connected or unavailable).
  std::vector<uint8_t> GetPeerCertificateDer() const;

  bool SendCastMessage(const std::string& namespace_, const std::string& payload_utf8,
                       const std::string& destination_id = kPlatformReceiverId,
                       const std::string& source_id = kPlatformSenderId);

  bool ConnectVirtual(const std::string& destination_id,
                      const std::string& source_id = kPlatformSenderId);

  // Each returns the requestId of the message it actually put on the wire, or
  // -1 when the send failed (channel closed, write error). Request ids start
  // at 1, so -1 is unambiguous: the caller must fail now instead of waiting
  // for a reply that can never arrive.
  int LaunchApp(const std::string& app_id);
  int StopApp(const std::string& session_id);
  int RequestReceiverStatus();

  void SetMessageCallback(MessageCallback callback);
  void SetStatusCallback(StatusCallback callback);
  void SetAppTransportId(const std::string& transport_id);

  bool HeartbeatTimedOut() const;

  void SetVerifyDeviceCert(bool verify) { verify_device_cert_ = verify; }

 private:
  void NoteIncomingPong();
  void NotifyDisconnected(const std::string& reason);
  void ReceiveLoop();
  void HeartbeatLoop();
  bool SendRawPacket(const uint8_t* data, size_t length);
  bool SendCastMessageBinary(const std::string& namespace_, const std::string& payload_binary,
                             const std::string& destination_id, const std::string& source_id);
  void HandleDeviceAuthResponse(const std::string& payload_binary);

  std::string ip_address_;
  std::string app_transport_id_;
  std::atomic<bool> is_connected_{false};
  std::atomic<bool> should_stop_{false};
  // Bumped by every Connect() before it starts its threads. The receive and
  // heartbeat loops capture it on entry and stop when it changes, so a loop
  // that ReleaseConnection() had to detach (teardown arriving on its own
  // callback) can never read or write the SSL* of a later connection.
  std::atomic<uint32_t> generation_{0};
  bool verify_device_cert_ = true;

  // Atomic so Disconnect() can shut the socket down from another thread to abort
  // a Connect() that is blocked in connect() or SSL_connect().
  std::atomic<int> socket_fd_{-1};
  SSL_CTX* ssl_ctx_ = nullptr;
  SSL* ssl_ = nullptr;

  // Held by Connect() for as long as it owns socket_fd_, ssl_ctx_ and ssl_ while
  // they are half built, so Disconnect() never frees them underneath it.
  std::mutex connect_mutex_;
  void AbortSocket();
  void ReleaseConnection();

  std::atomic<int> next_request_id_{1};
  mutable std::mutex send_mutex_;
  std::mutex callback_mutex_;

  MessageCallback message_callback_;
  StatusCallback status_callback_;

  std::thread receive_thread_;
  std::thread heartbeat_thread_;
  std::atomic<int64_t> last_pong_ms_{0};
  std::atomic<bool> disconnect_notified_{false};

  std::mutex auth_mutex_;
  std::condition_variable auth_cv_;
  bool auth_done_ = false;
  bool auth_verified_ = false;
  std::string auth_error_;
  std::vector<uint8_t> auth_nonce_;
};

}  // namespace castcore

#endif  // CASTCORE_CAST_CHANNEL_H_
