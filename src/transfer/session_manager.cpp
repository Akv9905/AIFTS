#include "transfer/session_manager.hpp"
#include "transfer/chunk_manager.hpp"

#include <algorithm>
#include <filesystem>

namespace aifts {

SessionManager::SessionManager(std::string storage_dir)
    : storage_dir_(std::move(storage_dir)) {
    std::error_code ec;
    std::filesystem::create_directories(storage_dir_, ec);
    // Seed ID counter using current wall clock to avoid collisions across server restarts.
    id_counter_.store((wallMillis() << 16) | 1ULL);
}

uint64_t SessionManager::nextTransferId() {
    uint64_t id = id_counter_.fetch_add(1);
    return id == 0 ? id_counter_.fetch_add(1) : id;
}

std::shared_ptr<TransferSession> SessionManager::createOrResumeUploadSession(
    uint64_t requested_id,
    const std::string& raw_filename,
    uint64_t file_size,
    uint32_t chunk_size,
    uint64_t resume_offset,
    TransportProtocol proto,
    const std::string& expected_sha256) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (requested_id != 0) {
        auto it = sessions_.find(requested_id);
        if (it != sessions_.end()) {
            auto& sess = it->second;
            if (sess->last_protocol != proto) {
                sess->protocol_switches++;
            }
            sess->last_protocol = proto;
            sess->chunk_size = chunk_size > 0 ? chunk_size : sess->chunk_size;
            sess->state = TransferState::IN_PROGRESS;
            sess->updated_ms = nowMillis();
            if (!expected_sha256.empty()) {
                sess->expected_sha256 = expected_sha256;
            }
            return sess;
        }
    }

    uint64_t tid = (requested_id != 0) ? requested_id : nextTransferId();
    std::string safe_name = sanitizeFilename(raw_filename);
    auto sess = std::make_shared<TransferSession>();
    sess->transfer_id = tid;
    sess->filename = safe_name;
    sess->final_path = (std::filesystem::path(storage_dir_) / safe_name).string();
    sess->temp_path = (std::filesystem::path(storage_dir_) / (".aifts_" + std::to_string(tid) + "_" + safe_name + ".part")).string();
    sess->direction = TransferDirection::UPLOAD;
    sess->last_protocol = proto;
    sess->file_size = file_size;
    sess->chunk_size = chunk_size;
    sess->confirmed_offset = resume_offset;
    sess->expected_sha256 = expected_sha256;
    sess->state = TransferState::IN_PROGRESS;
    sess->created_ms = nowMillis();
    sess->updated_ms = sess->created_ms;
    sessions_[tid] = sess;
    return sess;
}

Result<std::shared_ptr<TransferSession>> SessionManager::createOrResumeDownloadSession(
    uint64_t requested_id,
    const std::string& raw_filename,
    uint32_t chunk_size,
    uint64_t resume_offset,
    TransportProtocol proto) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (requested_id != 0) {
        auto it = sessions_.find(requested_id);
        if (it != sessions_.end()) {
            auto& sess = it->second;
            if (sess->last_protocol != proto) {
                sess->protocol_switches++;
            }
            sess->last_protocol = proto;
            sess->chunk_size = chunk_size > 0 ? chunk_size : sess->chunk_size;
            sess->confirmed_offset = resume_offset;
            sess->state = TransferState::IN_PROGRESS;
            sess->updated_ms = nowMillis();
            return Result<std::shared_ptr<TransferSession>>::Ok(sess);
        }
    }

    std::string safe_name = sanitizeFilename(raw_filename);
    std::filesystem::path fpath = std::filesystem::path(storage_dir_) / safe_name;
    std::error_code ec;
    if (!std::filesystem::exists(fpath, ec) || !std::filesystem::is_regular_file(fpath, ec)) {
        return Result<std::shared_ptr<TransferSession>>::Err("Requested file not found on server: " + safe_name);
    }

    uint64_t file_size = std::filesystem::file_size(fpath, ec);
    if (ec) {
        return Result<std::shared_ptr<TransferSession>>::Err("Cannot inspect file size: " + ec.message());
    }
    if (resume_offset > file_size) {
        return Result<std::shared_ptr<TransferSession>>::Err("Invalid resume offset beyond file size");
    }

    uint64_t tid = (requested_id != 0) ? requested_id : nextTransferId();
    auto sess = std::make_shared<TransferSession>();
    sess->transfer_id = tid;
    sess->filename = safe_name;
    sess->final_path = fpath.string();
    sess->direction = TransferDirection::DOWNLOAD;
    sess->last_protocol = proto;
    sess->file_size = file_size;
    sess->chunk_size = chunk_size;
    sess->confirmed_offset = resume_offset;
    sess->state = TransferState::IN_PROGRESS;
    sess->created_ms = nowMillis();
    sess->updated_ms = sess->created_ms;
    sessions_[tid] = sess;
    return Result<std::shared_ptr<TransferSession>>::Ok(sess);
}

std::shared_ptr<TransferSession> SessionManager::findSession(uint64_t transfer_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(transfer_id);
    return (it != sessions_.end()) ? it->second : nullptr;
}

void SessionManager::markPaused(uint64_t transfer_id, uint64_t confirmed_offset) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(transfer_id);
    if (it != sessions_.end()) {
        it->second->confirmed_offset = confirmed_offset;
        it->second->state = TransferState::PAUSED_SWITCHING;
        it->second->updated_ms = nowMillis();
    }
}

void SessionManager::markCompleted(uint64_t transfer_id, uint64_t confirmed_offset) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(transfer_id);
    if (it != sessions_.end()) {
        it->second->confirmed_offset = confirmed_offset;
        it->second->state = TransferState::COMPLETED;
        it->second->updated_ms = nowMillis();
    }
}

void SessionManager::markFailed(uint64_t transfer_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(transfer_id);
    if (it != sessions_.end()) {
        it->second->state = TransferState::FAILED;
        it->second->updated_ms = nowMillis();
    }
}

std::vector<RemoteFileInfo> SessionManager::listStoredFiles() const {
    std::vector<RemoteFileInfo> result;
    std::error_code ec;
    if (!std::filesystem::exists(storage_dir_, ec)) {
        return result;
    }
    for (const auto& entry : std::filesystem::directory_iterator(storage_dir_, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string name = entry.path().filename().string();
        if (name.rfind(".aifts_", 0) == 0) continue; // Hide incomplete temp files
        result.push_back(RemoteFileInfo{name, entry.file_size(ec), ""});
    }
    std::sort(result.begin(), result.end(),
              [](const RemoteFileInfo& a, const RemoteFileInfo& b) { return a.filename < b.filename; });
    return result;
}

std::vector<TransferProgress> SessionManager::snapshotSessions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TransferProgress> out;
    out.reserve(sessions_.size());
    for (const auto& [id, s] : sessions_) {
        TransferProgress p;
        p.transfer_id = s->transfer_id;
        p.filename = s->filename;
        p.direction = s->direction;
        p.active_protocol = s->last_protocol;
        p.state = s->state;
        p.file_size = s->file_size;
        p.bytes_transferred = s->confirmed_offset;
        p.total_chunks = computeChunkCount(s->file_size, s->chunk_size);
        p.chunks_completed = s->chunk_size > 0
                                 ? static_cast<uint32_t>((s->confirmed_offset + s->chunk_size - 1) / s->chunk_size)
                                 : 0;
        p.protocol_switches = s->protocol_switches;
        p.sha256_hex = s->expected_sha256;
        out.push_back(std::move(p));
    }
    return out;
}

} // namespace aifts
