#pragma once

#include "tcp_socket.hpp"

#include <filesystem>
#include <optional>

namespace rnd {

struct ReceivedFile {
    std::filesystem::path path;
    std::uint32_t size;
};

// One sender and one receiver can run on the same connection at the same time.
std::uint32_t send_file(TcpSocket& peer, const std::filesystem::path& path);
std::optional<ReceivedFile> receive_file(TcpSocket& peer,
                                         const std::filesystem::path& directory);

}
