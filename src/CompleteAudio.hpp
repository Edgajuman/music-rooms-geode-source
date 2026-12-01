#pragma once

#include "LocalMedia.hpp"
#include "AudioRelay.hpp"
#include <cstdio>
#include <memory>

#ifdef _WIN32
namespace mr {
class CompleteAudio {
public:
    enum class Status { Waiting, Ready, Failed };
    struct File {
        std::string key,ticket;
        std::filesystem::path path;
        size_t size=0;
        std::atomic<size_t> received {0};
        std::atomic<Status> status {Status::Waiting};
        std::atomic<bool> cancelled {false};
        ~File() {
            std::error_code ignore;
            if (!path.empty()) std::filesystem::remove(path,ignore);
        }
    };
private:
    struct Handle {
        HINTERNET value=nullptr;
        ~Handle() { if (value) WinHttpCloseHandle(value); }
        operator HINTERNET() const { return value; }
    };
    using Ptr=std::shared_ptr<File>;
    std::array<std::weak_ptr<File>,2> m_requests {};
    std::vector<Ptr> m_cache;
    bool m_stop=false;
    std::once_flag m_sweep;
    std::filesystem::path m_dir;

    static void sweepFiles(std::filesystem::path const& folder,bool stale) {
        std::error_code ec;
        std::filesystem::directory_iterator it(folder,ec),end;
        for (;!ec && it!=end;it.increment(ec)) {
            auto name=local::utf8(it->path().filename());
            if (!name.starts_with("mr-cache-") || (name.size()!=77 && name.size()!=82)) continue;
            auto id=std::string_view(name).substr(9,64);
            if (!secret(id) || !(name.ends_with(".mp3") || name.ends_with(".mp3.part"))) continue;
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
    void sweep(std::filesystem::path const& root) {
        std::call_once(m_sweep,[&] {
            sweepFiles(root,true);
            std::error_code ec;
            std::filesystem::directory_iterator it(root,ec),end;
            for (;!ec && it!=end;it.increment(ec)) {
                auto name=local::utf8(it->path().filename());
                if (!name.starts_with("mr-run-") || it->symlink_status(ec).type()!=std::filesystem::file_type::directory) { ec.clear(); continue; }
                auto time=it->last_write_time(ec);
                if (!ec && std::filesystem::file_time_type::clock::now()-time>std::chrono::hours(24)) {
                    sweepFiles(it->path(),true);
                    std::filesystem::remove(it->path(),ec);
                }
                ec.clear();
            }
        });
    }
    static bool secret(std::string_view value) {
        return value.size()==64 && std::ranges::all_of(value,[](char c) { return (c>='0' && c<='9') || (c>='a' && c<='f'); });
    }
    bool download(File& file) {
        auto folder=file.path.parent_path();
        std::filesystem::create_directories(folder);
        sweep(folder.parent_path());
        auto part=file.path;
        part += ".part";
        struct Temp {
            std::filesystem::path path;
            ~Temp() { std::error_code ec; std::filesystem::remove(path,ec); }
        } temp {part};
        Handle session {WinHttpOpen(L"EdgaBot-Music-Rooms/1.3",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0)};
        if (!session.value) return false;
        WinHttpSetTimeouts(session,3000,4000,4000,4500);
        Handle origin {WinHttpConnect(session,L"edgabot.akiomae.xyz",INTERNET_DEFAULT_HTTPS_PORT,0)};
        if (!origin.value || file.cancelled) return false;
        auto url=L"/api/mod/music-rooms/v1/audio/stream/"+std::wstring(file.ticket.begin(),file.ticket.end());
        LPCWSTR accept[] {L"audio/mpeg",nullptr};
        Handle request {WinHttpOpenRequest(origin,L"GET",url.c_str(),nullptr,WINHTTP_NO_REFERER,accept,WINHTTP_FLAG_SECURE)};
        if (!request.value) return false;
        DWORD redirects=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(request,WINHTTP_OPTION_REDIRECT_POLICY,&redirects,sizeof(redirects)) ||
            !WinHttpSendRequest(request,L"Accept-Encoding: identity\r\n",static_cast<DWORD>(-1),WINHTTP_NO_REQUEST_DATA,0,0,0) ||
            !WinHttpReceiveResponse(request,nullptr) || file.cancelled) return false;
        auto numeric=[&](DWORD header,DWORD& value) {
            DWORD length=sizeof(value);
            return WinHttpQueryHeaders(request,header | WINHTTP_QUERY_FLAG_NUMBER,WINHTTP_HEADER_NAME_BY_INDEX,&value,&length,WINHTTP_NO_HEADER_INDEX);
        };
        DWORD http=0,bytes=0;
        wchar_t type[96] {};
        DWORD length=sizeof(type);
        if (!numeric(WINHTTP_QUERY_STATUS_CODE,http) || http!=200 || !numeric(WINHTTP_QUERY_CONTENT_LENGTH,bytes) ||
            bytes!=file.size || !WinHttpQueryHeaders(request,WINHTTP_QUERY_CONTENT_TYPE,WINHTTP_HEADER_NAME_BY_INDEX,type,&length,WINHTTP_NO_HEADER_INDEX) ||
            !std::wstring_view(type).starts_with(L"audio/mpeg")) return false;
        std::ofstream output(part,std::ios::binary);
        if (!output) return false;
        std::array<char,32*1024> buffer {};
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(64);
        size_t total=0;
        while (!file.cancelled && std::chrono::steady_clock::now()<deadline) {
            DWORD size=0;
            if (!WinHttpReadData(request,buffer.data(),static_cast<DWORD>(buffer.size()),&size)) return false;
            if (!size) break;
            if (total+size>file.size || !output.write(buffer.data(),size)) return false;
            total+=size;
            file.received.store(total);
        }
        output.close();
        if (file.cancelled || total!=file.size || !output) return false;
        std::filesystem::rename(part,file.path);
        return true;
    }
public:
    static CompleteAudio& get() { static auto* cache=new CompleteAudio(); return *cache; }
    Ptr find(std::string_view key) {
        auto entry=std::ranges::find_if(m_cache,[&](auto const& file) {
            return file->key==key && !file->cancelled && file->status.load()!=Status::Failed;
        });
        return entry==m_cache.end()?Ptr{}:*entry;
    }
    Ptr begin(std::string key,std::string ticket,size_t count,bool ahead,std::filesystem::path const& root) {
        if (m_stop || !secret(ticket) || count<512 || count>40u*1024*1024) return {};
        if (auto current=find(key)) return current;
        for (auto it=m_cache.begin();it!=m_cache.end() && m_cache.size()>=4;) {
            if (it->use_count()==1 && (*it)->status.load()!=Status::Waiting) it=m_cache.erase(it);
            else ++it;
        }
        if (m_cache.size()>=4) return {};
        auto file=std::make_shared<File>();
        file->key=std::move(key); file->ticket=std::move(ticket); file->size=count;
        if (m_dir.empty()) m_dir=root/("mr-run-"+std::to_string(GetCurrentProcessId())+"-"+
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        file->path=m_dir/("mr-cache-"+file->ticket+".mp3");
        auto& slot=m_requests[ahead?1:0];
        if (auto old=slot.lock();old && old->status.load()==Status::Waiting) {
            old->cancelled=true; old->status=Status::Failed;
        }
        if (!ahead) if (auto prefetch=m_requests[1].lock();prefetch && prefetch->status.load()==Status::Waiting) {
            prefetch->cancelled=true; prefetch->status=Status::Failed;
        }
        slot=file;
        m_cache.push_back(file);
        local::Worker::get().queue(ahead?local::Worker::Upcoming:local::Worker::Download,[this,file] {
            bool ok=false;
            try { ok=!file->cancelled && download(*file); } catch (...) {}
            file->status.store(ok && !file->cancelled?Status::Ready:Status::Failed);
        });
        return file;
    }
    void cancelPending() {
        for (auto& weak:m_requests) if (auto job=weak.lock();job && job->status.load()==Status::Waiting) {
            job->cancelled=true; job->status=Status::Failed;
        }
    }
    void stop() { m_stop=true; cancelPending(); }
    void cleanup() {
        m_cache.clear();
        if (m_dir.empty()) return;
        sweepFiles(m_dir,false);
        std::error_code ec;
        std::filesystem::remove(m_dir,ec);
        m_dir.clear();
    }
};
}
#endif
