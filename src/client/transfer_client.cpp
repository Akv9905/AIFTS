#include "client/transfer_client.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"

#include <filesystem>
#include <utility>

namespace aifts {

TransferClient::TransferClient(TransferConfig cfg) : cfg_(cfg) {}

TransferClient::~TransferClient() {
    disconnect();
}

Status TransferClient::connect(const std::string& host, uint16_t tcp_port, uint16_t udp_port) {
    disconnect();

    Status st = tcp_sock_.connect(host, tcp_port, cfg_.connect_timeout_ms);
    if (!st) {
        return st;
    }
    tcp_sock_.setRecvTimeout(cfg_.socket_timeout_ms);
    tcp_sock_.setSendTimeout(cfg_.socket_timeout_ms);
    tcp_sock_.setNoDelay(true);
    tcp_sock_.setBufferSizes(1024 * 1024, 1024 * 1024);

    std::vector<uint8_t> hello_payload;
    wire::appendU8(hello_payload, PROTOCOL_VERSION);
    st = TcpTransport::sendFrame(tcp_sock_, TcpMsgType::HELLO, 0, 0, hello_payload);
    if (!st) {
        tcp_sock_.close();
        return st;
    }

    auto ack = TcpTransport::recvFrame(tcp_sock_);
    if (!ack) {
        tcp_sock_.close();
        return ack.status;
    }
    if (ack.value.first.type != TcpMsgType::HELLO_ACK) {
        tcp_sock_.close();
        return Status::Err("Unexpected response to HELLO");
    }

    size_t offset = 0;
    uint8_t server_ver = 0;
    uint16_t announced_udp_port = 0;
    uint32_t server_tcp_chunk = 0;
    uint32_t server_udp_payload = 0;
    const auto& p = ack.value.second;
    if (!wire::readU8(p.data(), p.size(), offset, server_ver) ||
        !wire::readU16(p.data(), p.size(), offset, announced_udp_port) ||
        !wire::readU32(p.data(), p.size(), offset, server_tcp_chunk) ||
        !wire::readU32(p.data(), p.size(), offset, server_udp_payload)) {
        tcp_sock_.close();
        return Status::Err("Malformed HELLO_ACK payload");
    }

    host_ = host;
    server_tcp_port_ = tcp_port;
    server_udp_port_ = (udp_port != 0) ? udp_port : announced_udp_port;
    tcp_connected_ = true;

    Status udp_st = connectUdpOnly(host, server_udp_port_);
    if (!udp_st) {
        AIFTS_LOG_WARN("Client", "TCP connected, but UDP setup failed: " + udp_st.message);
    }

    AIFTS_LOG_INFO("Client", "Connected to " + host_ + " (TCP:" + std::to_string(server_tcp_port_) +
                                 ", UDP:" + std::to_string(server_udp_port_) + ")");
    return Status::Ok();
}

Status TransferClient::connectUdpOnly(const std::string& host, uint16_t udp_port) {
    auto resolved = SocketAddress::resolve(host, udp_port, SOCK_DGRAM);
    if (!resolved) {
        return resolved.status;
    }
    Status st = udp_sock_.bind("0.0.0.0", 0);
    if (!st) {
        return st;
    }
    udp_sock_.setBufferSizes(4 * 1024 * 1024, 4 * 1024 * 1024);
    host_ = host;
    server_udp_port_ = udp_port;
    udp_server_addr_ = resolved.value;
    udp_ready_ = true;
    monitor_.start(host, udp_port);
    return Status::Ok();
}

void TransferClient::disconnect() {
    monitor_.stop();
    if (tcp_connected_) {
        tcp_sock_.shutdownBoth();
        tcp_sock_.close();
        tcp_connected_ = false;
    }
    if (udp_ready_) {
        udp_sock_.close();
        udp_ready_ = false;
    }
}

Result<double> TransferClient::pingTcp() {
    if (!tcp_connected_) return Result<double>::Err("TCP is not connected");
    uint64_t t0 = nowMicros();
    std::vector<uint8_t> payload;
    wire::appendU64(payload, t0);

    Status st = TcpTransport::sendFrame(tcp_sock_, TcpMsgType::PING, 0, 0, payload);
    if (!st) return Result<double>::Err(st.message, st.error_code);

    auto resp = TcpTransport::recvFrame(tcp_sock_);
    if (!resp) return Result<double>::Err(resp.status.message, resp.status.error_code);
    if (resp.value.first.type != TcpMsgType::PONG) {
        return Result<double>::Err("Expected PONG frame");
    }

    uint64_t t1 = nowMicros();
    return Result<double>::Ok(static_cast<double>(t1 - t0) / 1000.0);
}

Result<std::vector<uint8_t>> TransferClient::echoTcp(const std::vector<uint8_t>& payload) {
    if (!tcp_connected_) return Result<std::vector<uint8_t>>::Err("TCP is not connected");
    Status st = TcpTransport::sendFrame(tcp_sock_, TcpMsgType::ECHO_REQ, 0, 0, payload);
    if (!st) return Result<std::vector<uint8_t>>::Err(st.message, st.error_code);

    auto resp = TcpTransport::recvFrame(tcp_sock_);
    if (!resp) return Result<std::vector<uint8_t>>::Err(resp.status.message, resp.status.error_code);
    if (resp.value.first.type != TcpMsgType::ECHO_RESP) {
        return Result<std::vector<uint8_t>>::Err("Expected ECHO_RESP frame");
    }
    return Result<std::vector<uint8_t>>::Ok(std::move(resp.value.second));
}

Result<double> TransferClient::pingUdp(uint32_t seq, int timeout_ms) {
    if (!udp_ready_) return Result<double>::Err("UDP is not initialized");
    uint64_t t0 = nowMicros();

    UdpPacketHeader hdr{};
    hdr.type = UdpPktType::PROBE_PING;
    hdr.seq_num = seq;
    hdr.timestamp_us = t0;
    auto pkt = wire::encodeUdpPacket(hdr, nullptr, 0);

    auto sent = udp_sock_.sendTo(pkt.data(), pkt.size(), udp_server_addr_);
    if (!sent) return Result<double>::Err(sent.status.message, sent.status.error_code);

    std::vector<uint8_t> buf(2048);
    uint64_t deadline_ms = nowMillis() + static_cast<uint64_t>(timeout_ms);
    while (nowMillis() <= deadline_ms) {
        int remaining = static_cast<int>(deadline_ms - nowMillis());
        SocketAddress src{};
        auto r = udp_sock_.recvFrom(buf.data(), buf.size(), src, std::max(1, remaining));
        if (!r) {
            return Result<double>::Err(r.status.message, r.status.error_code);
        }
        UdpPacketHeader rhdr{};
        const uint8_t* rp = nullptr;
        size_t rlen = 0;
        if (wire::decodeUdpPacket(buf.data(), r.value, rhdr, rp, rlen) &&
            rhdr.type == UdpPktType::PROBE_PONG && rhdr.seq_num == seq) {
            uint64_t t1 = nowMicros();
            return Result<double>::Ok(static_cast<double>(t1 - rhdr.timestamp_us) / 1000.0);
        }
    }
    return Result<double>::Err("UDP ping timeout");
}

Result<std::vector<uint8_t>> TransferClient::echoUdp(const std::vector<uint8_t>& payload, int timeout_ms) {
    if (!udp_ready_) return Result<std::vector<uint8_t>>::Err("UDP is not initialized");

    UdpPacketHeader hdr{};
    hdr.type = UdpPktType::ECHO_REQ;
    hdr.seq_num = 1;
    hdr.timestamp_us = nowMicros();
    auto pkt = wire::encodeUdpPacket(hdr, payload.data(), payload.size());

    auto sent = udp_sock_.sendTo(pkt.data(), pkt.size(), udp_server_addr_);
    if (!sent) return Result<std::vector<uint8_t>>::Err(sent.status.message, sent.status.error_code);

    std::vector<uint8_t> buf(65536);
    SocketAddress src{};
    auto r = udp_sock_.recvFrom(buf.data(), buf.size(), src, timeout_ms);
    if (!r) return Result<std::vector<uint8_t>>::Err(r.status.message, r.status.error_code);

    UdpPacketHeader rhdr{};
    const uint8_t* rp = nullptr;
    size_t rlen = 0;
    if (!wire::decodeUdpPacket(buf.data(), r.value, rhdr, rp, rlen) ||
        rhdr.type != UdpPktType::ECHO_RESP) {
        return Result<std::vector<uint8_t>>::Err("Invalid UDP echo response");
    }

    std::vector<uint8_t> out;
    if (rp && rlen > 0) {
        out.assign(rp, rp + rlen);
    }
    return Result<std::vector<uint8_t>>::Ok(std::move(out));
}

Result<std::vector<RemoteFileInfo>> TransferClient::listRemoteFiles() {
    if (!tcp_connected_) return Result<std::vector<RemoteFileInfo>>::Err("TCP is not connected");
    Status st = TcpTransport::sendFrame(tcp_sock_, TcpMsgType::LIST_FILES_REQ, 0, 0, {});
    if (!st) return Result<std::vector<RemoteFileInfo>>::Err(st.message, st.error_code);

    auto resp = TcpTransport::recvFrame(tcp_sock_);
    if (!resp) return Result<std::vector<RemoteFileInfo>>::Err(resp.status.message, resp.status.error_code);
    if (resp.value.first.type != TcpMsgType::LIST_FILES_RESP) {
        return Result<std::vector<RemoteFileInfo>>::Err("Expected LIST_FILES_RESP");
    }

    size_t off = 0;
    uint32_t count = 0;
    const auto& p = resp.value.second;
    if (!wire::readU32(p.data(), p.size(), off, count)) {
        return Result<std::vector<RemoteFileInfo>>::Err("Malformed LIST_FILES_RESP");
    }
    std::vector<RemoteFileInfo> list;
    list.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        RemoteFileInfo info;
        if (!wire::readString(p.data(), p.size(), off, info.filename) ||
            !wire::readU64(p.data(), p.size(), off, info.file_size) ||
            !wire::readString(p.data(), p.size(), off, info.sha256_hex)) {
            return Result<std::vector<RemoteFileInfo>>::Err("Truncated LIST_FILES_RESP entry");
        }
        list.push_back(std::move(info));
    }
    return Result<std::vector<RemoteFileInfo>>::Ok(std::move(list));
}

Result<TcpTransferResult> TransferClient::uploadFileTcp(
    const std::string& local_path,
    const std::string& remote_name,
    ProgressCallback on_progress) {
    if (!tcp_connected_) return Result<TcpTransferResult>::Err("TCP is not connected");
    auto sha_res = Sha256::hashFile(local_path, cfg_.io_buffer_size);
    if (!sha_res) return Result<TcpTransferResult>::Err(sha_res.status.message);

    uint64_t prev_bytes = 0;
    auto wrapped_cb = [&](const TransferProgress& p) {
        if (p.bytes_transferred > prev_bytes) {
            monitor_.recordTransferBytes(p.bytes_transferred - prev_bytes);
            prev_bytes = p.bytes_transferred;
        }
        if (on_progress) on_progress(p);
    };
    return TcpTransport::clientUpload(
        tcp_sock_, local_path, remote_name, cfg_, 0, 0, 0, sha_res.value, wrapped_cb);
}

Result<TcpTransferResult> TransferClient::downloadFileTcp(
    const std::string& remote_name,
    const std::string& local_dest_path,
    ProgressCallback on_progress) {
    if (!tcp_connected_) return Result<TcpTransferResult>::Err("TCP is not connected");

    uint64_t prev_bytes = 0;
    auto wrapped_cb = [&](const TransferProgress& p) {
        if (p.bytes_transferred > prev_bytes) {
            monitor_.recordTransferBytes(p.bytes_transferred - prev_bytes);
            prev_bytes = p.bytes_transferred;
        }
        if (on_progress) on_progress(p);
    };
    return TcpTransport::clientDownload(
        tcp_sock_, remote_name, local_dest_path, cfg_, 0, 0, 0, wrapped_cb);
}

Result<UdpTransferResult> TransferClient::uploadFileUdp(
    const std::string& local_path,
    const std::string& remote_name,
    ProgressCallback on_progress) {
    if (!udp_ready_) return Result<UdpTransferResult>::Err("UDP is not initialized");
    auto sha_res = Sha256::hashFile(local_path, cfg_.io_buffer_size);
    if (!sha_res) return Result<UdpTransferResult>::Err(sha_res.status.message);

    uint64_t prev_bytes = 0;
    auto wrapped_cb = [&](const TransferProgress& p) {
        if (p.bytes_transferred > prev_bytes) {
            monitor_.recordTransferBytes(p.bytes_transferred - prev_bytes);
            prev_bytes = p.bytes_transferred;
        }
        if (on_progress) on_progress(p);
    };
    auto res = UdpTransport::clientUpload(
        udp_sock_, udp_server_addr_, local_path, remote_name, cfg_, 0, 0, 0, sha_res.value, wrapped_cb);
    if (res) {
        monitor_.recordUdpPacketStats(res.value.packets_sent, res.value.retransmissions);
    }
    return res;
}

Result<UdpTransferResult> TransferClient::downloadFileUdp(
    const std::string& remote_name,
    const std::string& local_dest_path,
    ProgressCallback on_progress) {
    if (!udp_ready_) return Result<UdpTransferResult>::Err("UDP is not initialized");

    uint64_t prev_bytes = 0;
    auto wrapped_cb = [&](const TransferProgress& p) {
        if (p.bytes_transferred > prev_bytes) {
            monitor_.recordTransferBytes(p.bytes_transferred - prev_bytes);
            prev_bytes = p.bytes_transferred;
        }
        if (on_progress) on_progress(p);
    };
    auto res = UdpTransport::clientDownload(
        udp_sock_, udp_server_addr_, remote_name, local_dest_path, cfg_, 0, 0, 0, wrapped_cb);
    if (res) {
        monitor_.recordUdpPacketStats(res.value.packets_sent, res.value.retransmissions);
    }
    return res;
}

Result<UnifiedTransferResult> TransferClient::uploadFile(
    const std::string& local_path,
    TransferMode mode,
    const std::string& remote_name,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag) {
    if (mode == TransferMode::UDP_ONLY && !udp_ready_) {
        return Result<UnifiedTransferResult>::Err("UDP channel not ready");
    }
    if (mode != TransferMode::UDP_ONLY && !tcp_connected_) {
        return Result<UnifiedTransferResult>::Err("TCP control/data connection not active");
    }
    auto res = TransferEngine::executeUpload(
        tcp_sock_, udp_sock_, udp_server_addr_, local_path, remote_name,
        mode, cfg_, monitor_, adaptive_, std::move(on_progress), cancel_flag);
    if (res) {
        uint32_t csize = (res.value.final_protocol == TransportProtocol::UDP)
                             ? cfg_.udp_payload_size
                             : cfg_.tcp_chunk_size;
        metrics_.recordTransfer(res.value, csize, toString(monitor_.latestSnapshot().quality));
    }
    return res;
}

Result<UnifiedTransferResult> TransferClient::downloadFile(
    const std::string& remote_name,
    const std::string& local_dest_path,
    TransferMode mode,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag) {
    if (mode == TransferMode::UDP_ONLY && !udp_ready_) {
        return Result<UnifiedTransferResult>::Err("UDP channel not ready");
    }
    if (mode != TransferMode::UDP_ONLY && !tcp_connected_) {
        return Result<UnifiedTransferResult>::Err("TCP control/data connection not active");
    }
    auto res = TransferEngine::executeDownload(
        tcp_sock_, udp_sock_, udp_server_addr_, remote_name, local_dest_path,
        mode, cfg_, monitor_, adaptive_, std::move(on_progress), cancel_flag);
    if (res) {
        uint32_t csize = (res.value.final_protocol == TransportProtocol::UDP)
                             ? cfg_.udp_payload_size
                             : cfg_.tcp_chunk_size;
        metrics_.recordTransfer(res.value, csize, toString(monitor_.latestSnapshot().quality));
    }
    return res;
}

Result<std::vector<UnifiedTransferResult>> TransferClient::runBenchmarkSuite(
    const std::string& local_path,
    const std::string& network_label,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag) {
    std::vector<UnifiedTransferResult> results;
    std::string base = std::filesystem::path(local_path).filename().string();
    const TransferMode modes[3] = {
        TransferMode::TCP_ONLY,
        TransferMode::UDP_ONLY,
        TransferMode::ADAPTIVE
    };

    for (TransferMode m : modes) {
        if (cancel_flag && cancel_flag->load()) {
            return Result<std::vector<UnifiedTransferResult>>::Err("Benchmark cancelled");
        }
        std::string rname = "bench_" + std::string(toString(m)) + "_" + base;
        auto res = TransferEngine::executeUpload(
            tcp_sock_, udp_sock_, udp_server_addr_, local_path, rname,
            m, cfg_, monitor_, adaptive_, on_progress, cancel_flag);
        if (!res) {
            return Result<std::vector<UnifiedTransferResult>>::Err(
                std::string(toString(m)) + " benchmark failed: " + res.status.message);
        }
        uint32_t csize = (res.value.final_protocol == TransportProtocol::UDP)
                             ? cfg_.udp_payload_size
                             : cfg_.tcp_chunk_size;
        metrics_.recordTransfer(res.value, csize, network_label);
        results.push_back(res.value);
    }
    return Result<std::vector<UnifiedTransferResult>>::Ok(std::move(results));
}

} // namespace aifts
