#pragma once

#include "common/types.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace aifts {

struct RemoteFileInfo {
    std::string filename;
    uint64_t file_size{0};
    std::string sha256_hex;
};

/// Persistent per-transfer session record maintained by the server across
/// TCP/UDP segments and resumable connections.
struct TransferSession {
    uint64_t transfer_id{0};
    std::string filename;
    std::string final_path;
    std::string temp_path;
    TransferDirection direction{TransferDirection::UPLOAD};
    TransportProtocol last_protocol{TransportProtocol::TCP};
    uint64_t file_size{0};
    uint32_t chunk_size{65536};
    uint64_t confirmed_offset{0};
    std::string expected_sha256;
    TransferState state{TransferState::IN_PROGRESS};
    uint64_t created_ms{0};
    uint64_t updated_ms{0};
    uint32_t protocol_switches{0};
    std::mutex io_mutex;
};

/// Thread-safe registry of active, paused, and completed transfer sessions.
class SessionManager {
public:
    explicit SessionManager(std::string storage_dir);

    /// Allocates a unique non-zero 64-bit transfer ID.
    uint64_t nextTransferId();

    /// Creates or retrieves an upload session. When requested_id != 0 and session exists,
    /// resumes cleanly from the requested/confirmed offset (used when switching TCP <-> UDP).
    std::shared_ptr<TransferSession> createOrResumeUploadSession(
        uint64_t requested_id,
        const std::string& raw_filename,
        uint64_t file_size,
        uint32_t chunk_size,
        uint64_t resume_offset,
        TransportProtocol proto,
        const std::string& expected_sha256 = "");

    /// Creates or retrieves a download session.
    Result<std::shared_ptr<TransferSession>> createOrResumeDownloadSession(
        uint64_t requested_id,
        const std::string& raw_filename,
        uint32_t chunk_size,
        uint64_t resume_offset,
        TransportProtocol proto);

    std::shared_ptr<TransferSession> findSession(uint64_t transfer_id) const;
    void markPaused(uint64_t transfer_id, uint64_t confirmed_offset);
    void markCompleted(uint64_t transfer_id, uint64_t confirmed_offset);
    void markFailed(uint64_t transfer_id);

    std::vector<RemoteFileInfo> listStoredFiles() const;
    std::vector<TransferProgress> snapshotSessions() const;
    const std::string& storageDir() const { return storage_dir_; }

private:
    std::string storage_dir_;
    mutable std::mutex mutex_;
    std::atomic<uint64_t> id_counter_{1};
    std::unordered_map<uint64_t, std::shared_ptr<TransferSession>> sessions_;
};

} // namespace aifts
