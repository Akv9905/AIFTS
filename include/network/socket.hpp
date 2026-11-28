#pragma once

#include "common/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
inline constexpr socket_t INVALID_SOCKET_FD = INVALID_SOCKET;
#else
#include <netinet/in.h>
#include <sys/socket.h>
using socket_t = int;
inline constexpr socket_t INVALID_SOCKET_FD = -1;
#endif

namespace aifts {

/// Initializes process-wide socket environment (Winsock on Windows; SIGPIPE ignore on POSIX).
void ensureSocketsInitialized();

/// Represents a resolved IPv4/IPv6 network endpoint.
struct SocketAddress {
    sockaddr_storage storage{};
    socklen_t length{0};

    static Result<SocketAddress> resolve(const std::string& host, uint16_t port, int socktype);
    std::string ip() const;
    uint16_t port() const;
    std::string toString() const;
    bool operator==(const SocketAddress& other) const;
};

/// Move-only RAII wrapper around a connected TCP stream socket.
/// Provides exact-length sendAll/recvAll primitives required on byte-stream transports.
class TcpSocket {
public:
    TcpSocket() = default;
    explicit TcpSocket(socket_t fd, SocketAddress peer = {});
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;
    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;

    bool isValid() const { return fd_ != INVALID_SOCKET_FD; }
    socket_t nativeHandle() const { return fd_; }
    const SocketAddress& peerAddress() const { return peer_; }

    Status connect(const std::string& host, uint16_t port, uint32_t timeout_ms = 5000);
    Status sendAll(const uint8_t* data, size_t len);
    Status recvAll(uint8_t* buf, size_t len);

    Status setRecvTimeout(uint32_t timeout_ms);
    Status setSendTimeout(uint32_t timeout_ms);
    Status setNoDelay(bool enabled);
    Status setBufferSizes(int rcvbuf, int sndbuf);
    bool pollReadable(int timeout_ms) const;

    void shutdownBoth();
    void close();

private:
    socket_t fd_{INVALID_SOCKET_FD};
    SocketAddress peer_{};
};

/// Move-only RAII wrapper around a listening TCP server socket.
class TcpListener {
public:
    TcpListener() = default;
    ~TcpListener();

    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;
    TcpListener(TcpListener&& other) noexcept;
    TcpListener& operator=(TcpListener&& other) noexcept;

    bool isValid() const { return fd_ != INVALID_SOCKET_FD; }
    uint16_t boundPort() const { return bound_port_; }

    Status bindAndListen(const std::string& bind_ip, uint16_t port, int backlog = 64);
    Result<TcpSocket> accept(int timeout_ms = 200);
    void close();

private:
    socket_t fd_{INVALID_SOCKET_FD};
    uint16_t bound_port_{0};
};

/// Move-only RAII wrapper around a connectionless UDP datagram socket.
/// Supports multiple concurrent peers through explicit destination addressing.
class UdpSocket {
public:
    UdpSocket() = default;
    ~UdpSocket();

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    UdpSocket(UdpSocket&& other) noexcept;
    UdpSocket& operator=(UdpSocket&& other) noexcept;

    bool isValid() const { return fd_ != INVALID_SOCKET_FD; }
    uint16_t boundPort() const { return bound_port_; }

    Status bind(const std::string& bind_ip, uint16_t port);
    Status openUnbound(int family = AF_INET);

    Result<size_t> sendTo(const uint8_t* data, size_t len, const SocketAddress& dest);
    Result<size_t> recvFrom(uint8_t* buf, size_t max_len, SocketAddress& out_src, int timeout_ms);

    Status setBufferSizes(int rcvbuf, int sndbuf);
    void close();

private:
    socket_t fd_{INVALID_SOCKET_FD};
    uint16_t bound_port_{0};
};

} // namespace aifts
