#include "network/network_monitor.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace aifts {

std::string NetworkSnapshot::summaryString() const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2)
        << "Quality=" << toString(quality)
        << " | RTT(Measured/Est)=" << measured_rtt_ms << "/" << estimated_srtt_ms << " ms"
        << " | Loss(Measured/Est)=" << measured_probe_loss_pct << "/" << estimated_loss_pct << "%"
        << " | Jitter(Measured/Est)=" << measured_jitter_ms << "/" << estimated_jitter_ms << " ms"
        << " | Throughput(" << (has_measured_throughput ? "Measured" : "Est") << ")="
        << (has_measured_throughput ? measured_throughput_mbps : estimated_bandwidth_mbps) << " Mbps"
        << " | Retx=" << measured_retransmissions
        << " (EstRate=" << estimated_retrans_rate_pct << "%)";
    return oss.str();
}

NetworkMonitor::NetworkMonitor(NetworkMonitorConfig cfg) : cfg_(cfg) {}

NetworkMonitor::~NetworkMonitor() {
    stop();
}

Status NetworkMonitor::start(const std::string& host, uint16_t udp_port) {
    stop();
    auto resolved = SocketAddress::resolve(host, udp_port, SOCK_DGRAM);
    if (!resolved) {
        return resolved.status;
    }

    Status st = probe_sock_.bind("0.0.0.0", 0);
    if (!st) {
        return st;
    }
    probe_sock_.setBufferSizes(256 * 1024, 256 * 1024);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_addr_ = resolved.value;
        last_retx_decay_ms_ = nowMillis();
    }

    running_.store(true);
    probe_thread_ = std::thread(&NetworkMonitor::probeLoop, this);
    AIFTS_LOG_INFO("NetMon", "Started active monitoring -> " + resolved.value.toString() +
                                 " (interval=" + std::to_string(cfg_.probe_interval_ms) + "ms)");
    return Status::Ok();
}

void NetworkMonitor::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    probe_sock_.close();
    if (probe_thread_.joinable()) {
        probe_thread_.join();
    }
}

void NetworkMonitor::resetStats() {
    std::lock_guard<std::mutex> lock(mutex_);
    current_ = NetworkSnapshot{};
    history_.clear();
    pending_probes_.clear();
    probe_outcomes_.clear();
    throughput_window_.clear();
    has_prev_rtt_ = false;
    prev_rtt_ms_ = 0.0;
    srtt_init_ = false;
    recent_udp_pkts_ = 0;
    recent_udp_retx_ = 0;
    last_retx_decay_ms_ = nowMillis();
}

void NetworkMonitor::recordTransferBytes(uint64_t bytes_delta) {
    if (bytes_delta == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t now_ms = nowMillis();
    throughput_window_.push_back(ByteSample{now_ms, bytes_delta});
    updateThroughputLocked(now_ms);
}

void NetworkMonitor::recordUdpPacketStats(uint64_t packets_sent_delta, uint64_t retrans_delta) {
    std::lock_guard<std::mutex> lock(mutex_);
    current_.measured_packets_sent += packets_sent_delta;
    current_.measured_retransmissions += retrans_delta;
    recent_udp_pkts_ += packets_sent_delta;
    recent_udp_retx_ += retrans_delta;

    if (recent_udp_pkts_ > 0) {
        double inst_retx_pct = (static_cast<double>(recent_udp_retx_) * 100.0) /
                               static_cast<double>(recent_udp_pkts_);
        current_.estimated_retrans_rate_pct =
            0.5 * current_.estimated_retrans_rate_pct + 0.5 * std::min(100.0, inst_retx_pct);
    }

    // Combined estimated loss blends active probe loss with observed RUDP retransmission rate.
    double combined = std::max(current_.measured_probe_loss_pct, current_.estimated_retrans_rate_pct);
    current_.estimated_loss_pct = 0.7 * current_.estimated_loss_pct + 0.3 * combined;
    current_.quality = classifyQuality(current_);
}

NetworkSnapshot NetworkMonitor::sampleNow() {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t now_ms = nowMillis();
    updateThroughputLocked(now_ms);
    commitSnapshotLocked(now_ms);
    return current_;
}

NetworkSnapshot NetworkMonitor::latestSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

std::vector<NetworkSnapshot> NetworkMonitor::history(size_t max_points) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (history_.empty() || max_points == 0) return {};
    size_t n = std::min(max_points, history_.size());
    auto start = history_.end() - static_cast<std::ptrdiff_t>(n);
    return std::vector<NetworkSnapshot>(start, history_.end());
}

NetworkQuality NetworkMonitor::classifyQuality(const NetworkSnapshot& s) {
    if (s.probes_received == 0 && s.probes_lost == 0) {
        return NetworkQuality::UNKNOWN;
    }
    double loss = std::max(s.measured_probe_loss_pct, s.estimated_loss_pct);
    double rtt = s.estimated_srtt_ms > 0.0 ? s.estimated_srtt_ms : s.measured_rtt_ms;
    double jit = s.estimated_jitter_ms;

    if (loss >= 5.0 || rtt >= 250.0 || jit >= 60.0) return NetworkQuality::CRITICAL;
    if (loss >= 2.0 || rtt >= 150.0 || jit >= 35.0) return NetworkQuality::POOR;
    if (loss >= 0.8 || rtt >= 80.0 || jit >= 15.0)  return NetworkQuality::FAIR;
    if (loss >= 0.2 || rtt >= 30.0 || jit >= 5.0)   return NetworkQuality::GOOD;
    return NetworkQuality::EXCELLENT;
}

void NetworkMonitor::updateThroughputLocked(uint64_t now_ms) {
    while (!throughput_window_.empty() &&
           now_ms - throughput_window_.front().timestamp_ms > cfg_.throughput_window_ms) {
        throughput_window_.pop_front();
    }

    if (throughput_window_.empty()) {
        current_.measured_throughput_mbps = 0.0;
        current_.has_measured_throughput = false;
        return;
    }

    uint64_t total_bytes = 0;
    for (const auto& s : throughput_window_) {
        total_bytes += s.bytes;
    }

    uint64_t span_ms = std::max<uint64_t>(50, now_ms - throughput_window_.front().timestamp_ms);
    double mbps = (static_cast<double>(total_bytes) * 8.0) / (static_cast<double>(span_ms) * 1000.0);
    current_.measured_throughput_mbps = mbps;
    current_.has_measured_throughput = true;
    if (current_.estimated_bandwidth_mbps <= 0.0) {
        current_.estimated_bandwidth_mbps = mbps;
    } else {
        current_.estimated_bandwidth_mbps = 0.7 * current_.estimated_bandwidth_mbps + 0.3 * mbps;
    }
}

void NetworkMonitor::commitSnapshotLocked(uint64_t now_ms) {
    current_.timestamp_ms = now_ms;
    current_.quality = classifyQuality(current_);
    if (history_.size() >= cfg_.history_capacity) {
        history_.pop_front();
    }
    history_.push_back(current_);
}

void NetworkMonitor::probeLoop() {
    std::vector<uint8_t> rx_buf(2048);
    uint64_t last_probe_sent_ms = 0;

    while (running_.load()) {
        uint64_t now_ms = nowMillis();
        if (now_ms - last_probe_sent_ms >= cfg_.probe_interval_ms) {
            uint32_t seq = 0;
            uint64_t send_us = nowMicros();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                seq = next_probe_seq_++;
                pending_probes_[seq] = PendingProbe{seq, send_us, now_ms};
                current_.probes_sent++;
            }

            UdpPacketHeader ph{};
            ph.type = UdpPktType::PROBE_PING;
            ph.seq_num = seq;
            ph.timestamp_us = send_us;
            auto encoded = wire::encodeUdpPacket(ph, nullptr, 0);
            probe_sock_.sendTo(encoded.data(), encoded.size(), target_addr_);
            last_probe_sent_ms = now_ms;
        }

        // Wait up to 40ms for incoming PROBE_PONG packets, draining any available replies.
        int poll_ms = 40;
        while (running_.load()) {
            SocketAddress src{};
            auto rx = probe_sock_.recvFrom(rx_buf.data(), rx_buf.size(), src, poll_ms);
            poll_ms = 0;
            if (!rx) {
                break;
            }
            UdpPacketHeader rhdr{};
            const uint8_t* rp = nullptr;
            size_t rlen = 0;
            if (!wire::decodeUdpPacket(rx_buf.data(), rx.value, rhdr, rp, rlen)) {
                continue;
            }
            if (rhdr.type == UdpPktType::PROBE_PONG) {
                uint64_t recv_us = nowMicros();
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = pending_probes_.find(rhdr.seq_num);
                if (it != pending_probes_.end()) {
                    double rtt_ms = static_cast<double>(recv_us - it->second.sent_us) / 1000.0;
                    pending_probes_.erase(it);

                    current_.probes_received++;
                    current_.measured_rtt_ms = rtt_ms;
                    if (current_.probes_received == 1 || rtt_ms < current_.measured_min_rtt_ms) {
                        current_.measured_min_rtt_ms = rtt_ms;
                    }
                    if (rtt_ms > current_.measured_max_rtt_ms) {
                        current_.measured_max_rtt_ms = rtt_ms;
                    }

                    if (!srtt_init_) {
                        current_.estimated_srtt_ms = rtt_ms;
                        srtt_init_ = true;
                    } else {
                        current_.estimated_srtt_ms = 0.875 * current_.estimated_srtt_ms + 0.125 * rtt_ms;
                    }

                    if (has_prev_rtt_) {
                        double diff = std::abs(rtt_ms - prev_rtt_ms_);
                        current_.measured_jitter_ms = diff;
                        // RFC 3550 smoothed interarrival jitter estimator
                        current_.estimated_jitter_ms += (diff - current_.estimated_jitter_ms) / 16.0;
                    }
                    prev_rtt_ms_ = rtt_ms;
                    has_prev_rtt_ = true;

                    probe_outcomes_.push_back(true);
                    if (probe_outcomes_.size() > cfg_.probe_window_size) {
                        probe_outcomes_.pop_front();
                    }
                }
            }
        }

        // Expire timed-out probes and commit periodic history snapshot.
        now_ms = nowMillis();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            uint64_t timeout_ms = cfg_.probe_timeout_ms;
            if (srtt_init_) {
                timeout_ms = std::clamp<uint64_t>(
                    static_cast<uint64_t>(current_.estimated_srtt_ms * 4.0 + 250.0),
                    cfg_.probe_timeout_ms, 2000ULL);
            }

            for (auto it = pending_probes_.begin(); it != pending_probes_.end();) {
                if (now_ms - it->second.sent_ms >= timeout_ms) {
                    current_.probes_lost++;
                    probe_outcomes_.push_back(false);
                    if (probe_outcomes_.size() > cfg_.probe_window_size) {
                        probe_outcomes_.pop_front();
                    }
                    it = pending_probes_.erase(it);
                } else {
                    ++it;
                }
            }

            if (!probe_outcomes_.empty()) {
                size_t lost_cnt = 0;
                for (bool ok : probe_outcomes_) {
                    if (!ok) lost_cnt++;
                }
                current_.measured_probe_loss_pct =
                    (static_cast<double>(lost_cnt) * 100.0) / static_cast<double>(probe_outcomes_.size());
            }

            // Periodically decay recent retransmission window when idle so stale loss doesn't stick forever.
            if (now_ms - last_retx_decay_ms_ >= 2000) {
                recent_udp_pkts_ /= 2;
                recent_udp_retx_ /= 2;
                if (recent_udp_pkts_ == 0) {
                    current_.estimated_retrans_rate_pct *= 0.5;
                }
                last_retx_decay_ms_ = now_ms;
            }

            double combined_loss = std::max(current_.measured_probe_loss_pct,
                                            current_.estimated_retrans_rate_pct);
            current_.estimated_loss_pct = 0.6 * current_.estimated_loss_pct + 0.4 * combined_loss;

            updateThroughputLocked(now_ms);

            if (history_.empty() || now_ms - history_.back().timestamp_ms >= cfg_.probe_interval_ms) {
                commitSnapshotLocked(now_ms);
            }
        }
    }
}

} // namespace aifts
