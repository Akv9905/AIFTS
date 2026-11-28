#include "analytics/metrics_collector.hpp"
#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "server/transfer_server.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace aifts;

namespace {

void writeBenchFile(const std::string& path, size_t size_bytes, uint32_t seed) {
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

} // namespace

TEST(Phase6AnalyticsPerfTest, BenchmarkSuiteComparesModesAndExportsValidCsv) {
    Logger::instance().setMinLevel(LogLevel::WARN);
    const std::string root = "transfers/test_phase6_tmp";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root + "/srv");
    std::filesystem::create_directories(root + "/cli");

    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = root + "/srv";

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    std::string payload_path = root + "/cli/bench_1mb.bin";
    writeBenchFile(payload_path, 1024 * 1024, 606);

    TransferConfig ccfg;
    ccfg.tcp_chunk_size = 65536;
    ccfg.udp_payload_size = 1400;
    ccfg.adaptive_segment_bytes = 524288;
    TransferClient client(ccfg);
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort()).ok);

    // Let active probes settle so Adaptive has real RTT/loss readings.
    std::this_thread::sleep_for(std::chrono::milliseconds(450));

    auto bench = client.runBenchmarkSuite(payload_path, "loopback_clean");
    ASSERT_TRUE(bench.ok()) << bench.status.message;
    ASSERT_EQ(bench.value.size(), 3u);

    for (const auto& r : bench.value) {
        EXPECT_TRUE(r.sha256_verified);
        EXPECT_EQ(r.file_size, 1024u * 1024u);
        EXPECT_GT(r.avg_throughput_mbps, 0.0);
        EXPECT_GT(r.duration_ms, 0.0);
    }

    auto summary = client.metricsCollector().summarizeByMode();
    EXPECT_EQ(summary[0].sample_count, 1u);
    EXPECT_EQ(summary[1].sample_count, 1u);
    EXPECT_EQ(summary[2].sample_count, 1u);
    EXPECT_EQ(summary[0].verified_count, 1u);

    std::string csv_path = root + "/report.csv";
    ASSERT_TRUE(client.metricsCollector().exportCsv(csv_path).ok);

    std::ifstream csv(csv_path);
    ASSERT_TRUE(csv.is_open());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(csv, line)) {
        if (!line.empty()) lines.push_back(line);
    }
    ASSERT_EQ(lines.size(), 4u); // 1 header + 3 transfer records
    EXPECT_NE(lines[0].find("avg_throughput_mbps"), std::string::npos);
    EXPECT_NE(lines[1].find("TCP_ONLY"), std::string::npos);
    EXPECT_NE(lines[2].find("UDP_ONLY"), std::string::npos);
    EXPECT_NE(lines[3].find("ADAPTIVE"), std::string::npos);

    client.disconnect();
    server.stop();
    std::filesystem::remove_all(root);
}
