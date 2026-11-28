#include "network/tcp_transport.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"

#include <algorithm>
#include <filesystem>

namespace aifts {

namespace {
constexpr size_t kMaxTcpPayloadSize = 16 * 1024 * 1024;
}

Status TcpTransport::sendFrame(TcpSocket& sock, TcpMsgType type, uint64_t transfer_id,
                               uint16_t flags, const std::vector<uint8_t>& payload) {
    TcpFrameHeader hdr{};
    hdr.type = type;
    hdr.flags = flags;
    hdr.transfer_id = transfer_id;
    hdr.payload_len = static_cast<uint32_t>(payload.size());
    auto hdr_bytes = wire::encodeTcpHeader(hdr);
    Status st = sock.sendAll(hdr_bytes.data(), hdr_bytes.size());
    if (!st) return st;
    if (!payload.empty()) {
        st = sock.sendAll(payload.data(), payload.size());
    }
    return st;
}

Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>> TcpTransport::recvFrame(TcpSocket& sock) {
    uint8_t raw_hdr[TCP_FRAME_HEADER_SIZE];
    Status st = sock.recvAll(raw_hdr, TCP_FRAME_HEADER_SIZE);
    if (!st) {
        return Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>>::Err(st.message, st.error_code);
    }

    TcpFrameHeader hdr{};
    if (!wire::decodeTcpHeader(raw_hdr, TCP_FRAME_HEADER_SIZE, hdr)) {
        return Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>>::Err("Invalid TCP frame header");
    }
    if (hdr.payload_len > kMaxTcpPayloadSize) {
        return Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>>::Err("TCP frame exceeds 16 MiB bound");
    }

    std::vector<uint8_t> payload(hdr.payload_len);
    if (hdr.payload_len > 0) {
        st = sock.recvAll(payload.data(), payload.size());
        if (!st) {
            return Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>>::Err(st.message, st.error_code);
        }
    }
    return Result<std::pair<TcpFrameHeader, std::vector<uint8_t>>>::Ok({hdr, std::move(payload)});
}

Result<TcpTransferResult> TcpTransport::clientUpload(
    TcpSocket& sock,
    const std::string& local_path,
    const std::string& remote_name,
    const TransferConfig& cfg,
    uint64_t transfer_id,
    uint64_t resume_offset,
    uint64_t max_segment_bytes,
    const std::string& expected_sha256,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<bool>* switch_requested) {
    ChunkReader reader;
    Status st = reader.open(local_path, cfg.tcp_chunk_size, cfg.io_buffer_size);
    if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

    const uint64_t file_size = reader.fileSize();
    if (resume_offset > file_size) {
        return Result<TcpTransferResult>::Err("Resume offset exceeds local file size");
    }

    std::string fname = remote_name.empty() ? std::filesystem::path(local_path).filename().string() : remote_name;

    std::vector<uint8_t> init_payload;
    wire::appendString(init_payload, fname);
    wire::appendU64(init_payload, file_size);
    wire::appendU32(init_payload, cfg.tcp_chunk_size);
    wire::appendU64(init_payload, resume_offset);
    wire::appendU64(init_payload, max_segment_bytes);
    wire::appendString(init_payload, expected_sha256);

    st = sendFrame(sock, TcpMsgType::UPLOAD_INIT, transfer_id, 0, init_payload);
    if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

    auto init_ack = recvFrame(sock);
    if (!init_ack) return Result<TcpTransferResult>::Err(init_ack.status.message, init_ack.status.error_code);
    if (init_ack.value.first.type == TcpMsgType::ERROR_MSG) {
        std::string err;
        size_t off = 0;
        wire::readString(init_ack.value.second.data(), init_ack.value.second.size(), off, err);
        return Result<TcpTransferResult>::Err("Server rejected upload: " + err);
    }
    if (init_ack.value.first.type != TcpMsgType::UPLOAD_INIT_ACK) {
        return Result<TcpTransferResult>::Err("Expected UPLOAD_INIT_ACK");
    }

    const uint64_t active_tid = init_ack.value.first.transfer_id;
    uint64_t confirmed_offset = resume_offset;
    {
        size_t off = 0;
        wire::readU64(init_ack.value.second.data(), init_ack.value.second.size(), off, confirmed_offset);
    }

    const uint64_t target_end = (max_segment_bytes > 0)
                                    ? std::min(file_size, confirmed_offset + max_segment_bytes)
                                    : file_size;

    uint64_t t_start_us = nowMicros();
    uint64_t cursor = confirmed_offset;
    uint32_t seq_num = static_cast<uint32_t>(confirmed_offset / cfg.tcp_chunk_size);
    uint32_t chunks_sent = 0;
    uint64_t seg_bytes_sent = 0;
    bool paused_early = false;

    std::vector<uint8_t> chunk_buf;
    std::vector<uint8_t> frame_payload;
    uint64_t last_cb_ms = nowMillis();

    while (cursor < target_end) {
        if (cancel_flag && cancel_flag->load()) {
            return Result<TcpTransferResult>::Err("Transfer cancelled by user");
        }
        if (switch_requested && switch_requested->load()) {
            paused_early = true;
            break;
        }

        size_t want = static_cast<size_t>(std::min<uint64_t>(cfg.tcp_chunk_size, target_end - cursor));
        auto r = reader.readAt(cursor, want, chunk_buf);
        if (!r) return Result<TcpTransferResult>::Err(r.status.message, r.status.error_code);
        if (r.value == 0) break;

        frame_payload.clear();
        frame_payload.reserve(12 + r.value);
        wire::appendU32(frame_payload, seq_num);
        wire::appendU64(frame_payload, cursor);
        wire::appendBytes(frame_payload, chunk_buf.data(), r.value);

        st = sendFrame(sock, TcpMsgType::DATA_CHUNK, active_tid, 0, frame_payload);
        if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

        cursor += r.value;
        seg_bytes_sent += r.value;
        seq_num++;
        chunks_sent++;

        uint64_t now_ms = nowMillis();
        if (on_progress && (now_ms - last_cb_ms >= 50 || cursor == target_end)) {
            last_cb_ms = now_ms;
            double elapsed_s = std::max(1e-6, static_cast<double>(nowMicros() - t_start_us) / 1e6);
            double speed_mbps = (static_cast<double>(seg_bytes_sent) * 8.0) / (elapsed_s * 1e6);

            TransferProgress prog;
            prog.transfer_id = active_tid;
            prog.filename = fname;
            prog.direction = TransferDirection::UPLOAD;
            prog.active_protocol = TransportProtocol::TCP;
            prog.state = TransferState::IN_PROGRESS;
            prog.file_size = file_size;
            prog.bytes_transferred = cursor;
            prog.total_chunks = computeChunkCount(file_size, cfg.tcp_chunk_size);
            prog.chunks_completed = computeChunkCount(cursor, cfg.tcp_chunk_size);
            prog.current_speed_mbps = speed_mbps;
            prog.avg_speed_mbps = speed_mbps;
            if (speed_mbps > 0.001 && file_size > cursor) {
                prog.eta_seconds = (static_cast<double>(file_size - cursor) * 8.0) / (speed_mbps * 1e6);
            }
            on_progress(prog);
        }
    }

    TcpTransferResult res;
    res.transfer_id = active_tid;
    res.bytes_transferred = seg_bytes_sent;
    res.total_bytes_at_end = cursor;
    res.chunks_transferred = chunks_sent;

    if (cursor < file_size || paused_early) {
        // Safe chunk-boundary pause (for adaptive switching or segmented streaming).
        std::vector<uint8_t> pause_payload;
        wire::appendU64(pause_payload, cursor);
        st = sendFrame(sock, TcpMsgType::PAUSE_SESSION, active_tid, 0, pause_payload);
        if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

        auto pack = recvFrame(sock);
        if (!pack || pack.value.first.type != TcpMsgType::PAUSE_ACK) {
            return Result<TcpTransferResult>::Err("Failed to receive PAUSE_ACK on TCP segment boundary");
        }
        res.paused_at_boundary = true;
    } else {
        // Entire file transferred; request server finalization & SHA-256 verification.
        std::vector<uint8_t> verify_payload;
        wire::appendU64(verify_payload, file_size);
        wire::appendString(verify_payload, expected_sha256);
        st = sendFrame(sock, TcpMsgType::VERIFY_REQ, active_tid, 0, verify_payload);
        if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

        auto vresp = recvFrame(sock);
        if (!vresp) return Result<TcpTransferResult>::Err(vresp.status.message, vresp.status.error_code);
        if (vresp.value.first.type == TcpMsgType::ERROR_MSG) {
            std::string err;
            size_t off = 0;
            wire::readString(vresp.value.second.data(), vresp.value.second.size(), off, err);
            return Result<TcpTransferResult>::Err("Server verification failed: " + err);
        }
        if (vresp.value.first.type != TcpMsgType::VERIFY_RESP) {
            return Result<TcpTransferResult>::Err("Expected VERIFY_RESP");
        }
        size_t off = 0;
        uint8_t ok_flag = 0;
        std::string server_sha;
        wire::readU8(vresp.value.second.data(), vresp.value.second.size(), off, ok_flag);
        wire::readString(vresp.value.second.data(), vresp.value.second.size(), off, server_sha);
        res.sha256_verified = (ok_flag != 0);
        res.sha256_hex = server_sha;
        if (!res.sha256_verified) {
            return Result<TcpTransferResult>::Err("Server reported SHA-256 verification mismatch");
        }
    }

    uint64_t t_end_us = nowMicros();
    res.duration_ms = std::max(0.001, static_cast<double>(t_end_us - t_start_us) / 1000.0);
    res.throughput_mbps = (static_cast<double>(seg_bytes_sent) * 8.0) / (res.duration_ms * 1000.0);
    return Result<TcpTransferResult>::Ok(res);
}

Result<TcpTransferResult> TcpTransport::clientDownload(
    TcpSocket& sock,
    const std::string& remote_name,
    const std::string& local_dest_path,
    const TransferConfig& cfg,
    uint64_t transfer_id,
    uint64_t resume_offset,
    uint64_t max_segment_bytes,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<bool>* switch_requested) {
    std::vector<uint8_t> init_payload;
    wire::appendString(init_payload, remote_name);
    wire::appendU32(init_payload, cfg.tcp_chunk_size);
    wire::appendU64(init_payload, resume_offset);
    wire::appendU64(init_payload, max_segment_bytes);

    Status st = sendFrame(sock, TcpMsgType::DOWNLOAD_INIT, transfer_id, 0, init_payload);
    if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

    auto init_ack = recvFrame(sock);
    if (!init_ack) return Result<TcpTransferResult>::Err(init_ack.status.message, init_ack.status.error_code);
    if (init_ack.value.first.type == TcpMsgType::ERROR_MSG) {
        std::string err;
        size_t off = 0;
        wire::readString(init_ack.value.second.data(), init_ack.value.second.size(), off, err);
        return Result<TcpTransferResult>::Err("Server rejected download: " + err);
    }
    if (init_ack.value.first.type != TcpMsgType::DOWNLOAD_INIT_ACK) {
        return Result<TcpTransferResult>::Err("Expected DOWNLOAD_INIT_ACK");
    }

    const uint64_t active_tid = init_ack.value.first.transfer_id;
    uint64_t file_size = 0;
    uint64_t confirmed_offset = 0;
    std::string server_sha256;
    {
        size_t off = 0;
        const auto& p = init_ack.value.second;
        if (!wire::readU64(p.data(), p.size(), off, file_size) ||
            !wire::readU64(p.data(), p.size(), off, confirmed_offset)) {
            return Result<TcpTransferResult>::Err("Malformed DOWNLOAD_INIT_ACK");
        }
        wire::readString(p.data(), p.size(), off, server_sha256);
    }

    std::string temp_path = local_dest_path + ".part";
    ChunkWriter writer;
    st = writer.open(local_dest_path, temp_path, file_size, cfg.tcp_chunk_size,
                     confirmed_offset > 0, cfg.io_buffer_size);
    if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

    uint64_t t_start_us = nowMicros();
    uint64_t cursor = confirmed_offset;
    uint64_t seg_bytes_recv = 0;
    uint32_t chunks_recv = 0;
    bool paused_at_boundary = false;
    uint64_t last_cb_ms = nowMillis();

    while (true) {
        if (cancel_flag && cancel_flag->load()) {
            return Result<TcpTransferResult>::Err("Download cancelled");
        }

        auto frame = recvFrame(sock);
        if (!frame) return Result<TcpTransferResult>::Err(frame.status.message, frame.status.error_code);

        const auto& hdr = frame.value.first;
        const auto& payload = frame.value.second;

        if (hdr.type == TcpMsgType::DATA_CHUNK) {
            size_t off = 0;
            uint32_t seq_num = 0;
            uint64_t chunk_offset = 0;
            if (!wire::readU32(payload.data(), payload.size(), off, seq_num) ||
                !wire::readU64(payload.data(), payload.size(), off, chunk_offset)) {
                return Result<TcpTransferResult>::Err("Malformed DATA_CHUNK frame");
            }
            size_t data_len = payload.size() - off;
            st = writer.writeAt(chunk_offset, payload.data() + off, data_len);
            if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

            cursor = std::max(cursor, chunk_offset + data_len);
            seg_bytes_recv += data_len;
            chunks_recv++;

            uint64_t now_ms = nowMillis();
            if (on_progress && (now_ms - last_cb_ms >= 50 || cursor == file_size)) {
                last_cb_ms = now_ms;
                double elapsed_s = std::max(1e-6, static_cast<double>(nowMicros() - t_start_us) / 1e6);
                double speed_mbps = (static_cast<double>(seg_bytes_recv) * 8.0) / (elapsed_s * 1e6);

                TransferProgress prog;
                prog.transfer_id = active_tid;
                prog.filename = remote_name;
                prog.direction = TransferDirection::DOWNLOAD;
                prog.active_protocol = TransportProtocol::TCP;
                prog.state = TransferState::IN_PROGRESS;
                prog.file_size = file_size;
                prog.bytes_transferred = cursor;
                prog.total_chunks = computeChunkCount(file_size, cfg.tcp_chunk_size);
                prog.chunks_completed = computeChunkCount(cursor, cfg.tcp_chunk_size);
                prog.current_speed_mbps = speed_mbps;
                prog.avg_speed_mbps = speed_mbps;
                if (speed_mbps > 0.001 && file_size > cursor) {
                    prog.eta_seconds = (static_cast<double>(file_size - cursor) * 8.0) / (speed_mbps * 1e6);
                }
                on_progress(prog);
            }

            if (switch_requested && switch_requested->load()) {
                // Ask server to stop after current boundary cleanly if not already finished.
            }
        } else if (hdr.type == TcpMsgType::PAUSE_SESSION) {
            writer.flush();
            writer.close();
            std::vector<uint8_t> ack_p;
            wire::appendU64(ack_p, cursor);
            sendFrame(sock, TcpMsgType::PAUSE_ACK, active_tid, 0, ack_p);
            paused_at_boundary = true;
            break;
        } else if (hdr.type == TcpMsgType::VERIFY_REQ) {
            size_t off = 0;
            uint64_t expected_sz = 0;
            std::string srv_sha;
            wire::readU64(payload.data(), payload.size(), off, expected_sz);
            wire::readString(payload.data(), payload.size(), off, srv_sha);
            if (!srv_sha.empty()) {
                server_sha256 = srv_sha;
            }
            if (cursor != file_size) {
                std::vector<uint8_t> resp_p;
                wire::appendU8(resp_p, 0);
                wire::appendString(resp_p, "");
                sendFrame(sock, TcpMsgType::VERIFY_RESP, active_tid, 0, resp_p);
                return Result<TcpTransferResult>::Err("Downloaded byte count mismatch");
            }
            st = writer.finalize();
            if (!st) return Result<TcpTransferResult>::Err(st.message, st.error_code);

            auto local_sha_res = Sha256::hashFile(local_dest_path, cfg.io_buffer_size);
            if (!local_sha_res) {
                return Result<TcpTransferResult>::Err(local_sha_res.status.message);
            }
            bool sha_ok = server_sha256.empty() || (local_sha_res.value == server_sha256);
            if (server_sha256.empty()) {
                server_sha256 = local_sha_res.value;
            }

            std::vector<uint8_t> resp_p;
            wire::appendU8(resp_p, sha_ok ? 1 : 0);
            wire::appendString(resp_p, local_sha_res.value);
            sendFrame(sock, TcpMsgType::VERIFY_RESP, active_tid, 0, resp_p);
            if (!sha_ok) {
                return Result<TcpTransferResult>::Err(
                    "TCP download SHA-256 mismatch: expected " + server_sha256 +
                    ", got " + local_sha_res.value);
            }
            break;
        } else if (hdr.type == TcpMsgType::ERROR_MSG) {
            std::string err;
            size_t off = 0;
            wire::readString(payload.data(), payload.size(), off, err);
            return Result<TcpTransferResult>::Err("Server download error: " + err);
        } else {
            return Result<TcpTransferResult>::Err("Unexpected frame type during TCP download");
        }
    }

    uint64_t t_end_us = nowMicros();
    TcpTransferResult res;
    res.transfer_id = active_tid;
    res.bytes_transferred = seg_bytes_recv;
    res.total_bytes_at_end = cursor;
    res.chunks_transferred = chunks_recv;
    res.paused_at_boundary = paused_at_boundary;
    res.sha256_verified = !paused_at_boundary;
    res.sha256_hex = server_sha256;
    res.duration_ms = std::max(0.001, static_cast<double>(t_end_us - t_start_us) / 1000.0);
    res.throughput_mbps = (static_cast<double>(seg_bytes_recv) * 8.0) / (res.duration_ms * 1000.0);
    return Result<TcpTransferResult>::Ok(res);
}

Status TcpTransport::serverHandleUpload(
    TcpSocket& sock,
    const TcpFrameHeader& init_hdr,
    const std::vector<uint8_t>& init_payload,
    SessionManager& sessions,
    const TransferConfig& cfg) {
    size_t off = 0;
    std::string raw_name;
    uint64_t file_size = 0;
    uint32_t chunk_size = cfg.tcp_chunk_size;
    uint64_t resume_offset = 0;
    uint64_t max_seg = 0;
    std::string expected_sha;

    if (!wire::readString(init_payload.data(), init_payload.size(), off, raw_name) ||
        !wire::readU64(init_payload.data(), init_payload.size(), off, file_size) ||
        !wire::readU32(init_payload.data(), init_payload.size(), off, chunk_size) ||
        !wire::readU64(init_payload.data(), init_payload.size(), off, resume_offset)) {
        std::vector<uint8_t> err;
        wire::appendString(err, "Malformed UPLOAD_INIT");
        return sendFrame(sock, TcpMsgType::ERROR_MSG, init_hdr.transfer_id, 0, err);
    }
    wire::readU64(init_payload.data(), init_payload.size(), off, max_seg);
    wire::readString(init_payload.data(), init_payload.size(), off, expected_sha);

    auto sess = sessions.createOrResumeUploadSession(
        init_hdr.transfer_id, raw_name, file_size, chunk_size,
        resume_offset, TransportProtocol::TCP, expected_sha);

    std::lock_guard<std::mutex> io_lock(sess->io_mutex);
    ChunkWriter writer;
    Status st = writer.open(sess->final_path, sess->temp_path, sess->file_size,
                            sess->chunk_size, resume_offset > 0, cfg.io_buffer_size);
    if (!st) {
        std::vector<uint8_t> err;
        wire::appendString(err, st.message);
        return sendFrame(sock, TcpMsgType::ERROR_MSG, sess->transfer_id, 0, err);
    }

    std::vector<uint8_t> ack_p;
    wire::appendU64(ack_p, resume_offset);
    st = sendFrame(sock, TcpMsgType::UPLOAD_INIT_ACK, sess->transfer_id, 0, ack_p);
    if (!st) return st;

    uint64_t cursor = resume_offset;
    while (true) {
        auto frame = recvFrame(sock);
        if (!frame) {
            sessions.markPaused(sess->transfer_id, cursor);
            return frame.status;
        }
        const auto& hdr = frame.value.first;
        const auto& payload = frame.value.second;

        if (hdr.type == TcpMsgType::DATA_CHUNK) {
            size_t p_off = 0;
            uint32_t seq_num = 0;
            uint64_t chunk_offset = 0;
            if (!wire::readU32(payload.data(), payload.size(), p_off, seq_num) ||
                !wire::readU64(payload.data(), payload.size(), p_off, chunk_offset)) {
                return Status::Err("Malformed DATA_CHUNK on server");
            }
            size_t data_len = payload.size() - p_off;
            st = writer.writeAt(chunk_offset, payload.data() + p_off, data_len);
            if (!st) return st;
            cursor = std::max(cursor, chunk_offset + data_len);
            sess->confirmed_offset = cursor;
        } else if (hdr.type == TcpMsgType::PAUSE_SESSION) {
            writer.flush();
            writer.close();
            sessions.markPaused(sess->transfer_id, cursor);
            std::vector<uint8_t> pack;
            wire::appendU64(pack, cursor);
            return sendFrame(sock, TcpMsgType::PAUSE_ACK, sess->transfer_id, 0, pack);
        } else if (hdr.type == TcpMsgType::VERIFY_REQ) {
            size_t p_off = 0;
            uint64_t expected_total = 0;
            std::string client_sha;
            wire::readU64(payload.data(), payload.size(), p_off, expected_total);
            wire::readString(payload.data(), payload.size(), p_off, client_sha);

            st = writer.finalize();
            if (!st) {
                sessions.markFailed(sess->transfer_id);
                std::vector<uint8_t> err;
                wire::appendString(err, st.message);
                return sendFrame(sock, TcpMsgType::ERROR_MSG, sess->transfer_id, 0, err);
            }

            bool size_ok = (cursor == sess->file_size);
            auto actual_sha_res = Sha256::hashFile(sess->final_path, cfg.io_buffer_size);
            if (!actual_sha_res) {
                sessions.markFailed(sess->transfer_id);
                std::vector<uint8_t> err;
                wire::appendString(err, actual_sha_res.status.message);
                return sendFrame(sock, TcpMsgType::ERROR_MSG, sess->transfer_id, 0, err);
            }
            const std::string& expected = !client_sha.empty() ? client_sha : sess->expected_sha256;
            bool sha_ok = expected.empty() || (actual_sha_res.value == expected);
            bool verified = size_ok && sha_ok;

            if (verified) {
                sess->expected_sha256 = actual_sha_res.value;
                sessions.markCompleted(sess->transfer_id, cursor);
            } else {
                sessions.markFailed(sess->transfer_id);
            }
            std::vector<uint8_t> vresp;
            wire::appendU8(vresp, verified ? 1 : 0);
            wire::appendString(vresp, actual_sha_res.value);
            AIFTS_LOG_INFO("Server", "TCP upload " + std::string(verified ? "verified" : "FAILED SHA-256") +
                                         ": " + sess->filename + " (" + formatBytes(sess->file_size) +
                                         ", sha256=" + actual_sha_res.value.substr(0, 12) + "...)");
            return sendFrame(sock, TcpMsgType::VERIFY_RESP, sess->transfer_id, 0, vresp);
        } else {
            return Status::Err("Unexpected frame during TCP server upload");
        }
    }
}

Status TcpTransport::serverHandleDownload(
    TcpSocket& sock,
    const TcpFrameHeader& init_hdr,
    const std::vector<uint8_t>& init_payload,
    SessionManager& sessions,
    const TransferConfig& cfg) {
    size_t off = 0;
    std::string raw_name;
    uint32_t chunk_size = cfg.tcp_chunk_size;
    uint64_t resume_offset = 0;
    uint64_t max_seg = 0;

    if (!wire::readString(init_payload.data(), init_payload.size(), off, raw_name) ||
        !wire::readU32(init_payload.data(), init_payload.size(), off, chunk_size) ||
        !wire::readU64(init_payload.data(), init_payload.size(), off, resume_offset)) {
        std::vector<uint8_t> err;
        wire::appendString(err, "Malformed DOWNLOAD_INIT");
        return sendFrame(sock, TcpMsgType::ERROR_MSG, init_hdr.transfer_id, 0, err);
    }
    wire::readU64(init_payload.data(), init_payload.size(), off, max_seg);

    auto sess_res = sessions.createOrResumeDownloadSession(
        init_hdr.transfer_id, raw_name, chunk_size, resume_offset, TransportProtocol::TCP);
    if (!sess_res) {
        std::vector<uint8_t> err;
        wire::appendString(err, sess_res.status.message);
        return sendFrame(sock, TcpMsgType::ERROR_MSG, init_hdr.transfer_id, 0, err);
    }
    auto sess = sess_res.value;

    ChunkReader reader;
    Status st = reader.open(sess->final_path, chunk_size, cfg.io_buffer_size);
    if (!st) {
        std::vector<uint8_t> err;
        wire::appendString(err, st.message);
        return sendFrame(sock, TcpMsgType::ERROR_MSG, sess->transfer_id, 0, err);
    }

    if (sess->expected_sha256.empty()) {
        auto hres = Sha256::hashFile(sess->final_path, cfg.io_buffer_size);
        if (hres) {
            sess->expected_sha256 = hres.value;
        }
    }

    std::vector<uint8_t> ack_p;
    wire::appendU64(ack_p, sess->file_size);
    wire::appendU64(ack_p, resume_offset);
    wire::appendString(ack_p, sess->expected_sha256);
    st = sendFrame(sock, TcpMsgType::DOWNLOAD_INIT_ACK, sess->transfer_id, 0, ack_p);
    if (!st) return st;

    const uint64_t target_end = (max_seg > 0)
                                    ? std::min(sess->file_size, resume_offset + max_seg)
                                    : sess->file_size;

    uint64_t cursor = resume_offset;
    uint32_t seq_num = static_cast<uint32_t>(resume_offset / chunk_size);
    std::vector<uint8_t> chunk_buf;
    std::vector<uint8_t> frame_payload;

    while (cursor < target_end) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(chunk_size, target_end - cursor));
        auto r = reader.readAt(cursor, want, chunk_buf);
        if (!r) return r.status;
        if (r.value == 0) break;

        frame_payload.clear();
        frame_payload.reserve(12 + r.value);
        wire::appendU32(frame_payload, seq_num);
        wire::appendU64(frame_payload, cursor);
        wire::appendBytes(frame_payload, chunk_buf.data(), r.value);

        st = sendFrame(sock, TcpMsgType::DATA_CHUNK, sess->transfer_id, 0, frame_payload);
        if (!st) {
            sessions.markPaused(sess->transfer_id, cursor);
            return st;
        }
        cursor += r.value;
        seq_num++;
        sess->confirmed_offset = cursor;
    }

    if (cursor < sess->file_size) {
        std::vector<uint8_t> p_payload;
        wire::appendU64(p_payload, cursor);
        st = sendFrame(sock, TcpMsgType::PAUSE_SESSION, sess->transfer_id, 0, p_payload);
        if (!st) return st;
        auto pack = recvFrame(sock);
        if (!pack || pack.value.first.type != TcpMsgType::PAUSE_ACK) {
            return Status::Err("Missing client PAUSE_ACK during TCP download");
        }
        sessions.markPaused(sess->transfer_id, cursor);
        return Status::Ok();
    }

    std::vector<uint8_t> verify_p;
    wire::appendU64(verify_p, sess->file_size);
    wire::appendString(verify_p, sess->expected_sha256);
    st = sendFrame(sock, TcpMsgType::VERIFY_REQ, sess->transfer_id, 0, verify_p);
    if (!st) return st;

    auto vresp = recvFrame(sock);
    if (!vresp || vresp.value.first.type != TcpMsgType::VERIFY_RESP) {
        return Status::Err("Missing client VERIFY_RESP");
    }
    sessions.markCompleted(sess->transfer_id, sess->file_size);
    AIFTS_LOG_INFO("Server", "TCP download complete: " + sess->filename + " (" +
                                 formatBytes(sess->file_size) + ", tid=" +
                                 std::to_string(sess->transfer_id) + ")");
    return Status::Ok();
}

} // namespace aifts
