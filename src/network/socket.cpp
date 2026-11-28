#include "network/socket.hpp"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <mutex>

#ifdef _WIN32
using sock_ssize_t = int;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>
using sock_ssize_t = ssize_t;
#endif

namespace aifts {

namespace {

int lastSocketErrno() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

std::string formatSocketError(const std::string& prefix, int err) {
#ifdef _WIN32
    return prefix + " (WSA error " + std::to_string(err) + ")";
#else
    return prefix + ": " + std::strerror(err) + " (errno " + std::to_string(err) + ")";
#endif
}

void closeRawSocket(socket_t fd) {
    if (fd == INVALID_SOCKET_FD) return;
#ifdef _WIN32
    closesocket(fd);
#else
    ::close(fd);
#endif
}

bool setNonBlocking(socket_t fd, bool nonblocking) {
#ifdef _WIN32
    u_long mode = nonblocking ? 1 : 0;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (nonblocking) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    return fcntl(fd, F_SETFL, flags) == 0;
#endif
}

void suppressSigpipeOnSocket(socket_t fd) {
#if defined(SO_NOSIGPIPE)
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#else
    (void)fd;
#endif
}

int sendFlags() {
#if defined(MSG_NOSIGNAL)
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
}

int pollSocket(socket_t fd, short events, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = fd;
    pfd.events = events;
    return WSAPoll(&pfd, 1, timeout_ms);
#else
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    int rc = 0;
    do {
        rc = ::poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc;
#endif
}

uint16_t queryBoundPort(socket_t fd) {
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
        return 0;
    }
    if (ss.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
    }
    if (ss.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
    }
    return 0;
}

} // namespace

void ensureSocketsInitialized() {
    static std::once_flag flag;
    std::call_once(flag, []() {
#ifdef _WIN32
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
#else
        // Prevent SIGPIPE from terminating server/client when peer disconnects mid-write.
        std::signal(SIGPIPE, SIG_IGN);
#endif
    });
}

Result<SocketAddress> SocketAddress::resolve(const std::string& host, uint16_t port, int socktype) {
    ensureSocketsInitialized();
    struct addrinfo hints{};
    hints.ai_family = AF_INET; // Default to IPv4 for consistent dual-machine & netem testing
    hints.ai_socktype = socktype;
    if (host.empty()) {
        hints.ai_flags = AI_PASSIVE;
    }

    std::string port_str = std::to_string(port);
    struct addrinfo* res = nullptr;
    const char* node = host.empty() ? nullptr : host.c_str();
    int rc = getaddrinfo(node, port_str.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        return Result<SocketAddress>::Err(
            std::string("getaddrinfo failed for ") + host + ":" + port_str + " - " + gai_strerror(rc), rc);
    }

    SocketAddress addr{};
    std::memcpy(&addr.storage, res->ai_addr, res->ai_addrlen);
    addr.length = static_cast<socklen_t>(res->ai_addrlen);
    freeaddrinfo(res);
    return Result<SocketAddress>::Ok(addr);
}

std::string SocketAddress::ip() const {
    char buf[INET6_ADDRSTRLEN]{};
    if (storage.ss_family == AF_INET) {
        const auto* sa = reinterpret_cast<const sockaddr_in*>(&storage);
        inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf));
    } else if (storage.ss_family == AF_INET6) {
        const auto* sa = reinterpret_cast<const sockaddr_in6*>(&storage);
        inet_ntop(AF_INET6, &sa->sin6_addr, buf, sizeof(buf));
    }
    return std::string(buf);
}

uint16_t SocketAddress::port() const {
    if (storage.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(&storage)->sin_port);
    }
    if (storage.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&storage)->sin6_port);
    }
    return 0;
}

std::string SocketAddress::toString() const {
    return ip() + ":" + std::to_string(port());
}

bool SocketAddress::operator==(const SocketAddress& other) const {
    if (length != other.length || storage.ss_family != other.storage.ss_family) {
        return false;
    }
    return std::memcmp(&storage, &other.storage, length) == 0;
}

// --- TcpSocket ---

TcpSocket::TcpSocket(socket_t fd, SocketAddress peer) : fd_(fd), peer_(peer) {
    ensureSocketsInitialized();
    if (fd_ != INVALID_SOCKET_FD) {
        suppressSigpipeOnSocket(fd_);
    }
}

TcpSocket::~TcpSocket() {
    close();
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept
    : fd_(other.fd_), peer_(other.peer_) {
    other.fd_ = INVALID_SOCKET_FD;
    other.peer_ = {};
}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        peer_ = other.peer_;
        other.fd_ = INVALID_SOCKET_FD;
        other.peer_ = {};
    }
    return *this;
}

Status TcpSocket::connect(const std::string& host, uint16_t port, uint32_t timeout_ms) {
    close();
    auto resolved = SocketAddress::resolve(host, port, SOCK_STREAM);
    if (!resolved) return resolved.status;

    socket_t s = ::socket(resolved.value.storage.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET_FD) {
        return Status::Err(formatSocketError("TCP socket() failed", lastSocketErrno()), lastSocketErrno());
    }
    suppressSigpipeOnSocket(s);

    // Non-blocking connect with poll() enforces a bounded connection timeout across machines.
    setNonBlocking(s, true);
    int rc = ::connect(s, reinterpret_cast<const sockaddr*>(&resolved.value.storage), resolved.value.length);
    if (rc != 0) {
        int err = lastSocketErrno();
#ifdef _WIN32
        bool in_progress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
        bool in_progress = (err == EINPROGRESS);
#endif
        if (!in_progress) {
            closeRawSocket(s);
            return Status::Err(formatSocketError("TCP connect() failed", err), err);
        }

        int prc = pollSocket(s, POLLOUT, static_cast<int>(timeout_ms));
        if (prc == 0) {
            closeRawSocket(s);
            return Status::Err("TCP connect() timed out after " + std::to_string(timeout_ms) + " ms", ETIMEDOUT);
        }
        if (prc < 0) {
            int perr = lastSocketErrno();
            closeRawSocket(s);
            return Status::Err(formatSocketError("TCP connect poll() failed", perr), perr);
        }

        int so_error = 0;
        socklen_t optlen = sizeof(so_error);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &optlen) != 0 || so_error != 0) {
            int cerr = so_error != 0 ? so_error : lastSocketErrno();
            closeRawSocket(s);
            return Status::Err(formatSocketError("TCP connect() rejected", cerr), cerr);
        }
    }

    setNonBlocking(s, false);
    fd_ = s;
    peer_ = resolved.value;
    return Status::Ok();
}

Status TcpSocket::sendAll(const uint8_t* data, size_t len) {
    if (!isValid()) return Status::Err("TCP socket is closed");
    size_t total = 0;
    while (total < len) {
        sock_ssize_t n = ::send(
            fd_,
            reinterpret_cast<const char*>(data + total),
#ifdef _WIN32
            static_cast<int>(len - total),
#else
            len - total,
#endif
            sendFlags());
        if (n < 0) {
            int err = lastSocketErrno();
#ifndef _WIN32
            if (err == EINTR) continue;
#endif
            return Status::Err(formatSocketError("TCP send() failed", err), err);
        }
        if (n == 0) {
            return Status::Err("TCP connection closed during send");
        }
        total += static_cast<size_t>(n);
    }
    return Status::Ok();
}

Status TcpSocket::recvAll(uint8_t* buf, size_t len) {
    if (!isValid()) return Status::Err("TCP socket is closed");
    size_t total = 0;
    while (total < len) {
        sock_ssize_t n = ::recv(
            fd_,
            reinterpret_cast<char*>(buf + total),
#ifdef _WIN32
            static_cast<int>(len - total),
#else
            len - total,
#endif
            0);
        if (n < 0) {
            int err = lastSocketErrno();
#ifndef _WIN32
            if (err == EINTR) continue;
#endif
            return Status::Err(formatSocketError("TCP recv() failed", err), err);
        }
        if (n == 0) {
            return Status::Err("TCP peer disconnected cleanly (EOF)", 0);
        }
        total += static_cast<size_t>(n);
    }
    return Status::Ok();
}

Status TcpSocket::setRecvTimeout(uint32_t timeout_ms) {
    if (!isValid()) return Status::Err("TCP socket is closed");
#ifdef _WIN32
    DWORD tv = timeout_ms;
    if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv)) != 0) {
        return Status::Err(formatSocketError("setsockopt SO_RCVTIMEO failed", lastSocketErrno()));
    }
#else
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(timeout_ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return Status::Err(formatSocketError("setsockopt SO_RCVTIMEO failed", lastSocketErrno()));
    }
#endif
    return Status::Ok();
}

Status TcpSocket::setSendTimeout(uint32_t timeout_ms) {
    if (!isValid()) return Status::Err("TCP socket is closed");
#ifdef _WIN32
    DWORD tv = timeout_ms;
    if (setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv)) != 0) {
        return Status::Err(formatSocketError("setsockopt SO_SNDTIMEO failed", lastSocketErrno()));
    }
#else
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(timeout_ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    if (setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
        return Status::Err(formatSocketError("setsockopt SO_SNDTIMEO failed", lastSocketErrno()));
    }
#endif
    return Status::Ok();
}

Status TcpSocket::setNoDelay(bool enabled) {
    if (!isValid()) return Status::Err("TCP socket is closed");
    int flag = enabled ? 1 : 0;
    if (setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&flag), sizeof(flag)) != 0) {
        return Status::Err(formatSocketError("setsockopt TCP_NODELAY failed", lastSocketErrno()));
    }
    return Status::Ok();
}

Status TcpSocket::setBufferSizes(int rcvbuf, int sndbuf) {
    if (!isValid()) return Status::Err("TCP socket is closed");
    if (rcvbuf > 0) {
        setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    }
    if (sndbuf > 0) {
        setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
    }
    return Status::Ok();
}

bool TcpSocket::pollReadable(int timeout_ms) const {
    if (!isValid()) return false;
    return pollSocket(fd_, POLLIN, timeout_ms) > 0;
}

void TcpSocket::shutdownBoth() {
    if (fd_ != INVALID_SOCKET_FD) {
#ifdef _WIN32
        ::shutdown(fd_, SD_BOTH);
#else
        ::shutdown(fd_, SHUT_RDWR);
#endif
    }
}

void TcpSocket::close() {
    if (fd_ != INVALID_SOCKET_FD) {
        closeRawSocket(fd_);
        fd_ = INVALID_SOCKET_FD;
        peer_ = {};
    }
}

// --- TcpListener ---

TcpListener::~TcpListener() {
    close();
}

TcpListener::TcpListener(TcpListener&& other) noexcept
    : fd_(other.fd_), bound_port_(other.bound_port_) {
    other.fd_ = INVALID_SOCKET_FD;
    other.bound_port_ = 0;
}

TcpListener& TcpListener::operator=(TcpListener&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        bound_port_ = other.bound_port_;
        other.fd_ = INVALID_SOCKET_FD;
        other.bound_port_ = 0;
    }
    return *this;
}

Status TcpListener::bindAndListen(const std::string& bind_ip, uint16_t port, int backlog) {
    close();
    auto resolved = SocketAddress::resolve(bind_ip.empty() ? "0.0.0.0" : bind_ip, port, SOCK_STREAM);
    if (!resolved) return resolved.status;

    socket_t s = ::socket(resolved.value.storage.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET_FD) {
        return Status::Err(formatSocketError("TCP listener socket() failed", lastSocketErrno()));
    }

    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

    if (::bind(s, reinterpret_cast<const sockaddr*>(&resolved.value.storage), resolved.value.length) != 0) {
        int err = lastSocketErrno();
        closeRawSocket(s);
        return Status::Err(formatSocketError("TCP bind() failed", err), err);
    }

    if (::listen(s, backlog) != 0) {
        int err = lastSocketErrno();
        closeRawSocket(s);
        return Status::Err(formatSocketError("TCP listen() failed", err), err);
    }

    fd_ = s;
    bound_port_ = queryBoundPort(s);
    return Status::Ok();
}

Result<TcpSocket> TcpListener::accept(int timeout_ms) {
    if (!isValid()) return Result<TcpSocket>::Err("TCP listener is closed");
    if (timeout_ms >= 0) {
        int prc = pollSocket(fd_, POLLIN, timeout_ms);
        if (prc == 0) {
            return Result<TcpSocket>::Err("accept timeout", ETIMEDOUT);
        }
        if (prc < 0) {
            int err = lastSocketErrno();
            return Result<TcpSocket>::Err(formatSocketError("TCP accept poll() failed", err), err);
        }
    }

    SocketAddress peer{};
    peer.length = sizeof(peer.storage);
    socket_t client_fd = ::accept(fd_, reinterpret_cast<sockaddr*>(&peer.storage), &peer.length);
    if (client_fd == INVALID_SOCKET_FD) {
        int err = lastSocketErrno();
        return Result<TcpSocket>::Err(formatSocketError("TCP accept() failed", err), err);
    }
    return Result<TcpSocket>::Ok(TcpSocket(client_fd, peer));
}

void TcpListener::close() {
    if (fd_ != INVALID_SOCKET_FD) {
        closeRawSocket(fd_);
        fd_ = INVALID_SOCKET_FD;
        bound_port_ = 0;
    }
}

// --- UdpSocket ---

UdpSocket::~UdpSocket() {
    close();
}

UdpSocket::UdpSocket(UdpSocket&& other) noexcept
    : fd_(other.fd_), bound_port_(other.bound_port_) {
    other.fd_ = INVALID_SOCKET_FD;
    other.bound_port_ = 0;
}

UdpSocket& UdpSocket::operator=(UdpSocket&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        bound_port_ = other.bound_port_;
        other.fd_ = INVALID_SOCKET_FD;
        other.bound_port_ = 0;
    }
    return *this;
}

Status UdpSocket::bind(const std::string& bind_ip, uint16_t port) {
    close();
    auto resolved = SocketAddress::resolve(bind_ip.empty() ? "0.0.0.0" : bind_ip, port, SOCK_DGRAM);
    if (!resolved) return resolved.status;

    socket_t s = ::socket(resolved.value.storage.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET_FD) {
        return Status::Err(formatSocketError("UDP socket() failed", lastSocketErrno()));
    }

    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

    if (::bind(s, reinterpret_cast<const sockaddr*>(&resolved.value.storage), resolved.value.length) != 0) {
        int err = lastSocketErrno();
        closeRawSocket(s);
        return Status::Err(formatSocketError("UDP bind() failed", err), err);
    }

    fd_ = s;
    bound_port_ = queryBoundPort(s);
    return Status::Ok();
}

Status UdpSocket::openUnbound(int family) {
    close();
    ensureSocketsInitialized();
    socket_t s = ::socket(family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET_FD) {
        return Status::Err(formatSocketError("UDP socket() failed", lastSocketErrno()));
    }
    fd_ = s;
    bound_port_ = 0;
    return Status::Ok();
}

Result<size_t> UdpSocket::sendTo(const uint8_t* data, size_t len, const SocketAddress& dest) {
    if (!isValid()) return Result<size_t>::Err("UDP socket is closed");
    sock_ssize_t sent = ::sendto(
        fd_,
        reinterpret_cast<const char*>(data),
#ifdef _WIN32
        static_cast<int>(len),
#else
        len,
#endif
        0,
        reinterpret_cast<const sockaddr*>(&dest.storage),
        dest.length);
    if (sent < 0) {
        int err = lastSocketErrno();
        return Result<size_t>::Err(formatSocketError("UDP sendto() failed", err), err);
    }
    return Result<size_t>::Ok(static_cast<size_t>(sent));
}

Result<size_t> UdpSocket::recvFrom(uint8_t* buf, size_t max_len, SocketAddress& out_src, int timeout_ms) {
    if (!isValid()) return Result<size_t>::Err("UDP socket is closed");
    if (timeout_ms >= 0) {
        int prc = pollSocket(fd_, POLLIN, timeout_ms);
        if (prc == 0) {
            return Result<size_t>::Err("UDP recvFrom timeout", ETIMEDOUT);
        }
        if (prc < 0) {
            int err = lastSocketErrno();
            return Result<size_t>::Err(formatSocketError("UDP poll() failed", err), err);
        }
    }

    out_src.length = sizeof(out_src.storage);
    sock_ssize_t n = ::recvfrom(
        fd_,
        reinterpret_cast<char*>(buf),
#ifdef _WIN32
        static_cast<int>(max_len),
#else
        max_len,
#endif
        0,
        reinterpret_cast<sockaddr*>(&out_src.storage),
        &out_src.length);
    if (n < 0) {
        int err = lastSocketErrno();
        return Result<size_t>::Err(formatSocketError("UDP recvfrom() failed", err), err);
    }
    return Result<size_t>::Ok(static_cast<size_t>(n));
}

Status UdpSocket::setBufferSizes(int rcvbuf, int sndbuf) {
    if (!isValid()) return Status::Err("UDP socket is closed");
    if (rcvbuf > 0) {
        setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    }
    if (sndbuf > 0) {
        setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
    }
    return Status::Ok();
}

void UdpSocket::close() {
    if (fd_ != INVALID_SOCKET_FD) {
        closeRawSocket(fd_);
        fd_ = INVALID_SOCKET_FD;
        bound_port_ = 0;
    }
}

} // namespace aifts
