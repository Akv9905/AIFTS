#pragma once

#include "adaptive/adaptive_engine.hpp"
#include "common/types.hpp"
#include "network/network_monitor.hpp"
#include "network/socket.hpp"
#include "network/tcp_transport.hpp"
#include "network/udp_transport.hpp"

#include <atomic>
#include <cstdint>
#include <string>

namespace aifts {

/// Outcome summary returned by TransferEngine for any TCP, UDP, or Adaptive transfer.
struct UnifiedTransferResult {
    uint64_t transfer_id{0};
    TransferMode mode{TransferMode::ADAPTIVE};
    TransferDirection direction{TransferDirection::UPLOAD};
    TransportProtocol initial_protocol{TransportProtocol::TCP};
    TransportProtocol final_protocol{TransportProtocol::TCP};
    std::string filename;
    uint64_t file_size{0};
    uint64_t bytes_transferred{0};
    double duration_ms{0.0};
    double avg_throughput_mbps{0.0};
    double peak_throughput_mbps{0.0};
    double avg_rtt_ms{0.0};
    double avg_jitter_ms{0.0};
    double packet_loss_pct{0.0};
    uint64_t retransmissions{0};
    uint32_t protocol_switches{0};
    double cpu_usage_pct{0.0};
    bool sha256_verified{false};
    std::string sha256_hex;
};

/// Orchestrates full file uploads/downloads in TCP-only, UDP-only, or Adaptive mode.
/// In Adaptive mode, evaluates NetworkMonitor telemetry via AdaptiveEngine before starting
/// and at safe chunk/segment boundaries while preserving transfer_id and file_offset.
class TransferEngine {
public:
    static Result<UnifiedTransferResult> executeUpload(
        TcpSocket& tcp_sock,
        UdpSocket& udp_sock,
        const SocketAddress& udp_server_addr,
        const std::string& local_path,
        const std::string& remote_name,
        TransferMode mode,
        const TransferConfig& cfg,
        NetworkMonitor& monitor,
        AdaptiveEngine& adaptive,
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr);

    static Result<UnifiedTransferResult> executeDownload(
        TcpSocket& tcp_sock,
        UdpSocket& udp_sock,
        const SocketAddress& udp_server_addr,
        const std::string& remote_name,
        const std::string& local_dest_path,
        TransferMode mode,
        const TransferConfig& cfg,
        NetworkMonitor& monitor,
        AdaptiveEngine& adaptive,
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr);

private:
    static uint64_t generateTransferId();
};

} // namespace aifts
