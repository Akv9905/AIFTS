#pragma once

#include "adaptive/adaptive_engine.hpp"
#include "analytics/metrics_collector.hpp"
#include "common/protocol.hpp"
#include "common/types.hpp"
#include "network/network_monitor.hpp"
#include "network/socket.hpp"
#include "network/tcp_transport.hpp"
#include "network/udp_transport.hpp"
#include "transfer/session_manager.hpp"
#include "transfer/transfer_engine.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace aifts {

/// High-level client API supporting TCP & UDP connectivity, RTT probing,
/// remote file listing, and chunked file upload/download.
class TransferClient {
public:
    explicit TransferClient(TransferConfig cfg = {});
    ~TransferClient();

    TransferClient(const TransferClient&) = delete;
    TransferClient& operator=(const TransferClient&) = delete;

    Status connect(const std::string& host, uint16_t tcp_port, uint16_t udp_port = 0);
    Status connectUdpOnly(const std::string& host, uint16_t udp_port);
    void disconnect();

    bool isTcpConnected() const { return tcp_connected_; }
    bool isUdpReady() const { return udp_ready_; }
    uint16_t serverUdpPort() const { return server_udp_port_; }
    const std::string& serverHost() const { return host_; }
    TransferConfig& config() { return cfg_; }
    const TransferConfig& config() const { return cfg_; }
    NetworkMonitor& networkMonitor() { return monitor_; }
    const NetworkMonitor& networkMonitor() const { return monitor_; }
    AdaptiveEngine& adaptiveEngine() { return adaptive_; }
    const AdaptiveEngine& adaptiveEngine() const { return adaptive_; }
    MetricsCollector& metricsCollector() { return metrics_; }
    const MetricsCollector& metricsCollector() const { return metrics_; }
    NetworkSnapshot latestNetworkSnapshot() const { return monitor_.latestSnapshot(); }

    Result<double> pingTcp();
    Result<std::vector<uint8_t>> echoTcp(const std::vector<uint8_t>& payload);
    Result<double> pingUdp(uint32_t seq = 1, int timeout_ms = 1000);
    Result<std::vector<uint8_t>> echoUdp(const std::vector<uint8_t>& payload, int timeout_ms = 1000);

    Result<std::vector<RemoteFileInfo>> listRemoteFiles();

    Result<TcpTransferResult> uploadFileTcp(
        const std::string& local_path,
        const std::string& remote_name = "",
        ProgressCallback on_progress = nullptr);

    Result<TcpTransferResult> downloadFileTcp(
        const std::string& remote_name,
        const std::string& local_dest_path,
        ProgressCallback on_progress = nullptr);

    Result<UdpTransferResult> uploadFileUdp(
        const std::string& local_path,
        const std::string& remote_name = "",
        ProgressCallback on_progress = nullptr);

    Result<UdpTransferResult> downloadFileUdp(
        const std::string& remote_name,
        const std::string& local_dest_path,
        ProgressCallback on_progress = nullptr);

    /// Unified transfer entrypoint supporting TCP_ONLY, UDP_ONLY, and ADAPTIVE modes.
    Result<UnifiedTransferResult> uploadFile(
        const std::string& local_path,
        TransferMode mode = TransferMode::ADAPTIVE,
        const std::string& remote_name = "",
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr);

    Result<UnifiedTransferResult> downloadFile(
        const std::string& remote_name,
        const std::string& local_dest_path,
        TransferMode mode = TransferMode::ADAPTIVE,
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr);

    /// Runs a real comparative benchmark (TCP_ONLY vs UDP_ONLY vs ADAPTIVE) for local_path,
    /// recording measured analytics in MetricsCollector.
    Result<std::vector<UnifiedTransferResult>> runBenchmarkSuite(
        const std::string& local_path,
        const std::string& network_label = "live",
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr);

private:
    TransferConfig cfg_;
    std::string host_;
    uint16_t server_tcp_port_{0};
    uint16_t server_udp_port_{0};

    TcpSocket tcp_sock_;
    UdpSocket udp_sock_;
    SocketAddress udp_server_addr_{};
    NetworkMonitor monitor_;
    AdaptiveEngine adaptive_;
    MetricsCollector metrics_;

    bool tcp_connected_{false};
    bool udp_ready_{false};
};

} // namespace aifts
