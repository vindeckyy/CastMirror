#include "castcore/device_discovery.h"
#include "castcore/logger.h"
#include "castcore/config.h"
#include "castcore/net_platform.h"

#include <nlohmann/json.hpp>
#include <cstring>
#include <chrono>
#include <algorithm>
#include <vector>
#include <set>
#include <thread>
#include <future>
#include <sstream>
#include <random>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
typedef int socklen_t;
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#endif

namespace castcore {

namespace {

constexpr const char* kMdnsMulticastGroup = "224.0.0.251";
constexpr uint16_t kMdnsPort = 5353;

// Jitter for the subnet-probe retry backoff.
//
// This used to be `rand()`, which is a process-global: concurrent discovery
// calls contend on the same state, it is not reproducible under
// ThreadSanitizer, and seeding it deterministically would silently change the
// production backoff. A per-thread engine keeps the same 10-34 ms spread while
// removing the shared state. Discovery runs on a dedicated thread, so the
// seeding cost is paid once.
int RetryJitterMs(int base_ms, int spread_ms) {
  static thread_local std::mt19937 engine(std::random_device{}());
  std::uniform_int_distribution<int> dist(0, spread_ms > 0 ? spread_ms - 1 : 0);
  return base_ms + dist(engine);
}

// Helper: Attempt non-blocking TCP connect with timeout in milliseconds
bool CheckTcpPort(const std::string& ip, uint16_t port, int timeout_ms) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;

#if defined(_WIN32)
  u_long mode = 1;
  ioctlsocket(fd, FIONBIO, &mode);
#else
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif

  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) <= 0) {
    CloseSocket(fd);
    return false;
  }

  int res = connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
  if (res == 0) {
    CloseSocket(fd);
    return true;
  }

#if defined(_WIN32)
  fd_set setW, setE;
  FD_ZERO(&setW);
  FD_ZERO(&setE);
  FD_SET(fd, &setW);
  FD_SET(fd, &setE);
  struct timeval tv;
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  int sel = select(0, nullptr, &setW, &setE, &tv);
  bool connected = (sel > 0 && FD_ISSET(fd, &setW) && !FD_ISSET(fd, &setE));
#else
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLOUT;
  int poll_res = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : 350);
  bool connected = false;
  if (poll_res > 0 && (pfd.revents & POLLOUT) && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
    int error = 0;
    socklen_t len = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0) {
      connected = true;
    }
  }
#endif

  CloseSocket(fd);
  return connected;
}
// Helper: Query Chromecast Eureka Info (HTTP 8008)
bool FetchEurekaInfo(const std::string& ip, std::string* out_name, std::string* out_model,
                     std::string* out_id) {
  // Phase 2: 400ms timeout + 2 retries with jitter, strict JSON parse
  constexpr int kMaxAttempts = 3;  // initial + 2 retries
  constexpr int kTimeoutUs = 400000;  // 400ms
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      if (attempt + 1 < kMaxAttempts) {
        int jitter_ms = RetryJitterMs(attempt * 17, 30);
        std::this_thread::sleep_for(std::chrono::milliseconds(jitter_ms));
        continue;
      }
      return false;
    }

#if defined(_WIN32)
    // Windows SO_RCVTIMEO/SO_SNDTIMEO take a DWORD in milliseconds, not a
    // struct timeval — passing a timeval is read as timeout=0 (infinite) and
    // can hang the probe forever.
    DWORD sock_timeout_ms = static_cast<DWORD>(kTimeoutUs / 1000);
    setsockopt(fd,
               SOL_SOCKET,
               SO_RCVTIMEO,
               reinterpret_cast<const char*>(&sock_timeout_ms),
               sizeof(sock_timeout_ms));
    setsockopt(fd,
               SOL_SOCKET,
               SO_SNDTIMEO,
               reinterpret_cast<const char*>(&sock_timeout_ms),
               sizeof(sock_timeout_ms));
#else
    struct timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = kTimeoutUs;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#endif

#if defined(_WIN32)
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8008);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) <= 0) {
      CloseSocket(fd);
      return false;
    }

    int conn_res = connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool connected = false;
    if (conn_res == 0) {
      connected = true;
    } else {
#if defined(_WIN32)
      fd_set setW, setE;
      FD_ZERO(&setW);
      FD_ZERO(&setE);
      FD_SET(fd, &setW);
      FD_SET(fd, &setE);
      struct timeval ctv{};
      ctv.tv_sec = 0;
      ctv.tv_usec = kTimeoutUs;
      int sel = select(0, nullptr, &setW, &setE, &ctv);
      if (sel > 0 && FD_ISSET(fd, &setW) && !FD_ISSET(fd, &setE)) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) == 0 &&
            err == 0) {
          connected = true;
        }
      }
#else
      // Non-blocking connect: poll for writability with timeout
      struct pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      int pr = poll(&pfd, 1, kTimeoutUs / 1000);
      if (pr > 0 && (pfd.revents & POLLOUT)) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
          connected = true;
        }
      } else if (pr > 0) {
        // Check error
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err == 0) connected = true;
      }
#endif
    }

    if (!connected) {
      CloseSocket(fd);
      if (attempt + 1 < kMaxAttempts) {
        int jitter_ms = RetryJitterMs(20 + attempt * 15, 40);
        std::this_thread::sleep_for(std::chrono::milliseconds(jitter_ms));
        continue;
      }
      return false;
    }

#if defined(_WIN32)
    mode = 0;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    // Restore blocking for send/recv timeout handling. connect() can complete
    // synchronously (loopback, same-host receiver), and SO_RCVTIMEO is
    // ignored on a non-blocking socket, so recv() would fail with EAGAIN.
    if (flags >= 0) fcntl(fd, F_SETFL, flags);
#endif

    std::string req =
        "GET /setup/eureka_info?params=name,device_info HTTP/1.1\r\n"
        "Host: " +
        ip +
        ":8008\r\n"
        "User-Agent: CastMirror\r\n"
        "Connection: close\r\n\r\n";

    size_t total_sent = 0;
    bool send_failed = false;
    while (total_sent < req.size()) {
      ssize_t s = send(fd, req.data() + total_sent, req.size() - total_sent, 0);
      if (s > 0) {
        total_sent += static_cast<size_t>(s);
      } else {
#if !defined(_WIN32)
        if (errno == EINTR) continue;
#else
        if (WSAGetLastError() == WSAEINTR) continue;
#endif
        send_failed = true;
        break;
      }
    }
    if (send_failed) {
      CloseSocket(fd);
      if (attempt + 1 < kMaxAttempts) {
        std::this_thread::sleep_for(std::chrono::milliseconds(RetryJitterMs(20, 30)));
        continue;
      }
      return false;
    }

    constexpr size_t kMaxEurekaRespBytes = 65536;
    char buf[4096];
    std::string resp;
    bool recv_ok = false;
    while (resp.size() < kMaxEurekaRespBytes) {
      int r = recv(fd, buf, sizeof(buf) - 1, 0);
      if (r > 0) {
        size_t take = std::min(static_cast<size_t>(r), kMaxEurekaRespBytes - resp.size());
        resp.append(buf, take);
        recv_ok = true;
      } else if (r == 0) {
        break;
      } else {
#if defined(_WIN32)
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT) break;
        if (err == WSAEINTR) continue;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
#endif
        break;
      }
    }
    CloseSocket(fd);

    if (!recv_ok) {
      if (attempt + 1 < kMaxAttempts) {
        std::this_thread::sleep_for(std::chrono::milliseconds(RetryJitterMs(15, 35)));
        continue;
      }
      return false;
    }

    size_t body_pos = resp.find("\r\n\r\n");
    if (body_pos == std::string::npos) {
      if (attempt + 1 < kMaxAttempts) {
        std::this_thread::sleep_for(std::chrono::milliseconds(RetryJitterMs(10, 20)));
        continue;
      }
      return false;
    }

    std::string json_str = resp.substr(body_pos + 4);
    try {
      auto j = nlohmann::json::parse(json_str);
      if (out_name) *out_name = j.value("name", "");
      if (out_model) {
        if (j.contains("device_info") && j["device_info"].is_object()) {
          *out_model = j["device_info"].value("model_name", "Chromecast");
        } else {
          *out_model = "Chromecast";
        }
      }
      if (out_id) {
        if (j.contains("device_info") && j["device_info"].is_object()) {
          *out_id = j["device_info"].value("cloud_device_id", ip);
        } else {
          *out_id = ip;
        }
      }
      return true;
    } catch (const nlohmann::json::exception&) {
      if (attempt + 1 < kMaxAttempts) {
        std::this_thread::sleep_for(std::chrono::milliseconds(RetryJitterMs(10, 25)));
        continue;
      }
      return false;
    } catch (...) {
      if (attempt + 1 < kMaxAttempts) {
        std::this_thread::sleep_for(std::chrono::milliseconds(RetryJitterMs(10, 25)));
        continue;
      }
      return false;
    }
  }
  return false;
}

// I compare only the fields the UI shows. last_seen always moves when a
// device re-announces, so it must not count as a change or I would fire the
// callback on every packet again.
bool SameVisibleDevice(const CastDevice& a, const CastDevice& b) {
  return a.id == b.id && a.name == b.name && a.model_name == b.model_name &&
         a.ip_address == b.ip_address && a.port == b.port && a.status == b.status &&
         a.capabilities == b.capabilities;
}

bool SameVisibleList(const std::vector<CastDevice>& a, const std::vector<CastDevice>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (!SameVisibleDevice(a[i], b[i])) return false;
  }
  return true;
}

// I sort by numeric IP so 192.168.1.9 stays before 192.168.1.10. A plain
// string sort would put .10 first and shuffle the list for no reason.
bool ParseIpOctets(const std::string& ip, int octets[4]) {
  size_t start = 0;
  for (int i = 0; i < 4; ++i) {
    size_t dot = ip.find('.', start);
    if (i < 3 && dot == std::string::npos) return false;
    if (i == 3 && dot != std::string::npos) return false;
    const std::string part = ip.substr(start, i < 3 ? dot - start : std::string::npos);
    if (part.empty() || part.size() > 3) return false;
    int value = 0;
    for (char c : part) {
      if (c < '0' || c > '9') return false;
      value = value * 10 + (c - '0');
    }
    if (value > 255) return false;
    octets[i] = value;
    start = dot + 1;
  }
  return true;
}

bool DeviceOrderLess(const CastDevice& a, const CastDevice& b) {
  int a_octets[4] = {0, 0, 0, 0};
  int b_octets[4] = {0, 0, 0, 0};
  const bool a_ip = ParseIpOctets(a.ip_address, a_octets);
  const bool b_ip = ParseIpOctets(b.ip_address, b_octets);
  if (a_ip && b_ip) {
    for (int i = 0; i < 4; ++i) {
      if (a_octets[i] != b_octets[i]) return a_octets[i] < b_octets[i];
    }
  } else if (a_ip != b_ip) {
    return a_ip;
  } else if (a.ip_address != b.ip_address) {
    return a.ip_address < b.ip_address;
  }
  if (a.name != b.name) return a.name < b.name;
  return a.id < b.id;
}

bool IsHexDigit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

}  // namespace

bool DeviceDiscovery::IsIpAddress(const std::string& value) {
  int octets[4] = {0, 0, 0, 0};
  return ParseIpOctets(value, octets);
}

bool DeviceDiscovery::IsUuidStyleId(const std::string& value) {
  if (value.empty() || IsIpAddress(value)) return false;
  int hex_digits = 0;
  for (char c : value) {
    if (c == '-') continue;
    if (!IsHexDigit(c)) return false;
    ++hex_digits;
  }
  return hex_digits >= 8;
}

bool DeviceDiscovery::ShouldSettleDiscovery(int unchanged_rounds, std::size_t device_count) {
  return device_count > 0 && unchanged_rounds >= kSettleUnchangedRounds;
}

DeviceDiscovery::DeviceDiscovery() = default;

DeviceDiscovery::~DeviceDiscovery() {
  Stop();
}

bool DeviceDiscovery::Start() {
  // A call from the discovery thread itself (a devices callback) must never
  // wait on lifecycle_mutex_: another thread can hold it while joining this
  // very thread, and the join would then never complete.
  if (discovery_thread_id_.load() == std::this_thread::get_id()) {
    LOG_WARN << "Cannot restart discovery from the discovery thread";
    return running_.load();
  }

  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  if (running_.load()) return true;

  // Winsock must be up before the discovery thread calls socket(); on POSIX
  // this is a no-op. Without it every socket() call fails with
  // WSANOTINITIALISED and discovery silently finds nothing.
  if (!EnsureSocketInit()) {
    LOG_ERROR << "Socket subsystem initialization failed; discovery cannot run";
    return false;
  }

  // A Stop() that ran on the discovery thread could not join itself, so the
  // handle can still be joinable here. Reap it before assigning a new thread:
  // assigning over a joinable std::thread calls std::terminate.
  if (discovery_thread_.joinable()) {
    discovery_thread_.join();
  }

  LOG_INFO << "Starting Cast device discovery...";
  running_ = true;
  discovery_thread_ = std::thread(&DeviceDiscovery::DiscoveryLoop, this);
  if (ConfigStore::Instance().Get().subnet_scan_enabled && !subnet_scanning_.exchange(true)) {
    std::lock_guard<std::mutex> lock(subnet_mutex_);
    if (subnet_thread_.joinable()) {
      subnet_thread_.join();
    }
    subnet_thread_ = std::thread(&DeviceDiscovery::ProbeLocalSubnets, this);
  }
  return true;
}

void DeviceDiscovery::Stop() {
  // Called on the discovery thread itself (a devices callback): joining self
  // would deadlock, and taking lifecycle_mutex_ could block behind another
  // thread joining this one. Publish the stop and return; the next Stop()
  // from another thread reaps the thread handles.
  if (discovery_thread_id_.load() == std::this_thread::get_id()) {
    running_ = false;
    return;
  }

  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  if (running_.exchange(false)) {
    LOG_INFO << "Stopping Cast device discovery...";
  }

  // Reap even when running_ was already false: a Stop() that ran on the
  // discovery thread left the handle joinable. That thread exits at its next
  // running_ check, so joining it here always completes.
  if (discovery_thread_.joinable()) {
    discovery_thread_.join();
  }
  std::lock_guard<std::mutex> lock(subnet_mutex_);
  if (subnet_thread_.joinable() && std::this_thread::get_id() != subnet_thread_.get_id()) {
    subnet_thread_.join();
  }
}

bool DeviceDiscovery::IsRunning() const {
  return running_.load();
}

void DeviceDiscovery::TriggerScan() {
  force_mdns_query_ = true;
  if (!running_.load() || !ConfigStore::Instance().Get().subnet_scan_enabled) {
    return;
  }
  if (subnet_scanning_.exchange(true)) {
    return;
  }
  std::lock_guard<std::mutex> lock(subnet_mutex_);
  if (!running_.load()) {
    subnet_scanning_ = false;
    return;
  }
  if (subnet_thread_.joinable() && std::this_thread::get_id() != subnet_thread_.get_id()) {
    subnet_thread_.join();
  }
  subnet_thread_ = std::thread(&DeviceDiscovery::ProbeLocalSubnets, this);
}

std::vector<CastDevice> DeviceDiscovery::GetDevices() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return devices_;
}

std::optional<CastDevice> DeviceDiscovery::FindDeviceById(const std::string& id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& dev : devices_) {
    if (dev.id == id) return dev;
  }
  return std::nullopt;
}

std::optional<CastDevice> DeviceDiscovery::FindDeviceByIp(const std::string& ip) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& dev : devices_) {
    if (dev.ip_address == ip) return dev;
  }
  return std::nullopt;
}

void DeviceDiscovery::SetCallback(DevicesCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  callback_ = std::move(callback);
}

void DeviceDiscovery::AddOrUpdateDevice(const CastDevice& device, bool from_mdns) {
  // How long a row keeps its address while the same id also answers from
  // another one. Well under the ten-minute mDNS expiry, so a device that really
  // moved takes over long before the row could be dropped.
  constexpr auto kAddressChangeGrace = std::chrono::minutes(2);
  CastDevice normalized = device;
  const bool custom_endpoint =
      normalized.model_name == "Custom Chromecast" || normalized.ip_address.rfind("127.", 0) == 0;
  if (!custom_endpoint && normalized.port != 8009 && normalized.port != 8008) {
    LOG_WARN << "Ignoring non-Cast SRV port " << normalized.port << " for " << normalized.ip_address
             << "; using Cast control port 8009";
    normalized.port = 8009;
  }

  DevicesCallback cb;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::vector<CastDevice> before = devices_;
    // Endpoint identity is the id, or (address, port) when the id is unknown.
    // Address alone is not identity: two endpoints can share a host (a manual
    // entry next to a discovered one, or two loopback endpoints), and matching
    // the address alone merged the second into the first row. The id-adoption
    // below then kept the old non-IP id and discarded the incoming one, so
    // FindDeviceById could never resolve it again and a cast to it failed with
    // "Target device not found". Real Cast devices already have their port
    // normalized to 8009/8008 above, so mDNS dedupe is unchanged.
    auto it = std::find_if(devices_.begin(), devices_.end(), [&](const CastDevice& d) {
      return (!normalized.id.empty() && d.id == normalized.id) ||
             (normalized.id.empty() && d.ip_address == normalized.ip_address &&
              d.port == normalized.port) ||
             (d.ip_address == normalized.ip_address && d.port == normalized.port);
    });

    std::string stored_id;
    // A row that is already being tracked keeps its tracking across an id
    // rename: the erase below returns 0 for an id I was not tracking, so this
    // only carries tracking from one id of mine to the next.
    bool was_tracked = false;
    if (it != devices_.end()) {
      // I keep the id I already have unless I have a good reason to change
      // it. The same TV announces under different ids: the mDNS TXT id, its
      // IP, and the subnet probe cloud id. Swapping between them made the
      // UI drop one row and add another, so the IP is my dedup key and the
      // id only moves up: an IP gives way to a real id, and a TXT id gives
      // way to another TXT id. Anything else keeps what I have.
      std::string new_id = it->id;
      if (it->id.empty()) {
        new_id = normalized.id;
      } else if (IsIpAddress(it->id) && !normalized.id.empty() && !IsIpAddress(normalized.id)) {
        new_id = normalized.id;
      } else if (!IsIpAddress(it->id) && !normalized.id.empty() && normalized.id != it->id &&
                 from_mdns && IsUuidStyleId(normalized.id) && IsUuidStyleId(it->id)) {
        new_id = normalized.id;
      }
      // A superseded mDNS id must not stay tracked: the expiry sweep only
      // looks at each row's current id, so every replaced id would leak. The
      // tracking moves to the new id below even when this update did not come
      // from mDNS, or the row would outlive the TV as an untracked entry.
      if (new_id != it->id) {
        was_tracked = mdns_ids_.erase(it->id) > 0;
      }
      it->id = new_id;
      it->name = normalized.name.empty() ? it->name : normalized.name;
      it->model_name = normalized.model_name.empty() ? it->model_name : normalized.model_name;
      // A receiver that answers from two addresses (dual-homed, or a reflector
      // forwarding it) must not make the row flip on every announcement: each
      // flip changes the address a connection goes to and the UI row with it. I
      // keep the address I have while the row is still fresh, and I do not
      // refresh last_seen for a different one, so a real move is adopted once
      // the stored address has been quiet for kAddressChangeGrace.
      const auto now = std::chrono::steady_clock::now();
      const bool address_moved = normalized.ip_address != it->ip_address;
      if (!address_moved || now - it->last_seen > kAddressChangeGrace) {
        it->ip_address = normalized.ip_address;
        it->last_seen = now;
      }
      it->port = normalized.port;
      it->status = normalized.status;
      it->capabilities = normalized.capabilities;
      stored_id = it->id;
    } else {
      devices_.push_back(normalized);
      devices_.back().last_seen = std::chrono::steady_clock::now();
      stored_id = devices_.back().id;
      LOG_INFO << "Discovered Cast Device: " << normalized.name << " (" << normalized.model_name
               << ") at " << normalized.ip_address << ":" << normalized.port;
    }
    if ((from_mdns || was_tracked) && !stored_id.empty()) {
      mdns_ids_.insert(stored_id);
    }

    // I sort by IP so the list order does not depend on which device
    // happened to answer first. That keeps the UI rows in one place.
    std::sort(devices_.begin(), devices_.end(), DeviceOrderLess);

    // I only tell the UI when something it shows actually changed. An
    // identical re-announcement still refreshes last_seen above, but it
    // must not fire the callback or the list rebuilds every few seconds.
    if (!SameVisibleList(before, devices_)) {
      cb = callback_;
    }
  }

  DeliverDevices(cb);
}

size_t DeviceDiscovery::ExpireStaleDevices(std::chrono::steady_clock::time_point now,
                                           std::chrono::seconds ttl) {
  DevicesCallback cb;
  size_t removed = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = devices_.begin(); it != devices_.end();) {
      const bool from_mdns = mdns_ids_.count(it->id) > 0;
      if (from_mdns && now - it->last_seen > ttl) {
        LOG_INFO << "Device " << it->name << " has not been seen for " << ttl.count()
                 << " s; removing it from the list";
        mdns_ids_.erase(it->id);
        it = devices_.erase(it);
        ++removed;
      } else {
        ++it;
      }
    }
    if (removed > 0) {
      cb = callback_;
    }
  }
  DeliverDevices(cb);
  return removed;
}

void DeviceDiscovery::DeliverDevices(const DevicesCallback& callback) {
  if (!callback) return;
  // The publish decision (something visible changed) was taken under mutex_ by
  // one of possibly several threads. Holding deliver_mutex_ across the call
  // orders those deliveries, and reading the list again under mutex_ here means
  // a publisher that lost the race can only deliver a list that is at least as
  // new as the one already delivered.
  std::lock_guard<std::recursive_mutex> deliver(deliver_mutex_);
  callback(GetDevices());
}

void DeviceDiscovery::RemoveDevice(const std::string& device_id) {
  DevicesCallback cb;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::remove_if(
        devices_.begin(), devices_.end(), [&](const CastDevice& d) { return d.id == device_id; });
    if (it != devices_.end()) {
      devices_.erase(it, devices_.end());
      mdns_ids_.erase(device_id);
      cb = callback_;
    }
  }

  DeliverDevices(cb);
}

void DeviceDiscovery::RemoveMdnsDeviceByAnnouncement(const std::string& id,
                                                     const std::string& ip) {
  DevicesCallback cb;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    // A goodbye without an id can only retire a row this manager tracks over
    // mDNS. Matching any row on the address alone could pick a manual entry
    // that shares the host (two endpoints on one IP), find it untracked, and
    // return without dropping the device that actually said goodbye - which
    // then sat in the list until the ten-minute expiry.
    auto it = std::find_if(devices_.begin(), devices_.end(), [&](const CastDevice& d) {
      return (!id.empty() && d.id == id) ||
             (!ip.empty() && d.ip_address == ip && mdns_ids_.count(d.id) > 0);
    });
    if (it == devices_.end()) return;
    // Erase returns 0 for a row that is not mDNS-tracked: a manual or probed
    // entry that happens to share the address is not mine to drop.
    if (mdns_ids_.erase(it->id) == 0) return;
    LOG_INFO << "Device " << it->name << " sent an mDNS goodbye; removing it from the list";
    devices_.erase(it);
    cb = callback_;
  }

  DeliverDevices(cb);
}

std::map<std::string, std::string> DeviceDiscovery::ParseTxtRecord(
    const std::vector<std::string>& txt_entries) {
  std::map<std::string, std::string> result;
  constexpr size_t kMaxEntrySize = 255;
  constexpr size_t kMaxKeySize = 64;
  constexpr size_t kMaxValSize = 255;
  for (const auto& entry : txt_entries) {
    if (entry.empty()) continue;
    // Oversize guard: TXT entry length byte max 255
    if (entry.size() > kMaxEntrySize) {
      // Oversize entries are truncated/ignored per RFC 6763; keep robustness by skipping
      continue;
    }
    auto eq = entry.find('=');
    if (eq != std::string::npos) {
      std::string key = entry.substr(0, eq);
      std::string val = entry.substr(eq + 1);
      if (key.empty()) continue;
      if (key.size() > kMaxKeySize) continue;
      if (val.size() > kMaxValSize) {
        // Oversize value: truncate to limit or skip; we skip to avoid overflow
        continue;
      }
      // Duplicate handling: keep first occurrence, ignore subsequent duplicates
      if (result.find(key) != result.end()) {
        continue;
      }
      result[key] = val;
    } else {
      // Key without value
      if (entry.size() > kMaxKeySize) continue;
      if (result.find(entry) != result.end()) continue;
      result[entry] = "";
    }
  }
  return result;
}

CastDevice DeviceDiscovery::ParseFromMdnsData(const std::string& name, const std::string& ip,
                                              uint16_t port,
                                              const std::vector<std::string>& txt_entries) {
  auto txt_map = ParseTxtRecord(txt_entries);
  CastDevice device;
  device.ip_address = ip;
  // Standard Cast V2 control channel always connects on port 8009 (or 8008).
  // Auxiliary SRV records (e.g. streaming ports 10001, airplay 7000) must not override control port.
  device.port = (port == 8009 || port == 8008) ? port : 8009;
  device.id = txt_map.count("id") ? txt_map["id"] : ip;
  if (device.id.empty()) device.id = ip;
  const std::string txt_name = txt_map.count("fn") ? txt_map["fn"] : std::string();
  device.name = !txt_name.empty() ? txt_name : (name.empty() ? ("Chromecast-" + ip) : name);
  device.model_name = txt_map.count("md") ? txt_map["md"] : "Chromecast";

  if (txt_map.count("ca")) {
    // Decimal digits only: std::stoul accepts a leading '-' (it wraps to
    // ULONG_MAX without throwing) and stops at the first non-digit, so "ca=-1"
    // stored 0xFFFFFFFF capabilities, which reads as every flag including the
    // multizone one. Accumulated by hand so a 10-digit value cannot overflow.
    const std::string& ca = txt_map["ca"];
    uint64_t value = 0;
    bool decimal = !ca.empty() && ca.size() <= 10;
    for (char c : ca) {
      if (c < '0' || c > '9') {
        decimal = false;
        break;
      }
      value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    device.capabilities = (decimal && value <= 0xFFFFFFFFull)
                              ? static_cast<uint32_t>(value)
                              : static_cast<uint32_t>(kCapVideoOut | kCapAudioOut);
  } else {
    device.capabilities = kCapVideoOut | kCapAudioOut;
  }

  if (txt_map.count("st")) {
    device.status = (txt_map["st"] == "1") ? DeviceStatus::kBusy : DeviceStatus::kReady;
  } else {
    device.status = DeviceStatus::kReady;
  }

  device.last_seen = std::chrono::steady_clock::now();
  return device;
}

void DeviceDiscovery::SendMdnsQuery(int socket_fd) {
  auto build_query =
      [](const std::vector<const char*>& labels, uint16_t qclass, uint8_t* out_buf) -> size_t {
    size_t offset = 0;
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x00;  // ID
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x00;  // Standard query
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x01;  // QDCOUNT = 1
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x00;  // ANCOUNT = 0
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x00;  // NSCOUNT = 0
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x00;  // ARCOUNT = 0

    for (const char* label : labels) {
      size_t len = std::strlen(label);
      out_buf[offset++] = static_cast<uint8_t>(len);
      std::memcpy(&out_buf[offset], label, len);
      offset += len;
    }
    out_buf[offset++] = 0x00;  // Root terminator
    out_buf[offset++] = 0x00;
    out_buf[offset++] = 0x0C;  // QTYPE: PTR (12)
    out_buf[offset++] = static_cast<uint8_t>((qclass >> 8) & 0xFF);
    out_buf[offset++] = static_cast<uint8_t>(qclass & 0xFF);
    return offset;
  };

  struct sockaddr_in dest_addr{};
  dest_addr.sin_family = AF_INET;
  dest_addr.sin_port = htons(kMdnsPort);
  inet_pton(AF_INET, kMdnsMulticastGroup, &dest_addr.sin_addr);

  uint8_t q_buf[512];
  std::vector<std::vector<const char*>> service_targets = {{"_googlecast", "_tcp", "local"},
                                                           {"_googlezone", "_tcp", "local"}};

  // Set Multicast TTL and Loopback
  unsigned char ttl = 255;
  setsockopt(
      socket_fd, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
  unsigned char loop = 1;
  setsockopt(
      socket_fd, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));

  // Transmit on each active non-loopback IPv4 interface. This matters on
  // multi-NIC machines (Ethernet + WiFi + VPN/virtual adapters): the default
  // route can point at a virtual adapter while the Chromecasts live on the
  // physical LAN, so only sending on the default interface loses devices.
  for (const auto& iface : EnumerateIPv4Interfaces()) {
    if (!iface.is_up || iface.is_loopback) continue;

    struct in_addr if_addr{};
    if (inet_pton(AF_INET, iface.address.c_str(), &if_addr) <= 0) continue;
    setsockopt(socket_fd,
               IPPROTO_IP,
               IP_MULTICAST_IF,
               reinterpret_cast<const char*>(&if_addr),
               sizeof(if_addr));

    for (const auto& target : service_targets) {
      size_t len = build_query(target, 0x0001, q_buf);  // QM (Multicast response)
      sendto(socket_fd,
             reinterpret_cast<const char*>(q_buf),
             len,
             0,
             reinterpret_cast<struct sockaddr*>(&dest_addr),
             sizeof(dest_addr));
      size_t qlen = build_query(target, 0x8001, q_buf);  // QU (Unicast response)
      sendto(socket_fd,
             reinterpret_cast<const char*>(q_buf),
             qlen,
             0,
             reinterpret_cast<struct sockaddr*>(&dest_addr),
             sizeof(dest_addr));
    }
  }

  // Default interface send
  struct in_addr any_addr{};
  any_addr.s_addr = htonl(INADDR_ANY);
  setsockopt(socket_fd,
             IPPROTO_IP,
             IP_MULTICAST_IF,
             reinterpret_cast<const char*>(&any_addr),
             sizeof(any_addr));

  for (const auto& target : service_targets) {
    size_t len = build_query(target, 0x0001, q_buf);
    sendto(socket_fd,
           reinterpret_cast<const char*>(q_buf),
           len,
           0,
           reinterpret_cast<struct sockaddr*>(&dest_addr),
           sizeof(dest_addr));
    size_t qlen = build_query(target, 0x8001, q_buf);
    sendto(socket_fd,
           reinterpret_cast<const char*>(q_buf),
           qlen,
           0,
           reinterpret_cast<struct sockaddr*>(&dest_addr),
           sizeof(dest_addr));
  }
}

namespace {

size_t SkipDnsName(const uint8_t* buf, size_t len, size_t offset) {
  size_t jumped = 0;
  while (offset < len) {
    uint8_t l = buf[offset];
    if (l == 0) {
      return offset + 1;
    }
    if ((l & 0xC0) == 0xC0) {
      return (offset + 2 <= len) ? (offset + 2) : len;
    }
    if ((l & 0xC0) != 0) {
      return len;
    }
    if (offset + 1 + l > len) {
      return len;
    }
    offset += 1 + l;
    jumped++;
    if (jumped > 100) break;
  }
  return offset;
}

// First label of a record owner name: the DNS-SD instance name for an SRV
// owner such as "Living Room TV._googlecast._tcp.local". Follows compression
// pointers within the packet and stops at the first label boundary.
bool ReadFirstDnsLabel(const uint8_t* buf, size_t len, size_t offset, std::string* out) {
  for (int hop = 0; hop < 8 && offset < len; ++hop) {
    const uint8_t l = buf[offset];
    if ((l & 0xC0) == 0xC0) {
      if (offset + 1 >= len) return false;
      offset = (static_cast<size_t>(l & 0x3F) << 8) | buf[offset + 1];
      continue;
    }
    if (l == 0 || (l & 0xC0) != 0 || offset + 1 + l > len) return false;
    out->assign(reinterpret_cast<const char*>(&buf[offset + 1]), l);
    return !out->empty();
  }
  return false;
}

}  // namespace

void DeviceDiscovery::ProcessMdnsResponse(const uint8_t* buffer, size_t length,
                                          const std::string& sender_ip) {
  if (!buffer || length < 12) return;
  // Only responses describe devices. Other hosts' queries can carry known-answer
  // records, and our own multicast queries loop back to this socket.
  if ((buffer[2] & 0x80) == 0) return;

  std::vector<std::string> txt_entries;
  bool saw_txt_rr = false;
  // Set when a TXT or SRV record carries TTL 0: the instance is being retired,
  // so the packet is a removal, not an announcement.
  bool goodbye = false;
  uint16_t parsed_port = 8009;
  std::string parsed_name;
  // The device's own address when the response carries an A record; the packet
  // source can be a reflector or a different interface of a multi-homed device.
  std::string parsed_ip;

  // Structured DNS Resource Record parser
  uint16_t qdcount = (buffer[4] << 8) | buffer[5];
  uint16_t ancount = (buffer[6] << 8) | buffer[7];
  uint16_t nscount = (buffer[8] << 8) | buffer[9];
  uint16_t arcount = (buffer[10] << 8) | buffer[11];
  size_t total_records = ancount + nscount + arcount;

  size_t offset = 12;
  for (uint16_t q = 0; q < qdcount && offset < length; ++q) {
    offset = SkipDnsName(buffer, length, offset);
    offset += 4;  // QTYPE (2) + QCLASS (2)
  }

  for (size_t r = 0; r < total_records && offset < length; ++r) {
    const size_t name_offset = offset;
    offset = SkipDnsName(buffer, length, offset);
    if (offset + 10 > length) break;

    uint16_t rtype = (buffer[offset] << 8) | buffer[offset + 1];
    // A TTL of 0 is a DNS-SD goodbye: the responder is retiring the record. It
    // says the device left, so it must not be merged as an announcement. RCLASS
    // is not read: the cache-flush bit does not change how a device is merged.
    const uint32_t ttl = (static_cast<uint32_t>(buffer[offset + 4]) << 24) |
                         (static_cast<uint32_t>(buffer[offset + 5]) << 16) |
                         (static_cast<uint32_t>(buffer[offset + 6]) << 8) |
                         static_cast<uint32_t>(buffer[offset + 7]);
    uint16_t rdlength = (buffer[offset + 8] << 8) | buffer[offset + 9];
    offset += 10;

    if (offset + rdlength > length) break;

    if (ttl == 0 && (rtype == 16 || rtype == 33)) {  // TXT or SRV goodbye
      goodbye = true;
    }

    if (rtype == 16) {  // TXT Record
      saw_txt_rr = true;
      size_t txt_pos = offset;
      size_t txt_end = offset + rdlength;
      while (txt_pos < txt_end) {
        uint8_t tlen = buffer[txt_pos++];
        if (txt_pos + tlen > txt_end) {
          break;
        }
        if (tlen > 0) {
          std::string entry(reinterpret_cast<const char*>(&buffer[txt_pos]), tlen);
          txt_entries.push_back(entry);
          txt_pos += tlen;
        }
      }
    } else if (rtype == 1 && rdlength == 4 && parsed_ip.empty()) {  // A Record
      char ip_buf[INET_ADDRSTRLEN];
      if (inet_ntop(AF_INET, &buffer[offset], ip_buf, sizeof(ip_buf))) {
        parsed_ip = ip_buf;
      }
    } else if (rtype == 33 && rdlength >= 6) {  // SRV Record
      uint16_t srv_port = (buffer[offset + 4] << 8) | buffer[offset + 5];
      if (srv_port == 8009 || srv_port == 8008) {
        parsed_port = srv_port;
      }
      // The owner's first label is the DNS-SD instance name. A label that
      // starts with '_' is the service type, not a device name.
      if (parsed_name.empty()) {
        std::string instance;
        if (ReadFirstDnsLabel(buffer, length, name_offset, &instance) && instance[0] != '_') {
          parsed_name = instance;
        }
      }
    }
    offset += rdlength;
  }

  // Fallback sliding-window scan only when the packet had no structured TXT RR.
  if (txt_entries.empty() && !saw_txt_rr) {
    const char* const kKnownKeys[] = {"fn=", "id=", "md=", "ca=", "st=", "ve=", "rs=", "bs="};
    std::set<std::string> seen_keys;
    for (size_t i = 0; i < length; ++i) {
      for (const char* key : kKnownKeys) {
        size_t klen = std::strlen(key);
        if (i + klen <= length && std::memcmp(&buffer[i], key, klen) == 0) {
          std::string prefix(key);
          if (seen_keys.count(prefix)) continue;

          size_t val_start = i;
          size_t val_end = i + klen;
          while (val_end < length && buffer[val_end] >= 32 && buffer[val_end] <= 126) {
            val_end++;
          }
          if (val_end > val_start) {
            std::string entry(reinterpret_cast<const char*>(&buffer[val_start]),
                              val_end - val_start);
            txt_entries.push_back(entry);
            seen_keys.insert(prefix);
          }
        }
      }
    }
  }

  if (!txt_entries.empty()) {
    // A Cast device always publishes its id or friendly name. Unrelated mDNS
    // traffic (printers, AirPlay, other TXT records on the LAN) has neither and
    // must not show up as a phantom TV.
    const auto keys = ParseTxtRecord(txt_entries);
    if (!keys.count("id") && !keys.count("fn")) return;
    const std::string announced_ip = parsed_ip.empty() ? sender_ip : parsed_ip;
    if (goodbye) {
      // The device just told me it is retiring its records. Merging the packet
      // would re-insert it and reset last_seen, leaving a TV that is off in the
      // list for another ten minutes, so I drop the row it was tracked under.
      const auto id_it = keys.find("id");
      RemoveMdnsDeviceByAnnouncement(id_it == keys.end() ? std::string() : id_it->second,
                                     announced_ip);
      return;
    }
    CastDevice dev = ParseFromMdnsData(parsed_name, announced_ip, parsed_port, txt_entries);
    // I pass from_mdns so the TXT id wins over a cloud id from the probe.
    // AddOrUpdateDevice records the stored id for expiry tracking.
    AddOrUpdateDevice(dev, /*from_mdns=*/true);
  }
}

void DeviceDiscovery::DiscoveryLoop() {
  discovery_thread_id_ = std::this_thread::get_id();
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    LOG_ERROR << "Failed to create mDNS discovery socket: " << SocketErrorString();
  }
  if (fd >= 0) {
    int reuse = 1;
#if defined(SO_REUSEPORT)
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    struct sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(kMdnsPort);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0) {
      LOG_WARN << "mDNS bind to port " << kMdnsPort << " failed: " << SocketErrorString()
               << " — discovery will rely on unicast replies and subnet probing";
      CloseSocket(fd);
      fd = socket(AF_INET, SOCK_DGRAM, 0);
      if (fd < 0) {
        LOG_ERROR << "Failed to recreate discovery socket: " << SocketErrorString();
      }
    }

    if (fd >= 0) {
      // Join on default interface
      struct ip_mreq mreq{};
      inet_pton(AF_INET, kMdnsMulticastGroup, &mreq.imr_multiaddr);
      mreq.imr_interface.s_addr = htonl(INADDR_ANY);
      setsockopt(
          fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq));

      // Join on each active non-loopback IPv4 interface so multicast replies
      // reach us no matter which NIC the Chromecasts are on.
      for (const auto& iface : EnumerateIPv4Interfaces()) {
        if (!iface.is_up || iface.is_loopback) continue;
        struct ip_mreq if_mreq{};
        inet_pton(AF_INET, kMdnsMulticastGroup, &if_mreq.imr_multiaddr);
        if (inet_pton(AF_INET, iface.address.c_str(), &if_mreq.imr_interface) <= 0) continue;
        setsockopt(fd,
                   IPPROTO_IP,
                   IP_ADD_MEMBERSHIP,
                   reinterpret_cast<const char*>(&if_mreq),
                   sizeof(if_mreq));
      }

      unsigned char ttl = 255;
      setsockopt(
          fd, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
      unsigned char loop = 1;
      setsockopt(
          fd, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));

#if defined(_WIN32)
      DWORD timeout_ms = 250;
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout_ms, sizeof(timeout_ms));
#else
      struct timeval tv{};
      tv.tv_sec = 0;
      tv.tv_usec = 250000;
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }
  }

  auto last_mdns_query = std::chrono::steady_clock::now() - std::chrono::seconds(10);
  auto last_expiry = std::chrono::steady_clock::now();

  // I slow the periodic re-query down after 10 unchanged query rounds with at
  // least one device found, about 30 seconds of stability at 3 seconds a
  // round. I never stop asking: last_seen only moves when a packet arrives, so
  // a query that stopped for good would let the expiry sweep below drop every
  // mDNS device after ten minutes and nothing would ever ask again. One query
  // a minute costs nothing next to that. The socket stays open the whole time,
  // so a TV that powers on later still shows up from its own unsolicited
  // announcement, and TriggerScan asks again immediately. I do not slow down on
  // an empty list: with nothing found I keep asking, so a TV that missed the
  // first rounds still gets found.
  constexpr auto kQueryPeriod = std::chrono::seconds(3);
  constexpr auto kSettledQueryPeriod = std::chrono::minutes(1);
  int stable_rounds = 0;
  bool settled = false;
  std::vector<CastDevice> last_round_devices;
  bool have_round_snapshot = false;

  while (running_.load()) {
    auto now = std::chrono::steady_clock::now();

    // Send mDNS query every 3 seconds, every minute once settled, or
    // immediately on TriggerScan, which also clears the settle.
    const bool forced = force_mdns_query_.exchange(false);
    if (forced) {
      settled = false;
      stable_rounds = 0;
      have_round_snapshot = false;
    }
    if (fd >= 0 && (forced || now - last_mdns_query >=
                                      (settled ? kSettledQueryPeriod : kQueryPeriod))) {
      SendMdnsQuery(fd);
      last_mdns_query = now;

      const std::vector<CastDevice> current_devices = GetDevices();
      if (have_round_snapshot && SameVisibleList(last_round_devices, current_devices)) {
        ++stable_rounds;
      } else {
        stable_rounds = 0;
        have_round_snapshot = true;
      }
      last_round_devices = current_devices;
      if (!settled && ShouldSettleDiscovery(stable_rounds, current_devices.size())) {
        settled = true;
        LOG_INFO << "Discovery settled: no list changes for " << stable_rounds
                 << " query rounds, slowing the periodic mDNS re-query to once a minute; "
                    "still listening for announcements";
      }
    }

    // Devices answer every query while they are on, so ten minutes of silence
    // means switched off or gone, not a dropped packet. A removal also means
    // something I was tracking went quiet: ask again straight away instead of
    // waiting out the settled minute, so a TV that is still on comes back
    // within one round rather than staying off the list.
    if (now - last_expiry >= std::chrono::seconds(30)) {
      if (ExpireStaleDevices(now, std::chrono::minutes(10)) > 0) {
        settled = false;
        stable_rounds = 0;
        have_round_snapshot = false;
        last_mdns_query = now - kQueryPeriod;
      }
      last_expiry = now;
    }

    if (fd >= 0) {
#if !defined(_WIN32)
      struct pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLIN;
      int pr = poll(&pfd, 1, 250);
      if (pr <= 0 || !(pfd.revents & POLLIN)) {
        continue;
      }
#endif
      uint8_t buffer[4096];
      struct sockaddr_in src_addr{};
      socklen_t addr_len = sizeof(src_addr);

      int bytes_read = recvfrom(fd,
                                reinterpret_cast<char*>(buffer),
                                sizeof(buffer),
                                0,
                                reinterpret_cast<struct sockaddr*>(&src_addr),
                                &addr_len);

      if (bytes_read > 0) {
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &src_addr.sin_addr, ip_str, sizeof(ip_str));
        ProcessMdnsResponse(buffer, static_cast<size_t>(bytes_read), std::string(ip_str));
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }

  if (fd >= 0) {
    CloseSocket(fd);
  }
  discovery_thread_id_ = std::thread::id();
}

void DeviceDiscovery::ProbeLocalSubnets() {
  struct ScanGuard {
    std::atomic<bool>& flag;
    ~ScanGuard() { flag = false; }
  } scan_guard{subnet_scanning_};
  std::vector<std::string> target_subnets;

  // Probe the /24 containing each active non-loopback interface. This is the
  // same heuristic used on every platform: Chromecasts are almost always on
  // the host's own subnet, and a /24 keeps the probe bounded (~4s at 64/s).
  for (const auto& iface : EnumerateIPv4Interfaces()) {
    if (!iface.is_up || iface.is_loopback) continue;
    size_t last_dot = iface.address.rfind('.');
    if (last_dot != std::string::npos) {
      target_subnets.push_back(iface.address.substr(0, last_dot + 1));
    }
  }

  // Remove duplicates
  std::sort(target_subnets.begin(), target_subnets.end());
  target_subnets.erase(std::unique(target_subnets.begin(), target_subnets.end()),
                       target_subnets.end());

  for (const auto& subnet_base : target_subnets) {
    // Phase 2: rate-limit subnet probe concurrency 32 rate 64 hosts/sec
    const int kBatchSize = 32;
    constexpr double kRatePerSec = 64.0;
    const auto kMinBatchInterval = std::chrono::milliseconds(
        static_cast<int>(1000.0 * kBatchSize / kRatePerSec));  // 500ms per 32
    for (int start_i = 1; start_i <= 254; start_i += kBatchSize) {
      if (!running_.load()) break;
      auto batch_start = std::chrono::steady_clock::now();
      std::vector<std::future<void>> futures;
      futures.reserve(kBatchSize);

      int batch_end = std::min(start_i + kBatchSize - 1, 254);
      for (int i = start_i; i <= batch_end; ++i) {
        std::string ip = subnet_base + std::to_string(i);
        // Ignore 127.0.0.0/8 loopback and own IPs already filtered via IFF_LOOPBACK, but double-check
        if (ip.rfind("127.", 0) == 0) continue;
        // Skip own interface IPs: compare against discovered subnet bases (own subnet would be probe to self)
        // We already avoid duplicate subnet bases, but skip broadcast and network address
        futures.push_back(std::async(std::launch::async, [this, ip]() {
          if (!running_.load()) return;
          if (CheckTcpPort(ip, 8009, 350)) {
            std::string name, model, id;
            if (!FetchEurekaInfo(ip, &name, &model, &id) || name.empty()) {
              name = "Cast Device (" + ip + ")";
              model = "Chromecast";
              id = ip;
            }
            CastDevice d;
            d.id = id;
            d.name = name;
            d.model_name = model;
            d.ip_address = ip;
            d.port = 8009;
            d.capabilities = kCapVideoOut | kCapAudioOut;
            d.status = DeviceStatus::kReady;
            AddOrUpdateDevice(d);
          }
        }));
      }

      for (auto& f : futures) {
        try {
          f.get();
        } catch (...) {}
      }
      // Rate limit: ensure at most 64 hosts/sec
      auto batch_elapsed = std::chrono::steady_clock::now() - batch_start;
      if (batch_elapsed < kMinBatchInterval) {
        auto sleep_dur = kMinBatchInterval - batch_elapsed;
        // Sleep in small chunks to allow early exit if Stop() called
        auto sleep_until = std::chrono::steady_clock::now() + sleep_dur;
        while (running_.load() && std::chrono::steady_clock::now() < sleep_until) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }
    }
  }
}

}  // namespace castcore
