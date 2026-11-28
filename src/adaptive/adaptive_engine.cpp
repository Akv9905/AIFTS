#include "adaptive/adaptive_engine.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace aifts {

AdaptiveEngine::AdaptiveEngine(AdaptiveConfig cfg) : cfg_(cfg) {}

void AdaptiveEngine::setConfig(const AdaptiveConfig& cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    cfg_ = cfg;
}

AdaptiveConfig AdaptiveEngine::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cfg_;
}

ProtocolScore AdaptiveEngine::scoreSnapshot(const NetworkSnapshot& snap) const {
    AdaptiveConfig cfg = config();
    ProtocolScore out;

    if (snap.quality == NetworkQuality::UNKNOWN && snap.probes_received == 0 && snap.probes_lost == 0) {
        out.tcp_score = 75.0;
        out.udp_score = 55.0;
        out.recommended = TransportProtocol::TCP;
        out.reason = "No active probe telemetry yet; defaulting conservatively to TCP";
        return out;
    }

    double loss = std::max(snap.measured_probe_loss_pct, snap.estimated_loss_pct);
    double rtt = snap.estimated_srtt_ms > 0.0 ? snap.estimated_srtt_ms : snap.measured_rtt_ms;
    double jitter = std::max(snap.measured_jitter_ms * 0.4, snap.estimated_jitter_ms);
    double retrans = snap.estimated_retrans_rate_pct;

    // UDP baseline starts higher on clean links due to minimal framing overhead and direct window control.
    double udp = 88.0;
    double tcp = 74.0;

    // Penalize UDP as packet loss, jitter, or retransmissions rise.
    udp -= loss * cfg.loss_penalty_weight;
    udp -= jitter * cfg.jitter_penalty_weight;
    udp -= retrans * cfg.retrans_penalty_weight;

    if (loss >= cfg.high_loss_threshold_pct) {
        udp -= 15.0;
        tcp += 10.0;
    }
    if (jitter >= cfg.high_jitter_threshold_ms) {
        udp -= 12.0;
        tcp += 8.0;
    }
    if (retrans >= cfg.high_retrans_rate_pct) {
        udp -= 12.0;
        tcp += 8.0;
    }
    if (rtt > cfg.high_rtt_threshold_ms) {
        udp -= (rtt - cfg.high_rtt_threshold_ms) * 0.08;
        tcp += 4.0;
    }

    // Reward UDP when link is genuinely low-loss and low-jitter.
    if (loss <= cfg.low_loss_threshold_pct &&
        jitter <= cfg.high_jitter_threshold_ms * 0.4 &&
        retrans <= cfg.high_retrans_rate_pct * 0.5) {
        udp += 7.0;
    }

    // TCP gains relative resilience score under degraded conditions.
    tcp += std::min(16.0, loss * 2.5 + jitter * 0.15 + retrans * 1.5);

    out.tcp_score = std::clamp(tcp, 0.0, 100.0);
    out.udp_score = std::clamp(udp, 0.0, 100.0);
    out.recommended = (out.udp_score > out.tcp_score) ? TransportProtocol::UDP : TransportProtocol::TCP;

    std::ostringstream reason;
    reason << std::fixed << std::setprecision(2);
    if (loss >= cfg.high_loss_threshold_pct) {
        reason << "High packet loss (" << loss << "% >= " << cfg.high_loss_threshold_pct
               << "%); preferring TCP";
    } else if (retrans >= cfg.high_retrans_rate_pct) {
        reason << "High retransmission rate (" << retrans << "% >= " << cfg.high_retrans_rate_pct
               << "%); reconsidering UDP in favor of TCP";
    } else if (jitter >= cfg.high_jitter_threshold_ms) {
        reason << "Unstable network jitter (" << jitter << " ms >= " << cfg.high_jitter_threshold_ms
               << " ms); preferring TCP";
    } else if (out.recommended == TransportProtocol::UDP) {
        reason << "Low packet loss (" << loss << "%) and stable jitter (" << jitter
               << " ms); selecting UDP for higher efficiency";
    } else {
        reason << "Network conditions (loss=" << loss << "%, jitter=" << jitter
               << " ms, RTT=" << rtt << " ms) favor TCP";
    }
    out.reason = reason.str();
    return out;
}

TransportProtocol AdaptiveEngine::selectInitialProtocol(uint64_t transfer_id, const NetworkSnapshot& snap) {
    ProtocolScore sc = scoreSnapshot(snap);
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t now = nowMillis();
    last_switch_ms_ = now;

    ProtocolDecisionRecord rec;
    rec.timestamp = currentTimestampStr();
    rec.timestamp_ms = now;
    rec.transfer_id = transfer_id;
    rec.file_offset = 0;
    rec.previous_protocol = sc.recommended;
    rec.selected_protocol = sc.recommended;
    rec.switched = false;
    rec.tcp_score = sc.tcp_score;
    rec.udp_score = sc.udp_score;
    rec.metrics = snap;
    rec.reason = "Initial selection: " + sc.reason;
    recordDecisionLocked(rec);

    AIFTS_LOG_INFO("Adaptive", "tid=" + std::to_string(transfer_id) + " initial=" +
                                   toString(rec.selected_protocol) + " (TCP=" +
                                   std::to_string(static_cast<int>(sc.tcp_score)) + ", UDP=" +
                                   std::to_string(static_cast<int>(sc.udp_score)) + ") | " + rec.reason);
    return rec.selected_protocol;
}

TransportProtocol AdaptiveEngine::evaluateAtBoundary(
    uint64_t transfer_id,
    uint64_t file_offset,
    TransportProtocol current_protocol,
    const NetworkSnapshot& snap) {
    ProtocolScore sc = scoreSnapshot(snap);
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t now = nowMillis();

    ProtocolDecisionRecord rec;
    rec.timestamp = currentTimestampStr();
    rec.timestamp_ms = now;
    rec.transfer_id = transfer_id;
    rec.file_offset = file_offset;
    rec.previous_protocol = current_protocol;
    rec.tcp_score = sc.tcp_score;
    rec.udp_score = sc.udp_score;
    rec.metrics = snap;

    if (sc.recommended == current_protocol) {
        rec.selected_protocol = current_protocol;
        rec.switched = false;
        rec.reason = "Retaining " + std::string(toString(current_protocol)) + ": " + sc.reason;
        recordDecisionLocked(rec);
        return current_protocol;
    }

    double current_score = (current_protocol == TransportProtocol::TCP) ? sc.tcp_score : sc.udp_score;
    double candidate_score = (sc.recommended == TransportProtocol::TCP) ? sc.tcp_score : sc.udp_score;
    double margin = candidate_score - current_score;

    if (last_switch_ms_ != 0 && (now - last_switch_ms_) < cfg_.min_evaluation_interval_ms) {
        rec.selected_protocol = current_protocol;
        rec.switched = false;
        rec.reason = "Switch to " + std::string(toString(sc.recommended)) +
                     " suppressed by cooldown (" + std::to_string(now - last_switch_ms_) +
                     "ms < " + std::to_string(cfg_.min_evaluation_interval_ms) + "ms): " + sc.reason;
        recordDecisionLocked(rec);
        return current_protocol;
    }

    if (margin < cfg_.hysteresis_margin) {
        rec.selected_protocol = current_protocol;
        rec.switched = false;
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1)
            << "Switch to " << toString(sc.recommended) << " suppressed by hysteresis (delta="
            << margin << " < " << cfg_.hysteresis_margin << "): " << sc.reason;
        rec.reason = oss.str();
        recordDecisionLocked(rec);
        return current_protocol;
    }

    rec.selected_protocol = sc.recommended;
    rec.switched = true;
    rec.reason = "Switched " + std::string(toString(current_protocol)) + " -> " +
                 toString(sc.recommended) + " at offset " + std::to_string(file_offset) +
                 ": " + sc.reason;
    last_switch_ms_ = now;
    recordDecisionLocked(rec);

    AIFTS_LOG_INFO("Adaptive", "tid=" + std::to_string(transfer_id) + " " + rec.reason);
    return rec.selected_protocol;
}

std::vector<ProtocolDecisionRecord> AdaptiveEngine::decisionHistory(size_t max_entries) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (history_.empty() || max_entries == 0) return {};
    size_t n = std::min(max_entries, history_.size());
    auto start = history_.end() - static_cast<std::ptrdiff_t>(n);
    return std::vector<ProtocolDecisionRecord>(start, history_.end());
}

ProtocolDecisionRecord AdaptiveEngine::latestDecision() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (history_.empty()) return ProtocolDecisionRecord{};
    return history_.back();
}

void AdaptiveEngine::clearHistory() {
    std::lock_guard<std::mutex> lock(mutex_);
    history_.clear();
    last_switch_ms_ = 0;
}

void AdaptiveEngine::recordDecisionLocked(const ProtocolDecisionRecord& rec) {
    if (history_.size() >= cfg_.max_history_entries) {
        history_.pop_front();
    }
    history_.push_back(rec);
}

std::string AdaptiveEngine::currentTimestampStr() {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%H:%M:%S") << '.'
        << std::setw(3) << std::setfill('0') << ms.count();
    return oss.str();
}

} // namespace aifts
