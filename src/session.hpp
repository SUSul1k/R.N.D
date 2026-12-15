#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>

namespace rnd {

namespace udp_packet {
constexpr int header_size = 9;
enum Type : unsigned char {
    Hello = 1, Welcome, Offer, AskSize, Size, AskName, Name, AskPart, Part, Done, Cancel
};
}

// Окно передаёт сетевому потоку один файл за раз.
struct Session {
    bool server;
    std::wstring address;
    std::uint16_t port;
    std::filesystem::path folder;
    std::function<void(std::wstring)> log;
    std::atomic<bool> stop{false}, ready{false}, sending{false};
    std::mutex mutex;
    std::filesystem::path pending;

    void submit(const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lock(mutex);
        pending = path;
        sending = true;
    }

    std::filesystem::path take_file() {
        std::lock_guard<std::mutex> lock(mutex);
        std::filesystem::path path;
        path.swap(pending);
        return path;
    }
};

inline std::wstring describe(const std::exception& error) {
    const std::string text(error.what());
    return std::wstring(text.begin(), text.end());
}

void run_udp(Session& session);
int run_window(bool server, bool udp);

}
