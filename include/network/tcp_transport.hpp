#pragma once

#include "common/protocol.hpp"
#include "common/types.hpp"
#include "network/socket.hpp"
#include "transfer/chunk_manager.hpp"
#include "transfer/session_manager.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace aifts {

using ProgressCallback = std::function<void(const TransferProgress&)>;

struct TcpTransferResult {
    uint64_t transfer_id{0};
    uint64_t bytes_transferred{0};
    uint64_t total_bytes_at_end{0};
    uint32_t chunks_transferred{0};
    double duration_ms{0.0};
    double throughput_mbps{0.0};
    bool paused_at_boundary{false};
    bool sha256_verified{false};
    std::string sha256_hex;
};

/// Reliable TCP chunked file transport (Module C).
/// Uses length-prefixed framing over a connected TcpSocket to stream binary chunks
/// with constant memory usage and segment-boundary pause support for adaptive switching.
class TcpTransport {
public:
    static Status sendFrame(TcpSocket& sock, TcpMsgType type, uint64_t transfer_id,
                            uint16_t flags, const std::vector<uint8_t>& payload);

    static Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>> recvFrame(TcpSocket& sock);

    /// Client-side upload over an already-connected TCP control/data socket.
    /// If max_segment_bytes > 0, transfers at most max_segment_bytes and pauses cleanly at chunk boundary.
    static Result<TcpTransferResult> clientUpload(
        TcpSocket& sock,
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

    /// Client-side download over an already-connected TCP control/data socket.
    static Result<TcpTransferResult> clientDownload(
        TcpSocket& sock,
        const std::string& remote_name,
        const std::string& local_dest_path,
        const TransferConfig& cfg,
        uint64_t transfer_id = 0,
        uint64_t resume_offset = 0,
        uint64_t max_segment_bytes = 0,
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr,
        std::atomic<bool>* switch_requested = nullptr);

    /// Server-side handler for UPLOAD_INIT frame (receives chunks until VERIFY_REQ or PAUSE_SESSION).
    static Status serverHandleUpload(
        TcpSocket& sock,
        const TcpFrameHeader& init_hdr,
        const std::vector<uint8_t>& init_payload,
        SessionManager& sessions,
        const TransferConfig& cfg);

    /// Server-side handler for DOWNLOAD_INIT frame (streams chunks until segment end or EOF).
    static Status serverHandleDownload(
        TcpSocket& sock,
        const TcpFrameHeader& init_hdr,
        const std::vector<uint8_t>& init_payload,
        SessionManager& sessions,
        const TransferConfig& cfg);
};

} // namespace aifts
