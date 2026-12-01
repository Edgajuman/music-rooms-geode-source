#pragma once

// FMOD's built-in HTTP playback is fast, but its embedded TLS client can fail
// at CDNs that Windows can reach. Only relay our already-authorized EdgaBot
// ticket, over verified HTTPS, to a one-use, loopback-only HTTP endpoint.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>

namespace mr {
class AudioRelay {
    using Clock = std::chrono::steady_clock;
    inline static std::atomic<unsigned> running {0};
    std::atomic<bool> cancelled {false};
    std::atomic<bool> interruptedRead {false};
    SOCKET listener = INVALID_SOCKET;
    unsigned port = 0;
    std::string ticket;

    struct Socket {
        SOCKET value = INVALID_SOCKET;
        ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
    };
    struct HttpHandle {
        HINTERNET value = nullptr;
        ~HttpHandle() { if (value) WinHttpCloseHandle(value); }
        operator HINTERNET() const { return value; }
    };
    bool sendAll(SOCKET socket, std::string_view data) const {
        while (!data.empty() && !cancelled.load()) {
            auto written = send(socket, data.data(), static_cast<int>(data.size()), 0);
            if (written <= 0) return false;
            data.remove_prefix(static_cast<size_t>(written));
        }
        return data.empty();
    }
    bool openSocket() {
        static const bool socketsReady = [] { WSADATA data {}; return !WSAStartup(MAKEWORD(2,2),&data); }();
        if (!socketsReady) return false;
        listener = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        if (listener == INVALID_SOCKET) return false;
        const BOOL exclusive = TRUE;
        if (setsockopt(listener,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,reinterpret_cast<char const*>(&exclusive),sizeof(exclusive))) return false;
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address)) ||
            listen(listener,2)) return false;
        int size = sizeof(address);
        if (getsockname(listener,reinterpret_cast<sockaddr*>(&address),&size)) return false;
        port = ntohs(address.sin_port);
        return port != 0;
    }
    bool validRequest(SOCKET client) const {
        const DWORD timeout = 1100;
        setsockopt(client,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<char const*>(&timeout),sizeof(timeout));
        std::array<char,768> buffer {};
        std::string request;
        while (!cancelled.load() && request.size() < 4096 && !request.contains("\r\n\r\n")) {
            auto count = recv(client,buffer.data(),static_cast<int>(buffer.size()),0);
            if (count <= 0) return false;
            request.append(buffer.data(),static_cast<size_t>(count));
        }
        return request.starts_with("GET /stream/" + ticket + " HTTP/") && request.contains("\r\n\r\n");
    }
    void serve(SOCKET client) {
        const DWORD writeTimeout = 8000;
        setsockopt(client,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<char const*>(&writeTimeout),sizeof(writeTimeout));
        HttpHandle session { WinHttpOpen(L"EdgaBot-Music-Rooms/1.0",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0) };
        if (!session.value) return;
        WinHttpSetTimeouts(session,4000,5000,5000,12000);
        HttpHandle connect { WinHttpConnect(session,L"edgabot.akiomae.xyz",INTERNET_DEFAULT_HTTPS_PORT,0) };
        if (!connect.value || cancelled.load()) return;
        const auto path = L"/api/mod/music-rooms/v1/audio/stream/" + std::wstring(ticket.begin(),ticket.end());
        LPCWSTR prefer[] = { L"audio/mpeg", nullptr };
        HttpHandle request { WinHttpOpenRequest(connect,L"GET",path.c_str(),nullptr,WINHTTP_NO_REFERER,prefer,WINHTTP_FLAG_SECURE) };
        if (!request.value) return;
        DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(request,WINHTTP_OPTION_REDIRECT_POLICY,&redirect,sizeof(redirect))) return;
        if (!WinHttpSendRequest(request,L"Accept-Encoding: identity\r\n",static_cast<DWORD>(-1),WINHTTP_NO_REQUEST_DATA,0,0,0) ||
            !WinHttpReceiveResponse(request,nullptr) || cancelled.load()) return;
        DWORD status = 0, size = sizeof(status);
        wchar_t type[96] {};
        DWORD typeSize = sizeof(type);
        if (!WinHttpQueryHeaders(request,WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,WINHTTP_HEADER_NAME_BY_INDEX,&status,&size,WINHTTP_NO_HEADER_INDEX) ||
            status != 200 || !WinHttpQueryHeaders(request,WINHTTP_QUERY_CONTENT_TYPE,WINHTTP_HEADER_NAME_BY_INDEX,type,&typeSize,WINHTTP_NO_HEADER_INDEX) ||
            !std::wstring_view(type).starts_with(L"audio/mpeg")) {
            sendAll(client,"HTTP/1.0 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        // Always present a streaming MP3 to FMOD. The origin already aligned
        // it to the requested time, so there is no need for native HTTP seeks.
        if (!sendAll(client,"HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\nAccept-Ranges: none\r\nConnection: close\r\n\r\n")) return;
        std::array<char,16*1024> buffer {};
        while (!cancelled.load()) {
            DWORD read = 0;
            if (!WinHttpReadData(request,buffer.data(),static_cast<DWORD>(buffer.size()),&read)) {
                interruptedRead.store(!cancelled.load());
                break;
            }
            if (!read) break;
            if (!sendAll(client,std::string_view(buffer.data(),read))) break;
        }
        shutdown(client,SD_SEND);
    }
    void run() {
        const auto deadline = Clock::now()+std::chrono::seconds(8);
        while (!cancelled.load() && Clock::now()<deadline) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(listener,&ready);
            timeval wait {0,200000};
            if (select(0,&ready,nullptr,nullptr,&wait)<=0) continue;
            Socket client {accept(listener,nullptr,nullptr)};
            if (client.value == INVALID_SOCKET || !validRequest(client.value)) continue;
            closesocket(listener);
            listener = INVALID_SOCKET;
            serve(client.value);
            return;
        }
    }
public:
    ~AudioRelay() { if (listener != INVALID_SOCKET) closesocket(listener); }
    static std::shared_ptr<AudioRelay> start(std::string value) {
        if (value.size() != 64 || !std::ranges::all_of(value,[](char c) {
                return (c>='0' && c<='9') || (c>='a' && c<='f');
            })) return {};
        if (running.fetch_add(1) >= 2) { running.fetch_sub(1); return {}; }
        auto relay = std::make_shared<AudioRelay>();
        relay->ticket = std::move(value);
        if (!relay->openSocket()) { running.fetch_sub(1); return {}; }
        try {
            auto context=std::make_unique<std::shared_ptr<AudioRelay>>(relay);
            if (!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE,void* pointer) {
                std::unique_ptr<std::shared_ptr<AudioRelay>> work(static_cast<std::shared_ptr<AudioRelay>*>(pointer));
                try { (*work)->run(); } catch (...) {}
                running.fetch_sub(1);
            },context.get(),nullptr)) { running.fetch_sub(1); return {}; }
            context.release();
        } catch (...) { running.fetch_sub(1); return {}; }
        return relay;
    }
    void stop() { cancelled.store(true); }
    bool interrupted() const { return interruptedRead.load(); }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/stream/" + ticket; }
};
} // namespace mr
#endif
