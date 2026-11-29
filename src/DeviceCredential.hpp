#pragma once
#include <Geode/Geode.hpp>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dpapi.h>
#endif

namespace mr::device {
inline bool valid(std::string_view token) {
    if (token.size() != 64) return false;
    for (char c : token) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

inline std::filesystem::path path() {
    return std::filesystem::path((geode::Mod::get()->getSaveDir() / "discord-device.dat").native());
}

inline void forget() {
    std::error_code ec;
    std::filesystem::remove(path(), ec);
}

inline bool remember(std::string const& token) {
#ifdef _WIN32
    if (!valid(token)) return false;
    DATA_BLOB plain { static_cast<DWORD>(token.size()), reinterpret_cast<BYTE*>(const_cast<char*>(token.data())) }, encrypted {};
    if (!CryptProtectData(&plain, L"EdgaBot Music Rooms device", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted)) return false;
    auto destination = path();
    std::error_code ec;
    std::filesystem::create_directories(destination.parent_path(), ec);
    auto draft = destination;
    draft += ".new";
    bool written = false;
    {
        std::ofstream output(draft, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<char const*>(encrypted.pbData), encrypted.cbData);
        output.close();
        written = static_cast<bool>(output);
    }
    LocalFree(encrypted.pbData);
    if (written && MoveFileExW(draft.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    std::filesystem::remove(draft, ec);
#endif
    return false;
}

inline std::string restore() {
#ifdef _WIN32
    std::ifstream input(path(), std::ios::binary | std::ios::ate);
    if (!input) return {};
    const auto size = input.tellg();
    if (size <= 0 || size > 4096) return {};
    auto data = std::vector<BYTE>(static_cast<size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return {};
    DATA_BLOB encrypted { static_cast<DWORD>(data.size()), data.data() }, plain {};
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &plain)) return {};
    std::string value(reinterpret_cast<char const*>(plain.pbData), plain.cbData);
    SecureZeroMemory(plain.pbData, plain.cbData);
    LocalFree(plain.pbData);
    if (valid(value)) return value;
#endif
    return {};
}
} // namespace mr::device
