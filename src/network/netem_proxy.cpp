#include "network/netem_proxy.hpp"
#include "common/types.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <unordered_map>
#include <vector>

namespace aifts {

namespace {

struct ScheduledDatagram {
    uint64_t release_us{0};
    bool to_server{true};
    std::string client_key;
    std::vector<uint8_t> bytes;

    bool operator>(const ScheduledDatagram& other) const {
        return release_us > other.release_us;
    }
};

struct ClientNatEntry {
    SocketAddress client_addr{};
    std::unique_ptr<UdpSocket> upstream_sock;
    uint64_t last_seen_ms{0};
};

} // namespace

UdpImpairmentProxy::UdpImpairmentProxy(uint16_t listen_port, const std::string& target_host, uint16_t target_port)
    : listen_port_(listen_port), target_host_(target_host), target_port_(target_port) {}

UdpImpairmentProxy::~UdpImpairmentProxy() {
    stop();
}

Status UdpImpairmentProxy::start() {
    if (running_.load()) return Status::Err("Proxy already running");

    auto res = SocketAddress::resolve(target_host_, target_port_, SOCK_DGRAM);
    if (!res) return res.status;
    target_addr_ = res.value;

    Status st = listen_sock_.bind("127.0.0.1", listen_port_);
    if (!st) return st;
    listen_sock_.setBufferSizes(4 * 1024 * 1024, 4 * 1024 * 1024);

    running_.store(true);
    worker_ = std::thread(&UdpImpairmentProxy::runLoop, this);
    return Status::Ok();
}

void UdpImpairmentProxy::stop() {
    if (!running_.exchange(false)) return;
    listen_sock_.close();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void UdpImpairmentProxy::setPolicy(const NetemPolicy& policy) {
    std::lock_guard<std::mutex> lock(policy_mutex_);
    policy_ = policy;
}

NetemPolicy UdpImpairmentProxy::policy() const {
    std::lock_guard<std::mutex> lock(policy_mutex_);
    return policy_;
}

void UdpImpairmentProxy::runLoop() {
    std::mt19937_64 rng(nowMicros() ^ 0x9E3779B97F4A7C15ULL);
    std::uniform_real_distribution<double> uni(0.0, 1.0);

    std::priority_queue<ScheduledDatagram, std::vector<ScheduledDatagram>, std::greater<ScheduledDatagram>> pq;
    std::unordered_map<std::string, ClientNatEntry> nat_table;
    std::vector<uint8_t> buf(65536);
    uint64_t next_tx_slot_us = nowMicros();

    auto schedulePacket = [&](bool to_server, const std::string& client_key, std::vector<uint8_t> data) {
        NetemPolicy pol = policy();
        if (pol.blackout || (pol.loss_rate > 0.0 && uni(rng) < pol.loss_rate)) {
            dropped_.fetch_add(1);
            return;
        }

        if (pol.corrupt_rate > 0.0 && data.size() > 50 && uni(rng) < pol.corrupt_rate) {
            data[data.size() - 1] ^= 0x55;
        }

        uint64_t now_us = nowMicros();
        int64_t delay_ms = static_cast<int64_t>(pol.base_delay_ms);
        if (pol.jitter_ms > 0) {
            std::uniform_int_distribution<int64_t> jdist(
                -static_cast<int64_t>(pol.jitter_ms),
                static_cast<int64_t>(pol.jitter_ms));
            delay_ms = std::max<int64_t>(0, delay_ms + jdist(rng));
        }

        uint64_t release = now_us + static_cast<uint64_t>(delay_ms) * 1000ULL;
        if (pol.reorder_rate > 0.0 && uni(rng) < pol.reorder_rate) {
            release += 15000ULL;
            reordered_.fetch_add(1);
        }

        if (pol.bandwidth_kbps > 0) {
            double tx_us = (static_cast<double>(data.size()) * 8.0 * 1000.0) /
                           static_cast<double>(pol.bandwidth_kbps);
            next_tx_slot_us = std::max(next_tx_slot_us, now_us) + static_cast<uint64_t>(tx_us);
            release = std::max(release, next_tx_slot_us);
        }

        if (pol.duplicate_rate > 0.0 && uni(rng) < pol.duplicate_rate) {
            duplicated_.fetch_add(1);
            pq.push(ScheduledDatagram{release + 1000ULL, to_server, client_key, data});
        }

        pq.push(ScheduledDatagram{release, to_server, client_key, std::move(data)});
    };

    while (running_.load()) {
        uint64_t now_us = nowMicros();
        while (!pq.empty() && pq.top().release_us <= now_us) {
            auto item = pq.top();
            pq.pop();
            auto it = nat_table.find(item.client_key);
            if (it == nat_table.end()) continue;
            if (item.to_server) {
                it->second.upstream_sock->sendTo(item.bytes.data(), item.bytes.size(), target_addr_);
            } else {
                listen_sock_.sendTo(item.bytes.data(), item.bytes.size(), it->second.client_addr);
            }
            forwarded_.fetch_add(1);
        }

        int poll_ms = (pq.empty() && nat_table.empty()) ? 5 : 1;
        bool activity = false;

        do {
            activity = false;
            SocketAddress csrc{};
            auto r1 = listen_sock_.recvFrom(buf.data(), buf.size(), csrc, poll_ms);
            poll_ms = 0;
            if (r1) {
                activity = true;
                std::string key = csrc.toString();
                auto it = nat_table.find(key);
                if (it == nat_table.end()) {
                    ClientNatEntry entry;
                    entry.client_addr = csrc;
                    entry.upstream_sock = std::make_unique<UdpSocket>();
                    if (entry.upstream_sock->bind("0.0.0.0", 0).ok) {
                        entry.upstream_sock->setBufferSizes(4 * 1024 * 1024, 4 * 1024 * 1024);
                        entry.last_seen_ms = nowMillis();
                        it = nat_table.emplace(key, std::move(entry)).first;
                    }
                }
                if (it != nat_table.end()) {
                    it->second.last_seen_ms = nowMillis();
                    std::vector<uint8_t> pkt(buf.data(), buf.data() + r1.value);
                    schedulePacket(true, key, std::move(pkt));
                }
            }

            for (auto& [key, entry] : nat_table) {
                SocketAddress ssrc{};
                auto r2 = entry.upstream_sock->recvFrom(buf.data(), buf.size(), ssrc, 0);
                if (r2) {
                    activity = true;
                    entry.last_seen_ms = nowMillis();
                    std::vector<uint8_t> pkt(buf.data(), buf.data() + r2.value);
                    schedulePacket(false, key, std::move(pkt));
                }
            }
        } while (activity && running_.load());
    }
}

} // namespace aifts
