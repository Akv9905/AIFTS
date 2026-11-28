#pragma once

#include "network/socket.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace aifts {

/// Configurable real-socket packet impairment proxy (similar in role to Linux `tc netem`),
/// forwarding genuine OS UDP datagrams between a client port and server port while applying
/// real packet drops, out-of-order reordering, duplication, latency, jitter, corruption,
/// and bandwidth throttling for testing across macOS and Linux without elevated privileges.
struct NetemPolicy {
    double loss_rate{0.0};        // Probability [0.0, 1.0] of dropping a packet
    double duplicate_rate{0.0};   // Probability [0.0, 1.0] of duplicating a packet
    double reorder_rate{0.0};     // Probability [0.0, 1.0] of delaying a packet behind subsequent ones
    double corrupt_rate{0.0};     // Probability [0.0, 1.0] of flipping a bit in payload
    uint32_t base_delay_ms{0};    // One-way base latency in ms
    uint32_t jitter_ms{0};        // Uniform +/- jitter around base_delay_ms
    uint32_t bandwidth_kbps{0};   // Optional egress rate cap (0 = unlimited)
    bool blackout{false};         // If true, drop all packets (simulates link interruption)
};

class UdpImpairmentProxy {
public:
    UdpImpairmentProxy(uint16_t listen_port, const std::string& target_host, uint16_t target_port);
    ~UdpImpairmentProxy();

    Status start();
    void stop();

    uint16_t listenPort() const { return listen_sock_.boundPort(); }
    void setPolicy(const NetemPolicy& policy);
    NetemPolicy policy() const;

    uint64_t packetsForwarded() const { return forwarded_.load(); }
    uint64_t packetsDropped() const { return dropped_.load(); }
    uint64_t packetsDuplicated() const { return duplicated_.load(); }
    uint64_t packetsReordered() const { return reordered_.load(); }

private:
    void runLoop();

    uint16_t listen_port_;
    std::string target_host_;
    uint16_t target_port_;

    UdpSocket listen_sock_;
    UdpSocket upstream_sock_;
    SocketAddress target_addr_{};

    std::atomic<bool> running_{false};
    std::thread worker_;

    mutable std::mutex policy_mutex_;
    NetemPolicy policy_{};

    std::atomic<uint64_t> forwarded_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> duplicated_{0};
    std::atomic<uint64_t> reordered_{0};
};

} // namespace aifts
