#include "server/transfer_server.hpp"
#include "common/logger.hpp"

#include <filesystem>
#include <utility>

namespace aifts {

TransferServer::TransferServer(ServerConfig cfg)
    : cfg_(std::move(cfg)), sessions_(cfg_.storage_dir) {}

TransferServer::~TransferServer() {
    stop();
}

Status TransferServer::start() {
    if (running_.load()) {
        return Status::Err("Server is already running");
    }

    std::error_code ec;
    std::filesystem::create_directories(cfg_.storage_dir, ec);
    if (ec) {
        return Status::Err("Failed to create server storage directory '" + cfg_.storage_dir +
                           "': " + ec.message());
    }

    Status tcp_st = tcp_listener_.bindAndListen(cfg_.bind_ip, cfg_.tcp_port);
    if (!tcp_st) {
        return tcp_st;
    }

    Status udp_st = udp_socket_.bind(cfg_.bind_ip, cfg_.udp_port);
    if (!udp_st) {
        tcp_listener_.close();
        return udp_st;
    }
    udp_socket_.setBufferSizes(4 * 1024 * 1024, 4 * 1024 * 1024);

    running_.store(true);
    tcp_accept_thread_ = std::thread(&TransferServer::tcpAcceptLoop, this);
    udp_recv_thread_ = std::thread(&TransferServer::udpRecvLoop, this);

    AIFTS_LOG_INFO("Server", "Listening on TCP " + cfg_.bind_ip + ":" + std::to_string(tcpPort()) +
                                 " and UDP " + cfg_.bind_ip + ":" + std::to_string(udpPort()) +
                                 " (storage=" + cfg_.storage_dir + ")");
    return Status::Ok();
}

void TransferServer::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(udp_channels_mutex_);
        for (auto& [tid, ch] : udp_channels_) {
            ch->close();
        }
    }

    tcp_listener_.close();
    udp_socket_.close();

    if (tcp_accept_thread_.joinable()) {
        tcp_accept_thread_.join();
    }
    if (udp_recv_thread_.joinable()) {
        udp_recv_thread_.join();
    }

    {
        std::vector<std::thread> to_join;
        {
            std::lock_guard<std::mutex> lock(client_threads_mutex_);
            to_join.swap(client_threads_);
        }
        for (auto& t : to_join) {
            if (t.joinable()) t.join();
        }
    }

    {
        std::vector<std::thread> udp_to_join;
        {
            std::lock_guard<std::mutex> lock(udp_channels_mutex_);
            udp_to_join.swap(udp_worker_threads_);
            udp_channels_.clear();
        }
        for (auto& t : udp_to_join) {
            if (t.joinable()) t.join();
        }
    }

    AIFTS_LOG_INFO("Server", "Server stopped cleanly");
}

size_t TransferServer::activeUdpSessions() const {
    std::lock_guard<std::mutex> lock(udp_channels_mutex_);
    return udp_channels_.size();
}

void TransferServer::tcpAcceptLoop() {
    while (running_.load()) {
        auto accepted = tcp_listener_.accept(150);
        if (!accepted) {
            continue;
        }
        TcpSocket client = std::move(accepted.value);
        client.setRecvTimeout(cfg_.transfer_cfg.socket_timeout_ms);
        client.setSendTimeout(cfg_.transfer_cfg.socket_timeout_ms);
        client.setNoDelay(true);
        client.setBufferSizes(1024 * 1024, 1024 * 1024);

        std::lock_guard<std::mutex> lock(client_threads_mutex_);
        client_threads_.emplace_back(&TransferServer::handleTcpClient, this, std::move(client));
    }
}

void TransferServer::handleTcpClient(TcpSocket client) {
    active_tcp_clients_.fetch_add(1);
    const std::string peer = client.peerAddress().toString();
    AIFTS_LOG_INFO("Server", "Accepted TCP client from " + peer);

    while (running_.load()) {
        // Wait for incoming TCP frames without disconnecting clients that are idle
        // or actively transferring segments over the UDP transport.
        if (!client.pollReadable(200)) {
            continue;
        }
        auto frame = TcpTransport::recvFrame(client);
        if (!frame) {
            break;
        }
        const auto& hdr = frame.value.first;
        const auto& payload = frame.value.second;

        switch (hdr.type) {
            case TcpMsgType::HELLO: {
                std::vector<uint8_t> resp;
                wire::appendU8(resp, PROTOCOL_VERSION);
                wire::appendU16(resp, udpPort());
                wire::appendU32(resp, cfg_.transfer_cfg.tcp_chunk_size);
                wire::appendU32(resp, cfg_.transfer_cfg.udp_payload_size);
                TcpTransport::sendFrame(client, TcpMsgType::HELLO_ACK, hdr.transfer_id, 0, resp);
                break;
            }
            case TcpMsgType::PING: {
                TcpTransport::sendFrame(client, TcpMsgType::PONG, hdr.transfer_id, 0, payload);
                break;
            }
            case TcpMsgType::ECHO_REQ: {
                TcpTransport::sendFrame(client, TcpMsgType::ECHO_RESP, hdr.transfer_id, 0, payload);
                break;
            }
            case TcpMsgType::LIST_FILES_REQ: {
                auto files = sessions_.listStoredFiles();
                std::vector<uint8_t> resp;
                wire::appendU32(resp, static_cast<uint32_t>(files.size()));
                for (const auto& f : files) {
                    wire::appendString(resp, f.filename);
                    wire::appendU64(resp, f.file_size);
                    wire::appendString(resp, f.sha256_hex);
                }
                TcpTransport::sendFrame(client, TcpMsgType::LIST_FILES_RESP, hdr.transfer_id, 0, resp);
                break;
            }
            case TcpMsgType::UPLOAD_INIT: {
                Status st = TcpTransport::serverHandleUpload(
                    client, hdr, payload, sessions_, cfg_.transfer_cfg);
                if (!st) {
                    AIFTS_LOG_WARN("Server", "TCP upload failed from " + peer + ": " + st.message);
                }
                break;
            }
            case TcpMsgType::DOWNLOAD_INIT: {
                Status st = TcpTransport::serverHandleDownload(
                    client, hdr, payload, sessions_, cfg_.transfer_cfg);
                if (!st) {
                    AIFTS_LOG_WARN("Server", "TCP download failed for " + peer + ": " + st.message);
                }
                break;
            }
            default: {
                std::vector<uint8_t> err_payload;
                wire::appendString(err_payload, "Unsupported TCP message type");
                TcpTransport::sendFrame(client, TcpMsgType::ERROR_MSG, hdr.transfer_id, 0, err_payload);
                break;
            }
        }
    }

    client.close();
    active_tcp_clients_.fetch_sub(1);
    AIFTS_LOG_INFO("Server", "TCP client disconnected: " + peer);
}

void TransferServer::udpRecvLoop() {
    std::vector<uint8_t> buf(65536);
    while (running_.load()) {
        SocketAddress src{};
        auto r = udp_socket_.recvFrom(buf.data(), buf.size(), src, 150);
        if (!r) {
            continue;
        }
        UdpPacketHeader hdr{};
        const uint8_t* payload = nullptr;
        size_t payload_len = 0;
        if (!wire::decodeUdpPacket(buf.data(), r.value, hdr, payload, payload_len)) {
            AIFTS_LOG_WARN("Server", "Dropped malformed or CRC-invalid UDP datagram from " + src.toString());
            continue;
        }

        udp_packets_handled_.fetch_add(1);

        if (hdr.type == UdpPktType::PROBE_PING) {
            UdpPacketHeader pong{};
            pong.type = UdpPktType::PROBE_PONG;
            pong.transfer_id = hdr.transfer_id;
            pong.seq_num = hdr.seq_num;
            pong.ack_num = hdr.seq_num;
            pong.timestamp_us = hdr.timestamp_us;
            auto encoded = wire::encodeUdpPacket(pong, payload, payload_len);
            udp_socket_.sendTo(encoded.data(), encoded.size(), src);
            continue;
        }

        if (hdr.type == UdpPktType::ECHO_REQ) {
            UdpPacketHeader resp{};
            resp.type = UdpPktType::ECHO_RESP;
            resp.transfer_id = hdr.transfer_id;
            resp.seq_num = hdr.seq_num;
            resp.timestamp_us = hdr.timestamp_us;
            auto encoded = wire::encodeUdpPacket(resp, payload, payload_len);
            udp_socket_.sendTo(encoded.data(), encoded.size(), src);
            continue;
        }

        std::shared_ptr<DemuxedUdpChannel> existing;
        {
            std::lock_guard<std::mutex> lock(udp_channels_mutex_);
            auto it = udp_channels_.find(hdr.transfer_id);
            if (it != udp_channels_.end()) {
                existing = it->second;
            }
        }

        if (existing) {
            existing->enqueue(hdr, payload, payload_len);
            continue;
        }

        // If a FIN or PAUSE retry arrives after the session handler already exited, reply idempotently.
        if (hdr.type == UdpPktType::FIN) {
            auto sess = sessions_.findSession(hdr.transfer_id);
            if (sess && sess->state == TransferState::COMPLETED) {
                std::vector<uint8_t> fack_p;
                wire::appendU8(fack_p, 1);
                wire::appendString(fack_p, sess->expected_sha256);
                UdpPacketHeader fah{};
                fah.type = UdpPktType::FIN_ACK;
                fah.transfer_id = hdr.transfer_id;
                fah.timestamp_us = hdr.timestamp_us;
                auto encoded = wire::encodeUdpPacket(fah, fack_p.data(), fack_p.size());
                udp_socket_.sendTo(encoded.data(), encoded.size(), src);
            }
            continue;
        }

        if (hdr.type == UdpPktType::PAUSE) {
            auto sess = sessions_.findSession(hdr.transfer_id);
            if (sess && sess->state == TransferState::PAUSED_SWITCHING) {
                std::vector<uint8_t> pack_p;
                wire::appendU8(pack_p, 1);
                wire::appendString(pack_p, sess->expected_sha256);
                UdpPacketHeader pah{};
                pah.type = UdpPktType::PAUSE_ACK;
                pah.transfer_id = hdr.transfer_id;
                pah.timestamp_us = hdr.timestamp_us;
                auto encoded = wire::encodeUdpPacket(pah, pack_p.data(), pack_p.size());
                udp_socket_.sendTo(encoded.data(), encoded.size(), src);
            }
            continue;
        }

        if (hdr.type == UdpPktType::SYN) {
            auto channel = std::make_shared<DemuxedUdpChannel>(udp_socket_, src);
            std::vector<uint8_t> syn_copy;
            if (payload && payload_len > 0) {
                syn_copy.assign(payload, payload + payload_len);
            }

            {
                std::lock_guard<std::mutex> lock(udp_channels_mutex_);
                udp_channels_[hdr.transfer_id] = channel;
                udp_worker_threads_.emplace_back([this, channel, hdr, syn_copy = std::move(syn_copy), src]() {
                    Status st = UdpTransport::serverHandleSession(
                        channel, hdr, syn_copy, sessions_, cfg_.transfer_cfg);
                    if (!st) {
                        AIFTS_LOG_WARN("Server", "UDP session " + std::to_string(hdr.transfer_id) +
                                                     " from " + src.toString() + " ended: " + st.message);
                    }
                    channel->close();
                    std::lock_guard<std::mutex> lock(udp_channels_mutex_);
                    auto it = udp_channels_.find(hdr.transfer_id);
                    if (it != udp_channels_.end() && it->second == channel) {
                        udp_channels_.erase(it);
                    }
                });
            }
        }
    }
}

} // namespace aifts
