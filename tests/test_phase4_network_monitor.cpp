#include "common/logger.hpp"
#include "network/netem_proxy.hpp"
#include "network/network_monitor.hpp"
#include "server/transfer_server.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <thread>

using namespace aifts;

TEST(Phase4NetworkMonitorTest, MeasuresCleanLinkLatencyAndZeroLoss) {
    Logger::instance().setMinLevel(LogLevel::WARN);
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = "transfers/test_phase4_tmp";

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    NetworkMonitorConfig mcfg;
    mcfg.probe_interval_ms = 50;
    mcfg.probe_timeout_ms = 250;
    mcfg.probe_window_size = 20;

    NetworkMonitor monitor(mcfg);
    ASSERT_TRUE(monitor.start("127.0.0.1", server.udpPort()).ok);

    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    auto snap = monitor.sampleNow();

    EXPECT_GE(snap.probes_sent, 5u);
    EXPECT_GE(snap.probes_received, 5u);
    EXPECT_EQ(snap.probes_lost, 0u);
    EXPECT_DOUBLE_EQ(snap.measured_probe_loss_pct, 0.0);
    EXPECT_LT(snap.measured_rtt_ms, 20.0);
    EXPECT_GE(snap.estimated_srtt_ms, 0.0);
    EXPECT_FALSE(snap.has_measured_throughput);
    EXPECT_EQ(snap.quality, NetworkQuality::EXCELLENT);
    EXPECT_GE(monitor.history().size(), 2u);

    monitor.stop();
    server.stop();
    std::filesystem::remove_all("transfers/test_phase4_tmp");
}

TEST(Phase4NetworkMonitorTest, DetectsRealPacketLossLatencyAndJitterThroughProxy) {
    Logger::instance().setMinLevel(LogLevel::WARN);
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = "transfers/test_phase4_tmp2";

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    UdpImpairmentProxy proxy(0, "127.0.0.1", server.udpPort());
    NetemPolicy pol;
    pol.loss_rate = 0.20;     // 20% one-way -> ~36% round-trip probe loss
    pol.base_delay_ms = 25;   // 25ms one-way -> ~50ms RTT
    pol.jitter_ms = 12;
    proxy.setPolicy(pol);
    ASSERT_TRUE(proxy.start().ok);

    NetworkMonitorConfig mcfg;
    mcfg.probe_interval_ms = 40;
    mcfg.probe_timeout_ms = 250;
    mcfg.probe_window_size = 20;

    NetworkMonitor monitor(mcfg);
    ASSERT_TRUE(monitor.start("127.0.0.1", proxy.listenPort()).ok);

    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    auto snap = monitor.sampleNow();

    EXPECT_GT(snap.probes_lost, 0u);
    EXPECT_GT(snap.measured_probe_loss_pct, 5.0);
    EXPECT_GT(snap.estimated_srtt_ms, 30.0);
    EXPECT_GT(snap.estimated_jitter_ms, 0.5);
    EXPECT_NE(snap.quality, NetworkQuality::EXCELLENT);

    monitor.stop();
    proxy.stop();
    server.stop();
    std::filesystem::remove_all("transfers/test_phase4_tmp2");
}

TEST(Phase4NetworkMonitorTest, TracksPassiveThroughputAndRetransmissions) {
    NetworkMonitor monitor;
    // Simulate 250 KiB transferred over two updates.
    monitor.recordTransferBytes(131072);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    monitor.recordTransferBytes(131072);
    monitor.recordUdpPacketStats(100, 4);

    auto snap = monitor.sampleNow();
    EXPECT_TRUE(snap.has_measured_throughput);
    EXPECT_GT(snap.measured_throughput_mbps, 1.0);
    EXPECT_EQ(snap.measured_packets_sent, 100u);
    EXPECT_EQ(snap.measured_retransmissions, 4u);
    EXPECT_GT(snap.estimated_retrans_rate_pct, 0.0);
}
