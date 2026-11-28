#pragma once

#include "common/types.hpp"
#include "transfer/transfer_engine.hpp"

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace aifts {

/// Complete performance record captured from an actual file transfer run.
struct TransferBenchmarkRecord {
    std::string timestamp_iso;
    uint64_t transfer_id{0};
    TransferMode mode{TransferMode::ADAPTIVE};
    TransferDirection direction{TransferDirection::UPLOAD};
    TransportProtocol initial_protocol{TransportProtocol::TCP};
    TransportProtocol final_protocol{TransportProtocol::TCP};
    uint32_t protocol_switches{0};
    std::string filename;
    uint64_t file_size_bytes{0};
    uint32_t chunk_size_bytes{0};
    double duration_ms{0.0};
    double avg_throughput_mbps{0.0};
    double peak_throughput_mbps{0.0};
    double avg_rtt_ms{0.0};
    double avg_jitter_ms{0.0};
    double packet_loss_pct{0.0};
    uint64_t retransmissions{0};
    double cpu_usage_pct{0.0};
    bool sha256_verified{false};
    std::string sha256_hex;
    std::string network_condition;
};

/// Aggregated statistics per mode (TCP_ONLY, UDP_ONLY, ADAPTIVE) for side-by-side comparison.
struct ModeAggregateStats {
    TransferMode mode{TransferMode::TCP_ONLY};
    size_t sample_count{0};
    size_t verified_count{0};
    double avg_duration_ms{0.0};
    double avg_throughput_mbps{0.0};
    double max_throughput_mbps{0.0};
    double avg_rtt_ms{0.0};
    double avg_jitter_ms{0.0};
    double avg_packet_loss_pct{0.0};
    uint64_t total_retransmissions{0};
    double avg_cpu_usage_pct{0.0};
};

/// Collects real transfer analytics and exports structured CSV comparison reports (Module H).
class MetricsCollector {
public:
    void recordTransfer(
        const UnifiedTransferResult& result,
        uint32_t chunk_size_bytes,
        const std::string& network_condition = "");

    std::vector<TransferBenchmarkRecord> records() const;
    std::array<ModeAggregateStats, 3> summarizeByMode() const;
    Status exportCsv(const std::string& csv_path) const;
    void clear();

private:
    static std::string currentIsoTimestamp();
    static std::string escapeCsv(const std::string& s);

    mutable std::mutex mutex_;
    std::vector<TransferBenchmarkRecord> records_;
};

} // namespace aifts
