#include "tcp.hpp"

#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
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

namespace {

namespace fs = std::filesystem;
constexpr std::size_t name_bytes = 64;
constexpr std::size_t block_bytes = 64 * 1024;
using Header = std::array<char, sizeof(std::uint32_t) + name_bytes>;

fs::path validate_name(std::string_view name) {
    if (name.empty() || name.size() > name_bytes ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                            static_cast<int>(name.size()), nullptr, 0) == 0) {
        throw std::invalid_argument("File name must contain 1 to 64 valid UTF-8 bytes");
    }

    const auto path = fs::u8path(name.begin(), name.end());
    const auto& wide_name = path.native();
    const auto forbidden = [](wchar_t character) {
        return character < 32 || std::wstring_view(L"\\/:*?\"<>|").find(character) !=
                                     std::wstring_view::npos;
    };
    if (std::any_of(wide_name.begin(), wide_name.end(), forbidden) ||
        wide_name.back() == L'.' || wide_name.back() == L' ') {
        throw std::invalid_argument("Invalid Windows file name");
    }

    auto stem = wide_name.substr(0, wide_name.find(L'.'));
    stem.erase(stem.find_last_not_of(L' ') + 1);
    for (auto& character : stem) {
        character = static_cast<wchar_t>(std::towupper(character));
    }
    const bool numbered_device = stem.size() == 4 &&
        (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0) &&
        std::wstring_view(L"123456789\u00B9\u00B2\u00B3").find(stem.back()) != std::wstring_view::npos;
    if (numbered_device || stem == L"CON" || stem == L"PRN" || stem == L"AUX" ||
        stem == L"NUL" || stem == L"CONIN$" || stem == L"CONOUT$") {
        throw std::invalid_argument("Reserved Windows file name");
    }
    return path;
}

class TemporaryFile {
public:
    explicit TemporaryFile(const fs::path& directory) {
        fs::create_directories(directory);
        std::array<wchar_t, MAX_PATH> buffer{};
        if (GetTempFileNameW(directory.c_str(), L"rnd", 0, buffer.data()) == 0) {
            throw std::system_error(GetLastError(), std::system_category(),
                                    "Creating temporary receive file");
        }
        path_ = buffer.data();
    }

    ~TemporaryFile() {
        if (!path_.empty()) {
            DeleteFileW(path_.c_str());
        }
    }

    const fs::path& path() const { return path_; }

    fs::path save_as(const fs::path& name) {
        const auto directory = path_.parent_path();
        auto candidate = directory / name;
        for (unsigned index = 1; ; ++index) {
            if (MoveFileW(path_.c_str(), candidate.c_str())) {
                path_.clear();
                return candidate;
            }
            const auto error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) {
                throw std::system_error(error, std::system_category(), "Saving received file");
            }
            candidate = directory / (name.stem().wstring() + L" (" + std::to_wstring(index) +
                                     L")" + name.extension().wstring());
        }
    }

private:
    fs::path path_;
};

}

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

    const auto size = static_cast<std::uint32_t>(length);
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

}
