#pragma once

#include <Geode/Geode.hpp>
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace mr::save {
inline constexpr auto personalQueue = "personal-queue-v1";
inline constexpr auto personalState = "personal-state-v1";
inline constexpr auto lastRoom = "last-public-room-v1";
inline constexpr auto masterVolume = "player-master-volume-v1";
inline constexpr size_t queueLimit = 500;
inline constexpr int64_t maxPosition = 86'400'000;

inline bool roomId(std::string_view id) {
    if (id.size() != 36) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        auto c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

inline bool alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

inline std::string_view provider(std::string_view key) {
    const auto sep = key.find(':');
    if (sep == std::string_view::npos) return {};
    const auto source = key.substr(0,sep), id = key.substr(sep+1);
    if (source == "youtube" && id.size() == 11 && std::ranges::all_of(id,[](char c) { return alnum(c) || c == '-' || c == '_'; }))
        return source;
    if (source == "spotify" && id.size() == 22 && std::ranges::all_of(id,alnum)) return source;
    if (source == "soundcloud") {
        auto validPart = [](std::string_view part) {
            return !part.empty() && part.size() <= 120 && part.front() != '.' &&
                std::ranges::all_of(part,[](char c) { return alnum(c) || c == '-' || c == '_' || c == '.'; });
        };
        auto split = id.find('/');
        if (split != std::string_view::npos && validPart(id.substr(0,split)) && validPart(id.substr(split+1))) return source;
    }
    return {};
}

inline std::string limit(std::string value, size_t maxBytes) {
    if (value.size() <= maxBytes) return value;
    while (maxBytes && (static_cast<unsigned char>(value[maxBytes]) & 0xc0) == 0x80) --maxBytes;
    value.resize(maxBytes);
    return value;
}

// Only the metadata needed to play again belongs in the local queue.
inline matjson::Value track(matjson::Value const& input) {
    auto key = input.get<std::string>("key").unwrapOrDefault();
    auto source = provider(key);
    if (source.empty()) return {};
    auto result = matjson::Value::object();
    result["provider"] = std::string(source);
    result["key"] = std::move(key);
    result["title"] = limit(input.get<std::string>("title").unwrapOrDefault(),880);
    result["author"] = limit(input.get<std::string>("author").unwrapOrDefault(),480);
    result["durationMs"] = std::clamp<int64_t>(input.get<int64_t>("durationMs").unwrapOrDefault(),0,maxPosition);
    auto art = input.get<std::string>("artwork").unwrapOrDefault();
    if (art.size() <= 1500 && art.starts_with("https://")) result["artwork"] = std::move(art);
    return result;
}
} // namespace mr::save
