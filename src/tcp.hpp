#pragma once

#include <winsock2.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace rnd {

class WinsockSession {
public:
    WinsockSession();
    ~WinsockSession();
    WinsockSession(const WinsockSession&) = delete;
    WinsockSession& operator=(const WinsockSession&) = delete;
};

class TcpSocket {
public:
    ~TcpSocket();
    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(const TcpSocket&) = delete;

    static TcpSocket connect_to(const std::wstring& address, std::uint16_t port,
                                const std::atomic<bool>* cancel = nullptr);
    static TcpSocket listen_on(const std::wstring& address, std::uint16_t port);
    TcpSocket accept_peer(const std::atomic<bool>* cancel = nullptr) const;

    void send_all(const char* data, std::size_t size) const;
    bool read_exact(char* data, std::size_t size) const;
    void cancel_when(const std::atomic<bool>& flag) { cancel_ = &flag; }
    void stop() noexcept;

private:
    explicit TcpSocket(SOCKET socket);
    void wait_ready(bool writing, bool connecting = false,
                    const std::atomic<bool>* cancel = nullptr) const;

    SOCKET socket_;
    const std::atomic<bool>* cancel_ = nullptr;
    std::atomic<bool> stopped_{false};
};

struct ReceivedFile {
    std::filesystem::path path;
    std::uint32_t size;
};

// One sender and one receiver can run on the same connection at the same time.
std::uint32_t send_file(TcpSocket& peer, const std::filesystem::path& path);
std::optional<ReceivedFile> receive_file(TcpSocket& peer,
                                         const std::filesystem::path& directory);

}
