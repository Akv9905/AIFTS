#include "adaptive/adaptive_engine.hpp"
#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"
#include "network/netem_proxy.hpp"
#include "server/transfer_server.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace aifts;

namespace {

void writeBinaryFile(const std::string& path, size_t size_bytes, uint32_t seed) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    std::mt19937 rng(seed);
    std::vector<uint8_t> buf(65536);
    size_t rem = size_bytes;
    while (rem > 0) {
        size_t n = std::min(rem, buf.size());
        for (size_t i = 0; i < n; ++i) {
            buf[i] = static_cast<uint8_t>(rng() & 0xFFu);
        }
        f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
        rem -= n;
    }
}

NetworkSnapshot makeSnap(NetworkQuality q, double rtt, double jitter, double loss, double retrans) {
    NetworkSnapshot s;
    s.quality = q;
    s.probes_received = 20;
    s.measured_rtt_ms = rtt;
    s.estimated_srtt_ms = rtt;
    s.measured_jitter_ms = jitter;
    s.estimated_jitter_ms = jitter;
    s.measured_probe_loss_pct = loss;
    s.estimated_loss_pct = loss;
    s.estimated_retrans_rate_pct = retrans;
    return s;
}

class Phase5AdaptiveFixture : public ::testing::Test {
protected:
    std::string root_{"transfers/test_phase5_tmp"};
    std::string srv_dir_{root_ + "/server"};
    std::string cli_dir_{root_ + "/client"};

    void SetUp() override {
        Logger::instance().setMinLevel(LogLevel::WARN);
        std::filesystem::remove_all(root_);
        std::filesystem::create_directories(srv_dir_);
        std::filesystem::create_directories(cli_dir_);
    }

    void TearDown() override {
        std::filesystem::remove_all(root_);
    }
};

} // namespace

TEST_F(Phase5AdaptiveFixture, ScoringRulesAndHysteresisCooldown) {
    AdaptiveConfig cfg;
    cfg.min_evaluation_interval_ms = 200;
    cfg.hysteresis_margin = 12.0;
    AdaptiveEngine engine(cfg);

    // 1. Clean low-loss link -> selects UDP
    auto clean = makeSnap(NetworkQuality::EXCELLENT, 2.0, 0.5, 0.0, 0.0);
    TransportProtocol init = engine.selectInitialProtocol(1001, clean);
    EXPECT_EQ(init, TransportProtocol::UDP);

    // 2. Sudden high loss during cooldown -> suppressed by cooldown
    auto degraded = makeSnap(NetworkQuality::CRITICAL, 60.0, 35.0, 5.0, 6.0);
    TransportProtocol during_cooldown = engine.evaluateAtBoundary(1001, 131072, TransportProtocol::UDP, degraded);
    EXPECT_EQ(during_cooldown, TransportProtocol::UDP);
    EXPECT_FALSE(engine.latestDecision().switched);

    // 3. After cooldown expires -> switches cleanly to TCP
    std::this_thread::sleep_for(std::chrono::milliseconds(220));
    TransportProtocol after_cooldown = engine.evaluateAtBoundary(1001, 262144, TransportProtocol::UDP, degraded);
    EXPECT_EQ(after_cooldown, TransportProtocol::TCP);
    EXPECT_TRUE(engine.latestDecision().switched);
    EXPECT_EQ(engine.latestDecision().file_offset, 262144u);

    // 4. Mild fluctuation near tie (marginal UDP advantage < hysteresis_margin) -> held on TCP
    std::this_thread::sleep_for(std::chrono::milliseconds(220));
    auto borderline = makeSnap(NetworkQuality::FAIR, 30.0, 7.0, 0.6, 0.4);
    auto score = engine.scoreSnapshot(borderline);
    ASSERT_LT(std::abs(score.udp_score - score.tcp_score), cfg.hysteresis_margin);
    TransportProtocol held = engine.evaluateAtBoundary(1001, 393216, TransportProtocol::TCP, borderline);
    EXPECT_EQ(held, TransportProtocol::TCP);

    EXPECT_EQ(engine.decisionHistory().size(), 4u);
}

TEST_F(Phase5AdaptiveFixture, LiveMidTransferSwitchFromUdpToTcpWhenLossAppears) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    // Route UDP through proxy (initially clean 0% loss so Adaptive starts on UDP).
    UdpImpairmentProxy proxy(0, "127.0.0.1", server.udpPort());
    NetemPolicy clean_pol;
    proxy.setPolicy(clean_pol);
    ASSERT_TRUE(proxy.start().ok);

    const size_t file_size = 1280 * 1024 + 123; // ~1.28 MiB
    std::string src_file = cli_dir_ + "/adaptive_src.bin";
    writeBinaryFile(src_file, file_size, 909);
    auto expected_sha = Sha256::hashFile(src_file);
    ASSERT_TRUE(expected_sha.ok());

    TransferConfig ccfg;
    ccfg.tcp_chunk_size = 32768;
    ccfg.udp_payload_size = 1400;
    ccfg.adaptive_segment_bytes = 262144; // 256 KiB segments -> ~5 safe switch boundaries

    TransferClient client(ccfg);
    AdaptiveConfig acfg;
    acfg.min_evaluation_interval_ms = 250;
    acfg.hysteresis_margin = 10.0;
    client.adaptiveEngine().setConfig(acfg);

    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort(), proxy.listenPort()).ok);

    // Let active probes establish clean link telemetry first.
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    auto initial_snap = client.networkMonitor().sampleNow();
    EXPECT_EQ(initial_snap.measured_probe_loss_pct, 0.0);

    bool degraded_triggered = false;
    auto res = client.uploadFile(
        src_file,
        TransferMode::ADAPTIVE,
        "adaptive_remote.bin",
        [&](const TransferProgress& p) {
            // Once the first UDP segment finishes (~20%), degrade the UDP link mid-transfer!
            if (!degraded_triggered && p.bytes_transferred >= 262144) {
                degraded_triggered = true;
                NetemPolicy bad_pol;
                bad_pol.loss_rate = 0.25;   // Severe packet loss on UDP
                bad_pol.base_delay_ms = 20;
                bad_pol.jitter_ms = 25;
                proxy.setPolicy(bad_pol);
                // Allow probes + segment pacing to observe degradation at next boundary.
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
            }
        });

    ASSERT_TRUE(res.ok()) << res.status.message;
    EXPECT_EQ(res.value.initial_protocol, TransportProtocol::UDP);
    EXPECT_EQ(res.value.final_protocol, TransportProtocol::TCP);
    EXPECT_GE(res.value.protocol_switches, 1u);
    EXPECT_TRUE(res.value.sha256_verified);
    EXPECT_EQ(res.value.sha256_hex, expected_sha.value);

    auto srv_sha = Sha256::hashFile(srv_dir_ + "/adaptive_remote.bin");
    ASSERT_TRUE(srv_sha.ok());
    EXPECT_EQ(srv_sha.value, expected_sha.value);

    auto decisions = client.adaptiveEngine().decisionHistory();
    ASSERT_GE(decisions.size(), 2u);
    bool found_switch_log = false;
    for (const auto& d : decisions) {
        if (d.switched && d.previous_protocol == TransportProtocol::UDP &&
            d.selected_protocol == TransportProtocol::TCP) {
            found_switch_log = true;
            EXPECT_FALSE(d.reason.empty());
        }
    }
    EXPECT_TRUE(found_switch_log);

    client.disconnect();
    proxy.stop();
    server.stop();
}
