#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "common/protocol.hpp"
#include "server/transfer_server.hpp"

#include <gtest/gtest.h>

#include <string>
#include <thread>
#include <vector>

using namespace aifts;

TEST(Phase1ProtocolTest, TcpHeaderRoundTrip) {
    TcpFrameHeader hdr{};
    hdr.type = TcpMsgType::UPLOAD_INIT;
    hdr.flags = 0x1234;
    hdr.transfer_id = 0x0102030405060708ULL;
    hdr.payload_len = 65536;

    auto bytes = wire::encodeTcpHeader(hdr);
    ASSERT_EQ(bytes.size(), TCP_FRAME_HEADER_SIZE);

    TcpFrameHeader decoded{};
    ASSERT_TRUE(wire::decodeTcpHeader(bytes.data(), bytes.size(), decoded));
    EXPECT_EQ(decoded.magic, PROTOCOL_MAGIC);
    EXPECT_EQ(decoded.type, TcpMsgType::UPLOAD_INIT);
    EXPECT_EQ(decoded.flags, 0x1234);
    EXPECT_EQ(decoded.transfer_id, 0x0102030405060708ULL);
    EXPECT_EQ(decoded.payload_len, 65536u);
}

TEST(Phase1ProtocolTest, UdpPacketCrcDetectsCorruption) {
    std::vector<uint8_t> payload = {'H', 'e', 'l', 'l', 'o', ' ', 'U', 'D', 'P'};
    UdpPacketHeader hdr{};
    hdr.type = UdpPktType::DATA;
    hdr.flags = UDP_FLAG_RETRANSMIT;
    hdr.transfer_id = 42;
    hdr.seq_num = 7;
    hdr.ack_num = 5;
    hdr.sack_mask = 0x000FULL;
    hdr.timestamp_us = 987654321ULL;

    auto pkt = wire::encodeUdpPacket(hdr, payload.data(), payload.size());
    UdpPacketHeader dec{};
    const uint8_t* dec_payload = nullptr;
    size_t dec_len = 0;

    ASSERT_TRUE(wire::decodeUdpPacket(pkt.data(), pkt.size(), dec, dec_payload, dec_len));
    EXPECT_EQ(dec.transfer_id, 42ULL);
    EXPECT_EQ(dec.seq_num, 7u);
    EXPECT_EQ(dec.ack_num, 5u);
    EXPECT_EQ(dec.sack_mask, 0x000FULL);
    ASSERT_EQ(dec_len, payload.size());
    EXPECT_EQ(std::vector<uint8_t>(dec_payload, dec_payload + dec_len), payload);

    // Flip a bit in the payload and ensure CRC-32 verification catches it.
    pkt.back() ^= 0x01;
    EXPECT_FALSE(wire::decodeUdpPacket(pkt.data(), pkt.size(), dec, dec_payload, dec_len));
}

TEST(Phase1NetworkingTest, TcpAndUdpClientServerEchoAndPing) {
    Logger::instance().setMinLevel(LogLevel::WARN);
    ServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.tcp_port = 0; // ephemeral OS-assigned port
    cfg.udp_port = 0;
    cfg.storage_dir = "transfers/test_phase1_storage";

    TransferServer server(cfg);
    ASSERT_TRUE(server.start().ok);
    ASSERT_GT(server.tcpPort(), 0);
    ASSERT_GT(server.udpPort(), 0);

    TransferClient client;
    ASSERT_TRUE(client.connect("127.0.0.1", server.tcpPort()).ok);
    EXPECT_EQ(client.serverUdpPort(), server.udpPort());

    auto tcp_rtt = client.pingTcp();
    ASSERT_TRUE(tcp_rtt.ok());
    EXPECT_GE(tcp_rtt.value, 0.0);

    auto udp_rtt = client.pingUdp(1);
    ASSERT_TRUE(udp_rtt.ok());
    EXPECT_GE(udp_rtt.value, 0.0);

    std::vector<uint8_t> msg(1024, 0xAB);
    auto tcp_echo = client.echoTcp(msg);
    ASSERT_TRUE(tcp_echo.ok());
    EXPECT_EQ(tcp_echo.value, msg);

    auto udp_echo = client.echoUdp(msg);
    ASSERT_TRUE(udp_echo.ok());
    EXPECT_EQ(udp_echo.value, msg);

    client.disconnect();
    server.stop();
}

TEST(Phase1NetworkingTest, MultipleConcurrentClients) {
    Logger::instance().setMinLevel(LogLevel::WARN);
    ServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.tcp_port = 0;
    cfg.udp_port = 0;
    cfg.storage_dir = "transfers/test_phase1_storage";

    TransferServer server(cfg);
    ASSERT_TRUE(server.start().ok);

    constexpr int kNumClients = 6;
    std::vector<std::thread> workers;
    std::atomic<int> successes{0};

    for (int i = 0; i < kNumClients; ++i) {
        workers.emplace_back([&, i]() {
            TransferClient c;
            if (!c.connect("127.0.0.1", server.tcpPort()).ok) return;
            std::string text = "Client-" + std::to_string(i) + "-payload";
            std::vector<uint8_t> payload(text.begin(), text.end());
            auto tcp_res = c.echoTcp(payload);
            auto udp_res = c.echoUdp(payload);
            auto ping_res = c.pingUdp(static_cast<uint32_t>(i + 1));
            if (tcp_res.ok() && udp_res.ok() && ping_res.ok() &&
                tcp_res.value == payload && udp_res.value == payload) {
                successes.fetch_add(1);
            }
            c.disconnect();
        });
    }

    for (auto& w : workers) w.join();
    EXPECT_EQ(successes.load(), kNumClients);
    server.stop();
}

TEST(Phase1NetworkingTest, GracefulConnectionFailureOnClosedPort) {
    TransferClient client;
    TransferConfig cfg;
    cfg.connect_timeout_ms = 500;
    TransferClient fast_client(cfg);
    // Port 1 is privileged/closed on localhost; connect should fail cleanly without hanging/crashing.
    Status st = fast_client.connect("127.0.0.1", 59999);
    EXPECT_FALSE(st.ok);
    EXPECT_FALSE(fast_client.isTcpConnected());
}
