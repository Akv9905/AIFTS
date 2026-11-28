#pragma once

#include <cstddef>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace aifts {

enum class LogLevel {
    TRACE = 0,
    DEBUG = 1,
    INFO = 2,
    WARN = 3,
    ERROR = 4
};

struct LogEntry {
    std::string timestamp;
    LogLevel level;
    std::string component;
    std::string message;
};

/// Thread-safe logger that writes to stderr, optional file, and an in-memory ring buffer
/// so the desktop dashboard and tests can inspect live operational logs.
class Logger {
public:
    static Logger& instance();

    void setMinLevel(LogLevel level);
    void setConsoleOutput(bool enabled);
    bool setLogFile(const std::string& path);

    void log(LogLevel level, const std::string& component, const std::string& message);
    std::vector<LogEntry> recentEntries(size_t max_count = 200) const;
    void clearEntries();

private:
    Logger() = default;
    static const char* levelName(LogLevel level);
    static std::string currentTimestamp();

    mutable std::mutex mutex_;
    LogLevel min_level_{LogLevel::INFO};
    bool console_output_{true};
    std::ofstream log_file_;
    std::deque<LogEntry> ring_buffer_;
    static constexpr size_t kMaxRingEntries = 1000;
};

#define AIFTS_LOG_TRACE(comp, msg) ::aifts::Logger::instance().log(::aifts::LogLevel::TRACE, (comp), (msg))
#define AIFTS_LOG_DEBUG(comp, msg) ::aifts::Logger::instance().log(::aifts::LogLevel::DEBUG, (comp), (msg))
#define AIFTS_LOG_INFO(comp, msg)  ::aifts::Logger::instance().log(::aifts::LogLevel::INFO,  (comp), (msg))
#define AIFTS_LOG_WARN(comp, msg)  ::aifts::Logger::instance().log(::aifts::LogLevel::WARN,  (comp), (msg))
#define AIFTS_LOG_ERROR(comp, msg) ::aifts::Logger::instance().log(::aifts::LogLevel::ERROR, (comp), (msg))

} // namespace aifts
