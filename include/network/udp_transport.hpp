#pragma once

#include "common/protocol.hpp"
#include "common/types.hpp"
#include "network/socket.hpp"
#include "network/tcp_transport.hpp"
#include "transfer/chunk_manager.hpp"
#include "transfer/session_manager.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace aifts {

/// Abstract datagram channel allowing Reliable UDP sender/receiver logic to operate identically
/// over a direct client UdpSocket or a server-side demultiplexed per-session packet queue.
class IUdpChannel {
public:
    virtual ~IUdpChannel() = default;
    virtual Status sendPacket(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len) = 0;
    virtual Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>> recvPacket(int timeout_ms) = 0;
};

/// Direct client-side UDP channel bound to a peer SocketAddress.
class DirectUdpChannel : public IUdpChannel {
public:
    DirectUdpChannel(UdpSocket& sock, const SocketAddress& peer);
    Status sendPacket(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len) override;
    Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>> recvPacket(int timeout_ms) override;

private:
    UdpSocket& sock_;
    SocketAddress peer_;
    std::vector<uint8_t> rx_buf_;
};

/// Thread-safe incoming packet queue fed by TransferServer's UDP demultiplexer.
class DemuxedUdpChannel : public IUdpChannel {
public:
    DemuxedUdpChannel(UdpSocket& server_sock, const SocketAddress& peer);

    void enqueue(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len);
    void close();

    Status sendPacket(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len) override;
    Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>> recvPacket(int timeout_ms) override;

private:
    UdpSocket& server_sock_;
    SocketAddress peer_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::pair<UdpPacketHeader, std::vector<uint8_t>>> queue_;
    bool closed_{false};
};

struct UdpTransferResult {
    uint64_t transfer_id{0};
    uint64_t bytes_transferred{0};
    uint64_t total_bytes_at_end{0};
    uint32_t packets_sent{0};
    uint32_t packets_acked{0};
    uint64_t retransmissions{0};
    uint64_t duplicate_packets{0};
    uint64_t out_of_order_packets{0};
    double duration_ms{0.0};
    double throughput_mbps{0.0};
    double final_srtt_ms{0.0};
    double final_rto_ms{0.0};
    double final_cwnd{0.0};
    bool paused_at_boundary{false};
    bool sha256_verified{false};
    std::string sha256_hex;
};

/// Application-layer Reliable UDP (RUDP) engine (Modules B, D, G).
/// Implements sequence numbers, cumulative + 64-bit Selective ACK (SACK),
/// adaptive RFC 6298 RTO with Karn's algorithm, AIMD congestion control,
/// fast retransmit on 3 duplicate ACKs, duplicate detection, and out-of-order reconstruction.
class UdpTransport {
public:
    static Result<UdpTransferResult> clientUpload(
        UdpSocket& sock,
        const SocketAddress& server_addr,
        const std::string& local_path,
        const std::string& remote_name,
        const TransferConfig& cfg,
        uint64_t transfer_id = 0,
        uint64_t resume_offset = 0,
        uint64_t max_segment_bytes = 0,
        const std::string& expected_sha256 = "",
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr,
        std::atomic<bool>* switch_requested = nullptr);

    static Result<UdpTransferResult> clientDownload(
        UdpSocket& sock,
        const SocketAddress& server_addr,
        const std::string& remote_name,
        const std::string& local_dest_path,
        const TransferConfig& cfg,
        uint64_t transfer_id = 0,
        uint64_t resume_offset = 0,
        uint64_t max_segment_bytes = 0,
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr,
        std::atomic<bool>* switch_requested = nullptr);

    static Status serverHandleSession(
        std::shared_ptr<DemuxedUdpChannel> channel,
        const UdpPacketHeader& syn_hdr,
        const std::vector<uint8_t>& syn_payload,
        SessionManager& sessions,
        const TransferConfig& cfg);

    /// Core sliding-window sender shared by upload client and download server.
    static Result<UdpTransferResult> runSenderSegment(
        IUdpChannel& channel,
        uint64_t transfer_id,
        const std::string& display_name,
        TransferDirection dir,
        ChunkReader& reader,
        uint64_t base_offset,
        uint64_t end_offset,
        uint32_t pkt_payload_size,
        const TransferConfig& cfg,
        const std::string& expected_sha256,
        bool final_segment,
        ProgressCallback on_progress,
        std::atomic<bool>* cancel_flag,
        std::atomic<bool>* switch_requested);

    /// Core reordering + SACK receiver shared by upload server and download client.
    static Result<UdpTransferResult> runReceiverSegment(
        IUdpChannel& channel,
        uint64_t transfer_id,
        const std::string& display_name,
        TransferDirection dir,
        ChunkWriter& writer,
        uint64_t base_offset,
        uint64_t expected_segment_bytes,
        uint64_t total_file_size,
        uint32_t pkt_payload_size,
        const TransferConfig& cfg,
        const std::string& expected_sha256,
        bool final_segment,
        ProgressCallback on_progress,
        std::atomic<bool>* cancel_flag);
};

} // namespace aifts
