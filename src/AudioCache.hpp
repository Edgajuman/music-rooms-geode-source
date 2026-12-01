#pragma once

#include "LocalMedia.hpp"

namespace mr::cache {
inline bool ticket(std::string_view value) {
    return value.size()==64 && std::ranges::all_of(value,[](char c) {
        return (c>='0' && c<='9') || (c>='a' && c<='f');
    });
}
inline bool audioFile(std::string_view value) {
    return value.starts_with("mr-cache-") &&
        ((value.size()==77 && value.ends_with(".mp3")) || (value.size()==82 && value.ends_with(".mp3.part"))) &&
        ticket(value.substr(9,64));
}
inline void sweep(std::filesystem::path const& folder,bool stale) {
    std::error_code ec;
    std::filesystem::directory_iterator it(folder,ec),end;
    for (;!ec && it!=end;it.increment(ec)) {
        if (!audioFile(local::utf8(it->path().filename()))) continue;
        auto type=it->symlink_status(ec);
        if (ec || type.type()!=std::filesystem::file_type::regular) { ec.clear(); continue; }
        if (stale) {
            auto time=it->last_write_time(ec);
            if (ec || std::filesystem::file_time_type::clock::now()-time<=std::chrono::hours(24)) { ec.clear(); continue; }
        }
        std::filesystem::remove(it->path(),ec);
        ec.clear();
    }
}
}
