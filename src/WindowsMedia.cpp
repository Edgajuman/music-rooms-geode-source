#include "WindowsMedia.hpp"
#include "LocalMedia.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <appmodel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#include <cmath>
#include <deque>
#include <map>
#include <optional>
#include <ranges>

namespace mr::system_media {
namespace {
using namespace std::chrono_literals;
using namespace winrt::Windows::Media::Control;
using namespace winrt::Windows::Foundation;
using Clock=std::chrono::steady_clock;
using Media=GlobalSystemMediaTransportControlsSession;
using Volume=winrt::com_ptr<ISimpleAudioVolume>;
constexpr GUID eventId {0xa710c115,0x9ae1,0x4482,{0x84,0xaa,0xa1,0x17,0x63,0x33,0xcb,0x01}};
struct Intent { Command command; int value=0; std::string id; };
struct Settings { bool enabled=false,visible=false; float gain=1.f; };
struct Shared {
    std::mutex mutex;
    std::shared_ptr<Snapshot const> result=std::make_shared<Snapshot>();
    Settings desired;
    std::deque<Intent> pending;
    Clock::time_point after {};
};
Shared& shared() { static auto* value=new Shared; return *value; }

std::wstring lower(std::wstring value) {
    for (auto& c:value) if (c>=L'A' && c<=L'Z') c=static_cast<wchar_t>(c+L'a'-L'A');
    return value;
}
std::wstring family(std::wstring const& value) {
    auto name=lower(value);
    auto slash=name.find_last_of(L"\\/");
    if (slash!=name.npos) name.erase(0,slash+1);
    if (name.ends_with(L".exe")) name.resize(name.size()-4);
    if (name==L"chrome" || name.starts_with(L"chrome.")) return L"chrome";
    if (name==L"msedge" || name.starts_with(L"microsoft.microsoftedge") || name.starts_with(L"msedge.")) return L"msedge";
    if (name==L"firefox" || name.starts_with(L"firefox.")) return L"firefox";
    if (name==L"spotify" || name.starts_with(L"spotifyab.spotifymusic_")) return L"spotify";
    if (name==L"music.ui" || name==L"microsoft.media.player" || name.starts_with(L"microsoft.zunemusic_")) return L"media-player";
    if (name==L"vlc" || name.starts_with(L"videolan.vlc_")) return L"vlc";
    return name;
}
std::string label(std::wstring const& source) {
    auto key=family(source);
    if (key==L"chrome") return "Google Chrome";
    if (key==L"msedge") return "Microsoft Edge";
    if (key==L"firefox") return "Firefox";
    if (key==L"spotify") return "Spotify";
    if (key==L"vlc") return "VLC";
    if (key==L"media-player") return "Reproductor multimedia";
    auto result=source;
    if (auto slash=result.find_last_of(L"\\/");slash!=result.npos) result.erase(0,slash+1);
    if (auto app=result.find(L'!');app!=result.npos) result.resize(app);
    if (result.size()>80) result.resize(80);
    return result.empty()?"Aplicacion de Windows":winrt::to_string(result);
}
template<class T> std::optional<T> wait(IAsyncOperation<T> const& operation,std::chrono::milliseconds timeout=340ms) {
    if (!operation) return {};
    if (operation.wait_for(timeout)==AsyncStatus::Completed) return operation.GetResults();
    if (operation.Status()==AsyncStatus::Started) operation.Cancel();
    return {};
}
struct Wasapi {
    std::wstring id,app,key,aumid;
    Volume volume;
    float peak=0;
    bool active=false;
};
struct Target {
    Session show;
    Media media {nullptr};
    std::vector<Wasapi> audio;
    std::int64_t start=0;
    bool toggle=false;
};
struct Lease {
    Volume volume;
    float original=1.f,written=1.f;
};

class Engine {
    bool initialized=false;
    GlobalSystemMediaTransportControlsSessionManager manager {nullptr};
    winrt::com_ptr<IMMDeviceEnumerator> devices;
    std::map<std::wstring,Lease> leases;
    std::shared_ptr<local::Bytes const> art;
    std::string selected,lastTitle,lastArtist;
    Clock::time_point connectAfter {},metadataAfter {};

    std::vector<Wasapi> audioSessions() {
        std::vector<Wasapi> out;
        if (!devices && FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_INPROC_SERVER,
            __uuidof(IMMDeviceEnumerator),devices.put_void()))) return out;
        winrt::com_ptr<IMMDeviceCollection> outputs;
        if (FAILED(devices->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,outputs.put()))) return out;
        UINT endpoints=0;
        if (FAILED(outputs->GetCount(&endpoints))) return out;
        for (UINT i=0;i<std::min(endpoints,8u) && out.size()<64;++i) {
            winrt::com_ptr<IMMDevice> endpoint;
            winrt::com_ptr<IAudioSessionManager2> audio;
            if (FAILED(outputs->Item(i,endpoint.put())) || FAILED(endpoint->Activate(__uuidof(IAudioSessionManager2),
                CLSCTX_INPROC_SERVER,nullptr,audio.put_void()))) continue;
            LPWSTR deviceKey=nullptr;
            std::wstring prefix;
            if (SUCCEEDED(endpoint->GetId(&deviceKey)) && deviceKey) prefix=deviceKey;
            CoTaskMemFree(deviceKey);
            winrt::com_ptr<IAudioSessionEnumerator> sessions;
            if (FAILED(audio->GetSessionEnumerator(sessions.put()))) continue;
            int limit=0;
            if (FAILED(sessions->GetCount(&limit))) continue;
            for (int j=0;j<std::min(limit,80) && out.size()<64;++j) {
                winrt::com_ptr<IAudioSessionControl> native;
                if (FAILED(sessions->GetSession(j,native.put()))) continue;
                auto session=native.try_as<IAudioSessionControl2>();
                if (!session || session->IsSystemSoundsSession()==S_OK) continue;
                DWORD pid=0;
                AudioSessionState state {};
                if (FAILED(session->GetProcessId(&pid)) || !pid || pid==GetCurrentProcessId() ||
                    FAILED(session->GetState(&state)) || state==AudioSessionStateExpired) continue;
                auto volume=native.try_as<ISimpleAudioVolume>();
                if (!volume) continue;
                LPWSTR instance=nullptr;
                std::wstring id;
                if (SUCCEEDED(session->GetSessionInstanceIdentifier(&instance)) && instance) id=prefix+L"|"+instance;
                CoTaskMemFree(instance);
                if (id.empty() || (state!=AudioSessionStateActive && !leases.contains(id))) continue;
                HANDLE process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
                std::wstring path,app;
                if (process) {
                    wchar_t name[1024] {};
                    DWORD size=static_cast<DWORD>(std::size(name));
                    if (QueryFullProcessImageNameW(process,0,name,&size)) {
                        path.assign(name,size);
                        if(auto slash=path.find_last_of(L"\\/");slash!=path.npos)path.erase(0,slash+1);
                    }
                    UINT32 chars=0;
                    if (GetApplicationUserModelId(process,&chars,nullptr)==ERROR_INSUFFICIENT_BUFFER && chars>1 && chars<=512) {
                        std::wstring value(chars,L'\0');
                        if (GetApplicationUserModelId(process,&chars,value.data())==ERROR_SUCCESS) {
                            value.resize(chars-1);
                            app=std::move(value);
                        }
                    }
                    CloseHandle(process);
                }
                float peak=0;
                if (auto meter=native.try_as<IAudioMeterInformation>()) meter->GetPeakValue(&peak);
                auto human=path.empty()?app:path;
                auto key=family(app.empty()?path:app);
                if (key.empty()) key=L"pid-"+std::to_wstring(pid);
                out.push_back({std::move(id),std::move(human),std::move(key),lower(std::move(app)),std::move(volume),
                    peak,state==AudioSessionStateActive});
            }
        }
        return out;
    }
    std::vector<Target> targets(std::vector<Wasapi> const& audio,std::string& preferred) {
        std::vector<Target> out;
        auto now=Clock::now();
        if (!manager && now>=connectAfter) {
            connectAfter=now+8s;
            try {
                if (auto accepted=wait(GlobalSystemMediaTransportControlsSessionManager::RequestAsync(),650ms)) manager=*accepted;
            } catch (...) {}
        }
        if (manager) try {
            auto selectedByWindows=manager.GetCurrentSession();
            std::wstring primary=selectedByWindows?std::wstring(selectedByWindows.SourceAppUserModelId()):std::wstring();
            std::map<std::wstring,unsigned> indexes;
            for (auto const& player:manager.GetSessions()) {
                if (!player || out.size()>=20) break;
                auto id=std::wstring(player.SourceAppUserModelId());
                auto view=player.GetPlaybackInfo();
                if (id.empty() || !view || view.PlaybackStatus()==GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed) continue;
                Target item;
                item.media=player;
                auto& data=item.show;
                data.media=true; data.app=label(id); data.id="media:"+winrt::to_string(id)+":"+std::to_string(++indexes[id]);
                if (primary==id && preferred.empty()) preferred=data.id;
                auto controls=view.Controls();
                data.playing=view.PlaybackStatus()==GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                if (controls) {
                    item.toggle=controls.IsPlayPauseToggleEnabled();
                    data.play=controls.IsPlayEnabled() || item.toggle;
                    data.pause=controls.IsPauseEnabled() || item.toggle;
                    data.previous=controls.IsPreviousEnabled(); data.next=controls.IsNextEnabled();
                }
                auto time=player.GetTimelineProperties();
                if (time) {
                    auto start=time.StartTime().count(),end=time.EndTime().count();
                    constexpr std::int64_t perMs=10'000;
                    if (start>=0 && end>start && end-start<=7LL*86400*1000*perMs) {
                        item.start=start;
                        data.duration=static_cast<unsigned>((end-start)/perMs);
                        auto current=std::clamp<std::int64_t>(time.Position().count(),start,end);
                        if (data.playing) {
                            auto since=std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(winrt::clock::now()-time.LastUpdatedTime());
                            current+=std::clamp<std::int64_t>(since.count(),0,end-current);
                        }
                        data.position=static_cast<unsigned>((current-start)/perMs);
                        data.seek=controls && controls.IsPlaybackPositionEnabled() && !start && time.MinSeekTime().count()==0 &&
                            time.MaxSeekTime().count()>0;
                    }
                }
                auto normalized=lower(id);
                auto key=family(id);
                for (auto const& mix:audio) {
                    if ((!mix.aumid.empty() && normalized==mix.aumid) || (!key.empty() && (key==mix.key || key==family(mix.app))))
                        item.audio.push_back(mix);
                }
                out.push_back(std::move(item));
            }
        } catch (...) { manager=nullptr; connectAfter=now+5s; }
        for (auto const& mix:audio) {
            if (out.size()>=24) break;
            if (std::ranges::any_of(out,[&](auto const& t) {return t.show.media &&
                std::ranges::any_of(t.audio,[&](auto const& a){return a.id==mix.id;});})) continue;
            std::string id="audio:"+winrt::to_string(mix.key);
            auto found=std::ranges::find(out,id,[](Target const& t){return t.show.id;});
            if (found!=out.end()) {
                found->audio.push_back(mix);
                found->show.playing=found->show.playing || mix.active;
                continue;
            }
            Target item;
            item.show.id=std::move(id);
            item.show.app=label(mix.app);
            item.show.playing=mix.active;
            item.audio.push_back(mix);
            out.push_back(std::move(item));
        }
        return out;
    }
    void restore(Lease const& item) {
        float visible=0.f;
        if (SUCCEEDED(item.volume->GetMasterVolume(&visible)) && std::abs(visible-item.written)<.006f)
            item.volume->SetMasterVolume(item.original,&eventId);
    }
    void volumeState(Target& item,float gain,int delta,bool mute) {
        for (auto it=leases.begin();it!=leases.end();) {
            if (gain>=.999f || std::ranges::none_of(item.audio,[&](auto const& a){return a.id==it->first;})) {
                restore(it->second);
                it=leases.erase(it);
            } else ++it;
        }
        bool flip=false;
        if (mute && !item.audio.empty()) {
            BOOL checked=FALSE;
            if (SUCCEEDED(item.audio.front().volume->GetMute(&checked))) flip=!checked;
        }
        for (auto const& device:item.audio) {
            float current=1.f;
            if (FAILED(device.volume->GetMasterVolume(&current))) continue;
            auto recorded=leases.find(device.id);
            float initial=recorded!=leases.end() && std::abs(current-recorded->second.written)<.006f ? recorded->second.original : current;
            initial=std::clamp(initial+delta*.01f,0.f,1.f);
            float wanted=initial*gain;
            if (std::abs(current-wanted)>.002f && FAILED(device.volume->SetMasterVolume(wanted,&eventId))) continue;
            if (gain<.999f) leases[device.id]={device.volume,initial,wanted};
            if (mute) device.volume->SetMute(flip?TRUE:FALSE,&eventId);
            if (item.show.volume<0) {
                BOOL state=FALSE;
                device.volume->GetMute(&state);
                item.show.volume=static_cast<int>(std::lround(initial*100.f));
                item.show.muted=state!=FALSE;
            }
        }
    }
    void metadata(Target& item,bool visible,bool changed) {
        if (changed) { art.reset(); lastTitle.clear(); lastArtist.clear(); metadataAfter={}; }
        auto now=Clock::now();
        if (visible && item.media && now>=metadataAfter) {
            metadataAfter=now+1500ms;
            try {
                auto found=wait(item.media.TryGetMediaPropertiesAsync());
                if (found && *found) {
                    auto data=*found;
                    auto title=winrt::to_string(data.Title()),artist=winrt::to_string(data.Artist());
                    if (artist.empty()) artist=winrt::to_string(data.Subtitle());
                    bool update=changed || title!=lastTitle || artist!=lastArtist;
                    lastTitle=title.substr(0,240); lastArtist=artist.substr(0,160);
                    if (update) {
                        art.reset();
                        if (auto thumbnail=data.Thumbnail()) {
                            auto stream=wait(thumbnail.OpenReadAsync());
                            if (stream && *stream && stream->Size()>0 && stream->Size()<=local::artLimit) {
                                auto length=static_cast<std::uint32_t>(stream->Size());
                                winrt::Windows::Storage::Streams::DataReader reader(*stream);
                                if (auto bytes=wait(reader.LoadAsync(length));bytes && *bytes==length) {
                                    local::Bytes content(length);
                                    reader.ReadBytes(winrt::array_view<std::uint8_t>(content));
                                    if (local::safeImage(content)) art=std::make_shared<local::Bytes const>(std::move(content));
                                }
                                reader.Close();
                            }
                        }
                    }
                }
            } catch (...) {}
        }
        item.show.title=lastTitle.empty()?item.show.app:lastTitle;
        item.show.artist=lastArtist;
    }
public:
    void reset() {
        for (auto const& [_,item]:leases) restore(item);
        leases.clear();
        manager=nullptr; devices=nullptr;
        art.reset(); selected.clear(); lastTitle.clear(); lastArtist.clear();
        connectAfter={}; metadataAfter={};
        if (std::exchange(initialized,false)) winrt::uninit_apartment();
    }
    Snapshot update(Settings opts,std::deque<Intent> const& input) {
        if (!opts.enabled) { reset(); return {}; }
        if (!initialized) {
            try { winrt::init_apartment(winrt::apartment_type::multi_threaded); initialized=true; }
            catch (...) { Snapshot failure; failure.status="Windows no pudo iniciar el controlador."; return failure; }
        }
        std::string preferred;
        auto all=targets(audioSessions(),preferred);
        auto wanted=selected;
        for (auto const& action:input) if (action.command==Command::Select) wanted=action.id;
        auto current=std::ranges::find(all,wanted,[](Target const& item){return item.show.id;});
        if (current==all.end() && !preferred.empty()) current=std::ranges::find(all,preferred,[](Target const& item){return item.show.id;});
        if (current==all.end()) {
            current=std::ranges::find_if(all,[](auto const& item){return item.show.playing;});
            if (current==all.end()) current=all.begin();
        }
        Snapshot next;
        if (current==all.end()) {
            Target empty;
            volumeState(empty,1.f,0,false);
            art.reset(); selected.clear(); lastTitle.clear(); lastArtist.clear();
            next.status="Reproduce audio en otra aplicacion de Windows.";
            return next;
        }
        bool changed=selected!=current->show.id;
        selected=current->show.id;
        int delta=0;
        bool mute=false;
        for (auto const& action:input) {
            if (!action.id.empty() && action.command!=Command::Select && action.id!=selected) continue;
            if (action.command==Command::Volume) delta+=action.value;
            if (action.command==Command::Mute) mute=!mute;
            if (action.command==Command::Refresh) metadataAfter={};
        }
        volumeState(*current,opts.gain,std::clamp(delta,-100,100),mute);
        for (auto const& action:input) {
            if (!action.id.empty() && action.id!=selected) continue;
            if (!current->media) continue;
            auto const& s=current->show;
            try {
                std::optional<bool> completed;
                if (action.command==Command::Toggle && (s.playing?s.pause:s.play)) {
                    if (current->toggle) completed=wait(current->media.TryTogglePlayPauseAsync());
                    else completed=s.playing?wait(current->media.TryPauseAsync()):wait(current->media.TryPlayAsync());
                }
                if (action.command==Command::Previous && s.previous) completed=wait(current->media.TrySkipPreviousAsync());
                if (action.command==Command::Next && s.next) completed=wait(current->media.TrySkipNextAsync());
                if (action.command==Command::Seek && s.seek)
                    completed=wait(current->media.TryChangePlaybackPositionAsync(current->start+
                        10'000LL*std::clamp(action.value,0,static_cast<int>(s.duration))));
                if (completed && *completed) metadataAfter={};
            } catch (...) {}
        }
        metadata(*current,opts.visible,changed);
        next.current=current->show;
        next.art=art;
        next.status=current->show.media?(current->show.duration?"Control multimedia de Windows":"En vivo o sin duracion informada")
            :"La aplicacion solo publica el volumen.";
        for (auto& row:all) next.sessions.push_back(std::move(row.show));
        return next;
    }
};
Engine& engine() { static auto* value=new Engine; return *value; }
void schedule() {
    local::Worker::get().queue(local::Worker::SystemMedia,[] {
        auto& state=shared();
        Settings opts;
        std::deque<Intent> events;
        {
            auto lock=std::lock_guard(state.mutex);
            opts=state.desired;
            events.swap(state.pending);
        }
        Snapshot data;
        try { data=engine().update(opts,events); }
        catch (...) { data.status="No se pudo consultar el audio de Windows."; }
        auto lock=std::lock_guard(state.mutex);
        if (state.desired.enabled==opts.enabled) state.result=std::make_shared<Snapshot const>(std::move(data));
    });
}
}

std::shared_ptr<Snapshot const> snapshot() {
    auto& state=shared();
    auto lock=std::lock_guard(state.mutex);
    return state.result;
}
void request(Command command,int value,std::string id) {
    auto& state=shared();
    {
        auto lock=std::lock_guard(state.mutex);
        if (!state.desired.enabled || state.pending.size()>=12) return;
        if (command==Command::Seek || command==Command::Refresh || command==Command::Select)
            std::erase_if(state.pending,[&](auto const& row){return row.command==command;});
        state.pending.push_back({command,value,std::move(id)});
    }
    schedule();
}
void pump(bool enabled,bool visible,float sceneGain) {
    auto& state=shared();
    {
        auto lock=std::lock_guard(state.mutex);
        auto now=Clock::now();
        bool immediately=enabled!=state.desired.enabled || visible!=state.desired.visible ||
            std::abs(sceneGain-state.desired.gain)>.002f;
        if (!enabled && !state.desired.enabled) return;
        if (!immediately && now<state.after) return;
        state.desired={enabled,visible,std::clamp(sceneGain,0.f,1.f)};
        if (!enabled) {
            state.pending.clear();
            state.result=std::make_shared<Snapshot>();
        }
        state.after=now+(visible?700ms:1600ms);
    }
    schedule();
}
void stopOnWorker() {
    engine().reset();
    auto& state=shared();
    auto lock=std::lock_guard(state.mutex);
    state.desired={}; state.pending.clear(); state.result=std::make_shared<Snapshot>();
}
}
