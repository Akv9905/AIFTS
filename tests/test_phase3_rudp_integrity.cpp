#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"
#include "network/netem_proxy.hpp"
#include "server/transfer_server.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace aifts;

namespace {

void writeRandomFile(const std::string& path, size_t size_bytes, uint32_t seed) {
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

class Phase3IntegrityFixture : public ::testing::Test {
protected:
    std::string root_{"transfers/test_phase3_tmp"};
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

TEST_F(Phase3IntegrityFixture, Sha256NistTestVectorsAndStreamingFile) {
    EXPECT_EQ(Sha256::hashString(""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(Sha256::hashString("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(Sha256::hashString("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // Verify incremental chunked update matches single-shot file hash.
    std::string path = cli_dir_ + "/vec.bin";
    writeRandomFile(path, 350000, 777);
    auto file_hash = Sha256::hashFile(path, 4096);
    ASSERT_TRUE(file_hash.ok());

    std::ifstream ifs(path, std::ios::binary);
    std::vector<uint8_t> all((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_EQ(file_hash.value, Sha256::hashBytes(all.data(), all.size()));
}

TEST_F(Phase3IntegrityFixture, ReliableUdpRecoversFrom5PercentPacketLoss) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    UdpImpairmentProxy proxy(0, "127.0.0.1", server.udpPort());
    NetemPolicy pol;
    pol.loss_rate = 0.05; // 5% bidirectional packet loss
    pol.base_delay_ms = 2;
    proxy.setPolicy(pol);
    ASSERT_TRUE(proxy.start().ok);

    const size_t file_size = 320 * 1024 + 99;
    std::string src_path = cli_dir_ + "/loss5.bin";
    writeRandomFile(src_path, file_size, 303);
    auto expected_sha = Sha256::hashFile(src_path);
    ASSERT_TRUE(expected_sha.ok());

    TransferConfig ccfg;
    ccfg.udp_payload_size = 1200;
    ccfg.udp_min_rto_ms = 20;
    TransferClient client(ccfg);
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort(), proxy.listenPort()).ok);

    auto up = client.uploadFileUdp(src_path, "loss5_srv.bin");
    ASSERT_TRUE(up.ok()) << up.status.message;
    EXPECT_TRUE(up.value.sha256_verified);
    EXPECT_EQ(up.value.sha256_hex, expected_sha.value);
    EXPECT_GT(proxy.packetsDropped(), 0u);
    EXPECT_GT(up.value.retransmissions, 0u);

    auto srv_sha = Sha256::hashFile(srv_dir_ + "/loss5_srv.bin");
    ASSERT_TRUE(srv_sha.ok());
    EXPECT_EQ(srv_sha.value, expected_sha.value);

    // Also test download over the same 5% loss proxy.
    std::string dl_path = cli_dir_ + "/loss5_dl.bin";
    auto dl = client.downloadFileUdp("loss5_srv.bin", dl_path);
    ASSERT_TRUE(dl.ok()) << dl.status.message;
    EXPECT_TRUE(dl.value.sha256_verified);
    auto dl_sha = Sha256::hashFile(dl_path);
    ASSERT_TRUE(dl_sha.ok());
    EXPECT_EQ(dl_sha.value, expected_sha.value);

    client.disconnect();
    proxy.stop();
    server.stop();
}

TEST_F(Phase3IntegrityFixture, ReliableUdpHandlesReorderingDuplicatesAndCorruption) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    UdpImpairmentProxy proxy(0, "127.0.0.1", server.udpPort());
    NetemPolicy pol;
    pol.reorder_rate = 0.30;   // 30% out-of-order packets
    pol.duplicate_rate = 0.25; // 25% duplicate packets
    pol.corrupt_rate = 0.04;   // 4% bit-corrupted packets (must be caught by CRC-32 & retransmitted)
    pol.base_delay_ms = 2;
    pol.jitter_ms = 3;
    proxy.setPolicy(pol);
    ASSERT_TRUE(proxy.start().ok);

    const size_t file_size = 220 * 1024 + 17;
    std::string src_path = cli_dir_ + "/reorder_dup.bin";
    writeRandomFile(src_path, file_size, 404);
    auto expected_sha = Sha256::hashFile(src_path);
    ASSERT_TRUE(expected_sha.ok());

    TransferConfig ccfg;
    ccfg.udp_payload_size = 1200;
    ccfg.udp_min_rto_ms = 25;
    TransferClient client(ccfg);
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort(), proxy.listenPort()).ok);

    auto up = client.uploadFileUdp(src_path, "reorder_srv.bin");
    ASSERT_TRUE(up.ok()) << up.status.message;
    EXPECT_TRUE(up.value.sha256_verified);
    EXPECT_EQ(up.value.sha256_hex, expected_sha.value);
    EXPECT_GT(proxy.packetsReordered(), 0u);
    EXPECT_GT(proxy.packetsDuplicated(), 0u);

    auto srv_sha = Sha256::hashFile(srv_dir_ + "/reorder_srv.bin");
    ASSERT_TRUE(srv_sha.ok());
    EXPECT_EQ(srv_sha.value, expected_sha.value);

    client.disconnect();
    proxy.stop();
    server.stop();
}

TEST_F(Phase3IntegrityFixture, RejectsSha256Mismatch) {
    ServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.tcp_port = 0;
    scfg.udp_port = 0;
    scfg.storage_dir = srv_dir_;

    TransferServer server(scfg);
    ASSERT_TRUE(server.start().ok);

    std::string src_path = cli_dir_ + "/sha_test.bin";
    writeRandomFile(src_path, 32768, 505);

    TcpSocket sock;
    ASSERT_TRUE(sock.connect("127.0.0.1", server.tcpPort()).ok);

    // Send an intentionally wrong expected SHA-256 over TCP and confirm server rejects verification.
    TransferConfig cfg;
    std::string bad_sha(64, '0');
    auto res = TcpTransport::clientUpload(sock, src_path, "bad_sha.bin", cfg, 0, 0, 0, bad_sha);
    EXPECT_FALSE(res.ok());
    sock.close();

    // Do the same over UDP and confirm UDP receiver rejects verification.
    UdpSocket usock;
    ASSERT_TRUE(usock.bind("0.0.0.0", 0).ok);
    auto saddr = SocketAddress::resolve("127.0.0.1", server.udpPort(), SOCK_DGRAM);
    ASSERT_TRUE(saddr.ok());
    auto ures = UdpTransport::clientUpload(usock, saddr.value, src_path, "bad_sha_udp.bin", cfg, 0, 0, 0, bad_sha);
    EXPECT_FALSE(ures.ok());
    usock.close();

    server.stop();
}
