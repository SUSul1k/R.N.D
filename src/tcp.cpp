#include "tcp.hpp"

#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "file_io.hpp"

namespace rnd {

namespace {

std::runtime_error socket_error(const char* action, int code = WSAGetLastError()) {
    return std::runtime_error(std::string(action) + " failed (Winsock " + std::to_string(code) +
                              ")");
}

sockaddr_in ipv4_address(const std::wstring& address, std::uint16_t port) {
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port   = htons(port);
    if (InetPtonW(AF_INET, address.c_str(), &endpoint.sin_addr) != 1) {
        throw std::invalid_argument("Expected a numeric IPv4 address");
    }
    return endpoint;
}

int socket_buffer_size(std::size_t size) {
    constexpr auto max_size = static_cast<std::size_t>(std::numeric_limits<int>::max());
    return static_cast<int>(std::min(size, max_size));
}

}  // namespace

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
      cancel_(other.cancel_),
      stopped_(other.stopped_.load()) {}

TcpSocket TcpSocket::connect_to(const std::wstring& address, std::uint16_t port,
                                const std::atomic<bool>* cancel) {
    const auto endpoint = ipv4_address(address, port);
    TcpSocket peer(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (connect(peer.socket_, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) ==
        SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            throw socket_error("Connecting");
        }
        peer.wait_ready(true, true, cancel);
        int error  = 0;
        int length = sizeof(error);
        if (getsockopt(peer.socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error),
                       &length) == SOCKET_ERROR) {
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
    if (bind(listener.socket_, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) ==
        SOCKET_ERROR) {
        throw socket_error("Binding");
    }
    if (listen(listener.socket_, 1) == SOCKET_ERROR) {
        throw socket_error("Listening");
    }
    return listener;
}

TcpSocket TcpSocket::accept_peer(const std::atomic<bool>* cancel) const {
    for (;;) {
        wait_ready(false, false, cancel);
        const SOCKET peer = accept(socket_, nullptr, nullptr);
        if (peer != INVALID_SOCKET) {
            return TcpSocket(peer);
        }
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            throw socket_error("Accepting connection");
        }
    }
}

void TcpSocket::wait_ready(bool writing, bool connecting, const std::atomic<bool>* cancel) const {
    while (!stopped_ && !(cancel && *cancel) && !(cancel_ && *cancel_)) {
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

constexpr std::size_t block_bytes = 64 * 1024;
using Header                      = std::array<char, sizeof(std::uint32_t) + name_bytes>;

std::uint32_t send_file(TcpSocket& peer, const fs::path& path) {
    const auto name = path.filename().u8string();
    validate_name(name);
    std::error_code file_error;
    if (!fs::is_regular_file(path, file_error)) {
        throw std::invalid_argument("Expected the path to an existing file");
    }
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = input.tellg();
    if (length < 0 || !input.seekg(0)) {
        throw std::invalid_argument("Could not open the file for reading");
    }
    if (length > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("File is too large for the 4-byte size field");
    }

    const auto size         = static_cast<std::uint32_t>(length);
    const auto network_size = htonl(size);
    Header header{};
    std::memcpy(header.data(), &network_size, sizeof(network_size));
    std::copy(name.begin(), name.end(), header.begin() + sizeof(network_size));

    try {
        peer.send_all(header.data(), header.size());
        std::array<char, block_bytes> block;
        std::size_t remaining = size;
        while (remaining > 0) {
            const auto count = std::min(remaining, block.size());
            if (!input.read(block.data(), static_cast<std::streamsize>(count))) {
                throw std::runtime_error("File changed or could not be read during transfer");
            }
            peer.send_all(block.data(), count);
            remaining -= count;
        }
    } catch (...) {
        // A partially sent file cannot be followed by another header.
        peer.stop();
        throw;
    }
    return size;
}

std::optional<ReceivedFile> receive_file(TcpSocket& peer, const fs::path& directory) {
    try {
        Header header{};
        if (!peer.read_exact(header.data(), header.size())) {
            return std::nullopt;
        }

        std::uint32_t network_size;
        std::memcpy(&network_size, header.data(), sizeof(network_size));
        const std::uint32_t size = ntohl(network_size);
        const std::string_view name_field(header.data() + sizeof(network_size), name_bytes);
        const auto padding = name_field.find('\0');
        if (padding != std::string_view::npos &&
            name_field.find_first_not_of('\0', padding) != std::string_view::npos) {
            throw std::invalid_argument("Invalid file name padding");
        }
        const auto name = validate_name(name_field.substr(0, padding));

        TemporaryFile temporary(directory);
        std::ofstream output(temporary.path(), std::ios::binary);
        if (!output) {
            throw std::runtime_error("Could not open the temporary receive file");
        }

        std::array<char, block_bytes> block;
        std::size_t remaining = size;
        while (remaining > 0) {
            const auto count = std::min(remaining, block.size());
            if (!peer.read_exact(block.data(), count)) {
                throw std::runtime_error("Connection closed during a transfer");
            }
            if (!output.write(block.data(), static_cast<std::streamsize>(count))) {
                throw std::runtime_error("Could not write the received data");
            }
            remaining -= count;
        }
        output.close();
        if (!output) {
            throw std::runtime_error("Could not finish writing the received file");
        }
        return ReceivedFile{temporary.save_as(name), size};
    } catch (...) {
        peer.stop();
        throw;
    }
}

}  // namespace rnd
