#include "tcp_console.hpp"

#include <fcntl.h>
#include <io.h>

#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include "tcp.hpp"

namespace rnd {
namespace {

namespace fs = std::filesystem;

std::mutex output_mutex;

void print_line(const std::wstring& line) {
    const std::lock_guard<std::mutex> lock(output_mutex);
    std::wcout << line << std::endl;
}

std::wstring message(const std::exception& error) {
    const std::string text(error.what());
    return std::wstring(text.begin(), text.end());
}

TcpSocket open_peer(bool server, const std::wstring& address, std::uint16_t port) {
    if (server) {
        auto listener = TcpSocket::listen_on(address, port);
        print_line(L"Listening on " + address + L":" + std::to_wstring(port));
        return listener.accept_peer();
    }
    return TcpSocket::connect_to(address, port);
}

int transfer_session(TcpSocket& peer, const fs::path& directory) {
    std::atomic<bool> running{true};
    bool receive_failed = false;
    print_line(L"Connected. Receive folder: " + directory.wstring());
    print_line(L"Commands: send <path to file>, quit");

    std::thread receiver([&] {
        try {
            while (const auto file = receive_file(peer, directory)) {
                print_line(L"Received: " + file->path.wstring() + L" (" +
                           std::to_wstring(file->size) + L" bytes)");
            }
            if (running.exchange(false)) {
                print_line(L"Peer disconnected. Press Enter to exit.");
            }
        } catch (const std::exception& error) {
            if (running.exchange(false)) {
                receive_failed = true;
                print_line(L"Receive error: " + message(error) + L". Press Enter to exit.");
            }
        }
        peer.stop();
    });

    int status = 0;
    try {
        std::wstring line;
        while (running && std::getline(std::wcin, line) && running) {
            if (line == L"quit") {
                break;
            }
            if (line.empty()) {
                continue;
            }
            if (line.compare(0, 5, L"send ") != 0) {
                print_line(L"Use send <path to file> or quit.");
                continue;
            }

            auto path = line.substr(5);
            if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
                path = path.substr(1, path.size() - 2);
            }
            try {
                const auto size = send_file(peer, path);
                print_line(L"Sent: " + path + L" (" + std::to_wstring(size) + L" bytes)");
            } catch (const std::invalid_argument& error) {
                print_line(L"Cannot send file: " + message(error));
            }
        }
    } catch (const std::exception& error) {
        print_line(L"Send error: " + message(error));
        status = 1;
    }

    running = false;
    peer.stop();
    receiver.join();
    return receive_failed ? 1 : status;
}

}  // namespace

int run_console(int argc, wchar_t* argv[], bool server) {
    _setmode(_fileno(stdin), _O_U16TEXT);
    _setmode(_fileno(stdout), _O_U16TEXT);
    std::wcin.tie(nullptr);

    if (argc != 1 && argc != 4) {
        print_line(L"Usage: <program> [IPv4 port receive-folder]");
        return 2;
    }
    try {
        std::wstring address = L"127.0.0.1";
        std::uint16_t port   = 9000;
        fs::path directory   = server ? L"received/server" : L"received/client";
        if (argc == 4) {
            address                      = argv[1];
            std::size_t parsed           = 0;
            const std::wstring port_text = argv[2];
            const auto value             = std::stoul(port_text, &parsed);
            if (parsed != port_text.size() || value == 0 || value > 65535) {
                throw std::invalid_argument("Port must be in the range 1 to 65535");
            }
            port      = static_cast<std::uint16_t>(value);
            directory = argv[3];
        }
        directory = fs::absolute(directory);
        fs::create_directories(directory);

        WinsockSession winsock;
        auto peer = open_peer(server, address, port);
        return transfer_session(peer, directory);
    } catch (const std::exception& error) {
        print_line(L"Error: " + message(error));
        return 1;
    }
}

}  // namespace rnd
