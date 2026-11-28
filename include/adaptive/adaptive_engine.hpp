#pragma once

#include "common/types.hpp"
#include "network/network_monitor.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace aifts {

/// Configurable scoring weights, thresholds, hysteresis, and cooldown parameters
/// governing dynamic TCP vs UDP protocol selection.
struct AdaptiveConfig {
    double high_loss_threshold_pct{1.5};     // Packet loss above this favors TCP
    double low_loss_threshold_pct{0.5};      // Packet loss below this favors UDP
    double high_jitter_threshold_ms{20.0};   // Jitter above this indicates unstable link -> TCP
    double high_rtt_threshold_ms{120.0};     // High RTT threshold
    double high_retrans_rate_pct{2.5};     // RUDP retransmission rate above this favors TCP

    double hysteresis_margin{12.0};          // Candidate protocol must beat active by >= margin
    uint64_t min_evaluation_interval_ms{1500}; // Minimum time between protocol switches

    double loss_penalty_weight{18.0};
    double jitter_penalty_weight{1.1};
    double retrans_penalty_weight{10.0};
    size_t max_history_entries{500};
};

struct ProtocolScore {
    double tcp_score{0.0};
    double udp_score{0.0};
    TransportProtocol recommended{TransportProtocol::TCP};
    std::string reason;
};

struct ProtocolDecisionRecord {
    std::string timestamp;
    uint64_t timestamp_ms{0};
    uint64_t transfer_id{0};
    uint64_t file_offset{0};
    TransportProtocol previous_protocol{TransportProtocol::TCP};
    TransportProtocol selected_protocol{TransportProtocol::TCP};
    bool switched{false};
    double tcp_score{0.0};
    double udp_score{0.0};
    NetworkSnapshot metrics{};
    std::string reason;
};

/// Intelligent protocol selection engine (Module F).
/// Scores TCP vs Reliable UDP using real-time NetworkMonitor metrics, applies
/// hysteresis and cooldown guards to prevent oscillation, and logs every decision.
class AdaptiveEngine {
public:
    explicit AdaptiveEngine(AdaptiveConfig cfg = {});

    void setConfig(const AdaptiveConfig& cfg);
    AdaptiveConfig config() const;

    /// Computes transparent [0..100] scores for TCP and UDP given real measurements.
    ProtocolScore scoreSnapshot(const NetworkSnapshot& snap) const;

    /// Selects initial transport protocol before beginning a transfer session.
    TransportProtocol selectInitialProtocol(uint64_t transfer_id, const NetworkSnapshot& snap);

    /// Evaluates whether to switch protocols at a safe chunk/segment boundary.
    /// Enforces min_evaluation_interval_ms cooldown and hysteresis_margin.
    TransportProtocol evaluateAtBoundary(
        uint64_t transfer_id,
        uint64_t file_offset,
        TransportProtocol current_protocol,
        const NetworkSnapshot& snap);

    std::vector<ProtocolDecisionRecord> decisionHistory(size_t max_entries = 100) const;
    ProtocolDecisionRecord latestDecision() const;
    void clearHistory();

private:
    void recordDecisionLocked(const ProtocolDecisionRecord& rec);
    static std::string currentTimestampStr();

    mutable std::mutex mutex_;
    AdaptiveConfig cfg_;
    uint64_t last_switch_ms_{0};
    std::deque<ProtocolDecisionRecord> history_;
};

} // namespace aifts
