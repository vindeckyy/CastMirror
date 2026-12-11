#include "castcore/logger.h"
#include <iostream>
#include <chrono>
#include <iomanip>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <atomic>

namespace castcore {

namespace {

const char* LevelToString(LogLevel level) {
  switch (level) {
    case LogLevel::kDebug: return "DEBUG";
    case LogLevel::kInfo: return "INFO ";
    case LogLevel::kWarn: return "WARN ";
    case LogLevel::kError: return "ERROR";
    case LogLevel::kFatal: return "FATAL";
  }
  return "UNKNOWN";
}

const char* LevelColor(LogLevel level) {
  switch (level) {
    case LogLevel::kDebug: return "\033[36m";
    case LogLevel::kInfo: return "\033[32m";
    case LogLevel::kWarn: return "\033[33m";
    case LogLevel::kError: return "\033[31m";
    case LogLevel::kFatal: return "\033[35m";
  }
  return "\033[0m";
}

const char* BaseName(const char* path) {
  const char* p = std::strrchr(path, '/');
  if (!p) p = std::strrchr(path, '\\');
  return p ? p + 1 : path;
}

std::string EscapeJsonString(const std::string& input) {
  std::string out;
  out.reserve(input.size());
  for (unsigned char c : input) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[7];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

}  // namespace

Logger& Logger::Instance() {
  static Logger instance;
  return instance;
}

Logger::Logger() = default;

Logger::~Logger() {
  {
    std::lock_guard<std::mutex> lock(sink_mutex_);
    if (file_stream_.is_open()) {
      file_stream_.close();
    }
    if (session_stream_.is_open()) {
      session_stream_.close();
    }
  }
  {
    std::lock_guard<std::mutex> lock(json_mutex_);
    if (json_stream_.is_open()) {
      json_stream_.close();
    }
  }
}

void Logger::SetMinLevel(LogLevel level) {
  min_level_.store(level);
}

LogLevel Logger::GetMinLevel() const {
  return min_level_.load();
}

bool Logger::ShouldLog(LogLevel level) {
  const Logger& self = Instance();
  if (level >= self.min_level_.load(std::memory_order_relaxed)) {
    return true;
  }
  // The per-session log deliberately ignores the level floor (it is open
  // exactly when debug logging is wanted), so a DEBUG record still has a
  // destination while it is open.
  return self.session_logging_.load(std::memory_order_relaxed);
}

void Logger::RotateMainLogIfNeededLocked() {
  if (!file_stream_.is_open() || main_log_path_.empty()) {
    return;
  }
  log_write_count_++;
  if ((log_write_count_ % 64) != 0) {
    return;
  }
  file_stream_.flush();
  std::error_code ec;
  auto sz = std::filesystem::file_size(main_log_path_, ec);
  if (ec || sz < kMaxMainLogBytes) {
    return;
  }
  file_stream_.close();
  std::string rotated = main_log_path_ + ".old";
  std::filesystem::remove(rotated, ec);
  ec.clear();
  std::filesystem::rename(main_log_path_, rotated, ec);
  file_stream_.open(main_log_path_, std::ios::out | std::ios::trunc);
  file_logging_.store(file_stream_.is_open(), std::memory_order_relaxed);
  log_write_count_ = 0;
}

void Logger::RotateJsonLogIfNeededLocked() {
  if (!json_stream_.is_open() || json_log_path_.empty()) {
    return;
  }
  json_write_count_++;
  if ((json_write_count_ % 32) != 0) {
    return;
  }
  json_stream_.flush();
  std::error_code ec;
  auto sz = std::filesystem::file_size(json_log_path_, ec);
  if (ec || sz < kMaxJsonLogBytes) {
    return;
  }
  json_stream_.close();
  std::string rotated = json_log_path_ + ".old";
  std::filesystem::remove(rotated, ec);
  std::filesystem::rename(json_log_path_, rotated, ec);
  json_stream_.open(json_log_path_, std::ios::out | std::ios::trunc);
  json_write_count_ = 0;
}

std::string Logger::RedactIpAddresses(const std::string& input) const {
  std::string out;
  out.reserve(input.size());
  size_t i = 0;
  const size_t n = input.size();
  while (i < n) {
    const bool clean_prefix =
        (i == 0) ||
        (!std::isdigit(static_cast<unsigned char>(input[i - 1])) && input[i - 1] != '.');
    if (clean_prefix && std::isdigit(static_cast<unsigned char>(input[i]))) {
      size_t j = i;
      bool ok = true;
      int groups = 0;
      size_t scan = j;
      for (int g = 0; g < 4; ++g) {
        if (scan >= n || !std::isdigit(static_cast<unsigned char>(input[scan]))) {
          ok = false;
          break;
        }
        int val = 0;
        int digits = 0;
        while (scan < n && std::isdigit(static_cast<unsigned char>(input[scan]))) {
          val = val * 10 + (input[scan] - '0');
          ++digits;
          ++scan;
          if (digits > 3) {
            ok = false;
            break;
          }
        }
        if (!ok) break;
        if (val > 255 || digits == 0) {
          ok = false;
          break;
        }
        ++groups;
        if (g < 3) {
          if (scan >= n || input[scan] != '.') {
            ok = false;
            break;
          }
          ++scan;
        }
      }
      if (ok && groups == 4) {
        if (scan < n &&
            (std::isdigit(static_cast<unsigned char>(input[scan])) || input[scan] == '.')) {
          // Not a clean boundary, treat as not IP
          out.push_back(input[i]);
          ++i;
          continue;
        }
        // Ensure previous char is not digit/dot (to avoid matching part of longer number)
        // Already at start of digit run, so fine.
        out += "[REDACTED]";
        i = scan;
        continue;
      }
    }
    out.push_back(input[i]);
    ++i;
  }
  return out;
}

bool Logger::ShouldEmitJson() const {
  if (verbose_json_enabled_.load()) return true;
  const char* env = std::getenv("CASTMIRROR_VERBOSE_JSON");
  if (env && (std::strcmp(env, "1") == 0 || std::strcmp(env, "true") == 0 ||
              std::strcmp(env, "TRUE") == 0)) {
    return true;
  }
  return false;
}

std::string Logger::GetDefaultJsonPath() {
  const char* override_dir = std::getenv("CASTMIRROR_CONFIG_DIR");
  if (override_dir && override_dir[0] != '\0') {
    return (std::filesystem::path(override_dir) / "castmirror.ndjson").string();
  }
#if defined(_WIN32)
  const char* appdata = std::getenv("APPDATA");
  std::string base = appdata ? std::string(appdata) : "C:\\ProgramData";
  return base + "\\CastMirror\\castmirror.ndjson";
#else
  const char* home = std::getenv("HOME");
  std::string base = home ? std::string(home) : "/tmp";
  return base + "/.config/castmirror/castmirror.ndjson";
#endif
}

void Logger::SetFileLogging(const std::string& file_path) {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  if (file_stream_.is_open()) {
    file_stream_.close();
  }
  main_log_path_ = file_path;
  log_write_count_ = 0;
  try {
    if (std::filesystem::exists(file_path) &&
        std::filesystem::file_size(file_path) >= kMaxMainLogBytes) {
      std::string rotated = file_path + ".old";
      std::error_code ec;
      std::filesystem::remove(rotated, ec);
      std::filesystem::rename(file_path, rotated, ec);
    }
    const auto parent = std::filesystem::path(file_path).parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent);
    }
  } catch (...) {}
  file_stream_.open(file_path, std::ios::out | std::ios::app);
  file_logging_.store(file_stream_.is_open(), std::memory_order_relaxed);
}

void Logger::SetSessionFileLogging(const std::string& file_path) {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  if (session_stream_.is_open()) {
    session_stream_.close();
  }
  try {
    const auto parent = std::filesystem::path(file_path).parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent);
    }
  } catch (...) {}
  session_stream_.open(file_path, std::ios::out | std::ios::trunc);
  session_logging_.store(session_stream_.is_open(), std::memory_order_relaxed);
}

void Logger::ClearSessionFileLogging() {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  session_logging_.store(false, std::memory_order_relaxed);
  if (session_stream_.is_open()) {
    session_stream_.close();
  }
}

void Logger::SetCallback(LogCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  callback_ = std::move(callback);
}

void Logger::OpenJsonStreamLocked(const std::string& file_path) {
  if (json_stream_.is_open()) {
    json_stream_.close();
  }
  json_log_path_ = file_path;
  json_write_count_ = 0;
  try {
    const auto parent = std::filesystem::path(file_path).parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent);
    }
    if (std::filesystem::exists(file_path) &&
        std::filesystem::file_size(file_path) >= kMaxJsonLogBytes) {
      std::string rotated = file_path + ".old";
      std::error_code ec;
      std::filesystem::remove(rotated, ec);
      std::filesystem::rename(file_path, rotated, ec);
    }
  } catch (...) {}
  json_stream_.open(file_path, std::ios::out | std::ios::app);
}

void Logger::SetJsonLogging(const std::string& file_path) {
  std::lock_guard<std::mutex> lock(json_mutex_);
  OpenJsonStreamLocked(file_path);
}

void Logger::ClearJsonLogging() {
  std::lock_guard<std::mutex> lock(json_mutex_);
  if (json_stream_.is_open()) {
    json_stream_.close();
  }
  json_log_path_.clear();
  json_write_count_ = 0;
}

void Logger::SetVerboseJsonEnabled(bool enabled) {
  verbose_json_enabled_.store(enabled);
  if (!enabled) {
    // Close the sidecar on the way out: with the old comment-only block the
    // NDJSON stream and its path survived every disable, and ClearJsonLogging()
    // had no caller at all.
    ClearJsonLogging();
    LOG_INFO << "Verbose JSON diagnostics disabled";
    return;
  }
  std::string path;
  {
    std::lock_guard<std::mutex> lock(json_mutex_);
    if (json_log_path_.empty()) {
      json_log_path_ = GetDefaultJsonPath();
    }
    // Report the file this call really targets, not the default path: a caller
    // may have pointed the sidecar elsewhere via SetJsonLogging() first.
    path = json_log_path_;
    if (!json_stream_.is_open()) {
      OpenJsonStreamLocked(path);
    }
  }
  LOG_INFO << "Verbose JSON diagnostics enabled -> " << path;
}

bool Logger::IsVerboseJsonEnabled() const {
  return ShouldEmitJson();
}

void Logger::LogJson(const std::string& json_line) {
  if (!ShouldEmitJson()) {
    return;
  }
  std::lock_guard<std::mutex> lock(json_mutex_);
  if (!ShouldEmitJson()) {
    return;
  }
  if (!json_stream_.is_open()) {
    std::string path = json_log_path_.empty() ? GetDefaultJsonPath() : json_log_path_;
    OpenJsonStreamLocked(path);
    if (!json_stream_.is_open()) {
      return;
    }
  }
  json_stream_ << json_line << "\n";
  json_stream_.flush();
  RotateJsonLogIfNeededLocked();
}

void Logger::LogBreadcrumb(uint32_t frame_id, int64_t encode_ms, uint32_t udp_bytes, double rtt_ms,
                           uint32_t nack_count) {
  LogBreadcrumbEx(frame_id,
                  encode_ms,
                  udp_bytes,
                  rtt_ms,
                  nack_count,
                  "capture->gpu->encode->crypto->rtp->udp",
                  "udp");
}

void Logger::LogBreadcrumbEx(uint32_t frame_id, int64_t encode_ms, uint32_t udp_bytes,
                             double rtt_ms, uint32_t nack_count, const std::string& pipeline,
                             const std::string& stage) {
  if (!IsVerboseJsonEnabled()) return;
  auto now = std::chrono::system_clock::now();
  int64_t ts_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  std::ostringstream ss;
  ss << "{\"ts\":" << ts_ms << ",\"frame_id\":" << frame_id << ",\"pipeline\":\"" << pipeline
     << "\""
     << ",\"stage\":\"" << stage << "\""
     << ",\"encode_ms\":" << encode_ms << ",\"udp_bytes\":" << udp_bytes << ",\"rtt_ms\":" << rtt_ms
     << ",\"nack_count\":" << nack_count << "}";
  LogJson(ss.str());
}

void Logger::LogAvSyncTrace(const AvSyncTrace& trace) {
  if (!IsVerboseJsonEnabled()) return;
  const auto now = std::chrono::system_clock::now();
  const int64_t ts_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  std::ostringstream ss;
  ss << "{\"type\":\"av_sync_trace\",\"ts_ms\":" << ts_ms << ",\"stream\":\""
     << EscapeJsonString(trace.stream) << "\""
     << ",\"frame_id\":" << trace.frame_id << ",\"capture_steady_us\":" << trace.capture_steady_us
     << ",\"raw_source_ts_us\":" << trace.raw_source_ts_us << ",\"enc_in_us\":" << trace.enc_in_us
     << ",\"enc_out_capture_us\":" << trace.enc_out_capture_us << ",\"rtp_ts\":" << trace.rtp_ts
     << ",\"send_steady_us\":" << trace.send_steady_us
     << ",\"sr_ntp_unix_us\":" << trace.sr_ntp_unix_us << ",\"sr_rtp\":" << trace.sr_rtp
     << ",\"implied_origin_ntp_us\":" << trace.implied_origin_ntp_us << "}";
  LogJson(ss.str());
}

void Logger::LogAvSyncWindow(const AvSyncWindow& window) {
  if (!IsVerboseJsonEnabled()) return;
  const auto now = std::chrono::system_clock::now();
  const int64_t ts_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  const double safe_rate_ppm = std::isfinite(window.rate_ppm) ? window.rate_ppm : 0.0;
  std::ostringstream ss;
  ss << "{\"type\":\"av_sync_window\",\"ts_ms\":" << ts_ms
     << ",\"av_capture_offset_us\":" << window.av_capture_offset_us
     << ",\"av_sr_origin_skew_us\":" << window.av_sr_origin_skew_us
     << ",\"audio_rtp_step_error_ticks\":" << window.audio_rtp_step_error_ticks
     << ",\"wasapi_qpc_mismatch_us\":" << window.wasapi_qpc_mismatch_us
     << ",\"pa_signed_latency_us\":" << window.pa_signed_latency_us
     << ",\"rate_ppm\":" << safe_rate_ppm << "}";
  LogJson(ss.str());
}

void Logger::Log(LogLevel level, const char* file, int line, const std::string& message) {
  // Decide whether anything wants this line before taking any lock: at the
  // default level a LOG_DEBUG from a capture/audio thread must not queue behind
  // the thread that is currently writing to a slow or stalled sink.
  const bool level_ok = level >= min_level_.load(std::memory_order_relaxed);
  if (!level_ok && !session_logging_.load(std::memory_order_relaxed)) {
    return;
  }

  LogCallback cb_copy;
  if (level_ok) {
    std::lock_guard<std::mutex> lock(mutex_);
    cb_copy = callback_;
  }
  const bool to_main = level_ok && file_logging_.load(std::memory_order_relaxed);

  auto now = std::chrono::system_clock::now();
  auto in_time_t = std::chrono::system_clock::to_time_t(now);
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;

  std::tm tm_buf{};
#if defined(_WIN32)
  localtime_s(&tm_buf, &in_time_t);
#else
  localtime_r(&in_time_t, &tm_buf);
#endif

  std::ostringstream ss;
  ss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S.") << std::setfill('0') << std::setw(3)
     << ms.count() << " "
     << "[" << LevelToString(level) << "] "
     << "[" << BaseName(file) << ":" << line << "] " << message;

  const std::string formatted = ss.str();
  // Redaction only feeds castmirror.log; do the per-character scan before the
  // lock instead of inside it.
  const std::string redacted = to_main ? RedactIpAddresses(formatted) : std::string();

  {
    // sink_mutex_ covers the insertions only: formatting and redaction above are
    // outside every lock, and a callback is never invoked from inside it.
    std::lock_guard<std::mutex> lock(sink_mutex_);
    if (level_ok) {
      std::cout << LevelColor(level) << formatted << "\033[0m" << std::endl;
    }
    if (to_main && file_stream_.is_open()) {
      file_stream_ << redacted << std::endl;
      RotateMainLogIfNeededLocked();
    }
    // Deliberately not gated on the level: this is the per-session debug log.
    if (session_stream_.is_open()) {
      session_stream_ << formatted << std::endl;
    }
  }

  // Invoke outside the locks so callbacks can safely log or update logger state
  // without self-deadlocking.
  if (cb_copy) {
    cb_copy(level, formatted);
  }
}

}  // namespace castcore
