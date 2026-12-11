#ifndef CASTCORE_LOGGER_H_
#define CASTCORE_LOGGER_H_

#include <string>
#include <sstream>
#include <mutex>
#include <functional>
#include <memory>
#include <fstream>
#include <cstdint>
#include <atomic>

namespace castcore {

enum class LogLevel { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3, kFatal = 4 };

struct AvSyncTrace {
  std::string stream;  // "a" or "v"
  uint32_t frame_id = 0;
  int64_t capture_steady_us = 0;
  int64_t raw_source_ts_us = 0;
  int64_t enc_in_us = 0;
  int64_t enc_out_capture_us = 0;
  uint32_t rtp_ts = 0;
  int64_t send_steady_us = 0;
  int64_t sr_ntp_unix_us = 0;
  uint32_t sr_rtp = 0;
  int64_t implied_origin_ntp_us = 0;
};

struct AvSyncWindow {
  int64_t av_capture_offset_us = 0;
  int64_t av_sr_origin_skew_us = 0;
  int64_t audio_rtp_step_error_ticks = 0;
  int64_t wasapi_qpc_mismatch_us = 0;
  int64_t pa_signed_latency_us = 0;
  double rate_ppm = 0.0;
};

class Logger {
 public:
  using LogCallback = std::function<void(LogLevel level, const std::string& message)>;

  static Logger& Instance();

  void SetMinLevel(LogLevel level);
  LogLevel GetMinLevel() const;

  void SetFileLogging(const std::string& file_path);
  void SetSessionFileLogging(const std::string& file_path);
  void ClearSessionFileLogging();
  void SetCallback(LogCallback callback);

  static constexpr uint64_t kMaxMainLogBytes = 8ull * 1024ull * 1024ull;
  static constexpr uint64_t kMaxJsonLogBytes = 8ull * 1024ull * 1024ull;

  // Structured diagnostics JSON sidecar (Phase 0.2)
  static std::string GetDefaultJsonPath();
  void SetJsonLogging(const std::string& file_path);
  void ClearJsonLogging();
  void SetVerboseJsonEnabled(bool enabled);
  bool IsVerboseJsonEnabled() const;
  void LogJson(const std::string& json_line);
  void LogBreadcrumb(uint32_t frame_id, int64_t encode_ms, uint32_t udp_bytes, double rtt_ms,
                     uint32_t nack_count);
  void LogBreadcrumbEx(uint32_t frame_id, int64_t encode_ms, uint32_t udp_bytes, double rtt_ms,
                       uint32_t nack_count, const std::string& pipeline, const std::string& stage);
  void LogAvSyncTrace(const AvSyncTrace& trace);
  void LogAvSyncWindow(const AvSyncWindow& window);

  void Log(LogLevel level, const char* file, int line, const std::string& message);

  // Cheap pre-check used by the LOG_* macros: true when a record at `level`
  // could reach any sink, so a line that every sink filters out is never
  // formatted. Safe to call from any thread.
  static bool ShouldLog(LogLevel level);

 private:
  Logger();
  ~Logger();

  std::atomic<LogLevel> min_level_{LogLevel::kInfo};
  // Guards callback_ only: no stream I/O happens while this is held.
  mutable std::mutex mutex_;
  // Guards the sinks, their paths and the rotation counters. Held only for the
  // stream insertions, never for formatting or redaction.
  mutable std::mutex sink_mutex_;
  // Guards the JSON sidecar stream, path and rotation counter separately from
  // sink_mutex_ so verbose JSON writes never block on console/file log I/O.
  mutable std::mutex json_mutex_;
  std::ofstream file_stream_;
  std::ofstream session_stream_;
  std::string main_log_path_;
  LogCallback callback_;
  uint32_t log_write_count_ = 0;
  // Mirror of the sink-open state for the lock-free path in ShouldLog()/Log().
  std::atomic<bool> file_logging_{false};
  std::atomic<bool> session_logging_{false};

  // JSON sidecar
  std::ofstream json_stream_;
  std::string json_log_path_;
  uint32_t json_write_count_ = 0;
  std::atomic<bool> verbose_json_enabled_{false};

  void RotateMainLogIfNeededLocked();
  void RotateJsonLogIfNeededLocked();
  void OpenJsonStreamLocked(const std::string& file_path);
  std::string RedactIpAddresses(const std::string& input) const;
  bool ShouldEmitJson() const;
};

class LogMessage {
 public:
  LogMessage(LogLevel level, const char* file, int line)
      : level_(level), file_(file), line_(line) {}

  ~LogMessage() { Logger::Instance().Log(level_, file_, line_, stream_.str()); }

  template <typename T>
  LogMessage& operator<<(const T& val) {
    stream_ << val;
    return *this;
  }

 private:
  LogLevel level_;
  const char* file_;
  int line_;
  std::ostringstream stream_;
};

}  // namespace castcore

// Each macro asks ShouldLog() first, so a filtered line costs one atomic load
// instead of an ostringstream plus a lock. The empty `{}` keeps a caller's
// trailing `else` bound to its own `if`.
#define LOG_DEBUG \
  if (!castcore::Logger::ShouldLog(castcore::LogLevel::kDebug)) { \
  } else \
    castcore::LogMessage(castcore::LogLevel::kDebug, __FILE__, __LINE__)
#define LOG_INFO \
  if (!castcore::Logger::ShouldLog(castcore::LogLevel::kInfo)) { \
  } else \
    castcore::LogMessage(castcore::LogLevel::kInfo, __FILE__, __LINE__)
#define LOG_WARN \
  if (!castcore::Logger::ShouldLog(castcore::LogLevel::kWarn)) { \
  } else \
    castcore::LogMessage(castcore::LogLevel::kWarn, __FILE__, __LINE__)
#define LOG_ERROR \
  if (!castcore::Logger::ShouldLog(castcore::LogLevel::kError)) { \
  } else \
    castcore::LogMessage(castcore::LogLevel::kError, __FILE__, __LINE__)

#endif  // CASTCORE_LOGGER_H_
