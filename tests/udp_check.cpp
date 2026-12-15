// Проверка клиента без второго компьютера. Пропускаем первый ответ с частью файла.
#include "tcp.hpp"
#include "session.hpp"
#include <windows.h>
#include <array>
#include <fstream>
#include <iostream>
#include <thread>

namespace fs = std::filesystem;

int main() {
    using namespace rnd::udp_packet;
    rnd::WinsockSession winsock;
    SOCKET server = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(local);
    DWORD timeout = 3000;
    if (bind(server, reinterpret_cast<sockaddr*>(&local), length) ||
        getsockname(server, reinterpret_cast<sockaddr*>(&local), &length) ||
        setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout))) {
        closesocket(server);
        return 1;
    }

    rnd::Session client{};
    client.folder = fs::temp_directory_path() / ("rnd-test-" + std::to_string(GetCurrentProcessId()));
    client.address = L"127.0.0.1";
    client.port = ntohs(local.sin_port);
    client.log = [](const std::wstring&) {};
    if (!fs::create_directory(client.folder)) {
        closesocket(server);
        return 1;
    }
    std::thread worker([&] {
        try {
            rnd::run_udp(client);
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
        }
    });

    sockaddr_in peer{};
    auto reply = [&](Type type, const std::string& data = "") {
        std::string packet(header_size, '\0');
        packet[0] = type;
        packet[4] = 1;
        packet += data;
        sendto(server, packet.data(), static_cast<int>(packet.size()), 0,
               reinterpret_cast<sockaddr*>(&peer), sizeof(peer));
    };

    int requests = 0;
    bool saved = false;
    for (int step = 0; step < 20 && !saved; ++step) {
        std::array<char, 128> packet{};
        length = sizeof(peer);
        if (recvfrom(server, packet.data(), static_cast<int>(packet.size()), 0,
                     reinterpret_cast<sockaddr*>(&peer), &length) < header_size) break;
        switch (packet[0]) {
        case Hello:
            reply(Welcome);
            reply(Offer);
            break;
        case AskSize: reply(Size, std::string("\0\0\0\2", 4)); break;
        case AskName: reply(Name, "test.txt"); break;
        case AskPart:
            if (++requests == 2) reply(Part, "OK");
            break;
        case Done: saved = true; break;
        }
    }
    client.stop = true;
    worker.join();
    closesocket(server);

    const auto path = client.folder / "test.txt";
    std::ifstream input(path, std::ios::binary);
    std::string content;
    std::getline(input, content, '\0');
    input.close();
    const bool success = saved && requests == 2 && content == "OK" && fs::file_size(path) == 2;
    fs::remove(path);
    fs::remove(client.folder);
    std::cout << (success ? "PASS" : "FAIL") << ": requests = " << requests << '\n';
    return success ? 0 : 1;
}
