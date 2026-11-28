#include "analytics/metrics_collector.hpp"
#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"
#include "network/netem_proxy.hpp"
#include "server/transfer_server.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace aifts;

namespace {

void writePatternBinaryFile(const std::string& path, size_t size_bytes, uint32_t seed) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    std::mt19937 rng(seed);
    std::vector<uint8_t> buf(65536);
    size_t rem = size_bytes;
    while (rem > 0) {
        size_t n = std::min(rem, buf.size());
        for (size_t i = 0; i < n; i += 4) {
            uint32_t r = rng();
            for (size_t k = 0; k < 4 && (i + k) < n; ++k) {
                buf[i + k] = static_cast<uint8_t>((r >> (k * 8)) & 0xFFu);
            }
        }
        f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
        rem -= n;
    }
}

class Phase8IntegrationFixture : public ::testing::Test {
protected:
    std::string root_{"transfers/test_phase8_tmp"};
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

// Conditions 1, 2, 3, 4, 5, 6: Stable, 1% loss, 5% loss, High Latency, High Jitter, Varying Bandwidth
TEST_F(Phase8IntegrationFixture, NetworkConditionMatrixBenchmarkAndAdaptiveBehavior) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    UdpImpairmentProxy proxy(0, "127.0.0.1", server.udpPort());
    ASSERT_TRUE(proxy.start().ok);

    const size_t file_size = 512 * 1024 + 77;
    std::string src_file = cli_dir_ + "/matrix_512kb.bin";
    writePatternBinaryFile(src_file, file_size, 808);
    auto expected_sha = Sha256::hashFile(src_file);
    ASSERT_TRUE(expected_sha.ok());

    MetricsCollector suite_metrics;

    struct Scenario {
        const char* name;
        NetemPolicy policy;
        TransportProtocol expected_adaptive_choice;
        bool check_choice;
    };

    std::vector<Scenario> scenarios = {
        {"1_stable_minimal_loss", NetemPolicy{0.0, 0.0, 0.0, 0.0, 1, 0, 0, false}, TransportProtocol::UDP, true},
        {"2_packet_loss_1pct",    NetemPolicy{0.01, 0.0, 0.0, 0.0, 5, 1, 0, false}, TransportProtocol::TCP, false},
        {"3_packet_loss_5pct",    NetemPolicy{0.05, 0.0, 0.0, 0.0, 5, 2, 0, false}, TransportProtocol::TCP, true},
        {"4_high_latency_140ms",  NetemPolicy{0.0, 0.0, 0.0, 0.0, 70, 2, 0, false}, TransportProtocol::UDP, false},
        {"5_high_jitter_35ms",    NetemPolicy{0.0, 0.0, 0.0, 0.0, 30, 35, 0, false}, TransportProtocol::TCP, true},
        {"6_varying_bw_cap",      NetemPolicy{0.0, 0.0, 0.0, 0.0, 4, 2, 8000, false}, TransportProtocol::UDP, false},
    };

    for (const auto& sc : scenarios) {
        proxy.setPolicy(sc.policy);

        TransferConfig ccfg;
        ccfg.tcp_chunk_size = 32768;
        ccfg.udp_payload_size = 1400;
        ccfg.adaptive_segment_bytes = 262144;

        TransferClient client(ccfg);
        ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort(), proxy.listenPort()).ok) << sc.name;

        // Collect real active probe samples under the scenario's network policy.
        std::this_thread::sleep_for(std::chrono::milliseconds(850));

        if (std::string(sc.name) == "6_varying_bw_cap") {
            // Vary bandwidth dynamically mid-transfer!
            std::thread bw_shaper([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                NetemPolicy p2 = sc.policy;
                p2.bandwidth_kbps = 2500;
                proxy.setPolicy(p2);
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                p2.bandwidth_kbps = 16000;
                proxy.setPolicy(p2);
            });
            auto res = client.uploadFile(src_file, TransferMode::ADAPTIVE, std::string(sc.name) + ".bin");
            bw_shaper.join();
            ASSERT_TRUE(res.ok()) << sc.name << ": " << res.status.message;
            EXPECT_TRUE(res.value.sha256_verified);
            EXPECT_EQ(res.value.sha256_hex, expected_sha.value);
            suite_metrics.recordTransfer(res.value, ccfg.udp_payload_size, sc.name);
        } else {
            auto bench = client.runBenchmarkSuite(src_file, sc.name);
            ASSERT_TRUE(bench.ok()) << sc.name << ": " << bench.status.message;
            for (const auto& r : bench.value) {
                EXPECT_TRUE(r.sha256_verified) << sc.name;
                EXPECT_EQ(r.sha256_hex, expected_sha.value) << sc.name;
                suite_metrics.recordTransfer(r,
                    r.final_protocol == TransportProtocol::UDP ? ccfg.udp_payload_size : ccfg.tcp_chunk_size,
                    sc.name);
            }
            if (sc.check_choice) {
                EXPECT_EQ(bench.value[2].initial_protocol, sc.expected_adaptive_choice) << sc.name;
            }
        }
        client.disconnect();
    }

    std::string csv_path = root_ + "/matrix_report.csv";
    ASSERT_TRUE(suite_metrics.exportCsv(csv_path).ok);
    EXPECT_TRUE(std::filesystem::exists(csv_path));
    EXPECT_GE(suite_metrics.records().size(), 16u);

    proxy.stop();
    server.stop();
}

// Condition 7: Large file transfer (20 MiB streaming without loading entire file in memory)
TEST_F(Phase8IntegrationFixture, LargeFileTransferTcpUdpAndAdaptive) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    const size_t large_size = 20ULL * 1024ULL * 1024ULL + 4321; // > 20 MiB
    std::string src_file = cli_dir_ + "/large_20mb.bin";
    writePatternBinaryFile(src_file, large_size, 7070);
    auto expected_sha = Sha256::hashFile(src_file);
    ASSERT_TRUE(expected_sha.ok());

    TransferConfig ccfg;
    ccfg.tcp_chunk_size = 65536;
    ccfg.udp_payload_size = 1400;
    ccfg.adaptive_segment_bytes = 5ULL * 1024ULL * 1024ULL;
    TransferClient client(ccfg);
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort()).ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(450));

    auto tcp_up = client.uploadFile(src_file, TransferMode::TCP_ONLY, "large_tcp.bin");
    ASSERT_TRUE(tcp_up.ok()) << tcp_up.status.message;
    EXPECT_TRUE(tcp_up.value.sha256_verified);
    EXPECT_EQ(tcp_up.value.sha256_hex, expected_sha.value);

    auto adap_up = client.uploadFile(src_file, TransferMode::ADAPTIVE, "large_adap.bin");
    ASSERT_TRUE(adap_up.ok()) << adap_up.status.message;
    EXPECT_TRUE(adap_up.value.sha256_verified);
    EXPECT_EQ(adap_up.value.sha256_hex, expected_sha.value);

    std::string dl_dest = cli_dir_ + "/large_dl.bin";
    auto udp_dl = client.downloadFile("large_adap.bin", dl_dest, TransferMode::UDP_ONLY);
    ASSERT_TRUE(udp_dl.ok()) << udp_dl.status.message;
    EXPECT_TRUE(udp_dl.value.sha256_verified);
    EXPECT_EQ(Sha256::hashFile(dl_dest).value, expected_sha.value);

    client.disconnect();
    server.stop();
}

// Condition 8: Interrupted connections (temporary blackout recovery + mid-transfer disconnect & resume)
TEST_F(Phase8IntegrationFixture, InterruptedConnectionRecoveryAndSessionResume) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    // 8a. Temporary UDP link blackout mid-transfer followed by recovery
    {
        UdpImpairmentProxy proxy(0, "127.0.0.1", server.udpPort());
        ASSERT_TRUE(proxy.start().ok);

        std::string src_file = cli_dir_ + "/blackout.bin";
        writePatternBinaryFile(src_file, 262144, 818);
        auto expected_sha = Sha256::hashFile(src_file);
        ASSERT_TRUE(expected_sha.ok());

        TransferConfig ccfg;
        ccfg.udp_payload_size = 1400;
        ccfg.udp_min_rto_ms = 30;
        ccfg.udp_max_rto_ms = 400;
        TransferClient client(ccfg);
        ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort(), proxy.listenPort()).ok);

        bool triggered_blackout = false;
        auto up = client.uploadFile(src_file, TransferMode::UDP_ONLY, "blackout_srv.bin",
            [&](const TransferProgress& p) {
                if (!triggered_blackout && p.bytes_transferred >= 60000) {
                    triggered_blackout = true;
                    NetemPolicy blk;
                    blk.blackout = true;
                    proxy.setPolicy(blk);
                    std::thread([&proxy]() {
                        std::this_thread::sleep_for(std::chrono::milliseconds(300));
                        proxy.setPolicy(NetemPolicy{});
                    }).detach();
                }
            });
        ASSERT_TRUE(up.ok()) << up.status.message;
        EXPECT_TRUE(up.value.sha256_verified);
        EXPECT_EQ(up.value.sha256_hex, expected_sha.value);

        client.disconnect();
        proxy.stop();
    }

    // 8b. Abrupt TCP disconnect mid-transfer -> server survives & allows resuming exact transfer_id/offset
    {
        std::string src_file = cli_dir_ + "/resumable.bin";
        writePatternBinaryFile(src_file, 524288, 919);
        auto expected_sha = Sha256::hashFile(src_file);
        ASSERT_TRUE(expected_sha.ok());

        TransferConfig cfg;
        cfg.tcp_chunk_size = 32768;
        const uint64_t tid = 987654321ULL;

        {
            TcpSocket s1;
            ASSERT_TRUE(s1.connect("127.0.0.1", server.tcpPort()).ok);
            // Transfer first 256 KiB cleanly at segment boundary, then close socket abruptly without finishing.
            auto part1 = TcpTransport::clientUpload(
                s1, src_file, "resumed.bin", cfg, tid, 0, 262144, expected_sha.value);
            ASSERT_TRUE(part1.ok()) << part1.status.message;
            EXPECT_TRUE(part1.value.paused_at_boundary);
            s1.close();
        }

        // Reconnect on a brand-new TCP socket and resume from offset 262144 with same tid.
        {
            TcpSocket s2;
            ASSERT_TRUE(s2.connect("127.0.0.1", server.tcpPort()).ok);
            auto part2 = TcpTransport::clientUpload(
                s2, src_file, "resumed.bin", cfg, tid, 262144, 0, expected_sha.value);
            ASSERT_TRUE(part2.ok()) << part2.status.message;
            EXPECT_TRUE(part2.value.sha256_verified);
            EXPECT_EQ(part2.value.sha256_hex, expected_sha.value);
            s2.close();
        }

        EXPECT_EQ(Sha256::hashFile(srv_dir_ + "/resumed.bin").value, expected_sha.value);
    }

    server.stop();
}

// Condition 9: Multiple simultaneous clients across TCP, UDP, and Adaptive
TEST_F(Phase8IntegrationFixture, MultipleSimultaneousClientsConcurrentTransfers) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    constexpr int kClients = 6;
    std::vector<std::string> files(kClients);
    std::vector<std::string> shas(kClients);
    for (int i = 0; i < kClients; ++i) {
        files[i] = cli_dir_ + "/concurrent_" + std::to_string(i) + ".bin";
        writePatternBinaryFile(files[i], 350000 + static_cast<size_t>(i) * 17111, static_cast<uint32_t>(1000 + i));
        shas[i] = Sha256::hashFile(files[i]).value;
    }

    std::atomic<int> passed{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kClients; ++i) {
        threads.emplace_back([&, i]() {
            TransferConfig ccfg;
            ccfg.tcp_chunk_size = 32768;
            ccfg.udp_payload_size = 1400;
            ccfg.adaptive_segment_bytes = 131072;
            TransferClient client(ccfg);
            if (!client.connect("127.0.0.1", server.tcpPort()).ok) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));

            TransferMode mode = static_cast<TransferMode>(i % 3);
            std::string remote = "srv_conc_" + std::to_string(i) + ".bin";
            auto up = client.uploadFile(files[i], mode, remote);
            if (!up.ok() || !up.value.sha256_verified || up.value.sha256_hex != shas[i]) {
                return;
            }

            std::string dl_dest = cli_dir_ + "/dl_conc_" + std::to_string(i) + ".bin";
            auto dl = client.downloadFile(remote, dl_dest, mode);
            if (!dl.ok() || !dl.value.sha256_verified ||
                Sha256::hashFile(dl_dest).value != shas[i]) {
                return;
            }
            passed.fetch_add(1);
            client.disconnect();
        });
    }

    for (auto& t : threads) t.join();
    EXPECT_EQ(passed.load(), kClients);

    server.stop();
}
