#include "tcp_transfer.hpp"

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

namespace rnd {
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
