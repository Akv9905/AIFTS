#pragma once

#include <chrono>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>

namespace aifts {

/// User-selectable transfer mode.
enum class TransferMode : uint8_t {
    TCP_ONLY = 0,
    UDP_ONLY = 1,
    ADAPTIVE = 2
};

/// Active transport protocol used on the wire for a session or segment.
enum class TransportProtocol : uint8_t {
    TCP = 0,
    UDP = 1
};

/// Direction of file transfer relative to the client.
enum class TransferDirection : uint8_t {
    UPLOAD = 0,
    DOWNLOAD = 1
};

/// Lifecycle state of a file transfer session.
enum class TransferState : uint8_t {
    PENDING = 0,
    CONNECTING = 1,
    IN_PROGRESS = 2,
    PAUSED_SWITCHING = 3,
    VERIFYING = 4,
    COMPLETED = 5,
    FAILED = 6,
    CANCELLED = 7
};

/// Qualitative network assessment derived from measured latency, jitter, and loss.
enum class NetworkQuality : uint8_t {
    UNKNOWN = 0,
    EXCELLENT = 1,
    GOOD = 2,
    FAIR = 3,
    POOR = 4,
    CRITICAL = 5
};

inline const char* toString(TransferMode mode) {
    switch (mode) {
        case TransferMode::TCP_ONLY: return "TCP_ONLY";
        case TransferMode::UDP_ONLY: return "UDP_ONLY";
        case TransferMode::ADAPTIVE: return "ADAPTIVE";
    }
    return "UNKNOWN";
}

inline const char* toString(TransportProtocol proto) {
    switch (proto) {
        case TransportProtocol::TCP: return "TCP";
        case TransportProtocol::UDP: return "UDP";
    }
    return "UNKNOWN";
}

inline const char* toString(TransferDirection dir) {
    switch (dir) {
        case TransferDirection::UPLOAD: return "UPLOAD";
        case TransferDirection::DOWNLOAD: return "DOWNLOAD";
    }
    return "UNKNOWN";
}

inline const char* toString(TransferState state) {
    switch (state) {
        case TransferState::PENDING: return "PENDING";
        case TransferState::CONNECTING: return "CONNECTING";
        case TransferState::IN_PROGRESS: return "IN_PROGRESS";
        case TransferState::PAUSED_SWITCHING: return "PAUSED_SWITCHING";
        case TransferState::VERIFYING: return "VERIFYING";
        case TransferState::COMPLETED: return "COMPLETED";
        case TransferState::FAILED: return "FAILED";
        case TransferState::CANCELLED: return "CANCELLED";
    }
    return "UNKNOWN";
}

inline const char* toString(NetworkQuality quality) {
    switch (quality) {
        case NetworkQuality::UNKNOWN: return "UNKNOWN";
        case NetworkQuality::EXCELLENT: return "EXCELLENT";
        case NetworkQuality::GOOD: return "GOOD";
        case NetworkQuality::FAIR: return "FAIR";
        case NetworkQuality::POOR: return "POOR";
        case NetworkQuality::CRITICAL: return "CRITICAL";
    }
    return "UNKNOWN";
}

/// Lightweight status type for propagating explicit network and I/O errors.
struct Status {
    bool ok{true};
    int error_code{0};
    std::string message;

    static Status Ok() { return Status{true, 0, ""}; }
    static Status Err(std::string msg, int code = -1) {
        return Status{false, code, std::move(msg)};
    }
    explicit operator bool() const { return ok; }
};

/// Result<T> pairs a value with a Status without relying on exceptions for flow control.
template <typename T>
struct Result {
    Status status;
    T value{};

    static Result<T> Ok(T val) { return Result<T>{Status::Ok(), std::move(val)}; }
    static Result<T> Err(std::string msg, int code = -1) {
        return Result<T>{Status::Err(std::move(msg), code), T{}};
    }
    bool ok() const { return status.ok; }
    explicit operator bool() const { return status.ok; }
};

/// Tunable transfer, socket, and RUDP parameters.
struct TransferConfig {
    uint16_t tcp_port{9000};
    uint16_t udp_port{9001};
    uint32_t tcp_chunk_size{65536};       // 64 KiB buffered TCP chunks
    uint32_t udp_payload_size{1400};      // 1400 B stays below standard 1500 B Ethernet MTU
    uint32_t udp_initial_window{8};       // Initial RUDP congestion window (packets)
    uint32_t udp_max_window{64};          // Max RUDP window (matches 64-bit SACK bitmask)
    uint32_t udp_min_rto_ms{15};          // Minimum adaptive RTO (ms)
    uint32_t udp_max_rto_ms{1500};        // Maximum adaptive RTO (ms)
    uint32_t udp_max_retries{25};         // Retries before declaring link failure
    uint32_t adaptive_segment_bytes{524288}; // Safe boundary checkpoint size (512 KiB)
    uint32_t io_buffer_size{262144};      // 256 KiB file stream buffer
    uint32_t connect_timeout_ms{5000};
    uint32_t socket_timeout_ms{3000};
};

/// Real-time transfer progress snapshot shared between transfer threads and UI.
struct TransferProgress {
    uint64_t transfer_id{0};
    std::string filename;
    TransferDirection direction{TransferDirection::UPLOAD};
    TransferMode mode{TransferMode::ADAPTIVE};
    TransportProtocol active_protocol{TransportProtocol::TCP};
    TransferState state{TransferState::PENDING};
    uint64_t file_size{0};
    uint64_t bytes_transferred{0};
    uint32_t chunks_completed{0};
    uint32_t total_chunks{0};
    double current_speed_mbps{0.0};
    double avg_speed_mbps{0.0};
    double eta_seconds{0.0};
    uint64_t retransmissions{0};
    uint32_t protocol_switches{0};
    bool sha256_verified{false};
    std::string sha256_hex;
    std::string error_message;

    double completionRatio() const {
        if (file_size == 0) {
            return state == TransferState::COMPLETED ? 1.0 : 0.0;
        }
        double ratio = static_cast<double>(bytes_transferred) / static_cast<double>(file_size);
        return ratio > 1.0 ? 1.0 : ratio;
    }
};

inline uint64_t nowMicros() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

inline uint64_t nowMillis() {
    return nowMicros() / 1000ULL;
}

inline uint64_t wallMillis() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

inline std::string formatBytes(uint64_t bytes) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double val = static_cast<double>(bytes);
    int idx = 0;
    while (val >= 1024.0 && idx < 4) {
        val /= 1024.0;
        ++idx;
    }
    std::ostringstream oss;
    if (idx == 0) {
        oss << bytes << " B";
    } else {
        oss << std::fixed << std::setprecision(2) << val << " " << units[idx];
    }
    return oss.str();
}

} // namespace aifts
