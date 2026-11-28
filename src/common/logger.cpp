#include "common/logger.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace aifts {

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::setMinLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);
    min_level_ = level;
}

void Logger::setConsoleOutput(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    console_output_ = enabled;
}

bool Logger::setLogFile(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    log_file_.close();
    if (path.empty()) {
        return true;
    }
    log_file_.open(path, std::ios::app);
    return log_file_.is_open();
}

void Logger::log(LogLevel level, const std::string& component, const std::string& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<int>(level) < static_cast<int>(min_level_)) {
        return;
    }

    std::string ts = currentTimestamp();
    LogEntry entry{ts, level, component, message};
    if (ring_buffer_.size() >= kMaxRingEntries) {
        ring_buffer_.pop_front();
    }
    ring_buffer_.push_back(entry);

    std::string formatted = "[" + ts + "] [" + levelName(level) + "] [" + component + "] " + message;
    if (console_output_) {
        std::cerr << formatted << '\n';
    }
    if (log_file_.is_open()) {
        log_file_ << formatted << '\n';
        log_file_.flush();
    }
}

std::vector<LogEntry> Logger::recentEntries(size_t max_count) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (max_count == 0 || ring_buffer_.empty()) {
        return {};
    }
    size_t count = std::min(max_count, ring_buffer_.size());
    auto start = ring_buffer_.end() - static_cast<std::ptrdiff_t>(count);
    return std::vector<LogEntry>(start, ring_buffer_.end());
}

void Logger::clearEntries() {
    std::lock_guard<std::mutex> lock(mutex_);
    ring_buffer_.clear();
}

const char* Logger::levelName(LogLevel level) {
    switch (level) {
        case LogLevel::TRACE: return "TRACE";
        case LogLevel::DEBUG: return "DEBUG";
        case LogLevel::INFO:  return "INFO ";
        case LogLevel::WARN:  return "WARN ";
        case LogLevel::ERROR: return "ERROR";
    }
    return "UNKWN";
}

std::string Logger::currentTimestamp() {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%H:%M:%S") << '.'
        << std::setw(3) << std::setfill('0') << ms.count();
    return oss.str();
}

} // namespace aifts
