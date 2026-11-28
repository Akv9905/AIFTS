#include "network/udp_transport.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>

namespace aifts {

namespace {

struct InFlightSlot {
    uint32_t seq{0};
    uint64_t file_offset{0};
    std::vector<uint8_t> data;
    uint64_t last_sent_us{0};
    uint32_t send_count{0};
    uint32_t dup_sack_hits{0};
    bool acked{false};
};

} // namespace

// --- DirectUdpChannel ---

DirectUdpChannel::DirectUdpChannel(UdpSocket& sock, const SocketAddress& peer)
    : sock_(sock), peer_(peer), rx_buf_(65536) {}

Status DirectUdpChannel::sendPacket(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len) {
    auto encoded = wire::encodeUdpPacket(hdr, payload, len);
    auto r = sock_.sendTo(encoded.data(), encoded.size(), peer_);
    return r.status;
}

Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>> DirectUdpChannel::recvPacket(int timeout_ms) {
    uint64_t deadline = nowMillis() + static_cast<uint64_t>(std::max(1, timeout_ms));
    while (true) {
        int rem = static_cast<int>(deadline > nowMillis() ? (deadline - nowMillis()) : 1);
        SocketAddress src{};
        auto r = sock_.recvFrom(rx_buf_.data(), rx_buf_.size(), src, rem);
        if (!r) {
            return Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>>::Err(r.status.message, r.status.error_code);
        }
        UdpPacketHeader hdr{};
        const uint8_t* payload = nullptr;
        size_t payload_len = 0;
        if (!wire::decodeUdpPacket(rx_buf_.data(), r.value, hdr, payload, payload_len)) {
            if (nowMillis() >= deadline) {
                return Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>>::Err("Corrupt UDP packet / timeout", ETIMEDOUT);
            }
            continue;
        }
        // Ignore stray probe responses if they hit the same socket.
        if (hdr.type == UdpPktType::PROBE_PONG || hdr.type == UdpPktType::PROBE_PING) {
            if (nowMillis() >= deadline) {
                return Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>>::Err("UDP recv timeout", ETIMEDOUT);
            }
            continue;
        }
        std::vector<uint8_t> copy;
        if (payload && payload_len > 0) {
            copy.assign(payload, payload + payload_len);
        }
        return Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>>::Ok({hdr, std::move(copy)});
    }
}

// --- DemuxedUdpChannel ---

DemuxedUdpChannel::DemuxedUdpChannel(UdpSocket& server_sock, const SocketAddress& peer)
    : server_sock_(server_sock), peer_(peer) {}

void DemuxedUdpChannel::enqueue(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return;
    std::vector<uint8_t> copy;
    if (payload && len > 0) {
        copy.assign(payload, payload + len);
    }
    queue_.emplace_back(hdr, std::move(copy));
    cv_.notify_one();
}

void DemuxedUdpChannel::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    cv_.notify_all();
}

Status DemuxedUdpChannel::sendPacket(const UdpPacketHeader& hdr, const uint8_t* payload, size_t len) {
    auto encoded = wire::encodeUdpPacket(hdr, payload, len);
    auto r = server_sock_.sendTo(encoded.data(), encoded.size(), peer_);
    return r.status;
}

Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>> DemuxedUdpChannel::recvPacket(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (queue_.empty() && !closed_) {
        cv_.wait_for(lock, std::chrono::milliseconds(std::max(1, timeout_ms)),
                     [this]() { return !queue_.empty() || closed_; });
    }
    if (queue_.empty()) {
        return Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>>::Err(
            closed_ ? "UDP session channel closed" : "UDP recv timeout", ETIMEDOUT);
    }
    auto item = std::move(queue_.front());
    queue_.pop_front();
    return Result<std::pair<UdpPacketHeader, std::vector<uint8_t>>>::Ok(std::move(item));
}

// --- UdpTransport ---

Result<UdpTransferResult> UdpTransport::clientUpload(
    UdpSocket& sock,
    const SocketAddress& server_addr,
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
    uint32_t pkt_payload = std::clamp<uint32_t>(cfg.udp_payload_size, 256, 8192);
    ChunkReader reader;
    Status st = reader.open(local_path, pkt_payload, cfg.io_buffer_size);
    if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);

    const uint64_t file_size = reader.fileSize();
    if (resume_offset > file_size) {
        return Result<UdpTransferResult>::Err("Resume offset beyond file size");
    }

    const uint64_t active_tid = (transfer_id != 0) ? transfer_id : ((wallMillis() << 16) | 0xA1F7ULL);
    const uint64_t end_offset = (max_segment_bytes > 0)
                                    ? std::min(file_size, resume_offset + max_segment_bytes)
                                    : file_size;
    const uint64_t seg_bytes = end_offset - resume_offset;
    const std::string fname = remote_name.empty()
                                  ? std::filesystem::path(local_path).filename().string()
                                  : remote_name;

    DirectUdpChannel channel(sock, server_addr);

    // Send reliable SYN handshake and await SYN_ACK with retransmission.
    std::vector<uint8_t> syn_p;
    wire::appendU64(syn_p, active_tid);
    wire::appendU8(syn_p, static_cast<uint8_t>(TransferDirection::UPLOAD));
    wire::appendString(syn_p, fname);
    wire::appendU64(syn_p, file_size);
    wire::appendU32(syn_p, pkt_payload);
    wire::appendU64(syn_p, resume_offset);
    wire::appendU64(syn_p, seg_bytes);
    wire::appendString(syn_p, expected_sha256);

    UdpPacketHeader syn_hdr{};
    syn_hdr.type = UdpPktType::SYN;
    syn_hdr.transfer_id = active_tid;
    syn_hdr.timestamp_us = nowMicros();

    bool syn_acked = false;
    uint64_t confirmed_tid = active_tid;
    for (int attempt = 0; attempt < 10; ++attempt) {
        st = channel.sendPacket(syn_hdr, syn_p.data(), syn_p.size());
        if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);
        auto r = channel.recvPacket(250);
        if (r && r.value.first.type == UdpPktType::SYN_ACK && r.value.first.transfer_id == active_tid) {
            syn_acked = true;
            confirmed_tid = r.value.first.transfer_id;
            break;
        }
        if (r && r.value.first.type == UdpPktType::ERROR_PKT) {
            std::string msg;
            size_t off = 0;
            wire::readString(r.value.second.data(), r.value.second.size(), off, msg);
            return Result<UdpTransferResult>::Err("Server rejected UDP upload: " + msg);
        }
    }
    if (!syn_acked) {
        return Result<UdpTransferResult>::Err("UDP upload SYN handshake timed out");
    }

    bool is_final = (end_offset >= file_size);
    return runSenderSegment(channel, confirmed_tid, fname, TransferDirection::UPLOAD,
                            reader, resume_offset, end_offset, pkt_payload, cfg,
                            expected_sha256, is_final, on_progress, cancel_flag, switch_requested);
}

Result<UdpTransferResult> UdpTransport::clientDownload(
    UdpSocket& sock,
    const SocketAddress& server_addr,
    const std::string& remote_name,
    const std::string& local_dest_path,
    const TransferConfig& cfg,
    uint64_t transfer_id,
    uint64_t resume_offset,
    uint64_t max_segment_bytes,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<bool>* switch_requested) {
    uint32_t pkt_payload = std::clamp<uint32_t>(cfg.udp_payload_size, 256, 8192);
    const uint64_t active_tid = (transfer_id != 0) ? transfer_id : ((wallMillis() << 16) | 0xD001ULL);

    DirectUdpChannel channel(sock, server_addr);

    std::vector<uint8_t> syn_p;
    wire::appendU64(syn_p, active_tid);
    wire::appendU8(syn_p, static_cast<uint8_t>(TransferDirection::DOWNLOAD));
    wire::appendString(syn_p, remote_name);
    wire::appendU64(syn_p, 0);
    wire::appendU32(syn_p, pkt_payload);
    wire::appendU64(syn_p, resume_offset);
    wire::appendU64(syn_p, max_segment_bytes);
    wire::appendString(syn_p, "");

    UdpPacketHeader syn_hdr{};
    syn_hdr.type = UdpPktType::SYN;
    syn_hdr.flags = UDP_FLAG_DOWNLOAD;
    syn_hdr.transfer_id = active_tid;
    syn_hdr.timestamp_us = nowMicros();

    uint64_t file_size = 0;
    uint64_t seg_bytes = 0;
    std::string server_sha;
    bool syn_acked = false;

    for (int attempt = 0; attempt < 10; ++attempt) {
        Status st = channel.sendPacket(syn_hdr, syn_p.data(), syn_p.size());
        if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);

        auto r = channel.recvPacket(250);
        if (r && r.value.first.type == UdpPktType::SYN_ACK && r.value.first.transfer_id == active_tid) {
            size_t off = 0;
            const auto& p = r.value.second;
            if (wire::readU64(p.data(), p.size(), off, file_size) &&
                wire::readU64(p.data(), p.size(), off, seg_bytes)) {
                wire::readString(p.data(), p.size(), off, server_sha);
                syn_acked = true;
                break;
            }
        }
        if (r && r.value.first.type == UdpPktType::ERROR_PKT) {
            std::string msg;
            size_t off = 0;
            wire::readString(r.value.second.data(), r.value.second.size(), off, msg);
            return Result<UdpTransferResult>::Err("Server rejected UDP download: " + msg);
        }
    }
    if (!syn_acked) {
        return Result<UdpTransferResult>::Err("UDP download SYN handshake timed out");
    }

    // Tell server receiver is ready to stream DATA packets.
    UdpPacketHeader ack_ready{};
    ack_ready.type = UdpPktType::ACK;
    ack_ready.transfer_id = active_tid;
    ack_ready.ack_num = 0;
    channel.sendPacket(ack_ready, nullptr, 0);

    std::string temp_path = local_dest_path + ".part";
    ChunkWriter writer;
    Status st = writer.open(local_dest_path, temp_path, file_size, pkt_payload,
                            resume_offset > 0, cfg.io_buffer_size);
    if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);

    bool is_final = (resume_offset + seg_bytes >= file_size);
    (void)switch_requested;
    return runReceiverSegment(channel, active_tid, remote_name, TransferDirection::DOWNLOAD,
                              writer, resume_offset, seg_bytes, file_size, pkt_payload,
                              cfg, server_sha, is_final, on_progress, cancel_flag);
}

Status UdpTransport::serverHandleSession(
    std::shared_ptr<DemuxedUdpChannel> channel,
    const UdpPacketHeader& syn_hdr,
    const std::vector<uint8_t>& syn_payload,
    SessionManager& sessions,
    const TransferConfig& cfg) {
    size_t off = 0;
    uint64_t client_tid = syn_hdr.transfer_id;
    uint8_t dir_raw = 0;
    std::string raw_name;
    uint64_t file_size = 0;
    uint32_t pkt_payload = cfg.udp_payload_size;
    uint64_t resume_offset = 0;
    uint64_t seg_bytes = 0;
    std::string expected_sha;

    if (!wire::readU64(syn_payload.data(), syn_payload.size(), off, client_tid) ||
        !wire::readU8(syn_payload.data(), syn_payload.size(), off, dir_raw) ||
        !wire::readString(syn_payload.data(), syn_payload.size(), off, raw_name) ||
        !wire::readU64(syn_payload.data(), syn_payload.size(), off, file_size) ||
        !wire::readU32(syn_payload.data(), syn_payload.size(), off, pkt_payload) ||
        !wire::readU64(syn_payload.data(), syn_payload.size(), off, resume_offset) ||
        !wire::readU64(syn_payload.data(), syn_payload.size(), off, seg_bytes)) {
        std::vector<uint8_t> err_p;
        wire::appendString(err_p, "Malformed UDP SYN payload");
        UdpPacketHeader eh{};
        eh.type = UdpPktType::ERROR_PKT;
        eh.transfer_id = syn_hdr.transfer_id;
        return channel->sendPacket(eh, err_p.data(), err_p.size());
    }
    wire::readString(syn_payload.data(), syn_payload.size(), off, expected_sha);
    pkt_payload = std::clamp<uint32_t>(pkt_payload, 256, 8192);

    auto dir = static_cast<TransferDirection>(dir_raw);
    if (dir == TransferDirection::UPLOAD) {
        auto sess = sessions.createOrResumeUploadSession(
            syn_hdr.transfer_id, raw_name, file_size, pkt_payload,
            resume_offset, TransportProtocol::UDP, expected_sha);
        std::lock_guard<std::mutex> io_lock(sess->io_mutex);

        ChunkWriter writer;
        Status st = writer.open(sess->final_path, sess->temp_path, sess->file_size,
                                pkt_payload, resume_offset > 0, cfg.io_buffer_size);
        if (!st) {
            std::vector<uint8_t> err_p;
            wire::appendString(err_p, st.message);
            UdpPacketHeader eh{};
            eh.type = UdpPktType::ERROR_PKT;
            eh.transfer_id = sess->transfer_id;
            return channel->sendPacket(eh, err_p.data(), err_p.size());
        }

        std::vector<uint8_t> syn_ack_p;
        wire::appendU64(syn_ack_p, sess->file_size);
        wire::appendU64(syn_ack_p, seg_bytes);
        UdpPacketHeader sah{};
        sah.type = UdpPktType::SYN_ACK;
        sah.transfer_id = sess->transfer_id;
        sah.timestamp_us = syn_hdr.timestamp_us;
        channel->sendPacket(sah, syn_ack_p.data(), syn_ack_p.size());

        bool is_final = (resume_offset + seg_bytes >= sess->file_size);
        auto res = runReceiverSegment(
            *channel, sess->transfer_id, sess->filename, TransferDirection::UPLOAD,
            writer, resume_offset, seg_bytes, sess->file_size, pkt_payload,
            cfg, expected_sha, is_final, nullptr, nullptr);
        if (!res) {
            sessions.markPaused(sess->transfer_id, resume_offset);
            return res.status;
        }
        if (res.value.paused_at_boundary) {
            sessions.markPaused(sess->transfer_id, res.value.total_bytes_at_end);
        } else {
            sessions.markCompleted(sess->transfer_id, res.value.total_bytes_at_end);
        }
        return Status::Ok();
    } else {
        auto sess_res = sessions.createOrResumeDownloadSession(
            syn_hdr.transfer_id, raw_name, pkt_payload, resume_offset, TransportProtocol::UDP);
        if (!sess_res) {
            std::vector<uint8_t> err_p;
            wire::appendString(err_p, sess_res.status.message);
            UdpPacketHeader eh{};
            eh.type = UdpPktType::ERROR_PKT;
            eh.transfer_id = syn_hdr.transfer_id;
            return channel->sendPacket(eh, err_p.data(), err_p.size());
        }
        auto sess = sess_res.value;
        ChunkReader reader;
        Status st = reader.open(sess->final_path, pkt_payload, cfg.io_buffer_size);
        if (!st) {
            std::vector<uint8_t> err_p;
            wire::appendString(err_p, st.message);
            UdpPacketHeader eh{};
            eh.type = UdpPktType::ERROR_PKT;
            eh.transfer_id = sess->transfer_id;
            return channel->sendPacket(eh, err_p.data(), err_p.size());
        }

        if (sess->expected_sha256.empty()) {
            auto hres = Sha256::hashFile(sess->final_path, cfg.io_buffer_size);
            if (hres) {
                sess->expected_sha256 = hres.value;
            }
        }

        uint64_t end_offset = (seg_bytes > 0)
                                  ? std::min(sess->file_size, resume_offset + seg_bytes)
                                  : sess->file_size;
        uint64_t actual_seg = end_offset - resume_offset;

        std::vector<uint8_t> syn_ack_p;
        wire::appendU64(syn_ack_p, sess->file_size);
        wire::appendU64(syn_ack_p, actual_seg);
        wire::appendString(syn_ack_p, sess->expected_sha256);
        UdpPacketHeader sah{};
        sah.type = UdpPktType::SYN_ACK;
        sah.transfer_id = sess->transfer_id;
        sah.timestamp_us = syn_hdr.timestamp_us;
        channel->sendPacket(sah, syn_ack_p.data(), syn_ack_p.size());

        // Allow a brief check for ACK/re-SYN, then begin streaming DATA immediately.
        auto r = channel->recvPacket(30);
        if (r && r.value.first.type == UdpPktType::SYN) {
            channel->sendPacket(sah, syn_ack_p.data(), syn_ack_p.size());
        }

        bool is_final = (end_offset >= sess->file_size);
        auto res = runSenderSegment(
            *channel, sess->transfer_id, sess->filename, TransferDirection::DOWNLOAD,
            reader, resume_offset, end_offset, pkt_payload, cfg,
            sess->expected_sha256, is_final, nullptr, nullptr, nullptr);
        if (!res) {
            sessions.markPaused(sess->transfer_id, resume_offset);
            return res.status;
        }
        if (res.value.paused_at_boundary) {
            sessions.markPaused(sess->transfer_id, res.value.total_bytes_at_end);
        } else {
            sessions.markCompleted(sess->transfer_id, res.value.total_bytes_at_end);
        }
        return Status::Ok();
    }
}

Result<UdpTransferResult> UdpTransport::runSenderSegment(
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
    std::atomic<bool>* switch_requested) {
    const uint64_t seg_bytes = end_offset - base_offset;
    const uint32_t total_pkts = computeChunkCount(seg_bytes, pkt_payload_size);
    const uint64_t file_size = reader.fileSize();

    // RFC 6298 RTT/RTO estimator + AIMD Congestion Control state.
    double srtt_ms = 0.0;
    double rttvar_ms = 0.0;
    bool rtt_initialized = false;
    double rto_ms = std::clamp(100.0, static_cast<double>(cfg.udp_min_rto_ms),
                               static_cast<double>(cfg.udp_max_rto_ms));

    double cwnd = static_cast<double>(std::clamp<uint32_t>(cfg.udp_initial_window, 2, 64));
    double ssthresh = static_cast<double>(std::clamp<uint32_t>(cfg.udp_max_window, 4, 64)) / 2.0;
    const double max_cwnd = static_cast<double>(std::clamp<uint32_t>(cfg.udp_max_window, 4, 64));

    uint32_t base_seq = 0;
    uint32_t next_seq = 0;
    std::map<uint32_t, InFlightSlot> window;

    uint32_t packets_sent = 0;
    uint32_t packets_acked = 0;
    uint64_t retransmissions = 0;
    uint64_t acked_bytes = 0;
    uint32_t consecutive_timeouts = 0;
    uint32_t last_cum_ack = 0;
    uint32_t dup_cum_acks = 0;
    bool paused_early = false;

    uint64_t t_start_us = nowMicros();
    uint64_t last_cb_ms = nowMillis();

    auto updateRtt = [&](double measured_ms) {
        if (!rtt_initialized) {
            srtt_ms = measured_ms;
            rttvar_ms = measured_ms / 2.0;
            rtt_initialized = true;
        } else {
            double diff = std::abs(srtt_ms - measured_ms);
            rttvar_ms = 0.75 * rttvar_ms + 0.25 * diff;
            srtt_ms = 0.875 * srtt_ms + 0.125 * measured_ms;
        }
        rto_ms = std::clamp(srtt_ms + std::max(5.0, 4.0 * rttvar_ms),
                            static_cast<double>(cfg.udp_min_rto_ms),
                            static_cast<double>(cfg.udp_max_rto_ms));
    };

    while (base_seq < total_pkts) {
        if (cancel_flag && cancel_flag->load()) {
            return Result<UdpTransferResult>::Err("UDP transfer cancelled");
        }
        if (switch_requested && switch_requested->load() && !paused_early) {
            // Drain currently queued window cleanly before switching at safe packet boundary.
            paused_early = true;
        }

        // Fill congestion window with new packets (unless draining for protocol switch).
        uint32_t win_limit = static_cast<uint32_t>(std::floor(cwnd));
        while (!paused_early && next_seq < total_pkts && (next_seq - base_seq) < win_limit) {
            uint64_t pkt_off = base_offset + static_cast<uint64_t>(next_seq) * pkt_payload_size;
            size_t want = static_cast<size_t>(std::min<uint64_t>(pkt_payload_size, end_offset - pkt_off));
            InFlightSlot slot;
            slot.seq = next_seq;
            slot.file_offset = pkt_off;
            auto r = reader.readAt(pkt_off, want, slot.data);
            if (!r) return Result<UdpTransferResult>::Err(r.status.message, r.status.error_code);

            slot.last_sent_us = nowMicros();
            slot.send_count = 1;

            UdpPacketHeader dh{};
            dh.type = UdpPktType::DATA;
            dh.flags = (next_seq + 1 == total_pkts) ? UDP_FLAG_LAST_PKT : 0;
            dh.transfer_id = transfer_id;
            dh.seq_num = next_seq;
            dh.timestamp_us = slot.last_sent_us;

            Status st = channel.sendPacket(dh, slot.data.data(), slot.data.size());
            if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);

            window.emplace(next_seq, std::move(slot));
            packets_sent++;
            next_seq++;
        }

        if (paused_early && base_seq == next_seq) {
            break;
        }

        // Drain all available ACKs in a burst to minimize syscall overhead and maximize window pipelining.
        int wait_ms = std::clamp(static_cast<int>(std::ceil(rto_ms * 0.5)), 2, 40);
        for (int burst = 0; burst < 64; ++burst) {
            auto rx = channel.recvPacket(burst == 0 ? wait_ms : 0);
            if (!rx) break;
            uint64_t now_us = nowMicros();

            const auto& hdr = rx.value.first;
            if (hdr.type == UdpPktType::SYN) {
                // Re-send SYN_ACK if peer missed our initial handshake.
                std::vector<uint8_t> syn_ack_p;
                wire::appendU64(syn_ack_p, file_size);
                wire::appendU64(syn_ack_p, seg_bytes);
                wire::appendString(syn_ack_p, expected_sha256);
                UdpPacketHeader sah{};
                sah.type = UdpPktType::SYN_ACK;
                sah.transfer_id = transfer_id;
                sah.timestamp_us = hdr.timestamp_us;
                channel.sendPacket(sah, syn_ack_p.data(), syn_ack_p.size());
            } else if (hdr.type == UdpPktType::ACK && hdr.transfer_id == transfer_id) {
                consecutive_timeouts = 0;
                uint32_t prev_base_seq = base_seq;
                uint32_t cum_ack = std::min(hdr.ack_num, total_pkts);
                uint32_t newly_acked = 0;

                // Acknowledge all packets < cum_ack.
                while (base_seq < cum_ack) {
                    auto it = window.find(base_seq);
                    if (it != window.end()) {
                        if (!it->second.acked) {
                            acked_bytes += it->second.data.size();
                            packets_acked++;
                            newly_acked++;
                            // Karn's algorithm: only sample RTT from non-retransmitted packets.
                            if (it->second.send_count == 1 && hdr.timestamp_us > 0) {
                                double sample_ms = static_cast<double>(now_us - hdr.timestamp_us) / 1000.0;
                                if (sample_ms >= 0.0 && sample_ms < 30000.0) {
                                    updateRtt(sample_ms);
                                }
                            }
                        }
                        window.erase(it);
                    }
                    base_seq++;
                }

                // Process 64-bit Selective ACK bitmask for out-of-order packets ahead of cum_ack.
                for (uint32_t bit = 0; bit < 64; ++bit) {
                    if ((hdr.sack_mask & (1ULL << bit)) != 0) {
                        uint32_t s_seq = cum_ack + 1 + bit;
                        auto it = window.find(s_seq);
                        if (it != window.end() && !it->second.acked) {
                            it->second.acked = true;
                            acked_bytes += it->second.data.size();
                            packets_acked++;
                            newly_acked++;
                        }
                    }
                }

                // AIMD Congestion Control update.
                if (newly_acked > 0) {
                    if (cwnd < ssthresh) {
                        cwnd = std::min(max_cwnd, cwnd + static_cast<double>(newly_acked));
                    } else {
                        cwnd = std::min(max_cwnd, cwnd + static_cast<double>(newly_acked) / std::max(1.0, cwnd));
                    }
                }

                // Fast Retransmit checks whether cumulative ACK (base_seq) stalled while SACK blocks arrive.
                if (cum_ack > prev_base_seq) {
                    dup_cum_acks = 0;
                    last_cum_ack = cum_ack;
                } else if (cum_ack == last_cum_ack && cum_ack < next_seq && hdr.sack_mask != 0) {
                    dup_cum_acks++;
                    if (dup_cum_acks == 3) {
                        auto miss_it = window.find(cum_ack);
                        if (miss_it != window.end() && !miss_it->second.acked) {
                            ssthresh = std::max(2.0, cwnd * 0.5);
                            cwnd = ssthresh;
                            miss_it->second.last_sent_us = now_us;
                            miss_it->second.send_count++;
                            retransmissions++;

                            UdpPacketHeader rdh{};
                            rdh.type = UdpPktType::DATA;
                            rdh.flags = UDP_FLAG_RETRANSMIT |
                                        ((miss_it->first + 1 == total_pkts) ? UDP_FLAG_LAST_PKT : 0);
                            rdh.transfer_id = transfer_id;
                            rdh.seq_num = miss_it->first;
                            rdh.timestamp_us = now_us;
                            channel.sendPacket(rdh, miss_it->second.data.data(), miss_it->second.data.size());
                        }
                    }
                }
            }
        }
        uint64_t now_us = nowMicros();

        // Scan in-flight slots for adaptive RTO expirations.
        bool any_timeout = false;
        uint64_t rto_us = static_cast<uint64_t>(rto_ms * 1000.0);
        for (auto& [seq, slot] : window) {
            if (slot.acked) continue;
            if (now_us - slot.last_sent_us >= rto_us) {
                any_timeout = true;
                if (slot.send_count >= cfg.udp_max_retries) {
                    return Result<UdpTransferResult>::Err(
                        "UDP max retries exceeded on packet seq " + std::to_string(seq));
                }
                slot.last_sent_us = now_us;
                slot.send_count++;
                retransmissions++;

                UdpPacketHeader rdh{};
                rdh.type = UdpPktType::DATA;
                rdh.flags = UDP_FLAG_RETRANSMIT |
                            ((seq + 1 == total_pkts) ? UDP_FLAG_LAST_PKT : 0);
                rdh.transfer_id = transfer_id;
                rdh.seq_num = seq;
                rdh.timestamp_us = now_us;
                channel.sendPacket(rdh, slot.data.data(), slot.data.size());
            }
        }

        if (any_timeout) {
            consecutive_timeouts++;
            ssthresh = std::max(2.0, cwnd * 0.5);
            cwnd = std::max(2.0, cwnd * 0.5);
            rto_ms = std::min(static_cast<double>(cfg.udp_max_rto_ms), rto_ms * 1.5);
            if (consecutive_timeouts > cfg.udp_max_retries) {
                return Result<UdpTransferResult>::Err("UDP peer unresponsive after repeated timeouts");
            }
        }

        uint64_t now_ms = nowMillis();
        if (on_progress && (now_ms - last_cb_ms >= 50 || base_seq == total_pkts)) {
            last_cb_ms = now_ms;
            double elapsed_s = std::max(1e-6, static_cast<double>(nowMicros() - t_start_us) / 1e6);
            double speed_mbps = (static_cast<double>(acked_bytes) * 8.0) / (elapsed_s * 1e6);
            uint64_t abs_pos = base_offset + acked_bytes;

            TransferProgress prog;
            prog.transfer_id = transfer_id;
            prog.filename = display_name;
            prog.direction = dir;
            prog.active_protocol = TransportProtocol::UDP;
            prog.state = TransferState::IN_PROGRESS;
            prog.file_size = file_size;
            prog.bytes_transferred = std::min(file_size, abs_pos);
            prog.total_chunks = computeChunkCount(file_size, pkt_payload_size);
            prog.chunks_completed = computeChunkCount(prog.bytes_transferred, pkt_payload_size);
            prog.current_speed_mbps = speed_mbps;
            prog.avg_speed_mbps = speed_mbps;
            prog.retransmissions = retransmissions;
            if (speed_mbps > 0.001 && file_size > prog.bytes_transferred) {
                prog.eta_seconds = (static_cast<double>(file_size - prog.bytes_transferred) * 8.0) /
                                   (speed_mbps * 1e6);
            }
            on_progress(prog);
        }
    }

    uint64_t end_pos = base_offset + static_cast<uint64_t>(base_seq) * pkt_payload_size;
    end_pos = std::min(end_offset, end_pos);
    bool is_paused = paused_early || !final_segment;

    // Exchange FIN / FIN_ACK (or PAUSE / PAUSE_ACK) with retries.
    UdpPktType close_type = is_paused ? UdpPktType::PAUSE : UdpPktType::FIN;
    UdpPktType close_ack_type = is_paused ? UdpPktType::PAUSE_ACK : UdpPktType::FIN_ACK;

    std::vector<uint8_t> fin_p;
    wire::appendU64(fin_p, end_pos);
    wire::appendString(fin_p, expected_sha256);

    UdpPacketHeader fh{};
    fh.type = close_type;
    fh.transfer_id = transfer_id;
    fh.seq_num = base_seq;
    fh.timestamp_us = nowMicros();

    bool verified = false;
    std::string confirmed_sha = expected_sha256;
    bool got_close_ack = false;

    for (int attempt = 0; attempt < 12; ++attempt) {
        channel.sendPacket(fh, fin_p.data(), fin_p.size());
        auto r = channel.recvPacket(200);
        if (r && r.value.first.type == close_ack_type && r.value.first.transfer_id == transfer_id) {
            size_t off = 0;
            uint8_t ok_flag = 1;
            wire::readU8(r.value.second.data(), r.value.second.size(), off, ok_flag);
            wire::readString(r.value.second.data(), r.value.second.size(), off, confirmed_sha);
            verified = (ok_flag != 0);
            got_close_ack = true;
            break;
        }
        if (r && r.value.first.type == UdpPktType::ERROR_PKT) {
            std::string err;
            size_t off = 0;
            wire::readString(r.value.second.data(), r.value.second.size(), off, err);
            return Result<UdpTransferResult>::Err("UDP completion error: " + err);
        }
    }

    if (!got_close_ack) {
        return Result<UdpTransferResult>::Err("Timed out waiting for UDP FIN_ACK/PAUSE_ACK");
    }
    if (!is_paused && !verified) {
        return Result<UdpTransferResult>::Err("UDP receiver failed integrity verification");
    }

    uint64_t t_end_us = nowMicros();
    UdpTransferResult res;
    res.transfer_id = transfer_id;
    res.bytes_transferred = acked_bytes;
    res.total_bytes_at_end = end_pos;
    res.packets_sent = packets_sent;
    res.packets_acked = packets_acked;
    res.retransmissions = retransmissions;
    res.duration_ms = std::max(0.001, static_cast<double>(t_end_us - t_start_us) / 1000.0);
    res.throughput_mbps = (static_cast<double>(acked_bytes) * 8.0) / (res.duration_ms * 1000.0);
    res.final_srtt_ms = srtt_ms;
    res.final_rto_ms = rto_ms;
    res.final_cwnd = cwnd;
    res.paused_at_boundary = is_paused;
    res.sha256_verified = !is_paused && verified;
    res.sha256_hex = confirmed_sha;
    return Result<UdpTransferResult>::Ok(res);
}

Result<UdpTransferResult> UdpTransport::runReceiverSegment(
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
    std::atomic<bool>* cancel_flag) {
    const uint32_t total_pkts = computeChunkCount(expected_segment_bytes, pkt_payload_size);
    uint32_t cum_expected = 0; // Smallest unreceived seq_num
    uint64_t bytes_received_unique = 0;
    uint64_t duplicate_pkts = 0;
    uint64_t ooo_pkts = 0;
    uint64_t t_start_us = nowMicros();
    uint64_t last_cb_ms = nowMillis();
    uint64_t last_activity_ms = nowMillis();
    bool paused = false;
    std::string final_sha = expected_sha256;

    auto buildSackMask = [&]() -> uint64_t {
        uint64_t mask = 0;
        for (uint32_t bit = 0; bit < 64; ++bit) {
            uint32_t s = cum_expected + 1 + bit;
            if (s < total_pkts && writer.isPacketReceived(s)) {
                mask |= (1ULL << bit);
            }
        }
        return mask;
    };

    auto sendAck = [&](uint64_t echo_ts_us) {
        UdpPacketHeader ah{};
        ah.type = UdpPktType::ACK;
        ah.transfer_id = transfer_id;
        ah.ack_num = cum_expected;
        ah.sack_mask = buildSackMask();
        ah.timestamp_us = echo_ts_us;
        channel.sendPacket(ah, nullptr, 0);
    };

    while (true) {
        if (cancel_flag && cancel_flag->load()) {
            return Result<UdpTransferResult>::Err("UDP receive cancelled");
        }

        auto rx = channel.recvPacket(250);
        if (!rx) {
            if (nowMillis() - last_activity_ms > std::max<uint64_t>(cfg.socket_timeout_ms * 4ULL, 10000ULL)) {
                return Result<UdpTransferResult>::Err("UDP receiver timed out waiting for packets");
            }
            continue;
        }
        last_activity_ms = nowMillis();

        const auto& hdr = rx.value.first;
        const auto& payload = rx.value.second;

        if (hdr.type == UdpPktType::SYN) {
            std::vector<uint8_t> syn_ack_p;
            wire::appendU64(syn_ack_p, total_file_size);
            wire::appendU64(syn_ack_p, expected_segment_bytes);
            wire::appendString(syn_ack_p, expected_sha256);
            UdpPacketHeader sah{};
            sah.type = UdpPktType::SYN_ACK;
            sah.transfer_id = transfer_id;
            sah.timestamp_us = hdr.timestamp_us;
            channel.sendPacket(sah, syn_ack_p.data(), syn_ack_p.size());
            continue;
        }

        if (hdr.type == UdpPktType::DATA) {
            uint32_t seq = hdr.seq_num;
            if (seq >= total_pkts) {
                sendAck(hdr.timestamp_us);
                continue;
            }
            if (writer.markPacketReceived(seq, total_pkts)) {
                uint64_t write_off = base_offset + static_cast<uint64_t>(seq) * pkt_payload_size;
                Status st = writer.writeAt(write_off, payload.data(), payload.size());
                if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);
                bytes_received_unique += payload.size();
                if (seq > cum_expected) {
                    ooo_pkts++;
                }
                while (cum_expected < total_pkts && writer.isPacketReceived(cum_expected)) {
                    cum_expected++;
                }
            } else {
                duplicate_pkts++;
            }
            sendAck(hdr.timestamp_us);

            uint64_t now_ms = nowMillis();
            if (on_progress && (now_ms - last_cb_ms >= 50 || cum_expected == total_pkts)) {
                last_cb_ms = now_ms;
                double elapsed_s = std::max(1e-6, static_cast<double>(nowMicros() - t_start_us) / 1e6);
                double speed_mbps = (static_cast<double>(bytes_received_unique) * 8.0) / (elapsed_s * 1e6);

                TransferProgress prog;
                prog.transfer_id = transfer_id;
                prog.filename = display_name;
                prog.direction = dir;
                prog.active_protocol = TransportProtocol::UDP;
                prog.state = TransferState::IN_PROGRESS;
                prog.file_size = total_file_size;
                prog.bytes_transferred = std::min(total_file_size, base_offset + bytes_received_unique);
                prog.total_chunks = computeChunkCount(total_file_size, pkt_payload_size);
                prog.chunks_completed = computeChunkCount(prog.bytes_transferred, pkt_payload_size);
                prog.current_speed_mbps = speed_mbps;
                prog.avg_speed_mbps = speed_mbps;
                if (speed_mbps > 0.001 && total_file_size > prog.bytes_transferred) {
                    prog.eta_seconds = (static_cast<double>(total_file_size - prog.bytes_transferred) * 8.0) /
                                       (speed_mbps * 1e6);
                }
                on_progress(prog);
            }
        } else if (hdr.type == UdpPktType::PAUSE) {
            writer.flush();
            writer.close();
            paused = true;

            std::vector<uint8_t> pack;
            wire::appendU8(pack, 1);
            wire::appendString(pack, final_sha);
            UdpPacketHeader ph{};
            ph.type = UdpPktType::PAUSE_ACK;
            ph.transfer_id = transfer_id;
            ph.ack_num = cum_expected;
            channel.sendPacket(ph, pack.data(), pack.size());
            break;
        } else if (hdr.type == UdpPktType::FIN) {
            size_t off = 0;
            uint64_t sender_end_pos = 0;
            std::string sender_sha;
            wire::readU64(payload.data(), payload.size(), off, sender_end_pos);
            wire::readString(payload.data(), payload.size(), off, sender_sha);
            if (!sender_sha.empty()) {
                final_sha = sender_sha;
            }

            bool all_received = (cum_expected >= total_pkts);
            if (!all_received) {
                sendAck(hdr.timestamp_us);
                continue;
            }

            bool sha_ok = true;
            if (final_segment) {
                Status st = writer.finalize();
                if (!st) return Result<UdpTransferResult>::Err(st.message, st.error_code);
                auto hres = Sha256::hashFile(writer.finalPath(), cfg.io_buffer_size);
                if (!hres) {
                    return Result<UdpTransferResult>::Err(hres.status.message);
                }
                if (!final_sha.empty() && hres.value != final_sha) {
                    sha_ok = false;
                }
                final_sha = hres.value;
            } else {
                writer.flush();
                writer.close();
            }

            std::vector<uint8_t> fack_p;
            wire::appendU8(fack_p, sha_ok ? 1 : 0);
            wire::appendString(fack_p, final_sha);
            UdpPacketHeader fah{};
            fah.type = UdpPktType::FIN_ACK;
            fah.transfer_id = transfer_id;
            fah.ack_num = cum_expected;
            fah.timestamp_us = hdr.timestamp_us;
            channel.sendPacket(fah, fack_p.data(), fack_p.size());
            if (!sha_ok) {
                return Result<UdpTransferResult>::Err(
                    "UDP SHA-256 verification mismatch (computed " + final_sha + ")");
            }
            break;
        }
    }

    uint64_t t_end_us = nowMicros();
    UdpTransferResult res;
    res.transfer_id = transfer_id;
    res.bytes_transferred = bytes_received_unique;
    res.total_bytes_at_end = base_offset + bytes_received_unique;
    res.duplicate_packets = duplicate_pkts;
    res.out_of_order_packets = ooo_pkts;
    res.duration_ms = std::max(0.001, static_cast<double>(t_end_us - t_start_us) / 1000.0);
    res.throughput_mbps = (static_cast<double>(bytes_received_unique) * 8.0) / (res.duration_ms * 1000.0);
    res.paused_at_boundary = paused || !final_segment;
    res.sha256_verified = !res.paused_at_boundary;
    res.sha256_hex = final_sha;
    return Result<UdpTransferResult>::Ok(res);
}

} // namespace aifts
