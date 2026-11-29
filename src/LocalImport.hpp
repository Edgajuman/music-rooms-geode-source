#pragma once

#include "LocalMedia.hpp"
#include <cctype>
#include <set>

namespace mr::local {
inline constexpr int firstExternal = -1000;
inline constexpr size_t externalLimit = 1800;
inline constexpr bool externalId(int id) { return id <= firstExternal && id > firstExternal - static_cast<int>(externalLimit); }
inline std::string utf8(std::filesystem::path const& path) {
    auto value = path.u8string();
    return {value.begin(),value.end()};
}
inline std::string pathKey(std::string value) {
#ifdef _WIN32
    for (auto& ch : value) {
        if (ch == '/') ch = '\\';
        else if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
    }
#endif
    return value;
}
struct ImportFile { std::string path,title; };
struct ImportScan { std::vector<ImportFile> files; bool limited = false; };

inline ImportScan scanAudio(std::vector<std::filesystem::path> const& selected, bool folders, size_t limit, auto stop) {
    namespace fs = std::filesystem;
    ImportScan result;
    std::set<std::string> seen;
    size_t inspected = 0;
    auto append = [&](fs::path const& item) {
        std::error_code error;
        if (!fs::is_regular_file(fs::symlink_status(item,error))) return;
        auto ext = utf8(item.extension());
        for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (ext!=".mp3" && ext!=".wav" && ext!=".flac" && ext!=".ogg" && ext!=".aiff" && ext!=".aif") return;
        auto clean = fs::weakly_canonical(item,error);
        if (error || !clean.is_absolute()) return;
        auto text = utf8(clean);
        if (text.empty() || text.size()>4096 || !seen.emplace(pathKey(text)).second) return;
        if (result.files.size()>=limit) { result.limited=true; return; }
        auto label = utf8(clean.stem());
        result.files.push_back({std::move(text),std::move(label)});
    };
    for (auto const& path : selected) {
        if (stop() || result.limited) break;
        if (!folders) { append(path); continue; }
        std::error_code error;
        if (!fs::is_directory(fs::symlink_status(path,error))) continue;
        auto it = fs::recursive_directory_iterator(path,fs::directory_options::skip_permission_denied,error);
        const auto end = fs::recursive_directory_iterator();
        while (!error && it!=end && !stop() && !result.limited) {
            if (++inspected>20000) { result.limited=true; break; }
            if (it.depth()>=12) it.disable_recursion_pending();
            append(it->path());
            it.increment(error);
        }
    }
    std::ranges::sort(result.files,[](auto const& a,auto const& b) { return a.path < b.path; });
    return result;
}
}
