#pragma once

#include "common/protocol.hpp"
#include "common/types.hpp"
#include "network/socket.hpp"
#include "network/tcp_transport.hpp"
#include "network/udp_transport.hpp"
#include "transfer/session_manager.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace aifts {

struct ServerConfig {
    std::string bind_ip{"0.0.0.0"};
    uint16_t tcp_port{9000};
    uint16_t udp_port{9001};
    std::string storage_dir{"transfers/server_storage"};
    TransferConfig transfer_cfg{};
};

/// Multi-threaded TCP + UDP server supporting concurrent clients,
/// chunked TCP transfers, and demultiplexed Reliable UDP transfers.
class TransferServer {
public:
    explicit TransferServer(ServerConfig cfg = {});
    ~TransferServer();

    TransferServer(const TransferServer&) = delete;
    TransferServer& operator=(const TransferServer&) = delete;

    Status start();
    void stop();

    bool isRunning() const { return running_.load(); }
    uint16_t tcpPort() const { return tcp_listener_.boundPort(); }
    uint16_t udpPort() const { return udp_socket_.boundPort(); }
    size_t activeTcpClients() const { return active_tcp_clients_.load(); }
    size_t activeUdpSessions() const;
    uint64_t udpPacketsHandled() const { return udp_packets_handled_.load(); }
    const ServerConfig& config() const { return cfg_; }
    SessionManager& sessions() { return sessions_; }
    const SessionManager& sessions() const { return sessions_; }

private:
    void tcpAcceptLoop();
    void handleTcpClient(TcpSocket client);
    void udpRecvLoop();
    void cleanupFinishedUdpThreads();

    ServerConfig cfg_;
    SessionManager sessions_;
    TcpListener tcp_listener_;
    UdpSocket udp_socket_;

    std::atomic<bool> running_{false};
    std::atomic<size_t> active_tcp_clients_{0};
    std::atomic<uint64_t> udp_packets_handled_{0};

    std::thread tcp_accept_thread_;
    std::thread udp_recv_thread_;

    std::mutex client_threads_mutex_;
    std::vector<std::thread> client_threads_;

    mutable std::mutex udp_channels_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<DemuxedUdpChannel>> udp_channels_;
    std::vector<std::thread> udp_worker_threads_;
};

} // namespace aifts
