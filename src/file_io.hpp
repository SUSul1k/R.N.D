#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace rnd {

namespace fs = std::filesystem;
constexpr std::size_t name_bytes = 64;

inline fs::path validate_name(std::string_view name) {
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
