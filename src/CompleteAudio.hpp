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
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::array<Ptr,2> m_pending {},m_active {};
    std::array<std::thread,2> m_workers {};
    std::vector<Ptr> m_cache;
    bool m_stop=false;
    std::once_flag m_sweep;

    void sweep(std::filesystem::path const& folder) {
        std::call_once(m_sweep,[&] {
            std::error_code ec;
            std::filesystem::directory_iterator it(folder,ec),end;
            for (;!ec && it!=end;it.increment(ec)) {
                auto name=local::utf8(it->path().filename());
                if (!name.starts_with("mr-cache-") || (name.size()!=77 && name.size()!=82)) continue;
                auto id=std::string_view(name).substr(9,64);
                if (!secret(id) || !(name.ends_with(".mp3") || name.ends_with(".mp3.part"))) continue;
                if (!it->is_regular_file(ec) || ec) { ec.clear(); continue; }
                auto time=it->last_write_time(ec);
                if (!ec && std::filesystem::file_time_type::clock::now()-time>std::chrono::hours(24))
                    std::filesystem::remove(it->path(),ec);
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
        sweep(folder);
        auto part=file.path;
        part += ".part";
        struct Temp {
            std::filesystem::path path;
            ~Temp() { std::error_code ec; std::filesystem::remove(path,ec); }
        } temp {part};
        Handle session {WinHttpOpen(L"EdgaBot-Music-Rooms/1.3",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0)};
        if (!session.value) return false;
        WinHttpSetTimeouts(session,3500,5000,5000,7000);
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
    void run(size_t lane) {
        for (;;) {
            Ptr file;
            {
                auto lock=std::unique_lock(m_mutex);
                m_changed.wait(lock,[&]{return m_stop || bool(m_pending[lane]);});
                if (m_stop) return;
                m_active[lane]=file=std::exchange(m_pending[lane],{});
            }
            bool ok=false;
            try { ok=!file->cancelled && download(*file); } catch (...) {}
            file->status.store(ok?Status::Ready:Status::Failed);
            auto lock=std::lock_guard(m_mutex);
            m_active[lane].reset();
        }
    }
    CompleteAudio() {
        m_workers[0]=std::thread([this]{run(0);});
        try { m_workers[1]=std::thread([this]{run(1);}); }
        catch (...) { stop(); throw; }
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
        if (!secret(ticket) || count<512 || count>40u*1024*1024) return {};
        if (auto current=find(key)) return current;
        for (auto it=m_cache.begin();it!=m_cache.end() && m_cache.size()>=4;) {
            if (it->use_count()==1 && (*it)->status.load()!=Status::Waiting) it=m_cache.erase(it);
            else ++it;
        }
        if (m_cache.size()>=4) return {};
        auto file=std::make_shared<File>();
        file->key=std::move(key); file->ticket=std::move(ticket); file->size=count;
        file->path=root/("mr-cache-"+file->ticket+".mp3");
        {
            auto lock=std::lock_guard(m_mutex);
            if (m_stop) return {};
            const size_t lane=ahead?1:0;
            if (m_pending[lane]) { m_pending[lane]->cancelled=true; m_pending[lane]->status=Status::Failed; }
            if (m_active[lane] && m_active[lane].use_count()<=3) m_active[lane]->cancelled=true;
            m_pending[lane]=file;
            m_cache.push_back(file);
        }
        m_changed.notify_all();
        return file;
    }
    void stop() {
        {
            auto lock=std::lock_guard(m_mutex);
            m_stop=true;
            for (auto& job : m_pending) if (job) { job->cancelled=true; job.reset(); }
            for (auto& job : m_active) if (job) job->cancelled=true;
        }
        m_changed.notify_all();
        for (auto& thread:m_workers) if (thread.joinable()) thread.join();
        m_cache.clear();
    }
};
}
#endif
