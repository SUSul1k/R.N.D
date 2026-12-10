#include "tcp_socket.hpp"

#include <ws2tcpip.h>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace rnd {
namespace {

std::runtime_error socket_error(const char* action, int code = WSAGetLastError()) {
    return std::runtime_error(std::string(action) + " failed (Winsock " +
                              std::to_string(code) + ")");
}

sockaddr_in ipv4_address(const std::wstring& address, std::uint16_t port) {
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    if (InetPtonW(AF_INET, address.c_str(), &endpoint.sin_addr) != 1) {
        throw std::invalid_argument("Expected a numeric IPv4 address");
    }
    return endpoint;
}

int socket_buffer_size(std::size_t size) {
    constexpr auto max_size = static_cast<std::size_t>(std::numeric_limits<int>::max());
    return static_cast<int>(std::min(size, max_size));
}

}

WinsockSession::WinsockSession() {
    WSADATA data{};
    const int error = WSAStartup(MAKEWORD(2, 2), &data);
    if (error != 0) {
        throw socket_error("WSAStartup", error);
    }
}

WinsockSession::~WinsockSession() {
    WSACleanup();
}

TcpSocket::TcpSocket(SOCKET socket) : socket_(socket) {
    if (socket_ == INVALID_SOCKET) {
        throw socket_error("Creating socket");
    }
    u_long nonblocking = 1;
    if (ioctlsocket(socket_, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        const auto error = socket_error("Enabling non-blocking mode");
        closesocket(socket_);
        throw error;
    }
}

TcpSocket::~TcpSocket() {
    if (socket_ != INVALID_SOCKET) {
        closesocket(socket_);
    }
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept
    : socket_(std::exchange(other.socket_, INVALID_SOCKET)),
      stopped_(other.stopped_.load()) {}

TcpSocket TcpSocket::connect_to(const std::wstring& address, std::uint16_t port) {
    const auto endpoint = ipv4_address(address, port);
    TcpSocket peer(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (connect(peer.socket_, reinterpret_cast<const sockaddr*>(&endpoint),
                sizeof(endpoint)) == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            throw socket_error("Connecting");
        }
        peer.wait_ready(true, true);
        int error = 0;
        int length = sizeof(error);
        if (getsockopt(peer.socket_, SOL_SOCKET, SO_ERROR,
                       reinterpret_cast<char*>(&error), &length) == SOCKET_ERROR) {
            throw socket_error("Reading connection status");
        }
        if (error != 0) {
            throw socket_error("Connecting", error);
        }
    }
    return peer;
}

TcpSocket TcpSocket::listen_on(const std::wstring& address, std::uint16_t port) {
    const auto endpoint = ipv4_address(address, port);
    TcpSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (bind(listener.socket_, reinterpret_cast<const sockaddr*>(&endpoint),
             sizeof(endpoint)) == SOCKET_ERROR) {
        throw socket_error("Binding");
    }
    if (listen(listener.socket_, 1) == SOCKET_ERROR) {
        throw socket_error("Listening");
    }
    return listener;
}

TcpSocket TcpSocket::accept_peer() const {
    for (;;) {
        wait_ready(false);
        const SOCKET peer = accept(socket_, nullptr, nullptr);
        if (peer != INVALID_SOCKET) {
            return TcpSocket(peer);
        }
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            throw socket_error("Accepting connection");
        }
    }
}

void TcpSocket::wait_ready(bool writing, bool connecting) const {
    while (!stopped_) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(socket_, &ready);
        fd_set errors = ready;
        // The timeout lets either thread stop a pending read or write.
        timeval interval{0, 200000};
        const int result = select(0, writing ? nullptr : &ready, writing ? &ready : nullptr,
                                  connecting ? &errors : nullptr, &interval);
        if (result == SOCKET_ERROR) {
            throw socket_error("Waiting for socket");
        }
        if (result > 0) {
            return;
        }
    }
    throw std::runtime_error("Connection closed");
}

void TcpSocket::send_all(const char* data, std::size_t size) const {
    while (size > 0) {
        wait_ready(true);
        const int count = send(socket_, data, socket_buffer_size(size), 0);
        if (count > 0) {
            data += count;
            size -= count;
        } else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
            throw socket_error("Sending data", count == 0 ? WSAECONNRESET : WSAGetLastError());
        }
    }
}

bool TcpSocket::read_exact(char* data, std::size_t size) const {
    std::size_t offset = 0;
    while (offset < size) {
        wait_ready(false);
        const int count = recv(socket_, data + offset, socket_buffer_size(size - offset), 0);
        if (count > 0) {
            offset += count;
        } else if (count == 0) {
            if (offset > 0) {
                throw std::runtime_error("Connection closed during a transfer");
            }
            return false;
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            throw socket_error("Receiving data");
        }
    }
    return true;
}

void TcpSocket::stop() noexcept {
    if (!stopped_.exchange(true)) {
        shutdown(socket_, SD_BOTH);
    }
}

}
