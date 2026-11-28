#pragma once

#include "common/protocol.hpp"
#include "common/types.hpp"
#include "network/socket.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace aifts {

/// Snapshot of real-time network telemetry separating directly Measured values
/// (observed from probe timestamps, counters, and socket I/O) from Estimated values
/// (EWMA smoothed estimators and rolling statistical models).
struct NetworkSnapshot {
    uint64_t timestamp_ms{0};

    // --- Directly Measured Values ---
    double measured_rtt_ms{0.0};
    double measured_min_rtt_ms{0.0};
    double measured_max_rtt_ms{0.0};
    double measured_jitter_ms{0.0};          // Latest |RTT_i - RTT_{i-1}|
    double measured_probe_loss_pct{0.0};     // Lost probes / sent probes in sliding window
    double measured_throughput_mbps{0.0};    // Actual bytes transferred in last window
    bool has_measured_throughput{false};
    uint64_t measured_retransmissions{0};    // Exact RUDP retransmission counter
    uint64_t measured_packets_sent{0};       // Exact RUDP packet counter
    uint64_t probes_sent{0};
    uint64_t probes_received{0};
    uint64_t probes_lost{0};

    // --- Estimated Values ---
    double estimated_srtt_ms{0.0};           // RFC 6298 EWMA smoothed RTT
    double estimated_jitter_ms{0.0};         // RFC 3550 smoothed interarrival jitter
    double estimated_loss_pct{0.0};          // Combined probe + retransmission EWMA loss
    double estimated_retrans_rate_pct{0.0};  // Windowed retransmission ratio (%)
    double estimated_bandwidth_mbps{0.0};    // Smoothed throughput / capacity estimate

    NetworkQuality quality{NetworkQuality::UNKNOWN};

    std::string summaryString() const;
};

struct NetworkMonitorConfig {
    uint32_t probe_interval_ms{200};
    uint32_t probe_timeout_ms{600};
    size_t probe_window_size{25};
    uint32_t throughput_window_ms{1000};
    size_t history_capacity{300};
};

/// Continuously monitors network health using dedicated UDP active probes
/// (PROBE_PING / PROBE_PONG) combined with passive transfer statistics.
class NetworkMonitor {
public:
    explicit NetworkMonitor(NetworkMonitorConfig cfg = {});
    ~NetworkMonitor();

    NetworkMonitor(const NetworkMonitor&) = delete;
    NetworkMonitor& operator=(const NetworkMonitor&) = delete;

    Status start(const std::string& host, uint16_t udp_port);
    void stop();
    bool isRunning() const { return running_.load(); }

    /// Feeds passive byte-transfer observations from TCP or UDP data paths.
    void recordTransferBytes(uint64_t bytes_delta);

    /// Feeds passive RUDP packet and retransmission counts.
    void recordUdpPacketStats(uint64_t packets_sent_delta, uint64_t retrans_delta);

    /// Forces a snapshot update immediately (useful during rapid transfers or unit tests).
    NetworkSnapshot sampleNow();

    /// Returns latest snapshot (thread-safe).
    NetworkSnapshot latestSnapshot() const;

    /// Returns historical snapshots for real-time graphs.
    std::vector<NetworkSnapshot> history(size_t max_points = 120) const;

    void resetStats();

    static NetworkQuality classifyQuality(const NetworkSnapshot& s);

private:
    void probeLoop();
    void updateThroughputLocked(uint64_t now_ms);
    void commitSnapshotLocked(uint64_t now_ms);

    NetworkMonitorConfig cfg_;
    UdpSocket probe_sock_;
    SocketAddress target_addr_{};

    std::atomic<bool> running_{false};
    std::thread probe_thread_;

    mutable std::mutex mutex_;
    NetworkSnapshot current_{};
    std::deque<NetworkSnapshot> history_;

    struct PendingProbe {
        uint32_t seq{0};
        uint64_t sent_us{0};
        uint64_t sent_ms{0};
    };
    struct ByteSample {
        uint64_t timestamp_ms{0};
        uint64_t bytes{0};
    };

    uint32_t next_probe_seq_{1};
    bool has_prev_rtt_{false};
    double prev_rtt_ms_{0.0};
    bool srtt_init_{false};

    std::unordered_map<uint32_t, PendingProbe> pending_probes_;
    std::deque<bool> probe_outcomes_; // true = received, false = lost
    std::deque<ByteSample> throughput_window_;

    uint64_t recent_udp_pkts_{0};
    uint64_t recent_udp_retx_{0};
    uint64_t last_retx_decay_ms_{0};
};

} // namespace aifts
