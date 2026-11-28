#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "server/transfer_server.hpp"
#include "transfer/chunk_manager.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace aifts;

namespace {

std::vector<uint8_t> readAllBytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void writeRandomBinaryFile(const std::string& path, size_t size_bytes, uint32_t seed) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    std::mt19937 rng(seed);
    std::vector<uint8_t> buf(65536);
    size_t remaining = size_bytes;
    while (remaining > 0) {
        size_t n = std::min(remaining, buf.size());
        for (size_t i = 0; i < n; ++i) {
            buf[i] = static_cast<uint8_t>(rng() & 0xFFu);
        }
        f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
        remaining -= n;
    }
}

class Phase2TransferFixture : public ::testing::Test {
protected:
    std::string test_root_{"transfers/test_phase2_tmp"};
    std::string server_dir_{test_root_ + "/server"};
    std::string client_dir_{test_root_ + "/client"};

    void SetUp() override {
        Logger::instance().setMinLevel(LogLevel::WARN);
        std::filesystem::remove_all(test_root_);
        std::filesystem::create_directories(server_dir_);
        std::filesystem::create_directories(client_dir_);
    }

    void TearDown() override {
        std::filesystem::remove_all(test_root_);
    }
};

} // namespace

TEST_F(Phase2TransferFixture, FilenameSanitizationAndChunkMath) {
    EXPECT_EQ(sanitizeFilename("../../etc/passwd"), "passwd");
    EXPECT_EQ(sanitizeFilename("folder\\sub\\report.bin"), "folder_sub_report.bin");
    EXPECT_EQ(sanitizeFilename(".."), "unnamed_transfer.bin");
    EXPECT_EQ(computeChunkCount(0, 1400), 0u);
    EXPECT_EQ(computeChunkCount(1400, 1400), 1u);
    EXPECT_EQ(computeChunkCount(1401, 1400), 2u);
}

TEST_F(Phase2TransferFixture, TcpChunkedUploadDownloadAndList) {
    ServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.tcp_port = 0;
    cfg.udp_port = 0;
    cfg.storage_dir = server_dir_;
    cfg.transfer_cfg.tcp_chunk_size = 16384; // non-default chunk size

    TransferServer server(cfg);
    ASSERT_TRUE(server.start().ok);

    // 1.5 MiB + odd tail bytes (not chunk aligned)
    const size_t file_size = 1572864 + 317;
    std::string src_file = client_dir_ + "/sample_tcp.bin";
    writeRandomBinaryFile(src_file, file_size, 101);

    TransferConfig cli_cfg;
    cli_cfg.tcp_chunk_size = 16384;
    TransferClient client(cli_cfg);
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort()).ok);

    bool saw_progress = false;
    auto up_res = client.uploadFileTcp(src_file, "uploaded_tcp.bin", [&](const TransferProgress& p) {
        if (p.bytes_transferred > 0) saw_progress = true;
    });
    ASSERT_TRUE(up_res.ok()) << up_res.status.message;
    EXPECT_TRUE(saw_progress);
    EXPECT_EQ(up_res.value.total_bytes_at_end, file_size);

    auto list_res = client.listRemoteFiles();
    ASSERT_TRUE(list_res.ok());
    ASSERT_EQ(list_res.value.size(), 1u);
    EXPECT_EQ(list_res.value[0].filename, "uploaded_tcp.bin");
    EXPECT_EQ(list_res.value[0].file_size, file_size);

    std::string dl_file = client_dir_ + "/downloaded_tcp.bin";
    auto dl_res = client.downloadFileTcp("uploaded_tcp.bin", dl_file);
    ASSERT_TRUE(dl_res.ok()) << dl_res.status.message;
    EXPECT_EQ(dl_res.value.total_bytes_at_end, file_size);

    EXPECT_EQ(readAllBytes(src_file), readAllBytes(server_dir_ + "/uploaded_tcp.bin"));
    EXPECT_EQ(readAllBytes(src_file), readAllBytes(dl_file));

    client.disconnect();
    server.stop();
}

TEST_F(Phase2TransferFixture, IndependentUdpChunkedUploadAndDownload) {
    ServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.tcp_port = 0;
    cfg.udp_port = 0;
    cfg.storage_dir = server_dir_;

    TransferServer server(cfg);
    ASSERT_TRUE(server.start().ok);

    // 700 KiB + odd tail to exercise multiple UDP sliding-window rounds without TCP involvement.
    const size_t file_size = 700 * 1024 + 513;
    std::string src_file = client_dir_ + "/sample_udp.bin";
    writeRandomBinaryFile(src_file, file_size, 202);

    TransferConfig cli_cfg;
    cli_cfg.udp_payload_size = 1200;
    TransferClient udp_client(cli_cfg);
    ASSERT_TRUE(udp_client.connectUdpOnly("127.0.0.1", server.udpPort()).ok);

    auto up_res = udp_client.uploadFileUdp(src_file, "uploaded_udp.bin");
    ASSERT_TRUE(up_res.ok()) << up_res.status.message;
    EXPECT_EQ(up_res.value.total_bytes_at_end, file_size);

    std::string dl_file = client_dir_ + "/downloaded_udp.bin";
    auto dl_res = udp_client.downloadFileUdp("uploaded_udp.bin", dl_file);
    ASSERT_TRUE(dl_res.ok()) << dl_res.status.message;
    EXPECT_EQ(dl_res.value.total_bytes_at_end, file_size);

    EXPECT_EQ(readAllBytes(src_file), readAllBytes(server_dir_ + "/uploaded_udp.bin"));
    EXPECT_EQ(readAllBytes(src_file), readAllBytes(dl_file));

    udp_client.disconnect();
    server.stop();
}

TEST_F(Phase2TransferFixture, ZeroByteAndMissingFileEdgeCases) {
    ServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.tcp_port = 0;
    cfg.udp_port = 0;
    cfg.storage_dir = server_dir_;

    TransferServer server(cfg);
    ASSERT_TRUE(server.start().ok);

    std::string empty_file = client_dir_ + "/empty.bin";
    writeRandomBinaryFile(empty_file, 0, 1);

    TransferClient client;
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort()).ok);

    auto up_tcp = client.uploadFileTcp(empty_file, "empty_tcp.bin");
    ASSERT_TRUE(up_tcp.ok()) << up_tcp.status.message;
    EXPECT_EQ(std::filesystem::file_size(server_dir_ + "/empty_tcp.bin"), 0u);

    auto up_udp = client.uploadFileUdp(empty_file, "empty_udp.bin");
    ASSERT_TRUE(up_udp.ok()) << up_udp.status.message;
    EXPECT_EQ(std::filesystem::file_size(server_dir_ + "/empty_udp.bin"), 0u);

    auto missing_tcp = client.downloadFileTcp("does_not_exist.bin", client_dir_ + "/x.bin");
    EXPECT_FALSE(missing_tcp.ok());

    auto missing_udp = client.downloadFileUdp("does_not_exist.bin", client_dir_ + "/y.bin");
    EXPECT_FALSE(missing_udp.ok());

    client.disconnect();
    server.stop();
}
