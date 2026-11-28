#include "transfer/transfer_engine.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"
#include "transfer/chunk_manager.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>

#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace aifts {

namespace {

std::atomic<uint64_t> g_client_tid_seq{1};

double readProcessCpuTimeMs() {
#ifndef _WIN32
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        double user_ms = static_cast<double>(ru.ru_utime.tv_sec) * 1000.0 +
                         static_cast<double>(ru.ru_utime.tv_usec) / 1000.0;
        double sys_ms = static_cast<double>(ru.ru_stime.tv_sec) * 1000.0 +
                        static_cast<double>(ru.ru_stime.tv_usec) / 1000.0;
        return user_ms + sys_ms;
    }
#endif
    return 0.0;
}

} // namespace

uint64_t TransferEngine::generateTransferId() {
    uint64_t seq = g_client_tid_seq.fetch_add(1);
    return (wallMillis() << 16) ^ (seq * 0x9E3779B97F4A7C15ULL);
}

Result<UnifiedTransferResult> TransferEngine::executeUpload(
    TcpSocket& tcp_sock,
    UdpSocket& udp_sock,
    const SocketAddress& udp_server_addr,
    const std::string& local_path,
    const std::string& remote_name,
    TransferMode mode,
    const TransferConfig& cfg,
    NetworkMonitor& monitor,
    AdaptiveEngine& adaptive,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag) {
    std::error_code ec;
    if (!std::filesystem::exists(local_path, ec) || !std::filesystem::is_regular_file(local_path, ec)) {
        return Result<UnifiedTransferResult>::Err("Local file not found: " + local_path);
    }

    const uint64_t file_size = std::filesystem::file_size(local_path, ec);
    const std::string fname = remote_name.empty()
                                  ? std::filesystem::path(local_path).filename().string()
                                  : remote_name;

    auto sha_res = Sha256::hashFile(local_path, cfg.io_buffer_size);
    if (!sha_res) {
        return Result<UnifiedTransferResult>::Err(sha_res.status.message);
    }
    const std::string expected_sha = sha_res.value;

    const uint64_t tid = generateTransferId();
    const uint64_t t0_us = nowMicros();
    const double cpu0_ms = readProcessCpuTimeMs();

    TransportProtocol current_proto = TransportProtocol::TCP;
    if (mode == TransferMode::TCP_ONLY) {
        current_proto = TransportProtocol::TCP;
    } else if (mode == TransferMode::UDP_ONLY) {
        current_proto = TransportProtocol::UDP;
    } else {
        current_proto = adaptive.selectInitialProtocol(tid, monitor.sampleNow());
    }

    UnifiedTransferResult out;
    out.transfer_id = tid;
    out.mode = mode;
    out.direction = TransferDirection::UPLOAD;
    out.initial_protocol = current_proto;
    out.filename = fname;
    out.file_size = file_size;
    out.sha256_hex = expected_sha;

    uint64_t offset = 0;
    const uint64_t seg_size = (mode == TransferMode::ADAPTIVE)
                                  ? std::max<uint64_t>(cfg.tcp_chunk_size, cfg.adaptive_segment_bytes)
                                  : 0ULL;

    double peak_mbps = 0.0;
    double rtt_sum = 0.0;
    double jit_sum = 0.0;
    double loss_sum = 0.0;
    uint64_t metric_samples = 0;

    do {
        if (cancel_flag && cancel_flag->load()) {
            return Result<UnifiedTransferResult>::Err("Transfer cancelled");
        }

        if (offset > 0 && mode == TransferMode::ADAPTIVE) {
            TransportProtocol next_proto = adaptive.evaluateAtBoundary(
                tid, offset, current_proto, monitor.sampleNow());
            if (next_proto != current_proto) {
                out.protocol_switches++;
                current_proto = next_proto;
            }
        }

        uint64_t seg_limit = (mode == TransferMode::ADAPTIVE) ? seg_size : 0ULL;
        uint64_t prev_seg_bytes = 0;

        auto seg_cb = [&](const TransferProgress& p) {
            if (p.bytes_transferred > offset + prev_seg_bytes) {
                uint64_t delta = p.bytes_transferred - (offset + prev_seg_bytes);
                monitor.recordTransferBytes(delta);
                prev_seg_bytes = p.bytes_transferred - offset;
            }
            peak_mbps = std::max(peak_mbps, p.current_speed_mbps);
            if (on_progress) {
                TransferProgress copy = p;
                copy.mode = mode;
                copy.protocol_switches = out.protocol_switches;
                copy.retransmissions = out.retransmissions + p.retransmissions;
                double total_elapsed_s = std::max(1e-6, static_cast<double>(nowMicros() - t0_us) / 1e6);
                copy.avg_speed_mbps = (static_cast<double>(p.bytes_transferred) * 8.0) / (total_elapsed_s * 1e6);
                on_progress(copy);
            }
        };

        if (current_proto == TransportProtocol::TCP) {
            auto r = TcpTransport::clientUpload(
                tcp_sock, local_path, fname, cfg, tid, offset, seg_limit,
                expected_sha, seg_cb, cancel_flag, nullptr);
            if (!r) return Result<UnifiedTransferResult>::Err(r.status.message, r.status.error_code);
            offset = r.value.total_bytes_at_end;
            out.sha256_verified = r.value.sha256_verified;
            if (!r.value.sha256_hex.empty()) out.sha256_hex = r.value.sha256_hex;
            peak_mbps = std::max(peak_mbps, r.value.throughput_mbps);
        } else {
            auto r = UdpTransport::clientUpload(
                udp_sock, udp_server_addr, local_path, fname, cfg, tid, offset, seg_limit,
                expected_sha, seg_cb, cancel_flag, nullptr);
            if (!r) return Result<UnifiedTransferResult>::Err(r.status.message, r.status.error_code);
            offset = r.value.total_bytes_at_end;
            out.retransmissions += r.value.retransmissions;
            out.sha256_verified = r.value.sha256_verified;
            if (!r.value.sha256_hex.empty()) out.sha256_hex = r.value.sha256_hex;
            monitor.recordUdpPacketStats(r.value.packets_sent, r.value.retransmissions);
            peak_mbps = std::max(peak_mbps, r.value.throughput_mbps);
        }

        auto snap = monitor.sampleNow();
        rtt_sum += (snap.estimated_srtt_ms > 0.0 ? snap.estimated_srtt_ms : snap.measured_rtt_ms);
        jit_sum += snap.estimated_jitter_ms;
        loss_sum += std::max(snap.measured_probe_loss_pct, snap.estimated_loss_pct);
        metric_samples++;

    } while (offset < file_size);

    const uint64_t t1_us = nowMicros();
    const double cpu1_ms = readProcessCpuTimeMs();

    out.final_protocol = current_proto;
    out.bytes_transferred = offset;
    out.duration_ms = std::max(0.001, static_cast<double>(t1_us - t0_us) / 1000.0);
    out.avg_throughput_mbps = (static_cast<double>(file_size) * 8.0) / (out.duration_ms * 1000.0);
    out.peak_throughput_mbps = std::max(peak_mbps, out.avg_throughput_mbps);
    if (metric_samples > 0) {
        out.avg_rtt_ms = rtt_sum / static_cast<double>(metric_samples);
        out.avg_jitter_ms = jit_sum / static_cast<double>(metric_samples);
        out.packet_loss_pct = loss_sum / static_cast<double>(metric_samples);
    }
    out.cpu_usage_pct = std::clamp(((cpu1_ms - cpu0_ms) / out.duration_ms) * 100.0, 0.0, 400.0);

    if (on_progress) {
        TransferProgress done;
        done.transfer_id = tid;
        done.filename = fname;
        done.direction = TransferDirection::UPLOAD;
        done.mode = mode;
        done.active_protocol = out.final_protocol;
        done.state = TransferState::COMPLETED;
        done.file_size = file_size;
        done.bytes_transferred = file_size;
        done.total_chunks = computeChunkCount(file_size, cfg.tcp_chunk_size);
        done.chunks_completed = done.total_chunks;
        done.current_speed_mbps = out.avg_throughput_mbps;
        done.avg_speed_mbps = out.avg_throughput_mbps;
        done.retransmissions = out.retransmissions;
        done.protocol_switches = out.protocol_switches;
        done.sha256_verified = out.sha256_verified;
        done.sha256_hex = out.sha256_hex;
        on_progress(done);
    }

    return Result<UnifiedTransferResult>::Ok(out);
}

Result<UnifiedTransferResult> TransferEngine::executeDownload(
    TcpSocket& tcp_sock,
    UdpSocket& udp_sock,
    const SocketAddress& udp_server_addr,
    const std::string& remote_name,
    const std::string& local_dest_path,
    TransferMode mode,
    const TransferConfig& cfg,
    NetworkMonitor& monitor,
    AdaptiveEngine& adaptive,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag) {
    const uint64_t tid = generateTransferId();
    const uint64_t t0_us = nowMicros();
    const double cpu0_ms = readProcessCpuTimeMs();

    TransportProtocol current_proto = TransportProtocol::TCP;
    if (mode == TransferMode::TCP_ONLY) {
        current_proto = TransportProtocol::TCP;
    } else if (mode == TransferMode::UDP_ONLY) {
        current_proto = TransportProtocol::UDP;
    } else {
        current_proto = adaptive.selectInitialProtocol(tid, monitor.sampleNow());
    }

    UnifiedTransferResult out;
    out.transfer_id = tid;
    out.mode = mode;
    out.direction = TransferDirection::DOWNLOAD;
    out.initial_protocol = current_proto;
    out.filename = remote_name;

    uint64_t offset = 0;
    uint64_t known_file_size = 0;
    bool finished = false;
    const uint64_t seg_size = (mode == TransferMode::ADAPTIVE)
                                  ? std::max<uint64_t>(cfg.tcp_chunk_size, cfg.adaptive_segment_bytes)
                                  : 0ULL;

    double peak_mbps = 0.0;
    double rtt_sum = 0.0;
    double jit_sum = 0.0;
    double loss_sum = 0.0;
    uint64_t metric_samples = 0;

    while (!finished) {
        if (cancel_flag && cancel_flag->load()) {
            return Result<UnifiedTransferResult>::Err("Download cancelled");
        }

        if (offset > 0 && mode == TransferMode::ADAPTIVE) {
            TransportProtocol next_proto = adaptive.evaluateAtBoundary(
                tid, offset, current_proto, monitor.sampleNow());
            if (next_proto != current_proto) {
                out.protocol_switches++;
                current_proto = next_proto;
            }
        }

        uint64_t seg_limit = (mode == TransferMode::ADAPTIVE) ? seg_size : 0ULL;
        uint64_t prev_seg_bytes = 0;

        auto seg_cb = [&](const TransferProgress& p) {
            if (p.file_size > 0) known_file_size = p.file_size;
            if (p.bytes_transferred > offset + prev_seg_bytes) {
                uint64_t delta = p.bytes_transferred - (offset + prev_seg_bytes);
                monitor.recordTransferBytes(delta);
                prev_seg_bytes = p.bytes_transferred - offset;
            }
            peak_mbps = std::max(peak_mbps, p.current_speed_mbps);
            if (on_progress) {
                TransferProgress copy = p;
                copy.mode = mode;
                copy.protocol_switches = out.protocol_switches;
                double total_elapsed_s = std::max(1e-6, static_cast<double>(nowMicros() - t0_us) / 1e6);
                copy.avg_speed_mbps = (static_cast<double>(p.bytes_transferred) * 8.0) / (total_elapsed_s * 1e6);
                on_progress(copy);
            }
        };

        if (current_proto == TransportProtocol::TCP) {
            auto r = TcpTransport::clientDownload(
                tcp_sock, remote_name, local_dest_path, cfg, tid, offset, seg_limit,
                seg_cb, cancel_flag, nullptr);
            if (!r) return Result<UnifiedTransferResult>::Err(r.status.message, r.status.error_code);
            offset = r.value.total_bytes_at_end;
            out.sha256_verified = r.value.sha256_verified;
            if (!r.value.sha256_hex.empty()) out.sha256_hex = r.value.sha256_hex;
            peak_mbps = std::max(peak_mbps, r.value.throughput_mbps);
            finished = !r.value.paused_at_boundary;
        } else {
            auto r = UdpTransport::clientDownload(
                udp_sock, udp_server_addr, remote_name, local_dest_path, cfg, tid, offset, seg_limit,
                seg_cb, cancel_flag, nullptr);
            if (!r) return Result<UnifiedTransferResult>::Err(r.status.message, r.status.error_code);
            offset = r.value.total_bytes_at_end;
            out.retransmissions += r.value.retransmissions;
            out.sha256_verified = r.value.sha256_verified;
            if (!r.value.sha256_hex.empty()) out.sha256_hex = r.value.sha256_hex;
            peak_mbps = std::max(peak_mbps, r.value.throughput_mbps);
            finished = !r.value.paused_at_boundary;
        }

        auto snap = monitor.sampleNow();
        rtt_sum += (snap.estimated_srtt_ms > 0.0 ? snap.estimated_srtt_ms : snap.measured_rtt_ms);
        jit_sum += snap.estimated_jitter_ms;
        loss_sum += std::max(snap.measured_probe_loss_pct, snap.estimated_loss_pct);
        metric_samples++;
    }

    std::error_code ec;
    uint64_t final_sz = std::filesystem::exists(local_dest_path, ec)
                            ? std::filesystem::file_size(local_dest_path, ec)
                            : std::max(offset, known_file_size);

    const uint64_t t1_us = nowMicros();
    const double cpu1_ms = readProcessCpuTimeMs();

    out.final_protocol = current_proto;
    out.file_size = final_sz;
    out.bytes_transferred = final_sz;
    out.duration_ms = std::max(0.001, static_cast<double>(t1_us - t0_us) / 1000.0);
    out.avg_throughput_mbps = (static_cast<double>(final_sz) * 8.0) / (out.duration_ms * 1000.0);
    out.peak_throughput_mbps = std::max(peak_mbps, out.avg_throughput_mbps);
    if (metric_samples > 0) {
        out.avg_rtt_ms = rtt_sum / static_cast<double>(metric_samples);
        out.avg_jitter_ms = jit_sum / static_cast<double>(metric_samples);
        out.packet_loss_pct = loss_sum / static_cast<double>(metric_samples);
    }
    out.cpu_usage_pct = std::clamp(((cpu1_ms - cpu0_ms) / out.duration_ms) * 100.0, 0.0, 400.0);

    if (on_progress) {
        TransferProgress done;
        done.transfer_id = tid;
        done.filename = remote_name;
        done.direction = TransferDirection::DOWNLOAD;
        done.mode = mode;
        done.active_protocol = out.final_protocol;
        done.state = TransferState::COMPLETED;
        done.file_size = final_sz;
        done.bytes_transferred = final_sz;
        done.total_chunks = computeChunkCount(final_sz, cfg.tcp_chunk_size);
        done.chunks_completed = done.total_chunks;
        done.current_speed_mbps = out.avg_throughput_mbps;
        done.avg_speed_mbps = out.avg_throughput_mbps;
        done.retransmissions = out.retransmissions;
        done.protocol_switches = out.protocol_switches;
        done.sha256_verified = out.sha256_verified;
        done.sha256_hex = out.sha256_hex;
        on_progress(done);
    }

    return Result<UnifiedTransferResult>::Ok(out);
}

} // namespace aifts
