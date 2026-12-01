#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mr::local {
using Bytes = std::vector<uint8_t>;
inline constexpr size_t artLimit = 2u*1024*1024;
inline std::filesystem::path utf8Path(std::string_view value) {
    return std::filesystem::path(std::u8string(value.begin(),value.end()));
}
inline std::string utf8(std::filesystem::path const& path) {
    auto value = path.u8string();
    return {value.begin(),value.end()};
}

// One worker, with one pending request per kind. Changing tracks never builds
// up a queue of old reads. Cocos and FMOD calls stay on the main thread.
class Worker {
    std::array<std::function<void()>,7> m_jobs;
    std::function<void()> m_finish;
    std::mutex m_lock;
    std::condition_variable m_ready;
    std::atomic<bool> m_stop {false};
    std::thread m_thread;
    void run() {
        for (;;) {
            std::function<void()> job;
            bool last=false;
            {
                auto lock = std::unique_lock(m_lock);
                m_ready.wait(lock,[&] { return m_stop.load() || std::ranges::any_of(m_jobs,[](auto const& item) { return bool(item); }); });
                if (m_stop.load()) { job=std::exchange(m_finish,{}); last=true; }
                else for (auto& item : m_jobs) if (item) { job = std::exchange(item,{}); break; }
            }
            try { if (job) job(); } catch (...) { /* Each request owns its fallback. */ }
            if (last) return;
        }
    }
    Worker() : m_thread([this] { run(); }) {}
public:
    enum Lane { SystemMedia, Download, Audio, Catalog, Artwork, Import, Upcoming };
    static Worker& get() { static auto* worker = new Worker(); return *worker; }
    bool stopping() const { return m_stop.load(); }
    void queue(Lane lane,std::function<void()> job) {
        { auto lock = std::lock_guard(m_lock); if (m_stop.load()) return; m_jobs[lane] = std::move(job); }
        m_ready.notify_one();
    }
    void stop(std::function<void()> finish={}) {
        { auto lock = std::lock_guard(m_lock); m_finish=std::move(finish); m_stop.store(true); m_jobs = {}; }
        m_ready.notify_all();
        if (m_thread.joinable()) m_thread.join();
    }
};

inline Bytes readFile(std::filesystem::path const& path,size_t limit) {
    std::ifstream file(path,std::ios::ate|std::ios::binary);
    if (!file) return {};
    auto length = file.tellg();
    if (length <= 0 || static_cast<uint64_t>(length) > limit) return {};
    auto data = Bytes(static_cast<size_t>(length));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()),static_cast<std::streamsize>(data.size()))) return {};
    return data;
}

inline uint32_t sizeOf(uint8_t const* bytes,bool syncsafe) {
    uint32_t value = 0;
    for (int i=0; i<4; ++i) {
        if (syncsafe && (bytes[i] & 0x80)) return 0;
        value = (value << (syncsafe ? 7 : 8)) | bytes[i];
    }
    return value;
}
inline bool imageData(Bytes const& bytes,size_t begin = 0) {
    return bytes.size() >= begin+8 && ((bytes[begin]==0xff && bytes[begin+1]==0xd8 && bytes[begin+2]==0xff) ||
        (bytes[begin]==0x89 && bytes[begin+1]=='P' && bytes[begin+2]=='N' && bytes[begin+3]=='G'));
}
inline bool safeImage(Bytes const& bytes) {
    if (!imageData(bytes)) return false;
    auto fits=[](uint32_t w,uint32_t h) { return w && h && w<=2048 && h<=2048; };
    if (bytes[0]==0x89) {
        return bytes.size()>=24 && bytes[12]=='I' && bytes[13]=='H' && bytes[14]=='D' && bytes[15]=='R' &&
            fits(sizeOf(bytes.data()+16,false),sizeOf(bytes.data()+20,false));
    }
    for (size_t i=2;i+4<bytes.size();) {
        if (bytes[i++]!=0xff) return false;
        while (i<bytes.size() && bytes[i]==0xff) ++i;
        if (i+3>=bytes.size()) return false;
        auto marker=bytes[i++];
        auto span=static_cast<size_t>(bytes[i])*256+bytes[i+1];
        if (span<2 || span>bytes.size()-i || marker==0xd9 || marker==0xda) return false;
        if ((marker>=0xc0 && marker<=0xcf) && marker!=0xc4 && marker!=0xc8 && marker!=0xcc) {
            if (span<8) return false;
            return fits(static_cast<uint32_t>(bytes[i+5])*256+bytes[i+6],static_cast<uint32_t>(bytes[i+3])*256+bytes[i+4]);
        }
        i+=span;
    }
    return false;
}
inline Bytes id3Cover(std::filesystem::path const& audio) {
    std::ifstream file(audio,std::ios::binary);
    uint8_t header[10] {};
    if (!file.read(reinterpret_cast<char*>(header),10) || header[0]!='I' || header[1]!='D' || header[2]!='3' ||
        (header[3]!=3 && header[3]!=4) || (header[5]&0xc0)) return {};
    auto tagSize = sizeOf(header+6,true);
    if (tagSize < 10 || tagSize > artLimit+64*1024) return {};
    auto tag = Bytes(tagSize);
    if (!file.read(reinterpret_cast<char*>(tag.data()),static_cast<std::streamsize>(tag.size()))) return {};
    Bytes alternate;
    for (size_t pos=0; pos+10<=tag.size();) {
        auto frame = tag.data()+pos;
        auto size = sizeOf(frame+4,header[3]==4);
        if (!size || size > tag.size()-pos-10) break;
        const auto from = pos+10, end = from+size;
        pos = end;
        if (frame[0]!='A' || frame[1]!='P' || frame[2]!='I' || frame[3]!='C' || frame[9] || size < 16) continue;
        auto i = from+1;
        while (i<end && tag[i]) ++i;
        if (i+2>=end || tag[from] > 3) continue;
        const auto kind = tag[i+1];
        i += 2; // MIME terminator and picture type.
        if (tag[from] == 1 || tag[from] == 2) {
            while (i+1<end && (tag[i] || tag[i+1])) i+=2;
            i += 2;
        } else {
            while (i<end && tag[i]) ++i;
            ++i;
        }
        if (i>=end || end-i<8 || end-i>artLimit || !imageData(tag,i)) continue;
        auto picture = Bytes(tag.begin()+i,tag.begin()+end);
        if (!safeImage(picture)) continue;
        if (kind==3) return picture;
        if (alternate.empty()) alternate = std::move(picture);
    }
    return alternate;
}
struct Art { Bytes cover,banner; };
inline Art readArt(std::string const& path) {
    Art art;
    try {
        auto audio = utf8Path(path);
        auto stem = audio;
        stem.replace_extension();
        auto find = [](auto const& base,auto const& suffixes) -> Bytes {
            for (auto suffix : suffixes) for (auto extension : {".png",".jpg",".jpeg"}) {
                auto candidate = base;
                candidate += suffix;
                candidate += extension;
                auto data = readFile(candidate,artLimit);
                if (safeImage(data)) return data;
            }
            return {};
        };
        art.cover = find(stem,std::array {".cover","-cover","_cover",""});
        if (art.cover.empty()) art.cover = find(audio,std::array {""});
        art.banner = find(stem,std::array {".banner","-banner","_banner"});
        if (art.cover.empty() && art.banner.empty()) art.cover = id3Cover(audio);
    } catch (...) { /* No local cover is a valid result. */ }
    return art;
}
} // namespace mr::local
