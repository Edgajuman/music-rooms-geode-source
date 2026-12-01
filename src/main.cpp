#include <Geode/Geode.hpp>
#include <Geode/binding/EditorUI.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/LevelTools.hpp>
#include <Geode/binding/MusicBrowser.hpp>
#include <Geode/binding/MusicDownloadManager.hpp>
#include <Geode/binding/SongInfoObject.hpp>
#include <Geode/binding/Slider.hpp>
#include <Geode/fmod/fmod.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/general.hpp>
#include <Geode/utils/web.hpp>
#include "AudioRelay.hpp"
#include "CompleteAudio.hpp"
#include "WindowsMedia.hpp"
#include "DeviceCredential.hpp"
#include "DockLayout.hpp"
#include "GeodeCompat.hpp"
#include "LocalMedia.hpp"
#include "PlaybackSave.hpp"
#include "PlaylistPane.hpp"
#include "Playlists.hpp"
#include "QuickSettings.hpp"
#include "Skin.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace {
constexpr auto api = "https://edgabot.akiomae.xyz/api/mod/music-rooms/v1";
constexpr auto connect = "https://edgabot.akiomae.xyz/music-rooms-geode/connect";
constexpr size_t audioCap = 40u * 1024 * 1024;
using Clock = std::chrono::steady_clock;
std::string token; // Only an EdgaBot device credential, never an OAuth or Discord token.
matjson::Value discordProfile;
enum class SceneAudio { Menu, Playing, Paused, Editor };
SceneAudio sceneAudio = SceneAudio::Menu;
bool editorPreview = false;
bool roomSelected = false;
bool personalSelected = false;
bool windowsSelected = false;
bool windowsVisible = false;
int masterVolume = 100;
int lastAudibleVolume = 100;
bool onlineAudio() { return roomSelected || personalSelected; }
bool anyExternalAudio() { return onlineAudio() || windowsSelected; }
bool allowWindowsMedia() { return Mod::get()->getSettingValue<bool>("windows-media"); }
void unlinkExpired() { token.clear(); discordProfile = matjson::Value(); mr::device::forget(); }

matjson::Value valueAt(matjson::Value const& row, std::string_view key) {
    auto value = row.get(key);
    return value.isOk() ? value.unwrap() : matjson::Value();
}

std::string stringAt(matjson::Value const& row, std::string_view key) {
    return row.get<std::string>(key).unwrapOrDefault();
}

std::string lower(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

float percent(std::string_view key) {
    return static_cast<float>(std::clamp<int64_t>(Mod::get()->getSettingValue<int64_t>(key), 0, 100)) / 100.f;
}

float sceneVolume(SceneAudio phase = sceneAudio) {
    if (windowsSelected) return 0.f;
    auto mod = Mod::get();
    float gain = 0.f;
    switch (phase) {
        case SceneAudio::Menu: gain = percent("menu-volume"); break;
        case SceneAudio::Paused:
            if (mod->getSettingValue<bool>("play-in-pause")) gain = percent("pause-volume");
            break;
        case SceneAudio::Editor:
            if (mod->getSettingValue<bool>("play-in-editor")) {
                gain = percent("menu-volume");
                if (editorPreview && mod->getSettingValue<bool>("duck-editor-preview")) gain *= .18f;
            }
            break;
        case SceneAudio::Playing: break;
    }
    return gain * masterVolume / 100.f;
}
bool audible(SceneAudio phase) { return sceneVolume(phase) > 0.f; }

void silenceVanillaMenu() {
    if (sceneAudio != SceneAudio::Menu) return;
    auto fmod = FMODAudioEngine::sharedEngine();
    auto expected = GameManager::get()->getMenuMusicFile();
    auto current = fmod ? fmod->getActiveMusic(0) : std::string();
    if (!expected.empty() && !current.empty() &&
        mr::local::utf8Path(expected).filename() == mr::local::utf8Path(current).filename())
        fmod->stopMusic(0);
}

struct Clip {
    std::string title, artist, path;
    int songId = 0;
};

bool validFile(std::string const& path) {
    std::error_code error;
    return !path.empty() && std::filesystem::is_regular_file(mr::local::utf8Path(path), error);
}

std::vector<Clip> captureCatalog() {
    auto manager = MusicDownloadManager::sharedState();
    std::vector<Clip> entries;
    std::set<std::string> seen;
    auto add = [&](Clip clip) {
        if (!clip.path.empty() && seen.insert(clip.path).second) entries.push_back(std::move(clip));
    };
    if (auto songs = manager->getDownloadedSongs()) {
        for (auto song : CCArrayExt<SongInfoObject*>(songs)) {
            if (song && song->m_songID > 0 && !song->m_isBlocked)
                add({ song->m_songName, song->m_artistName, manager->pathForSong(song->m_songID), song->m_songID });
        }
    }
    if (Mod::get()->getSettingValue<bool>("include-builtins")) {
        for (int id = 0; id < 26; ++id) {
            auto file = LevelTools::getAudioFileName(id);
            if (file.empty()) continue;
            add({ LevelTools::getAudioTitle(id), LevelTools::nameForArtist(LevelTools::artistForAudio(id)),
                CCFileUtils::sharedFileUtils()->fullPathForFilename(file.c_str(), false), -id - 1 });
        }
    }
    return entries;
}

class LocalCatalog {
    static constexpr auto filesKey = "local-external-audio-v1";
    bool m_pending = false;
    Clock::time_point m_after {};
    std::vector<Clip> m_items;
    std::unordered_map<int,size_t> m_index;
    std::vector<Clip> m_files;
    std::unordered_map<int,size_t> m_fileIndex;
    std::unordered_map<std::string,size_t> m_paths;
    unsigned m_revision = 0;
    void addFile(Clip clip) {
        const auto i = m_files.size();
        m_paths.emplace(mr::local::pathKey(clip.path),i);
        m_fileIndex.emplace(clip.songId,i);
        m_files.push_back(std::move(clip));
    }
    LocalCatalog() {
        auto saved = Mod::get()->getSavedValue<matjson::Value>(filesKey).asArray().unwrapOrDefault();
        for (auto const& item : saved) {
            if (m_files.size()>=mr::local::externalLimit) break;
            auto id = item.get<int>("id").unwrapOrDefault();
            auto file = stringAt(item,"path");
            if (!mr::local::externalId(id) || file.empty() || file.size()>4096 ||
                m_fileIndex.contains(id) || m_paths.contains(mr::local::pathKey(file))) continue;
            addFile({mr::save::limit(stringAt(item,"title"),880),"Archivo de tu PC",std::move(file),id});
        }
    }
public:
    static LocalCatalog& get() { static auto* catalog = new LocalCatalog(); return *catalog; }
    std::vector<Clip> const& items() const { return m_items; }
    std::vector<Clip> const& files() const { return m_files; }
    unsigned revision() const { return m_revision; }
    bool pending() const { return m_pending; }
    Clip const* find(int song) const {
        if (auto match=m_fileIndex.find(song); match!=m_fileIndex.end()) return &m_files[match->second];
        auto match = m_index.find(song);
        return match == m_index.end() ? nullptr : &m_items[match->second];
    }
    std::vector<matjson::Value> import(std::vector<mr::local::ImportFile> const& files) {
        std::vector<matjson::Value> tracks;
        auto before=m_files.size();
        auto id=mr::local::firstExternal;
        for (auto const& file : files) {
            auto key=mr::local::pathKey(file.path);
            auto found=m_paths.find(key);
            if (found==m_paths.end()) {
                while (m_fileIndex.contains(id)) --id;
                if (!mr::local::externalId(id)) continue;
                addFile({mr::save::limit(file.title,880),"Archivo de tu PC",file.path,id});
                found=m_paths.find(key);
            }
            auto const& clip=m_files[found->second];
            tracks.push_back(mr::lists::localTrack(clip.songId,clip.title,clip.artist));
        }
        if (m_files.size()!=before) {
            auto saved=matjson::Value::array();
            for (auto const& clip : m_files) {
                auto item=matjson::Value::object();
                item["id"]=clip.songId; item["path"]=clip.path; item["title"]=clip.title;
                saved.push(std::move(item));
            }
            Mod::get()->setSavedValue(filesKey,saved);
            ++m_revision;
        }
        return tracks;
    }
    void refresh(bool force = false) {
        if (m_pending || (!force && Clock::now() < m_after)) return;
        // The game's catalog is copied on the main thread. Disk checks run off it.
        m_pending = true;
        auto items = captureCatalog();
        auto& worker = mr::local::Worker::get();
        worker.queue(mr::local::Worker::Catalog,[this,items=std::move(items)]() mutable {
            std::unordered_map<int,size_t> index;
            try {
                std::erase_if(items,[](auto const& entry) { return !validFile(entry.path); });
                for (size_t i=0; i<items.size(); ++i) index.emplace(items[i].songId,i);
            } catch (...) { items.clear(); index.clear(); }
            if (mr::local::Worker::get().stopping()) return;
            Loader::get()->queueInMainThread([this,items=std::move(items),index=std::move(index)]() mutable {
                m_items = std::move(items); m_index = std::move(index);
                ++m_revision;
                m_after = Clock::now()+std::chrono::seconds(30);
                m_pending = false;
            });
        });
    }
};

class Player;

// A separate FMOD mixer keeps Geometry Dash's own scene cleanup/stopMusic calls
// from stopping Music Rooms when it swaps scenes.
class MusicBus final : public CCNode {
    FMOD::System* m_system = nullptr;
    std::vector<FMOD::Sound*> m_retired;
    std::vector<Player*> m_players;
public:
    static MusicBus& get() {
        static auto* singleton = [] {
            auto bus = new MusicBus();
            bus->init();
            bus->schedule(schedule_selector(MusicBus::update),1.f/60.f);
            CCDirector::sharedDirector()->getScheduler()->resumeTarget(bus);
            if (FMOD::System_Create(&bus->m_system) == FMOD_OK) {
                if (bus->m_system->init(12,FMOD_INIT_NORMAL,nullptr) != FMOD_OK) {
                    bus->m_system->release();
                    bus->m_system = nullptr;
                } else bus->m_system->setNetworkTimeout(8000);
            }
            return bus;
        }();
        return *singleton;
    }
    FMOD::System* system() const {
        if (m_system) return m_system;
        auto game = FMODAudioEngine::sharedEngine();
        return game ? game->m_system : nullptr;
    }
    bool canOpen() const { return m_retired.size() < 4; }
    void retire(FMOD::Sound* sound) { if (sound) m_retired.push_back(sound); }
    void add(Player* player) { m_players.push_back(player); }
    void remove(Player* player) { std::erase(m_players,player); }
    void update(float dt) override;
    void shutdown() {
        unscheduleAllSelectors();
        if (m_system) {
            m_system->release();
            m_system=nullptr;
            m_retired.clear();
        } else update(0.f);
    }
};

class Player {
    FMOD::Sound* m_sound = nullptr;
    FMOD::Channel* m_channel = nullptr;
    ByteVector m_bytes;
    bool m_network = false;
    float m_level = 0.f, m_fromLevel = 0.f, m_goalLevel = 0.f, m_ramp = 0.f, m_elapsed = 0.f;

    bool validChannel() const {
        FMOD::Sound* current = nullptr;
        return m_channel && m_channel->getCurrentSound(&current) == FMOD_OK && current == m_sound;
    }
    bool start(FMOD::System* system) {
        if (!m_sound || !system || system->playSound(m_sound,nullptr,true,&m_channel) != FMOD_OK) return false;
        m_level = m_fromLevel = m_goalLevel = m_ramp = m_elapsed = 0.f;
        m_channel->setVolume(0.f);
        return true;
    }
public:
    enum class Opening { Pending, Ready, Error };
    bool hasAudio() const { return m_sound!=nullptr; }
    Player() { MusicBus::get().add(this); }
    Player(Player const&) = delete;
    Player& operator=(Player const&) = delete;
    ~Player() { MusicBus::get().remove(this); clear(); }
    void clear() {
        if (validChannel()) m_channel->stop();
        if (m_sound) {
            if (m_network) MusicBus::get().retire(m_sound);
            else m_sound->release();
        }
        m_sound = nullptr;
        m_channel = nullptr;
        ByteVector().swap(m_bytes);
        m_network = false;
        m_level = m_fromLevel = m_goalLevel = m_ramp = m_elapsed = 0.f;
    }
    bool active() const {
        bool playing = false;
        return validChannel() && m_channel->isPlaying(&playing) == FMOD_OK && playing;
    }
    unsigned position() const {
        unsigned result = 0;
        if (validChannel()) m_channel->getPosition(&result, FMOD_TIMEUNIT_MS);
        return result;
    }
    unsigned duration() const {
        unsigned result = 0;
        if (m_sound) m_sound->getLength(&result, FMOD_TIMEUNIT_MS);
        return result == UINT32_MAX ? 0 : result;
    }
    bool network(std::string const& url) {
        clear();
        auto& bus = MusicBus::get();
        auto system = bus.system();
        if (!system || !bus.canOpen()) return false;
        m_network = true;
        if (system->createStream(url.c_str(), FMOD_NONBLOCKING | FMOD_LOOP_OFF, nullptr, &m_sound) == FMOD_OK) return true;
        clear();
        return false;
    }
    Opening pollOpen() {
        if (!m_sound || !m_network) return Opening::Error;
        FMOD_OPENSTATE state = FMOD_OPENSTATE_ERROR;
        auto result = m_sound->getOpenState(&state,nullptr,nullptr,nullptr);
        if (state == FMOD_OPENSTATE_ERROR || (result != FMOD_OK && result != FMOD_ERR_NOTREADY)) return Opening::Error;
        if (state != FMOD_OPENSTATE_READY) return Opening::Pending;
        return start(MusicBus::get().system()) ? Opening::Ready : Opening::Error;
    }
    bool starving() const {
        if (!m_sound || !m_network) return false;
        bool starved = false;
        m_sound->getOpenState(nullptr,nullptr,&starved,nullptr);
        return starved;
    }
    bool bytes(ByteVector bytes, bool mp3 = true) {
        clear();
        auto system = MusicBus::get().system();
        if (!system || bytes.empty() || bytes.size() > audioCap) return false;
        m_bytes = std::move(bytes);
        FMOD_CREATESOUNDEXINFO info {};
        info.cbsize = sizeof(info);
        info.length = static_cast<unsigned>(m_bytes.size());
        if (mp3) info.suggestedsoundtype = FMOD_SOUND_TYPE_MPEG;
        if (system->createStream(reinterpret_cast<char const*>(m_bytes.data()), FMOD_OPENMEMORY | FMOD_LOOP_OFF, &info, &m_sound) != FMOD_OK) {
            clear();
            return false;
        }
        if (start(system)) return true;
        clear();
        return false;
    }
    void set(float volume, bool pause) {
        if (!validChannel()) return;
        const float target = pause ? 0.f : std::clamp(volume,0.f,1.f);
        if (std::abs(target-m_goalLevel) < .0001f) return;
        m_fromLevel = m_level;
        m_goalLevel = target;
        m_elapsed = 0.f;
        m_ramp = Mod::get()->getSettingValue<bool>("smooth-scenes") ? (target == 0.f ? .11f : .23f) : 0.f;
        if (target > 0.f) m_channel->setPaused(false);
        else if (m_level == 0.f) m_channel->setPaused(true);
        if (!m_ramp) rampStep(0);
    }
    void rampStep(float dt) {
        if (m_level == m_goalLevel || !validChannel()) return;
        m_elapsed += std::max(0.f,dt);
        const float t = m_ramp ? std::min(1.f,m_elapsed/m_ramp) : 1.f;
        m_level = t >= 1.f ? m_goalLevel : std::lerp(m_fromLevel,m_goalLevel,t*t*(3.f-2.f*t));
        m_channel->setVolume(m_level);
        if (t >= 1.f && m_goalLevel == 0.f) m_channel->setPaused(true);
    }
    void synchronize(unsigned target, bool force) {
        if (!validChannel()) return;
        unsigned pos = 0, length = 0;
        if (m_channel->getPosition(&pos, FMOD_TIMEUNIT_MS) != FMOD_OK) return;
        if (m_sound->getLength(&length, FMOD_TIMEUNIT_MS) == FMOD_OK && length)
            target = std::min(target, length - 1);
        auto delta = pos > target ? pos - target : target - pos;
        if (force || delta > 1800) m_channel->setPosition(target, FMOD_TIMEUNIT_MS);
    }
    bool replay() {
        return !m_network && start(MusicBus::get().system());
    }
};

void MusicBus::update(float dt) {
    if (m_retired.empty() && std::ranges::none_of(m_players,[](auto player){return player->hasAudio();})) return;
    for (auto player : m_players) player->rampStep(dt);
    if (m_system) m_system->update();
    std::erase_if(m_retired, [](auto sound) {
        FMOD_OPENSTATE state = FMOD_OPENSTATE_ERROR;
        bool diskBusy = false;
        auto result = sound->getOpenState(&state,nullptr,nullptr,&diskBusy);
        if (result == FMOD_ERR_INVALID_HANDLE) return true;
        if (diskBusy || (state != FMOD_OPENSTATE_READY && state != FMOD_OPENSTATE_ERROR && state != FMOD_OPENSTATE_PLAYING)) return false;
        sound->release();
        return true;
    });
}

class LocalMusic : public CCNode {
    std::vector<Clip> m_bag;
    std::set<int> m_bad;
    std::mt19937 m_rng { std::random_device{}() };
    Clip m_now;
    Player m_player;
    bool m_menu = false, m_userPaused = false, m_manual = false, m_attemptedCycle = false, m_atEnd = false, m_recover = false;
    enum class Loading { None, Opening, Reading };
    Loading m_loading = Loading::None;
    Clock::time_point m_openUntil {};
    unsigned m_savedPosition = 0, m_generation = 0, m_listRevision = 0, m_catalogRevision = 0;
    std::string m_listId, m_error;
    auto& shelf() const { return mr::lists::Shelf::get(true); }
    bool wanted() const { return shelf().active() || m_manual || Mod::get()->getSettingValue<bool>("shuffle-menu"); }
    void refill(int after = 0) {
        m_bag.clear();
        auto& catalog = LocalCatalog::get();
        auto list = shelf().active();
        if (!list) {
            for (auto const& clip : catalog.items()) if (!m_bad.contains(clip.songId)) m_bag.push_back(clip);
        } else {
            for (auto const& item : list->tracks) {
                auto id = item.get<int>("songId").unwrapOrDefault();
                if (auto clip = catalog.find(id); clip && !m_bad.contains(id)) m_bag.push_back(*clip);
            }
        }
        if (!list || list->shuffle) {
            if (after) std::erase_if(m_bag,[&](auto const& song){ return song.songId==after; });
            std::shuffle(m_bag.begin(),m_bag.end(),m_rng);
            if (m_bag.size()>1 && m_bag.back().songId==m_now.songId) std::swap(m_bag.back(),m_bag.front());
        } else {
            if (after) {
                auto previous = std::ranges::find(m_bag,after,&Clip::songId);
                if (previous != m_bag.end()) m_bag.erase(m_bag.begin(),std::next(previous));
            }
            std::reverse(m_bag.begin(),m_bag.end());
        }
        m_attemptedCycle = !catalog.pending();
    }
    void syncList() {
        auto list = shelf().active();
        auto id = list ? list->id : std::string();
        auto revision = list ? list->revision : 0;
        if (id == m_listId && revision == m_listRevision) return;
        const bool same = m_listId == id;
        m_listId = std::move(id);
        m_listRevision = revision;
        m_atEnd = false;
        m_attemptedCycle = false;
        if (same && list && mr::lists::Shelf::contains(*list,mr::lists::key(m_now.songId))) refill(m_now.songId);
        else {
            ++m_generation;
            m_player.clear(); m_loading = Loading::None;
            m_now = {}; m_recover = false; m_bag.clear();
        }
    }
    void ready() {
        m_loading = Loading::None;
        m_recover = false;
        if (m_savedPosition) m_player.synchronize(m_savedPosition,true);
        silenceVanillaMenu();
        apply();
    }
    void readFallback() {
        m_player.clear();
        m_loading = Loading::Reading;
        auto generation = m_generation;
        mr::local::Worker::get().queue(mr::local::Worker::Audio,[this,generation,path=m_now.path] {
            mr::local::Bytes bytes;
            try { bytes = mr::local::readFile(mr::local::utf8Path(path),audioCap); } catch (...) {}
            if (mr::local::Worker::get().stopping()) return;
            Loader::get()->queueInMainThread([this,generation,bytes=std::move(bytes)]() mutable {
                if (generation != m_generation) return;
                if (m_player.bytes(std::move(bytes),false)) { ready(); return; }
                m_bad.insert(m_now.songId);
                m_loading = Loading::None;
                m_recover = false;
                m_error = "No se pudo abrir esa pista local.";
            });
        });
    }
    bool play(Clip clip, unsigned position = 0) {
        if (clip.path.empty() || m_bad.contains(clip.songId)) return false;
        ++m_generation;
        m_now = std::move(clip);
        m_savedPosition = position;
        m_recover = false;
        m_error.clear();
        if (m_player.network(m_now.path)) {
            m_loading = Loading::Opening;
            m_openUntil = Clock::now()+std::chrono::seconds(4);
        } else readFallback();
        return true;
    }
public:
    static LocalMusic& get() {
        static auto* music = [] {
            auto node = new LocalMusic();
            node->init();
            // This node has no parent. Resume only its scheduled target.
            CCDirector::sharedDirector()->getScheduler()->resumeTarget(node);
            return node;
        }();
        return *music;
    }
    bool next() {
        syncList();
        auto& catalog = LocalCatalog::get();
        if (!catalog.revision()) { catalog.refresh(); return catalog.pending(); }
        auto list = shelf().active();
        if (m_bag.empty()) {
            if (list && !list->loop && m_attemptedCycle) { m_atEnd = true; return false; }
            refill();
        }
        while (!m_bag.empty()) {
            auto clip = std::move(m_bag.back());
            m_bag.pop_back();
            if (play(std::move(clip))) { m_userPaused = false; m_atEnd = false; return true; }
        }
        if (list && !catalog.pending()) m_atEnd = true;
        return false;
    }
    bool playSelected(Clip clip) {
        syncList();
        if (auto list=shelf().active(); list && !mr::lists::Shelf::contains(*list,mr::lists::key(clip.songId))) return false;
        m_bad.erase(clip.songId);
        if (!play(std::move(clip))) return false;
        if (shelf().active()) refill(m_now.songId);
        m_userPaused = m_atEnd = false;
        m_manual = true;
        m_menu = true;
        return true;
    }
    bool selectPlaylist(std::string const& id,int first=0) {
        auto list = shelf().find(id);
        if (!list || list->tracks.empty() || !shelf().activate(id)) return false;
        syncList();
        m_bag.clear(); m_attemptedCycle = m_atEnd = m_userPaused = false;
        m_menu = true;
        if (first) if (auto clip=LocalCatalog::get().find(first)) return playSelected(*clip);
        return next();
    }
    void clearPlaylist() {
        shelf().activate({});
        syncList();
        m_atEnd = m_manual = m_userPaused = false;
        m_menu = true;
    }
    bool menuRequest() {
        if (sceneAudio != SceneAudio::Menu) return false;
        m_menu = true;
        if (anyExternalAudio()) return true;
        if (!wanted()) { m_player.clear(); return false; }
        syncList();
        LocalCatalog::get().refresh();
        if (!m_player.active() && m_loading == Loading::None && !m_userPaused && !m_atEnd && !resumeSaved() && !next() && !shelf().active()) { m_menu = false; return false; }
        if (m_player.active()) silenceVanillaMenu();
        apply();
        return true;
    }
    bool resumeSaved() {
        if (!m_recover) return false;
        m_recover = false;
        return play(m_now,m_savedPosition);
    }
    void remember() {
        if (m_player.active()) {
            m_savedPosition = m_player.position();
            m_recover = true;
        }
    }
    void apply() {
        auto volume = sceneVolume();
        m_player.set(volume, m_userPaused || anyExternalAudio());
    }
    bool togglePause() {
        if (!m_player.active() && m_loading == Loading::None) { m_atEnd = m_attemptedCycle = false; next(); return false; }
        m_userPaused = !m_userPaused;
        apply();
        return m_userPaused;
    }
    void tick(float) {
        if (m_loading == Loading::Opening) {
            auto state = m_player.pollOpen();
            if (state == Player::Opening::Ready) ready();
            else if (state == Player::Opening::Error || Clock::now() >= m_openUntil) readFallback();
        }
        if (!anyExternalAudio() && wanted() && sceneVolume()>0.f) {
            syncList();
            if (m_loading != Loading::None || m_userPaused || m_atEnd) { apply(); return; }
            auto& catalog = LocalCatalog::get();
            if (catalog.revision() != m_catalogRevision) { m_catalogRevision = catalog.revision(); m_bad.clear(); }
            if (!m_player.active() && (m_recover || m_menu)) {
                if (!resumeSaved() && !next() && sceneAudio == SceneAudio::Menu && !shelf().active()) { m_menu = false; GameManager::get()->playMenuMusic(); }
            } else if (m_player.active()) {
                silenceVanillaMenu();
                m_recover = false;
            }
        }
        apply();
    }
    std::string name() const { return m_now.title.empty() ? "Sin pista local" : m_now.title; }
    std::string artist() const { return m_now.artist; }
    Clip const& track() const { return m_now; }
    std::string status() const {
        if (m_loading != Loading::None) return "Abriendo pista local...";
        if (m_atEnd && shelf().active()) return "Fin de la lista o sin archivos disponibles.";
        if (LocalCatalog::get().pending()) return "Leyendo la biblioteca local...";
        return m_error;
    }
    unsigned position() const { return m_player.position(); }
    unsigned duration() const { return m_loading == Loading::None ? m_player.duration() : 0; }
    bool playing() const { return m_player.active() && !m_userPaused; }
    void seek(unsigned target) { m_player.synchronize(target, true); }
    void suspendForExternal() { remember(); closeAudio(); }
    void closeAudio() { ++m_generation; m_loading=Loading::None; m_player.clear(); }
};

using WebCallback = Function<void(web::WebResponse)>;
void prepareRequest(web::WebRequest& request, bool authenticated, int seconds = 50) {
    request.followRedirects(false);
    mr::compat::webTimeout(request, seconds);
    if (authenticated && !token.empty()) request.header("Authorization", "Bearer " + token);
}
void getWithParams(std::string path, bool authenticated, int seconds,
    std::initializer_list<std::pair<std::string, std::string>> params, WebCallback callback) {
    web::WebRequest request;
    prepareRequest(request, authenticated, seconds);
    for (auto const& [key, value] : params) request.param(key, value);
    async::spawn(request.get(std::string(api) + path), std::move(callback));
}
void get(std::string path, bool authenticated, WebCallback callback) {
    web::WebRequest request;
    prepareRequest(request, authenticated);
    async::spawn(request.get(std::string(api) + path), std::move(callback));
}
void post(std::string path, matjson::Value body, bool authenticated, WebCallback callback, int seconds = 50) {
    web::WebRequest request;
    prepareRequest(request, authenticated, seconds);
    request.bodyJSON(body);
    async::spawn(request.post(std::string(api) + path), std::move(callback));
}
std::string responseError(web::WebResponse const& response, matjson::Value const& body) {
    auto message = stringAt(body, "message");
    if (!message.empty()) return message;
    switch (response.code()) {
        case 401: return "Vincula EdgaBot para poder escuchar.";
        case 403: return "No tienes permiso para hacer eso en esta sala.";
        case 429: return "Demasiadas solicitudes. Intenta nuevamente en unos segundos.";
        case 500: case 502: case 503: case 504:
            return "El audio no esta disponible ahora. Pulsa Reintentar o cambia de pista.";
        default: return "No se pudo conectar con EdgaBot. Comprueba tu conexion.";
    }
}
int retrySeconds(web::WebResponse const& response, matjson::Value const& body) {
    auto seconds = body.get<int>("retryAfter").unwrapOrDefault();
    if (auto header = response.header("Retry-After")) {
        int value = 0;
        const std::string_view text = *header;
        const auto [end, err] = std::from_chars(text.data(), text.data()+text.size(), value);
        if (err == std::errc() && end == text.data()+text.size()) seconds = value;
    }
    return std::clamp(seconds, 0, 120);
}
bool transientAudioResponse(int code) {
    return code <= 0 || code == 408 || code == 410 || code == 429 ||
        code == 500 || code == 502 || code == 503 || code == 504;
}
void checkExpired(web::WebResponse const& response, std::string const& used) {
    if (response.code() == 401 && !used.empty() && used == token) unlinkExpired();
}
std::string identityStatus;
bool checkingIdentity = false;
void loadProfile() {
    if (token.empty() || checkingIdentity) return;
    checkingIdentity = true;
    getWithParams("/profile", true, 12, {}, [used = token](web::WebResponse response) {
        checkingIdentity = false;
        if (used != token) return;
        if (response.ok()) {
            discordProfile = valueAt(response.json().unwrapOrDefault(), "profile");
            identityStatus.clear();
        } else {
            checkExpired(response,used);
            identityStatus = token.empty() ? "La vinculacion expiro. Conecta Discord de nuevo." : "No se pudo comprobar la cuenta; sigue guardada.";
        }
    });
}

CCTexture2D* playerArtwork(std::string const& url) {
    struct Cache {
        std::string url;
        Ref<CCTexture2D> texture;
        unsigned generation = 0;
        bool pending = false;
        Clock::time_point after {};
    };
    static auto& cache = *new Cache();
    const auto valid = !token.empty() && url.size() <= 1500 && url.starts_with("https://");
    const auto next = valid ? url : std::string();
    if (cache.url != next) {
        cache.url = next; cache.texture = nullptr; cache.pending = false; cache.after = {};
        ++cache.generation;
    }
    if (!cache.url.empty() && !cache.texture && !cache.pending && cache.after <= Clock::now()) {
        cache.pending = true;
        getWithParams("/cover",true,8,{{"url",cache.url}},[generation=cache.generation,used=token](web::WebResponse reply) {
            if (generation != cache.generation) return;
            cache.pending = false;
            cache.after = Clock::now()+std::chrono::seconds(30);
            if (used != token || !reply.ok()) return;
            auto bytes = std::move(reply).data();
            if (auto texture = mr::skin::decodeImage(bytes)) {
                cache.texture = texture;
                texture->release();
            }
        });
    }
    return cache.texture.data();
}

struct TrackArt {
    CCTexture2D* cover = nullptr;
    CCTexture2D* banner = nullptr;
};
TrackArt localArtwork(std::string const& path) {
    struct Cache {
        std::string path;
        Ref<CCTexture2D> cover, banner;
        unsigned revision = 0;
    };
    static auto& cache = *new Cache();
    if (path != cache.path) {
        cache.path=path; cache.cover=nullptr; cache.banner=nullptr;
        const auto revision=++cache.revision;
        if (!path.empty()) {
            mr::local::Worker::get().queue(mr::local::Worker::Artwork,[path,revision] {
                auto art=mr::local::readArt(path);
                if (mr::local::Worker::get().stopping()) return;
                Loader::get()->queueInMainThread([revision,art=std::move(art)]() mutable {
                    if (revision!=cache.revision) return;
                    if (auto texture=mr::skin::decodeImage(art.cover)) { cache.cover=texture; texture->release(); }
                    if (auto texture=mr::skin::decodeImage(art.banner)) { cache.banner=texture; texture->release(); }
                });
            });
        }
    }
    return {cache.cover ? cache.cover.data() : cache.banner.data(),cache.banner ? cache.banner.data() : cache.cover.data()};
}

bool warmupWindow(unsigned position, unsigned length) {
    return length <= 330'000 || position + 180'000 >= length;
}

std::shared_ptr<mr::CompleteAudio::File> receiveComplete(std::string key,matjson::Value const& data,bool ahead) {
    const auto count=data.get<int64_t>("bytes").unwrapOrDefault();
    if (!data.get<bool>("complete").unwrapOrDefault() || count<512 || count>audioCap) return {};
    return mr::CompleteAudio::get().begin(std::move(key),stringAt(data,"ticket"),static_cast<size_t>(count),ahead,
        mr::compat::nativePath(Mod::get()->getSaveDir()/"audio-tmp"));
}

class UpcomingAudio {
    std::string m_key;
    unsigned m_generation = 0, m_attempts = 0;
    bool m_pending = false, m_supported = true;
    Clock::time_point m_notBefore {}, m_started {}, m_hintUntil {};
public:
    void reset() {
        ++m_generation;
        m_key.clear();
        m_attempts = 0;
        m_hintUntil = {};
    }
    bool warming() const {
        const auto now = Clock::now();
        return !m_key.empty() && (now < m_hintUntil || (m_pending && now-m_started > std::chrono::milliseconds(450)));
    }
    void consider(std::string endpoint, std::string key, bool eligible) {
        if (key != m_key) { reset(); m_key = std::move(key); }
        auto now = Clock::now();
        if (!eligible || !m_supported || m_key.empty() || token.empty() ||
            m_pending || m_attempts >= 11 || now < m_notBefore || mr::CompleteAudio::get().find(m_key)) return;
        m_pending = true;
        m_started = now;
        ++m_attempts;
        m_notBefore = now + std::chrono::seconds(8);
        auto body = matjson::Value::object();
        body["track"] = m_key;
        body["delivery"] = "complete";
        post(std::move(endpoint),std::move(body),true,[this,generation=m_generation,used=token](web::WebResponse response) {
            m_pending = false;
            auto data = response.json().unwrapOrDefault();
            if (response.code() == 404 && stringAt(data,"code").empty()) m_supported = false;
            if (generation != m_generation || used != token) return;
            if (response.code()==200) {
                if (receiveComplete(m_key,data,true)) m_hintUntil = Clock::now()+std::chrono::seconds(2);
            } else if (response.code()==204 || (response.code()!=202 && !transientAudioResponse(response.code()))) m_attempts=11;
            m_notBefore = std::max(m_notBefore,Clock::now()+std::chrono::seconds(retrySeconds(response,data)));
        },12);
    }
};

// An EdgaBot stream has the same lifetime as the listening session, not the popup
// or game scene. The stream starts at a server-aligned MP3 frame.
class StreamPlayback {
    enum class Stage { Idle, Selected, Preparing, Delay, Downloading, Opening, Buffered, Ready, Done, Failed };
    Player m_output;
    std::shared_ptr<mr::AudioRelay> m_relay;
    std::shared_ptr<mr::CompleteAudio::File> m_file;
    Stage m_stage = Stage::Idle;
    std::string m_endpoint, m_key, m_ticket, m_notice;
    uint64_t m_generation = 0;
    unsigned m_base = 0, m_from = 0, m_duration = 0, m_lastPosition = 0;
    int m_prepares = 0, m_recoveries = 0;
    bool m_buffered = false, m_roomRefresh = false;
    Clock::time_point m_after {}, m_starvingSince {}, m_playSince {}, m_noticeAt {};

    void stopNetwork() {
        if (m_relay) m_relay->stop();
        m_relay.reset();
        m_output.clear();
        m_file.reset();
    }
    void waitForFile(std::shared_ptr<mr::CompleteAudio::File> file, unsigned position) {
        m_file=std::move(file);
        m_base=0; m_from=m_lastPosition=position;
        m_after=Clock::now()+std::chrono::seconds(75);
        m_stage=Stage::Downloading;
        m_notice="Descargando el audio completo...";
    }
    void fileFailed(bool shared) {
        if (m_file) { m_file->cancelled=true; m_file->status=mr::CompleteAudio::Status::Failed; }
        reconnect("No se pudo descargar el audio completo. Puedes reintentar.",4,shared);
    }
    void fail(std::string why, int wait = 0) {
        m_stage = Stage::Failed;
        m_notice = std::move(why);
        m_after = Clock::now() + std::chrono::seconds(wait);
        stopNetwork();
    }
    void finish(bool shared) {
        stopNetwork();
        m_stage = Stage::Done;
        m_roomRefresh = shared;
        m_notice.clear();
    }
    void reconnect(std::string why, int wait, bool shared) {
        m_roomRefresh = shared;
        if (m_recoveries >= 3) { fail(std::move(why),wait); return; }
        stopNetwork();
        const auto delay = std::max(wait,2 << m_recoveries);
        ++m_recoveries;
        m_prepares = 0;
        m_from = m_lastPosition;
        m_starvingSince = {};
        m_buffered = false;
        m_stage = Stage::Delay;
        m_after = Clock::now() + std::chrono::seconds(delay);
        m_notice = "Reconectando el audio...";
    }
    void responseFailure(web::WebResponse const& response, matjson::Value const& data, bool shared) {
        auto message = responseError(response,data);
        auto wait = retrySeconds(response,data);
        if (transientAudioResponse(response.code())) {
            if (response.code() == 429) wait = std::max(wait,5);
            reconnect(std::move(message),wait,shared);
        } else fail(std::move(message),wait);
    }
    void fallback(bool shared) {
        if (m_ticket.empty()) { reconnect("No se pudo abrir el audio. Puedes reintentar.",4,shared); return; }
        stopNetwork();
        m_stage = Stage::Buffered;
        m_notice = "Abriendo el audio en modo compatible...";
        getWithParams("/audio/stream/" + m_ticket, false, 50, {}, [this, generation=m_generation,shared](web::WebResponse response) {
            if (generation != m_generation) return;
            if (!response.ok()) {
                auto body = response.json().unwrapOrDefault();
                responseFailure(response,body,shared);
                return;
            }
            if (!m_output.bytes(std::move(response).data())) {
                reconnect("El juego no pudo leer el audio. Prueba otra pista o reintenta.",4,shared);
                return;
            }
            m_stage = Stage::Ready;
            m_buffered = true;
            m_playSince = Clock::now();
            m_notice.clear();
        });
    }
    void prepare(unsigned position, bool shared) {
        if (token.empty()) { fail("Vincula tu cuenta de EdgaBot para escuchar."); return; }
        if (auto hit=mr::CompleteAudio::get().find(m_key)) { waitForFile(std::move(hit),position); return; }
        m_stage = Stage::Preparing;
        m_notice = m_recoveries ? "Reconectando el audio..." : "Preparando el audio...";
        ++m_prepares;
        auto body = matjson::Value::object();
        body["track"] = m_key;
        body["position"] = static_cast<int64_t>(position);
        body["delivery"] = "complete";
        post(m_endpoint,std::move(body),true,[this,generation=m_generation,used=token,shared,position](web::WebResponse response) {
            if (generation != m_generation) return;
            auto data = response.json().unwrapOrDefault();
            if (response.code() == 202) {
                if (m_prepares >= 12) {
                    fail("La pista todavia no esta lista. Puedes reintentar o elegir otra.",4);
                    return;
                }
                m_stage = Stage::Delay;
                m_after = Clock::now() + std::chrono::seconds(std::max(2,retrySeconds(response,data)));
                m_notice = "Preparando la pista completa...";
                return;
            }
            if (!response.ok()) {
                checkExpired(response,used);
                if (response.code() == 409 && stringAt(data,"code") == "GEODE_TRACK_CHANGED") {
                    m_roomRefresh = shared;
                    m_stage = Stage::Delay;
                    m_after = Clock::now() + std::chrono::seconds(2);
                    m_notice = "La pista de la sala cambio. Actualizando...";
                    if (m_prepares >= 3) fail("La sala cambio de pista. Pulsa Reintentar.");
                } else if (response.code() == 422 && stringAt(data,"code") == "GEODE_AUDIO_ENDED") {
                    m_lastPosition = position;
                    finish(shared);
                } else if (response.code() == 404 && stringAt(data,"code").empty()) {
                    fail("El servidor debe actualizar el puente de Music Rooms.");
                } else responseFailure(response,data,shared);
                return;
            }
            m_ticket = stringAt(data,"ticket");
            if (!mr::device::valid(m_ticket)) {
                fail("EdgaBot no entrego un enlace valido. Puedes reintentar.",4);
                return;
            }
            if (data.get<bool>("complete").unwrapOrDefault()) {
                if (auto file=receiveComplete(m_key,data,false)) waitForFile(std::move(file),position);
                else reconnect("No se pudo iniciar la descarga. Puedes reintentar.",4,shared);
                return;
            }
            m_base = static_cast<unsigned>(std::clamp<int64_t>(data.get<int64_t>("startMs").unwrapOrDefault(),0,86'400'000));
            m_lastPosition = m_base;
            m_stage = Stage::Opening;
            m_after = Clock::now() + std::chrono::seconds(11);
            m_notice = m_recoveries ? "Reconectando el audio..." : "Conectando al audio...";
            m_relay = mr::AudioRelay::start(m_ticket);
            if (!m_relay || !m_output.network(m_relay->url())) fallback(shared);
        },13);
    }
public:
    void reset() {
        ++m_generation;
        stopNetwork();
        m_stage = Stage::Idle;
        m_after = m_starvingSince = m_playSince = m_noticeAt = {};
        m_notice.clear(); m_ticket.clear(); m_key.clear(); m_endpoint.clear();
        m_prepares = m_recoveries = 0; m_base = m_from = m_duration = m_lastPosition = 0;
        m_buffered = m_roomRefresh = false;
    }
    void select(std::string endpoint, std::string key, unsigned position, unsigned duration) {
        reset();
        m_endpoint = std::move(endpoint);
        m_key = std::move(key);
        m_from = m_lastPosition = position;
        m_duration = duration;
        m_stage = Stage::Selected;
        m_noticeAt = Clock::now()+std::chrono::milliseconds(750);
    }
    void seek(unsigned position) {
        if (m_key.empty()) return;
        if (m_stage==Stage::Ready && m_file) {
            m_output.synchronize(position,true);
            m_lastPosition=position;
            return;
        }
        select(m_endpoint,m_key,position,m_duration);
    }
    void retry(unsigned position) {
        if (m_key.empty()) return;
        if ((m_stage == Stage::Failed || m_stage == Stage::Delay) && m_after > Clock::now()) return;
        if (m_stage == Stage::Preparing || m_stage == Stage::Downloading || m_stage == Stage::Opening || m_stage == Stage::Buffered) return;
        seek(position);
    }
    bool ready() const { return m_stage == Stage::Ready; }
    bool ended() const { return m_stage == Stage::Done; }
    bool failed() const { return m_stage == Stage::Failed; }
    bool quietLoading() const {
        return !m_recoveries && Clock::now() < m_noticeAt &&
            (m_stage == Stage::Selected || m_stage == Stage::Preparing || m_stage == Stage::Downloading || m_stage == Stage::Opening);
    }
    bool matches(std::string const& key) const { return !key.empty() && key == m_key; }
    bool takeRoomRefresh() { return std::exchange(m_roomRefresh,false); }
    unsigned position() const {
        if (m_stage == Stage::Ready && m_output.active()) return m_base+m_output.position();
        return m_lastPosition;
    }
    std::string notice() const {
        if (quietLoading()) return {};
        if (m_stage == Stage::Failed && m_after > Clock::now()) {
            auto seconds = std::chrono::ceil<std::chrono::seconds>(m_after-Clock::now()).count();
            return fmt::format("{} ({} s)",m_notice,seconds);
        }
        if (m_stage==Stage::Downloading && m_file && m_file->received.load())
            return fmt::format("Descargando el audio completo... {}%",100*m_file->received.load()/m_file->size);
        return m_notice;
    }
    void apply(bool playing) { m_output.set(sceneVolume(),!playing); }
    void tick(bool playing, bool allowed, unsigned alignPosition, bool shared) {
        if ((m_stage == Stage::Selected || m_stage == Stage::Delay) && playing && allowed && m_after <= Clock::now()) {
            if (shared && m_duration && alignPosition+350 >= m_duration) {
                m_lastPosition = alignPosition;
                finish(true);
            } else prepare(shared ? alignPosition : m_from,shared);
        }
        if (m_stage==Stage::Downloading && m_file) {
            auto state=m_file->status.load();
            if (state==mr::CompleteAudio::Status::Ready) {
                if (!m_output.network(mr::local::utf8(m_file->path))) { fileFailed(shared); return; }
                m_stage=Stage::Opening;
                m_after=Clock::now()+std::chrono::seconds(5);
            } else if (state==mr::CompleteAudio::Status::Failed || m_after<=Clock::now()) { fileFailed(shared); return; }
        }
        if (m_stage == Stage::Opening) {
            switch (m_output.pollOpen()) {
                case Player::Opening::Ready:
                    if (m_file) {
                        auto target=shared ? alignPosition : m_from;
                        if (target) m_output.synchronize(target,true);
                        m_lastPosition=target;
                    }
                    m_stage = Stage::Ready; m_playSince = Clock::now(); m_notice.clear();
                    break;
                case Player::Opening::Pending:
                    if (m_after <= Clock::now()) { if (m_file) fileFailed(shared); else fallback(shared); }
                    break;
                default: if (m_file) fileFailed(shared); else fallback(shared); break;
            }
        }
        if (m_stage != Stage::Ready) return;
        if (m_buffered && playing && allowed) {
            m_buffered = false;
            if (shared && alignPosition > m_base+1200) {
                m_output.synchronize(alignPosition-m_base,true);
                m_lastPosition = alignPosition;
            }
        }
        apply(playing && allowed);
        if (!playing || !allowed) { m_starvingSince = {}; return; }
        if (m_output.active()) {
            m_lastPosition = std::max(m_lastPosition,m_base+m_output.position());
            if (m_lastPosition > m_base+20'000 && Clock::now()-m_playSince > std::chrono::seconds(20)) m_recoveries = 0;
            if (!m_file && m_output.starving()) {
                if (m_starvingSince == Clock::time_point{}) m_starvingSince = Clock::now();
                if (Clock::now()-m_starvingSince > std::chrono::seconds(10))
                    reconnect("El audio perdio la conexion. Puedes reintentar.",4,shared);
            } else m_starvingSince = {};
        } else {
            if (Clock::now()-m_playSince < std::chrono::seconds(2)) return;
            const auto tolerance = std::clamp(m_duration/12,750u,8000u);
            const bool roomAtEnd = shared && m_duration && alignPosition+1000 >= m_duration;
            const auto length=m_file && m_output.duration()?m_output.duration():m_duration;
            const bool early = length && m_lastPosition+tolerance < length;
            if (!roomAtEnd && (early || (m_relay && m_relay->interrupted())))
                reconnect("No se pudo recuperar el audio. Puedes reintentar.",4,shared);
            else finish(shared);
        }
    }
};

class RoomSession : public CCNode {
    StreamPlayback m_audio;
    UpcomingAudio m_upcoming;
    unsigned m_session = 0, m_control = 0;
    bool m_polling = false, m_busy = false, m_align = false, m_needsResync = false, m_audible = false;
    Clock::time_point m_sample = Clock::now(), m_pollAfter {}, m_pollStarted {}, m_pollBackoff {}, m_mutedAt {};
    std::string m_connectionNotice, m_actionNotice;
    Clock::time_point m_actionUntil {};
    std::string m_savedRoom, m_savedName;
    bool m_unavailable = false;

    void rememberRoom(std::string id, std::string name = {}) {
        if (id == m_savedRoom && name == m_savedName) return;
        m_savedRoom = std::move(id);
        m_savedName = std::move(name);
        auto data = matjson::Value::object();
        data["id"] = m_savedRoom;
        data["name"] = m_savedName;
        Mod::get()->setSavedValue(mr::save::lastRoom,data);
    }

    bool quickPoll() const {
        const auto length = duration();
        return playing() && length && position()+4500 >= length;
    }

    void decode(web::WebResponse const& response) {
        auto body = response.json().unwrapOrDefault();
        if (!response.ok()) {
            m_connectionNotice = responseError(response,body);
            if (response.code() == 404) {
                leave();
                m_connectionNotice = "La sala publica ya no esta disponible.";
                return;
            }
            const auto retry = retrySeconds(response,body);
            if (transientAudioResponse(response.code())) {
                m_pollBackoff = Clock::now() + std::chrono::seconds(std::max(4,retry));
                m_pollAfter = std::max(m_pollBackoff,m_pollAfter);
            }
            return;
        }
        auto oldKey = stringAt(track(),"key");
        auto prior = position();
        auto oldPlaying = playing();
        snapshot = valueAt(body,"room");
        m_sample = Clock::now();
        m_connectionNotice.clear();
        if (stringAt(snapshot,"id") == roomId)
            rememberRoom(roomId,mr::save::limit(stringAt(snapshot,"name"),340));
        const auto current = position();
        if (m_audio.matches(oldKey) && oldKey == stringAt(track(),"key") &&
            (oldPlaying != playing() || prior + 4000 < current || current + 2200 < prior)) m_align = true;
    }
public:
    std::string roomId;
    matjson::Value snapshot;
    static RoomSession& getInstance() {
        static auto* instance = [] {
            auto node = new RoomSession();
            node->init();
            CCDirector::sharedDirector()->getScheduler()->resumeTarget(node);
            return node;
        }();
        return *instance;
    }
    matjson::Value state() const { return valueAt(snapshot,"state"); }
    matjson::Value track() const { return valueAt(state(),"track"); }
    bool playing() const { return stringAt(state(),"status") == "playing"; }
    void restoreBookmark() {
        auto data = Mod::get()->getSavedValue<matjson::Value>(mr::save::lastRoom);
        auto id = stringAt(data,"id");
        if (!mr::save::roomId(id)) return;
        m_savedRoom = std::move(id);
        m_savedName = mr::save::limit(stringAt(data,"name"),340);
    }
    bool hasBookmark() const { return !m_savedRoom.empty(); }
    std::string const& bookmarkName() const { return m_savedName; }
    void joinBookmark() { if (hasBookmark() && !token.empty()) join(m_savedRoom); }
    bool audioError() const { return m_audio.failed() || (!m_connectionNotice.empty() && (!m_audio.ready() || m_needsResync)); }
    bool hasAudio() const { return m_audio.ready(); }
    std::string status() const {
        if (!m_actionNotice.empty() && m_actionUntil > Clock::now()) return m_actionNotice;
        if (m_unavailable) return "Esta pista no se puede reproducir en el mod.";
        auto audio = m_audio.notice();
        if (!audio.empty()) return audio;
        if (!m_connectionNotice.empty() && (!m_audio.ready() || m_needsResync)) return m_connectionNotice;
        if (roomId.empty()) return {};
        if (m_audio.ready()) return playing()
            ? (m_upcoming.warming() ? "Preparando la siguiente pista..." : "Audio sincronizado con la sala.")
            : "La sala esta en pausa.";
        if (m_audio.quietLoading()) return {};
        const auto duration = this->duration();
        if (m_audio.ended() || (duration && position()+1000 >= duration)) return "Esperando la siguiente pista...";
        return "Esperando el audio de la sala...";
    }
    unsigned position() const {
        auto base = std::clamp<int64_t>(state().get<int64_t>("positionMs").unwrapOrDefault(),0,86'400'000);
        auto age = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-m_sample).count();
        return static_cast<unsigned>(base+(playing()?std::clamp<int64_t>(age,0,18'000):0));
    }
    unsigned duration() const {
        return static_cast<unsigned>(std::clamp<int64_t>(track().get<int64_t>("durationMs").unwrapOrDefault(),0,86'400'000));
    }
    void leave(bool forgetBookmark = true) {
        ++m_session;
        m_polling = m_busy = m_align = m_unavailable = m_needsResync = m_audible = false;
        m_pollAfter = m_pollStarted = m_pollBackoff = m_mutedAt = {};
        roomId.clear(); m_connectionNotice.clear(); m_actionNotice.clear();
        snapshot = matjson::Value();
        m_audio.reset();
        m_upcoming.reset();
        if (forgetBookmark) rememberRoom({});
        roomSelected = false;
        LocalMusic::get().apply();
    }
    void join(std::string id) {
        if (!mr::save::roomId(id)) return;
        if (roomId == id) { retry(); return; }
        leave(id != m_savedRoom);
        roomId = std::move(id);
        roomSelected = true;
        m_audible = audible(sceneAudio);
        if (!m_audible) m_mutedAt = Clock::now();
        silenceVanillaMenu();
        LocalMusic::get().apply();
        m_connectionNotice = "Conectando con la sala...";
        poll();
    }
    void retry() {
        if (roomId.empty()) return;
        m_audio.retry(position());
        poll(true);
    }
    void poll(bool urgent = false) {
        const auto now = Clock::now();
        if (roomId.empty() || m_polling || m_busy || now < m_pollBackoff ||
            (urgent && now-m_pollStarted < std::chrono::milliseconds(1500))) return;
        m_polling = true;
        m_pollStarted = now;
        m_pollAfter = now+std::chrono::milliseconds(m_audible ? (quickPoll() ? 1500 : 4000) : 12'000);
        getWithParams("/rooms/"+roomId,false,11,{},[this,generation=m_session,sequence=m_control](web::WebResponse reply) {
            if (generation != m_session) return;
            m_polling = false;
            if (sequence != m_control) return;
            decode(reply);
            if (reply.ok() && m_needsResync) { m_needsResync = false; m_align = true; }
        });
    }
    void refreshOutput() {
        if (roomId.empty()) return;
        const auto now = Clock::now();
        if (const auto allowed = audible(sceneAudio); allowed != m_audible) {
            m_audible = allowed;
            if (!allowed) m_mutedAt = now;
            else {
                if (now-m_mutedAt > std::chrono::milliseconds(2200)) m_align = true;
                if (now-m_sample > std::chrono::seconds(5)) {
                    m_align = m_needsResync = true;
                    m_pollAfter = now;
                    poll(true);
                }
                m_mutedAt = {};
            }
        }
        m_audio.apply(playing() && m_audible && !m_needsResync);
    }
    void control(std::string action, std::string query = {}, unsigned value = 0) {
        if (roomId.empty() || token.empty() || m_busy) return;
        m_busy = true;
        m_actionNotice.clear();
        ++m_control;
        auto body = matjson::Value::object();
        body["action"] = action;
        body["query"] = std::move(query);
        body["value"] = value;
        post("/rooms/"+roomId+"/control",std::move(body),true,[this,generation=m_session,used=token,action=std::move(action)](web::WebResponse reply) {
            if (generation != m_session) return;
            m_busy = false;
            if (reply.ok()) {
                decode(reply);
                if (action == "seek" || action == "previous") m_align = true;
            } else {
                checkExpired(reply,used);
                m_actionNotice = responseError(reply,reply.json().unwrapOrDefault());
                m_actionUntil = Clock::now()+std::chrono::seconds(5);
            }
        },15);
    }
    void tick(float) {
        if (roomId.empty()) return;
        if (m_pollAfter <= Clock::now()) poll();
        else if (m_audible && quickPoll()) poll(true);
        auto now = track();
        auto key = stringAt(now,"key");
        m_unavailable = now.get<bool>("stream").unwrapOrDefault() || (!key.empty() && stringAt(now,"provider").empty());
        if (key.empty() || m_unavailable) { m_audio.reset(); m_upcoming.reset(); return; }
        auto target = position();
        auto length = duration();
        const auto endpoint = "/rooms/"+roomId+"/audio/";
        if (!m_audio.matches(key)) m_audio.select(endpoint+"prepare",key,target,length);
        if (m_align && m_audible && !m_needsResync) {
            m_align = false;
            const auto local = m_audio.position();
            if (m_audio.ready() && (target > local+2200 || local > target+2200)) m_audio.seek(target);
        }
        // Recover a room loop over the same track without requesting anything
        // while its previous ending is still the current authoritative state.
        if (m_audio.ended() && m_audio.position() > target+2200 && (!length || target+350 < length)) m_audio.seek(target);
        m_audio.tick(playing(),m_audible && !m_needsResync,target,true);
        if (m_audio.takeRoomRefresh()) poll(true);
        m_upcoming.consider(endpoint+"prefetch",stringAt(state(),"nextAudioKey"),
            playing() && m_audible && !m_needsResync && m_audio.ready() && warmupWindow(target,length));
    }
};

// Personal listening has no server room and no shared playback mutations.
class PersonalSession : public CCNode {
    StreamPlayback m_audio;
    UpcomingAudio m_upcoming;
    std::vector<matjson::Value> m_queue;
    size_t m_index = 0;
    bool m_paused = false, m_restoreOnMenu = false;
    unsigned m_savedPosition = 0;
    Clock::time_point m_checkpointAt {},m_failedSince {};
    unsigned m_skippedFailures=0;
    std::string m_listId;
    unsigned m_listRevision = 0;
    std::mt19937 m_shuffle {std::random_device{}()};
    auto& shelf() const { return mr::lists::Shelf::get(false); }

    size_t indexOf(std::string_view key) const {
        auto found = std::ranges::find_if(m_queue,[&](auto const& row) { return stringAt(row,"key") == key; });
        return static_cast<size_t>(found-m_queue.begin());
    }
    void listQueue(mr::lists::List const& list) {
        m_listId = list.id;
        m_listRevision = list.revision;
        loop = list.loop;
        m_queue = list.tracks;
        if (list.shuffle) std::shuffle(m_queue.begin(),m_queue.end(),m_shuffle);
    }
    void syncPlaylist() {
        auto list = shelf().active();
        if (!list) return;
        loop = list->loop;
        if (list->id == m_listId && list->revision == m_listRevision) return;
        auto prior = stringAt(track(),"key");
        listQueue(*list);
        auto same = indexOf(prior);
        m_index = same == m_queue.size() ? 0 : same;
        if (personalSelected && same == m_queue.size()) {
            if (m_queue.empty()) stop();
            else choose(0);
        }
    }

    void saveQueue() const {
        if (shelf().active()) return;
        auto queue = matjson::Value::array();
        for (auto const& item : m_queue) queue.push(item);
        Mod::get()->setSavedValue(mr::save::personalQueue,queue);
    }
    void choose(size_t index, unsigned position = 0, bool paused = false) {
        if (index >= m_queue.size() || token.empty()) return;
        m_restoreOnMenu = false;
        m_index = index;
        m_paused = paused;
        m_failedSince={};
        personalSelected = true;
        RoomSession::getInstance().leave();
        const auto size = duration();
        m_savedPosition = size > 300 ? std::min(position,size-300) : position;
        m_audio.select("/personal/audio/prepare",stringAt(track(),"key"),m_savedPosition,size);
        LocalMusic::get().apply();
        silenceVanillaMenu();
        checkpoint();
    }
public:
    bool loop = true;
    static PersonalSession& getInstance() {
        static auto* instance = [] {
            auto node = new PersonalSession();
            node->init();
            CCDirector::sharedDirector()->getScheduler()->resumeTarget(node);
            return node;
        }();
        return *instance;
    }
    matjson::Value track() const { return m_index < m_queue.size() ? m_queue[m_index] : matjson::Value(); }
    std::vector<matjson::Value> const& queue() const { return m_queue; }
    size_t index() const { return m_index; }
    void restore(bool roomWasActive) {
        auto mod = Mod::get();
        auto saved = mod->getSavedValue<matjson::Value>(mr::save::personalState);
        auto queue = mod->getSavedValue<matjson::Value>(mr::save::personalQueue).asArray().unwrapOrDefault();
        const auto wanted = saved.get<size_t>("index").unwrapOrDefault();
        bool matched = false;
        for (size_t i=0; i<queue.size() && i<mr::save::queueLimit; ++i) {
            auto item = mr::save::track(queue[i]);
            if (stringAt(item,"key").empty()) continue;
            if (i == wanted) { m_index = m_queue.size(); matched = true; }
            m_queue.push_back(std::move(item));
        }
        if (matched) m_savedPosition = static_cast<unsigned>(std::clamp<int64_t>(saved.get<int64_t>("position").unwrapOrDefault(),0,mr::save::maxPosition));
        loop = saved.get<bool>("loop").unwrapOr(true);
        if (auto list = shelf().active()) {
            listQueue(*list);
            auto index = indexOf(stringAt(saved,"trackKey"));
            matched = index < m_queue.size() && stringAt(saved,"listId") == list->id;
            m_index = matched ? index : 0;
            if (!matched) m_savedPosition = 0;
            else m_savedPosition = static_cast<unsigned>(std::clamp<int64_t>(saved.get<int64_t>("position").unwrapOrDefault(),0,mr::save::maxPosition));
        }
        m_paused = saved.get<bool>("paused").unwrapOrDefault();
        m_restoreOnMenu = (matched || (!m_listId.empty() && !m_queue.empty())) && !roomWasActive && !token.empty() && saved.get<bool>("active").unwrapOrDefault();
    }
    void resumeOnMenu() {
        if (std::exchange(m_restoreOnMenu,false)) choose(m_index,m_savedPosition,m_paused);
    }
    void checkpoint() {
        if (personalSelected) m_savedPosition = m_audio.position();
        auto data = matjson::Value::object();
        data["index"] = static_cast<int64_t>(m_index);
        data["listId"] = m_listId;
        data["trackKey"] = stringAt(track(),"key");
        data["position"] = static_cast<int64_t>(m_savedPosition);
        data["paused"] = m_paused;
        data["loop"] = loop;
        data["active"] = !token.empty() && (m_restoreOnMenu || (personalSelected && !m_audio.ended()));
        Mod::get()->setSavedValue(mr::save::personalState,data);
        m_checkpointAt = Clock::now()+std::chrono::seconds(15);
    }
    bool playing() const { return personalSelected && !m_paused && m_audio.ready(); }
    bool failed() const { return m_audio.failed(); }
    unsigned position() const { return m_audio.position(); }
    unsigned duration() const { return static_cast<unsigned>(std::clamp<int64_t>(track().get<int64_t>("durationMs").unwrapOrDefault(),0,86'400'000)); }
    std::string status() const {
        auto notice = m_audio.notice();
        if (!notice.empty()) return notice;
        if (m_audio.ended()) return "Fin de la cola.";
        if (m_paused) return "Reproduccion personal en pausa.";
        if (m_audio.quietLoading()) return {};
        return m_audio.ready() ? (m_upcoming.warming() ? "Preparando la siguiente pista..." : "Reproduccion personal.")
            : "Preparando el audio personal...";
    }
    void apply() { m_audio.apply(personalSelected && !m_paused && audible(sceneAudio)); }
    void stop() {
        if (personalSelected) m_savedPosition = m_audio.position();
        m_restoreOnMenu = false;
        m_audio.reset();
        m_upcoming.reset();
        m_skippedFailures=0;
        personalSelected = false;
        if (!m_queue.empty()) checkpoint();
        LocalMusic::get().apply();
    }
    void releaseAudio() { m_audio.reset(); m_upcoming.reset(); }
    bool enqueue(std::vector<matjson::Value> tracks, bool replace, bool playlist = false) {
        if (tracks.empty() || token.empty()) return false;
        for (auto& item : tracks) item = mr::save::track(item);
        std::erase_if(tracks,[](auto const& item) { return stringAt(item,"key").empty(); });
        if (tracks.empty()) return false;
        if (auto list=shelf().active()) {
            if (replace) {
                syncPlaylist();
                auto index = indexOf(stringAt(tracks.front(),"key"));
                if (index >= m_queue.size()) return false;
                choose(index);
                return true;
            }
            if (!shelf().add(list->id,tracks)) return false;
            syncPlaylist();
            if (!personalSelected && !m_queue.empty()) choose(0);
            return true;
        }
        if (tracks.size()+(replace ? 0 : m_queue.size()) > mr::save::queueLimit) return false;
        if (replace) { m_queue.clear(); m_index = 0; }
        if (playlist) loop = true;
        auto firstNew = m_queue.size();
        m_queue.insert(m_queue.end(),std::make_move_iterator(tracks.begin()),std::make_move_iterator(tracks.end()));
        if (replace || !personalSelected || m_audio.ended()) choose(firstNew);
        saveQueue();
        checkpoint();
        return true;
    }
    bool selectPlaylist(std::string const& id,std::string const& first) {
        auto list = shelf().find(id);
        if (!list || token.empty() || list->tracks.empty() || !shelf().activate(id)) return false;
        listQueue(*list);
        auto index = indexOf(first);
        if (list->shuffle && index<m_queue.size()) { std::swap(m_queue.front(),m_queue[index]); index=0; }
        choose(index == m_queue.size() ? 0 : index);
        return true;
    }
    void clearPlaylist() {
        stop();
        shelf().activate({});
        m_listId.clear(); m_listRevision = 0;
        m_queue = Mod::get()->getSavedValue<matjson::Value>(mr::save::personalQueue).asArray().unwrapOrDefault();
        if (m_queue.size() > mr::save::queueLimit) m_queue.resize(mr::save::queueLimit);
        m_index = m_savedPosition = 0; m_paused = false; loop = true;
        checkpoint();
    }
    void select(size_t index) { choose(index); }
    bool reorder(size_t from,size_t to) {
        syncPlaylist();
        if (auto list=shelf().active()) {
            if (list->shuffle || !shelf().move(list->id,from,to)) return false;
            syncPlaylist();
        } else {
            if (!mr::order::move(m_queue,from,to)) return false;
            m_index=mr::order::relocated(m_index,from,to);
            saveQueue();
        }
        m_upcoming.reset();
        checkpoint();
        return true;
    }
    void next() {
        if (m_queue.empty()) return;
        if (m_index+1 < m_queue.size()) choose(m_index+1);
        else if (loop) {
            if (auto list=shelf().active(); list && list->shuffle && m_queue.size()>1) {
                auto last = stringAt(track(),"key");
                std::shuffle(m_queue.begin(),m_queue.end(),m_shuffle);
                if (stringAt(m_queue.front(),"key") == last) std::swap(m_queue.front(),m_queue.back());
            }
            choose(0);
        }
    }
    void previous() {
        if (m_queue.empty()) return;
        if (position() > 3000) seek(0);
        else if (m_index > 0) choose(m_index-1);
        else if (loop) choose(m_queue.size()-1);
        else if (personalSelected) seek(0);
    }
    void setLoop(bool value) {
        if (auto list=shelf().active()) shelf().order(list->id,list->shuffle,value);
        loop = value; checkpoint();
    }
    void seek(unsigned value) {
        auto size = duration();
        m_audio.seek(size > 300 ? std::min(value,size-300) : value);
        checkpoint();
    }
    void toggle() {
        if (!personalSelected) { choose(m_index,m_savedPosition); return; }
        if (m_audio.ended()) { choose(m_index); return; }
        if (m_audio.failed()) { m_audio.retry(position()); return; }
        m_paused = !m_paused;
        apply();
        checkpoint();
    }
    void tick(float) {
        syncPlaylist();
        if (!personalSelected) return;
        if (token.empty()) {
            // Keep the queued tracks but never start another request against a revoked device.
            if (!m_audio.failed()) stop();
            return;
        }
        const auto allowed = audible(sceneAudio);
        m_audio.tick(!m_paused,allowed,0,false);
        if (m_audio.ended() && (m_index+1<m_queue.size() || loop)) { next(); return; }
        if (m_audio.ready()) { m_failedSince={}; m_skippedFailures=0; }
        else if (m_audio.failed() && !m_paused && allowed && m_queue.size()>1 && (m_index+1<m_queue.size() || loop)) {
            auto now=Clock::now();
            if (m_failedSince==Clock::time_point{}) m_failedSince=now;
            if (m_skippedFailures<std::min<size_t>(3,m_queue.size()-1) && now-m_failedSince>std::chrono::seconds(6)) {
                ++m_skippedFailures;
                next();
                return;
            }
        }
        if (m_checkpointAt <= Clock::now()) checkpoint();
        const auto following = m_index+1 < m_queue.size() ? m_index+1 : loop ? 0 : m_queue.size();
        auto nextKey = following < m_queue.size() ? stringAt(m_queue[following],"key") : std::string();
        if (nextKey == stringAt(track(),"key")) nextKey.clear();
        m_upcoming.consider("/personal/audio/prefetch",std::move(nextKey),
            !m_paused && allowed && m_audio.ready() && warmupWindow(m_audio.position(),duration()));
    }
};

std::string supportedPastedLink(std::string text) {
    constexpr std::array<std::string_view,9> hosts{
        "https://youtube.com/", "https://www.youtube.com/", "https://m.youtube.com/",
        "https://music.youtube.com/", "https://youtu.be/", "https://open.spotify.com/",
        "https://soundcloud.com/", "https://www.soundcloud.com/", "https://on.soundcloud.com/",
    };
    auto first=text.find_first_not_of(" \r\n\t"), last=text.find_last_not_of(" \r\n\t");
    if (first==std::string::npos || last-first+1>500) return {};
    text=text.substr(first,last-first+1);
    if (std::ranges::none_of(hosts,[&](auto prefix) { return text.starts_with(prefix); }) ||
        text.find_first_of(" \r\n\t")!=std::string::npos) return {};
    return text;
}

class LinkImport final : public CCNode {
    enum class Phase { Idle, Opening, Waiting, Resolving };
    Phase m_phase=Phase::Idle;
    std::string m_code,m_token,m_list,m_room,m_message;
    bool m_playlist=false, m_pending=false;
    unsigned m_generation=0;
    Clock::time_point m_until {},m_pollAt {},m_noticeTo {};

    bool current(unsigned generation) const { return generation==m_generation && token==m_token; }
    void end(std::string status) {
        m_phase=Phase::Idle; m_pending=false; m_code.clear();
        m_message=std::move(status);
        m_noticeTo=Clock::now()+std::chrono::seconds(13);
    }
    void resolve(std::string url,std::string provider) {
        m_phase=Phase::Resolving;
        m_message=m_playlist?"Importando las pistas...":"Buscando el audio del enlace...";
        if (!m_room.empty()) {
            auto body=matjson::Value::object();
            body["action"]="add"; body["query"]=std::move(url);
            post("/rooms/"+m_room+"/control",std::move(body),true,[this,generation=m_generation](web::WebResponse reply) {
                if (!current(generation)) return;
                auto data=reply.json().unwrapOrDefault();
                end(reply.ok()?"Cancion encolada en la sala.":responseError(reply,data));
            },45);
            return;
        }
        getWithParams("/search",true,55,{{"q",std::move(url)},{"source",std::move(provider)},{"playlist",m_playlist?"1":"0"}},
            [this,generation=m_generation](web::WebResponse reply) {
                if (!current(generation)) return;
                auto data=reply.json().unwrapOrDefault();
                checkExpired(reply,m_token);
                if (!reply.ok()) { end(responseError(reply,data)); return; }
                auto tracks=valueAt(data,"tracks").asArray().unwrapOrDefault();
                if (tracks.empty()) { end("No se encontraron pistas compatibles en ese enlace."); return; }
                if (!m_playlist) tracks.resize(1);
                auto notice=[](size_t n) { return n==1?std::string("Cancion importada."):fmt::format("{} pistas importadas.",n); };
                if (!m_list.empty()) {
                    auto& shelf=mr::lists::Shelf::get(false);
                    if (!shelf.find(m_list)) { end("Esa playlist ya no existe. Elige otra."); return; }
                    auto added=shelf.add(m_list,tracks);
                    end(added?notice(added):"La lista esta llena o ya tiene esas pistas.");
                } else {
                    auto count=tracks.size();
                    auto omitted=data.get<int64_t>("omitted").unwrapOrDefault();
                    if (PersonalSession::getInstance().enqueue(std::move(tracks),false,m_playlist))
                        end(notice(count)+(omitted?fmt::format(" {} no compatibles.",omitted):""));
                    else end("No se pudo importar a la cola. Comprueba el limite de 500 pistas.");
                }
            });
    }
public:
    static LinkImport& get() {
        static auto* item=[] {
            auto node=new LinkImport();
            node->init();
            CCDirector::sharedDirector()->getScheduler()->resumeTarget(node);
            return node;
        }();
        return *item;
    }
    std::string notice() const { return m_phase!=Phase::Idle || Clock::now()<m_noticeTo ? m_message : std::string(); }
    void cancelForWindows() {
        if (m_phase==Phase::Idle) return;
        ++m_generation;
        end("Importacion cerrada al cambiar al modo Windows.");
    }
    void open(bool playlist,std::string list,std::string room,std::string pasted) {
        ++m_generation; m_pending=false; m_code.clear();
        if (token.empty()) { end("Vincula Discord primero."); return; }
        m_token=token; m_playlist=playlist; m_list=std::move(list); m_room=std::move(room);
        m_phase=Phase::Opening; m_message="Abriendo el formulario en tu navegador...";
        const auto kind=playlist?"playlist":"track";
        auto body=matjson::Value::object(); body["kind"]=kind;
        post("/imports",std::move(body),true,[this,generation=m_generation,kind,pasted=std::move(pasted)](web::WebResponse reply) {
            if (!current(generation)) return;
            auto data=reply.json().unwrapOrDefault();
            if (!reply.ok()) {
                checkExpired(reply,m_token);
                if (reply.code()==404) {
                    auto saved=supportedPastedLink(pasted);
                    if (saved.empty()) saved=supportedPastedLink(geode::utils::clipboard::read());
                    if (!saved.empty()) { resolve(std::move(saved),"all"); return; }
                }
                end(reply.code()==404?"Actualiza el puente de Music Rooms para abrir el navegador.":responseError(reply,data));
                return;
            }
            m_code=stringAt(data,"code");
            if (!mr::device::valid(m_code)) { end("No se pudo abrir un formulario de importacion."); return; }
            m_phase=Phase::Waiting;
            m_until=Clock::now()+std::chrono::seconds(240);
            m_pollAt=Clock::now()+std::chrono::seconds(2);
            m_message="Pega el enlace en el navegador y vuelve al juego.";
            web::openLinkInBrowser(std::string("https://edgabot.akiomae.xyz/music-rooms-geode/import#")+kind+"."+m_code);
        },12);
    }
    void tick(float) {
        if (m_phase==Phase::Idle) return;
        if (token!=m_token) { ++m_generation; end("Vincula tu cuenta para importar enlaces."); return; }
        if (m_phase!=Phase::Waiting) return;
        auto now=Clock::now();
        if (now>=m_until) { ++m_generation; end("El formulario caduco. Abre uno nuevo."); return; }
        if (m_pending || now<m_pollAt) return;
        m_pending=true; m_pollAt=now+std::chrono::seconds(3);
        auto body=matjson::Value::object(); body["code"]=m_code;
        post("/imports/claim",std::move(body),true,[this,generation=m_generation](web::WebResponse reply) {
            if (!current(generation)) return;
            m_pending=false;
            auto data=reply.json().unwrapOrDefault();
            if (reply.code()==202) return;
            if (!reply.ok()) {
                checkExpired(reply,m_token);
                if (transientAudioResponse(reply.code())) m_pollAt=Clock::now()+std::chrono::seconds(std::max(5,retrySeconds(reply,data)));
                else end(responseError(reply,data));
                return;
            }
            auto url=stringAt(data,"url");
            if (!url.starts_with("https://") || url.size()>500) { end("No se recibio un enlace valido."); return; }
            resolve(std::move(url),stringAt(data,"provider"));
        },11);
    }
};

void refreshPlaybackOutput() {
    LocalMusic::get().apply();
    RoomSession::getInstance().refreshOutput();
    PersonalSession::getInstance().apply();
    float gain=1.f;
    if (Mod::get()->getSettingValue<bool>("windows-scene-volume")) {
        if (sceneAudio==SceneAudio::Playing) gain=0.f;
        else if (sceneAudio==SceneAudio::Paused)
            gain=Mod::get()->getSettingValue<bool>("play-in-pause")?percent("pause-volume"):0.f;
    }
    mr::system_media::pump(windowsSelected,windowsVisible,gain);
}
void useWindowsMedia(bool active) {
    active=active && allowWindowsMedia();
    if (active==windowsSelected) return;
    windowsSelected=active;
    if (active) {
        LinkImport::get().cancelForWindows();
        PersonalSession::getInstance().stop();
        RoomSession::getInstance().leave(false);
        LocalMusic::get().suspendForExternal();
        mr::CompleteAudio::get().cancelPending();
        silenceVanillaMenu();
    } else if (sceneAudio==SceneAudio::Menu) LocalMusic::get().menuRequest();
    refreshPlaybackOutput();
}
void setMasterVolume(int value) {
    masterVolume = std::clamp(value,0,100);
    if (masterVolume) lastAudibleVolume = masterVolume;
    Mod::get()->setSavedValue<int64_t>(mr::save::masterVolume,masterVolume);
    refreshPlaybackOutput();
}

void applyScene(SceneAudio phase) {
    if (sceneAudio == phase) return;
    const auto previous = sceneAudio;
    if (audible(previous) && !audible(phase)) LocalMusic::get().remember();
    sceneAudio = phase;
    if (phase == SceneAudio::Menu) {
        if (anyExternalAudio()) silenceVanillaMenu();
        else LocalMusic::get().menuRequest();
    }
    refreshPlaybackOutput();
}

template<class T>
T* sceneLayer(CCNode* parent, int depth = 2) {
    if (!parent || depth < 0) return nullptr;
    if (auto layer = typeinfo_cast<T*>(parent)) return layer;
    if (auto children = parent->getChildren())
        for (auto child : CCArrayExt<CCNode*>(children)) if (auto found = sceneLayer<T>(child,depth-1)) return found;
    return nullptr;
}

CCScene* effectiveScene() {
    auto scene = CCDirector::sharedDirector()->getRunningScene();
    if (auto transition = typeinfo_cast<CCTransitionScene*>(scene)) return transition->m_pInScene ? transition->m_pInScene : scene;
    return scene;
}

class SceneObserver final : public CCNode {
    float onlineIn=0.f,importIn=0.f;
    template<class T> static T* belongs(T* node,CCScene* scene) {
        for (auto parent=static_cast<CCNode*>(node);parent;parent=parent->getParent())
            if (parent==scene) return node;
        return nullptr;
    }
public:
    static void install() {
        auto node = new SceneObserver();
        node->init();
        node->schedule(schedule_selector(SceneObserver::tick),.16f);
        CCDirector::sharedDirector()->getScheduler()->resumeTarget(node);
    }
    void tick(float dt) {
        auto scene = effectiveScene();
        if (!scene) return;
        const auto wasPreview = std::exchange(editorPreview,false);
        const auto previous = sceneAudio;
        if (auto play=belongs(PlayLayer::get(),scene)) {
            applyScene(play->m_isPaused ? SceneAudio::Paused : SceneAudio::Playing);
        } else if (auto editor=belongs(LevelEditorLayer::get(),scene)) {
            if (editor->m_playbackMode == PlaybackMode::Playing) applyScene(SceneAudio::Playing);
            else {
                editorPreview = editor->m_editorUI && editor->m_editorUI->m_isPlayingMusic;
                applyScene(SceneAudio::Editor);
            }
        }
        else applyScene(SceneAudio::Menu);
        if (previous == sceneAudio && editorPreview != wasPreview) refreshPlaybackOutput();
        if (windowsSelected) refreshPlaybackOutput();
        else if (!onlineAudio()) LocalMusic::get().tick(dt);
        onlineIn-=dt;
        if (onlineIn<=0.f) {
            onlineIn=.30f;
            if (roomSelected) RoomSession::getInstance().tick(dt);
            if (personalSelected) PersonalSession::getInstance().tick(dt);
        }
        importIn-=dt;
        if (importIn<=0.f) { importIn=.50f; LinkImport::get().tick(dt); }
    }
};

class Panel final : public Popup {
    enum class Mode { Local, Personal, Rooms, Windows };
    inline static Panel* opened = nullptr;
    inline static bool localPickerOpen = false;
    static constexpr float W = 506.f, H = 288.f;
    static constexpr std::array<std::string_view,4> providers = {"all","youtube","soundcloud","spotify"};
    using Clock = std::chrono::steady_clock;

    TextInput* input = nullptr;
    CCLabelBMFont *section = nullptr, *title = nullptr, *artist = nullptr, *details = nullptr, *notice = nullptr,
        *queueTitle = nullptr, *queueCount = nullptr, *clockLeft = nullptr, *clockRight = nullptr, *volumeLabel = nullptr,
        *footerTrack = nullptr, *footerArtist = nullptr, *profileName = nullptr, *profileDetail = nullptr,
        *repeatState = nullptr, *queuePageText = nullptr, *resumeName = nullptr;
    CCDrawNode *mainArt = nullptr, *heroInk = nullptr, *seekInk = nullptr;
    CCSprite *cover = nullptr, *banner = nullptr, *avatar = nullptr, *playGlyph = nullptr, *pauseGlyph = nullptr, *repeatIcon = nullptr,
        *nowHeart = nullptr,*nowLiked = nullptr;
    std::array<CCSprite*,3> resultGlyph {},itemHeart {},itemLiked {};
    std::array<CCSprite*,4> queueGrip {};
    std::array<CCMenuItemSpriteExtra*,3> resultBtn {}, appendBtn {},itemFavorite {};
    std::array<CCMenuItemSpriteExtra*,4> modeBtn {};
    std::array<CCMenuItemSpriteExtra*,20> seekBtns {};
    std::array<CCMenuItemSpriteExtra*,4> sourceBtn {}, queueBtn {};
    std::array<CCLabelBMFont*,3> rowTitle {}, rowMeta {};
    std::array<CCLabelBMFont*,4> queueRow {}, queueMeta {}, queueIndex {};
    CCMenuItemSpriteExtra *importBtn = nullptr, *copyBtn = nullptr, *leaveBtn = nullptr, *libraryBtn = nullptr,
        *ncsBtn = nullptr, *idBtn = nullptr, *loopBtn = nullptr, *retryBtn = nullptr, *backBtn = nullptr, *roomAddBtn = nullptr,
        *resumeBtn = nullptr,*playlistsBtn = nullptr,*favoriteBtn = nullptr,*finishAddingBtn = nullptr,
        *trackLinkBtn = nullptr,*roomLinkBtn = nullptr,*localFilesBtn = nullptr,*localFolderBtn = nullptr;
    CCMenuItemSpriteExtra *searchBtn=nullptr,*windowsRefreshBtn=nullptr,*playbackBtn=nullptr,*previousBtn=nullptr,*nextBtn=nullptr,
        *volumeDownBtn=nullptr,*volumeUpBtn=nullptr;
    std::shared_ptr<std::vector<std::uint8_t> const> windowsArt;
    mr::ui::QuickSettings* quickSettings = nullptr;
    mr::ui::PlaylistPane* playlistPane = nullptr;
    bool paneLocal = true;
    unsigned catalogRevision = 0;
    std::vector<Clip> local;
    std::vector<matjson::Value> catalog, rooms;
    std::string code, pollKey, message, coverUrl, avatarUrl, listTarget, localFilter;
    size_t page = 0, queuePage = 0, provider = 0;
    unsigned view = 0;
    Mode mode = Mode::Local;
    bool closed = false, searching = false, claiming = false, browsing = false;
    Clock::time_point nextClaim {};

    static void put(CCLabelBMFont* label, std::string text, float width, float scale, size_t chars = 52) {
        mr::skin::put(label,std::move(text),width,scale,chars);
    }
    static std::string time(unsigned ms) { return fmt::format("{}:{:02}", ms / 60000, (ms / 1000) % 60); }
    static std::string platform(matjson::Value const& track) {
        auto source = stringAt(track, "provider");
        if (source == "youtube") return "YouTube";
        if (source == "soundcloud") return "SoundCloud";
        if (source == "spotify") return "Spotify";
        return "EdgaBot";
    }
    static void visible(CCMenuItemSpriteExtra* node, bool show) { node->setVisible(show); node->setEnabled(show); }
    size_t sortableQueueSize() const {
        if (mode==Mode::Local) {
            auto list=mr::lists::Shelf::get(true).active();
            return list?list->tracks.size():0;
        }
        if (mode!=Mode::Personal) return 0;
        auto list=mr::lists::Shelf::get(false).active();
        return list && list->shuffle ? 0 : PersonalSession::getInstance().queue().size();
    }
    CCMenuItemSpriteExtra* button(std::string const& text, float x, float y, float w, float h, SEL_MenuHandler handler,
        std::string_view icon = {}, bool quiet = false, int tag = 0) {
        auto item = CCMenuItemSpriteExtra::create(mr::skin::button(text, w, h, false, icon, quiet), this, handler);
        item->setPosition({ x, y });
        item->setTag(tag);
        m_buttonMenu->addChild(item);
        return item;
    }
    void loadCover(std::string url,std::string const& path) {
        if (token.empty()) url.clear();
        auto key = path.empty() ? url : "file:"+path;
        if (key != coverUrl) {
            coverUrl = std::move(key);
            if (cover) { cover->removeFromParent(); cover = nullptr; }
            if (banner) { banner->removeFromParent(); banner = nullptr; }
        }
        if (cover || coverUrl.empty()) return;
        TrackArt art;
        if (!path.empty()) art = localArtwork(path);
        else { auto image=playerArtwork(url); art={image,image}; }
        if (!art.cover) return;
        cover = mr::skin::textureSprite(art.cover,159,128,72,72);
        if (art.banner) banner = mr::skin::textureSprite(art.banner,234,126,244,115);
        if (banner) { banner->setOpacity(39); m_mainLayer->addChild(banner,-2); }
        if (cover) m_mainLayer->addChild(cover,1);
    }
    void loadWindowsArt(std::shared_ptr<std::vector<std::uint8_t> const> const& image) {
        if (coverUrl=="windows-session" && image==windowsArt) return;
        coverUrl="windows-session";
        windowsArt=image;
        if (cover) { cover->removeFromParent(); cover=nullptr; }
        if (banner) { banner->removeFromParent(); banner=nullptr; }
        if (image) if (auto texture=mr::skin::decodeImage(*image)) {
            cover=mr::skin::textureSprite(texture,159,128,72,72);
            banner=mr::skin::textureSprite(texture,234,126,244,115);
            if (banner) { banner->setOpacity(42); m_mainLayer->addChild(banner,-2); }
            if (cover) m_mainLayer->addChild(cover,1);
            texture->release();
        }
    }
    void loadAvatar(std::string url) {
        if (url == avatarUrl) return;
        avatarUrl = std::move(url);
        if (avatar) { avatar->removeFromParent(); avatar = nullptr; }
        if (!avatarUrl.starts_with("https://cdn.discordapp.com/avatars/") &&
            !avatarUrl.starts_with("https://cdn.discordapp.com/embed/avatars/")) return;
        web::WebRequest request;
        prepareRequest(request, false, 8);
        async::spawn(request.get(avatarUrl), [self = Ref(this), key = avatarUrl](web::WebResponse reply) {
            if (self->closed || key != self->avatarUrl || !reply.ok()) return;
            auto bytes = std::move(reply).data();
            auto texture = mr::skin::decodeImage(bytes);
            if (!texture) return;
            self->avatar = mr::skin::textureSprite(texture,365,260,22,22);
            if (self->avatar) self->m_mainLayer->addChild(self->avatar,1);
            texture->release();
        });
    }
    size_t results() const {
        return mode == Mode::Local ? local.size() : mode == Mode::Rooms ? rooms.size() : catalog.size();
    }
    auto& store() const { return mr::lists::Shelf::get(mode==Mode::Local); }
    matjson::Value resultItem(size_t index) const {
        if (mode==Mode::Local && index<local.size()) {
            const auto& song=local[index];
            return mr::lists::localTrack(song.songId,song.title,song.artist);
        }
        if (mode==Mode::Personal && index<catalog.size()) return catalog[index];
        return {};
    }
    matjson::Value nowItem() const {
        if (roomSelected) return {};
        if (personalSelected) return PersonalSession::getInstance().track();
        auto const& song=LocalMusic::get().track();
        return mr::lists::localTrack(song.songId,song.title,song.artist);
    }
    void redraw(float) {
        using namespace mr::skin;
        if (mode==Mode::Windows && !allowWindowsMedia()) { showMode(Mode::Local); return; }
        const bool win=mode==Mode::Windows;
        auto desktop=win?mr::system_media::snapshot():std::shared_ptr<mr::system_media::Snapshot const>();
        auto const current=win?desktop->current:mr::system_media::Session{};
        auto& shared = RoomSession::getInstance();
        auto& personal = PersonalSession::getInstance();
        auto& library = LocalMusic::get();
        if (mode==Mode::Local && catalogRevision!=LocalCatalog::get().revision()) filterLocal();
        auto roomTrack = shared.track();
        auto audioTrack = roomSelected ? roomTrack : personalSelected ? personal.track() : matjson::Value();
        auto roomQueue = valueAt(shared.state(), "queue").asArray().unwrapOrDefault();
        const auto streamMode = roomSelected ? Mode::Rooms : personalSelected ? Mode::Personal : Mode::Local;
        std::string trackTitle = win?current.title:onlineAudio() ? stringAt(audioTrack,"title") : library.name();
        std::string trackAuthor = win?current.artist:onlineAudio() ? stringAt(audioTrack,"author") : library.artist();
        const bool playing = win?current.playing:roomSelected ? shared.playing() && shared.hasAudio() : personalSelected ? personal.playing() : library.playing();
        const auto duration = win?current.duration:roomSelected ? shared.duration() : personalSelected ? personal.duration() : library.duration();
        const auto position = win?current.position:roomSelected ? shared.position() : personalSelected ? personal.position() : library.position();
        if (trackTitle.empty()) trackTitle = win?"Esperando audio en el PC":"Esperando una pista";
        const bool codeVisible = !win && !code.empty() && token.empty();
        const bool searchView = !win && browsing && !codeVisible;
        input->setVisible(!win);
        input->setEnabled(!win);
        visible(searchBtn,!win);
        visible(windowsRefreshBtn,win);
        visible(modeBtn[3],allowWindowsMedia());
        playbackBtn->setEnabled(!win || (playing?current.pause:current.play));
        previousBtn->setEnabled(!win || current.previous);
        nextBtn->setEnabled(!win || current.next);
        volumeDownBtn->setEnabled(!win || current.volume>=0);
        volumeUpBtn->setEnabled(!win || current.volume>=0);
        for (auto button:seekBtns) button->setEnabled(!win || current.seek);

        put(footerTrack, trackTitle, 122,.61f,29);
        put(footerArtist, trackAuthor.empty() ? win ? current.app : streamMode == Mode::Local ? "Biblioteca local" : streamMode == Mode::Rooms ? "Sala EdgaBot" : "Modo personal" : trackAuthor, 115,.44f,27);
        auto displayName = stringAt(discordProfile,"name");
        put(profileName, token.empty() ? "Conecta Discord" : displayName.empty() ? "Cuenta vinculada" : displayName,79,.55f,22);
        auto username = stringAt(discordProfile, "username");
        put(profileDetail, token.empty() ? "Biblioteca en linea" : username.empty() ? "Cuenta vinculada" : "@"+username,79,.42f,26);
        loadAvatar(token.empty() ? "" : stringAt(discordProfile,"avatar"));
        for (size_t i = 0; i < sourceBtn.size(); ++i) visible(sourceBtn[i], mode == Mode::Personal);
        visible(importBtn, mode == Mode::Personal && !codeVisible);
        visible(trackLinkBtn, mode == Mode::Personal && !codeVisible);
        visible(roomLinkBtn,mode==Mode::Rooms && roomSelected && !codeVisible);
        visible(localFilesBtn,mode==Mode::Local && !codeVisible);
        visible(localFolderBtn,mode==Mode::Local && !codeVisible);
        visible(roomAddBtn, mode == Mode::Rooms && roomSelected && !codeVisible);
        const bool showResume = mode == Mode::Rooms && !roomSelected && !codeVisible && shared.hasBookmark();
        visible(resumeBtn,showResume);
        resumeName->setVisible(showResume);
        if (showResume) put(resumeName,shared.bookmarkName(),74,.40f,23);
        visible(copyBtn, codeVisible);
        visible(linkBtn, token.empty() && mode==Mode::Rooms);
        visible(leaveBtn, mode == Mode::Rooms && roomSelected && !codeVisible);
        visible(libraryBtn, mode == Mode::Local);
        visible(ncsBtn, mode == Mode::Local && !codeVisible && listTarget.empty());
        visible(idBtn, mode == Mode::Local && !codeVisible && listTarget.empty());
        visible(loopBtn, mode == Mode::Personal && !codeVisible);
        visible(playlistsBtn,!win && mode!=Mode::Rooms && !codeVisible);
        visible(finishAddingBtn,!win && !listTarget.empty() && mode!=Mode::Rooms && !codeVisible);
        if (repeatIcon) repeatIcon->setVisible(mode == Mode::Personal && !codeVisible);
        repeatState->setVisible(mode == Mode::Personal && !codeVisible);
        put(repeatState,personal.loop ? "Repetir: si" : "Repetir: no",52,.43f,14);
        repeatState->setColor(rgb(personal.loop ? mint : dim));
        visible(retryBtn, (roomSelected && shared.audioError()) || (personalSelected && personal.failed()));
        visible(backBtn, searchView && page > 0);
        visible(moreBtn, searchView && (page+1)*3 < results());

        mainArt->clear();
        for (size_t i = 0; i < modeBtn.size(); ++i) {
            if (i == static_cast<size_t>(mode)) {
                rounded(mainArt,16,200-25.f*i,79,22,6,0x382755);
                rounded(mainArt,17,205-25.f*i,2,11,1,accent);
            }
        }
        if (mode == Mode::Personal) rounded(mainArt,113.f + 44.f*provider,190,42,17,7,0x3c2b56);
        if (mode == Mode::Personal && !codeVisible) rounded(mainArt,17,80,76,18,5,secondary);

        put(section, win?"MULTIMEDIA DE WINDOWS":codeVisible ? "VINCULA TU CUENTA" : searchView ? mode == Mode::Rooms ? "SALAS PUBLICAS" : "RESULTADOS" : "SONANDO AHORA",193,.48f,34);
        title->setVisible(!searchView); artist->setVisible(!searchView); details->setVisible(!searchView);
        heroInk->setVisible(!searchView);
        fallbackArt->setVisible(!searchView && !cover);
        if (!searchView) {
            put(title, codeVisible ? code : trackTitle, 142,.99f,38);
            put(artist, codeVisible ? "Codigo de un solo uso" : trackAuthor, 142,.61f,36);
            auto activeList=streamMode!=Mode::Rooms ? mr::lists::Shelf::get(streamMode==Mode::Local).active() : nullptr;
            auto summary = win?(current.app.empty()?"Selecciona una aplicacion":current.app):activeList ? activeList->name : streamMode == Mode::Rooms ? stringAt(shared.snapshot,"name") : streamMode == Mode::Personal ? platform(audioTrack) + "  /  Personal" : "BIBLIOTECA DEL JUEGO";
            put(details, codeVisible ? "Pegalo en EdgaBot para continuar." : summary, 151,.47f,39);
        }
        if (win) loadWindowsArt(desktop->art);
        else {
            windowsArt.reset();
            loadCover(codeVisible ? "" : stringAt(audioTrack,"artwork"),!codeVisible && !onlineAudio() ? library.track().path : std::string());
        }
        fallbackArt->setVisible(!searchView && !cover);
        if (banner) banner->setVisible(!searchView);
        if (cover) cover->setVisible(!searchView);
        const auto playingKey=win?std::string():stringAt(nowItem(),"key");
        const bool showFavorite=!win && !playingKey.empty() && !searchView && !codeVisible;
        const bool liked=showFavorite && mr::lists::Shelf::get(!onlineAudio()).liked(playingKey);
        visible(favoriteBtn,showFavorite);
        if (nowHeart) nowHeart->setVisible(showFavorite && !liked);
        if (nowLiked) nowLiked->setVisible(showFavorite && liked);
        for (size_t i=0; i<3; ++i) {
            size_t idx = page*3+i;
            bool show = searchView && idx < results();
            visible(resultBtn[i],show);
            visible(appendBtn[i],show && (mode == Mode::Personal || (!listTarget.empty() && mode == Mode::Local)));
            visible(itemFavorite[i],show && mode!=Mode::Rooms);
            const bool marked=show && mode!=Mode::Rooms && store().liked(stringAt(resultItem(idx),"key"));
            if (itemHeart[i]) itemHeart[i]->setVisible(show && mode!=Mode::Rooms && !marked);
            if (itemLiked[i]) itemLiked[i]->setVisible(show && mode!=Mode::Rooms && marked);
            if (resultGlyph[i]) resultGlyph[i]->setVisible(show);
            rowTitle[i]->setVisible(show);
            rowMeta[i]->setVisible(show);
            if (show) {
                auto song = mode == Mode::Personal ? catalog[idx] : mode == Mode::Rooms ? rooms[idx] : matjson::Value();
                auto line = mode == Mode::Local ? local[idx].title : mode == Mode::Rooms ? stringAt(song,"name") : stringAt(song,"title");
                auto meta = mode == Mode::Local ? local[idx].artist : mode == Mode::Rooms ? "Entra para escuchar la sala" : stringAt(song,"author") + "  /  " + platform(song);
                const auto y = 155.f - 28.f*i;
                rounded(mainArt,114,y-12,mode == Mode::Rooms ? 240.f : 196.f,24,5,card);
                put(rowTitle[i],line,mode == Mode::Rooms ? 205.f : 168.f,.61f,47);
                put(rowMeta[i],meta,mode == Mode::Rooms ? 202.f : 166.f,.44f,50);
            }
        }

        auto const& list = personal.queue();
        auto active=!win && mode!=Mode::Rooms ? store().active() : nullptr;
        size_t count = win?desktop->sessions.size():mode == Mode::Personal ? list.size() : mode == Mode::Rooms ? roomQueue.size() : active ? active->tracks.size() : local.size();
        if (queuePage*4 >= count) queuePage = 0;
        put(queueTitle, win?"Aplicaciones":active ? active->name : mode == Mode::Local ? "Tu biblioteca" : "Cola de musica",110,.65f,20);
        const bool dragQueue=sortableQueueSize()>1;
        put(queueCount, win?fmt::format("{} fuente(s) de audio",count):count ? fmt::format("{} pistas{}",count,dragQueue?" / arrastra":"") : "Sin pistas en la cola",105,.43f,28);
        put(queuePageText,count ? fmt::format("{} / {}",queuePage+1,(count+3)/4) : "-",37,.42f,14);
        for(size_t i=0; i<4; ++i) {
            const auto idx = queuePage*4+i;
            const bool show = idx < count;
            auto real = win?show && desktop->sessions[idx].id==current.id:mode == Mode::Personal && personalSelected && idx == personal.index();
            visible(queueBtn[i], show && (mode != Mode::Rooms));
            queueRow[i]->setVisible(show); queueMeta[i]->setVisible(show); queueIndex[i]->setVisible(show && !dragQueue);
            if (queueGrip[i]) queueGrip[i]->setVisible(show && dragQueue);
            if (!show) continue;
            if (win) {
                auto const& source=desktop->sessions[idx];
                rounded(mainArt,371,176.f-27.f*i,119,23,5,real?0x34294d:side);
                put(queueIndex[i],fmt::format("{:02}",idx+1),14,.42f,4);
                queueIndex[i]->setColor(rgb(real?mint:dim));
                put(queueRow[i],source.app,94,.53f,24);
                put(queueMeta[i],real?"Seleccionada":source.media?"Multimedia":"Solo volumen",90,.42f,25);
                continue;
            }
            auto song = mode == Mode::Personal ? list[idx] : mode == Mode::Rooms ? roomQueue[idx] : active ? active->tracks[idx] : matjson::Value();
            if (mode==Mode::Local && active && !onlineAudio()) real=stringAt(song,"key")==playingKey;
            auto line = mode == Mode::Local && !active ? local[idx].title : stringAt(song,"title");
            auto sub = mode == Mode::Local && !active ? local[idx].artist : stringAt(song,"author");
            float y = 187.f-27.f*i;
            rounded(mainArt,371,y-11,119,23,5,real ? 0x34294d : side);
            put(queueIndex[i],fmt::format("{:02}",idx+1),14,.42f,4);
            queueIndex[i]->setColor(rgb(real ? mint : dim));
            put(queueMeta[i],real ? "En reproduccion" : sub,90,.42f,22);
            put(queueRow[i],line,94,.53f,24);
        }

        const auto status = win?desktop->status:roomSelected || mode == Mode::Rooms ? shared.status() : personalSelected ? personal.status() : library.status();
        std::string line = !message.empty() ? message : status;
        if (!win && mode!=Mode::Local) if (auto browser=LinkImport::get().notice(); !browser.empty()) line=std::move(browser);
        if (win && line.empty()) line="Detectando audio en Windows...";
        if (line.empty()) line = !identityStatus.empty() ? identityStatus : searchView && !results() ? "No hay resultados disponibles." : "Escucha y organiza tu musica.";
        put(notice,line,192,.45f,87);
        notice->setColor(rgb((roomSelected && shared.audioError()) || (personalSelected && personal.failed()) ? 0xe8ba8e : dim));
        put(clockLeft,time(position),31,.39f,9);
        put(clockRight,duration ? time(duration) : "--:--",36,.39f,9);
        put(volumeLabel,win?(current.volume<0?"--":current.muted?"Mute":fmt::format("{}%",current.volume)):fmt::format("{}%", masterVolume), 25, .49f,5);

        seekInk->clear();
        rounded(seekInk,157,17,186,2.8f,1.3f,0x504366);
        if (duration) {
            float f = std::min(1.f, static_cast<float>(position)/duration);
            if (f > 0.f) rounded(seekInk,157,17,186*f,2.8f,1.3f,accent);
            if (!win || current.seek) rounded(seekInk,154.3f+186*f,15.7f,5.4f,5.4f,2.5f,text);
        }
        if (playGlyph) playGlyph->setVisible(!playing);
        if (pauseGlyph) pauseGlyph->setVisible(playing);
        if (codeVisible && !claiming && Clock::now() >= nextClaim) claim(false);
    }

    void filterLocal() {
        auto& downloaded=LocalCatalog::get();
        local=downloaded.items();
        auto const& fromPC=downloaded.files();
        local.insert(local.end(),fromPC.begin(),fromPC.end());
        catalogRevision=downloaded.revision();
        std::erase_if(local,[&](Clip const& song) {
            return !localFilter.empty() && lower(song.title+" "+song.artist+" "+std::to_string(song.songId)).find(localFilter) == std::string::npos;
        });
    }
    void refreshLocal(bool query) {
        localFilter=query ? lower(input->getString()) : std::string();
        LocalCatalog::get().refresh(); filterLocal();
    }
    void showMode(Mode next) {
        if (next==Mode::Windows && !allowWindowsMedia()) return;
        windowsVisible=next==Mode::Windows;
        useWindowsMedia(windowsVisible);
        ++view; searching = false;
        listTarget.clear();
        mode = next; page = queuePage = 0; message.clear();
        browsing = (next == Mode::Rooms && !roomSelected) || (next == Mode::Local && onlineAudio());
        if (next == Mode::Local) refreshLocal(false);
        if (next == Mode::Rooms && browsing) fetchRooms();
        redraw(0);
    }
    void fetchRooms() {
        if (searching) return;
        searching = true;
        browsing = true;
        message = "Buscando salas...";
        get("/rooms",false,[self = Ref(this), generation = view](web::WebResponse reply) {
            if (self->closed || generation != self->view) return;
            self->searching = false;
            auto data = reply.json().unwrapOrDefault();
            if (reply.ok()) {
                self->rooms = valueAt(data,"rooms").asArray().unwrapOrDefault();
                auto filter = lower(self->input->getString());
                std::erase_if(self->rooms,[&](auto const& row) { return !filter.empty() && !lower(stringAt(row,"name")).contains(filter); });
                self->page = 0;
                self->message = self->rooms.empty() ? "No hay salas que coincidan." : "Elige una sala para escuchar.";
            } else self->message = responseError(reply,data);
            self->redraw(0);
        });
    }
    void find(bool import) {
        if (token.empty()) { message = "Vincula Discord primero."; redraw(0); return; }
        auto query = input->getString();
        if (searching || query.size() < 2) {
            if (!searching) { message = import ? "Pega el enlace de una playlist." : "Escribe el titulo o pega un enlace."; redraw(0); }
            return;
        }
        searching = true;
        if (!import) browsing = true;
        message = import ? "Importando playlist..." : "Buscando en el catalogo...";
        getWithParams("/search",true,55,{{"q",query},{"source",std::string(providers[provider])},{"playlist",import?"1":"0"}},
            [self = Ref(this), generation = view, import, used = token](web::WebResponse reply) {
                if (self->closed || generation != self->view) return;
                self->searching = false;
                auto data = reply.json().unwrapOrDefault();
                checkExpired(reply,used);
                if (!reply.ok()) self->message = responseError(reply,data);
                else {
                    auto tracks = valueAt(data,"tracks").asArray().unwrapOrDefault();
                    size_t count = tracks.size();
                    if (import) {
                        if (auto target=self->store().find(self->listTarget)) {
                            auto inserted=self->store().add(target->id,tracks);
                            self->message=inserted ? fmt::format("{} pistas guardadas en la playlist.",inserted) : "No hay pistas nuevas o la lista esta llena.";
                            self->redraw(0);
                            return;
                        }
                        auto& session = PersonalSession::getInstance();
                        const auto already = session.queue().size();
                        if (session.enqueue(std::move(tracks),false,true)) {
                            self->browsing = false;
                            self->queuePage = already/4;
                            auto omitted = data.get<int64_t>("omitted").unwrapOrDefault();
                            self->message = fmt::format("{} pistas añadidas · Repetir cola",count);
                            if (omitted > 0) self->message += fmt::format(" · {} omitidas",omitted);
                        } else self->message = "La cola admite hasta 500 pistas; no se cambio.";
                    } else {
                        self->catalog = std::move(tracks);
                        self->page = 0;
                        self->message = data.get<bool>("playlist").unwrapOrDefault() ? "Enlace de playlist: pulsa Importar." :
                            count ? (self->listTarget.empty()?"Reproduce una pista o anadela con +.":"Pulsa + para guardar la pista en tu lista.") : "No se encontraron coincidencias.";
                    }
                }
                self->redraw(0);
            });
        redraw(0);
    }
    void playLocal(size_t index) {
        if (index >= local.size()) return;
        if (LocalMusic::get().playSelected(local[index])) {
            PersonalSession::getInstance().stop();
            RoomSession::getInstance().leave();
            browsing = false;
            message.clear();
        } else message = store().active() ? "Esta pista no esta en la lista activa." : "No se pudo abrir ese archivo.";
        redraw(0);
    }
    void playResult(size_t idx, bool add) {
        if (idx >= results()) return;
        if (mode!=Mode::Rooms && !listTarget.empty()) {
            const auto inserted=store().add(listTarget,{resultItem(idx)});
            message=inserted ? "Pista guardada en la playlist." : "Esta pista ya estaba en la lista o no hay espacio.";
            redraw(0); return;
        }
        if (mode == Mode::Local) { playLocal(idx); return; }
        if (token.empty()) { message = "Vincula Discord para escuchar."; redraw(0); return; }
        if (mode == Mode::Rooms) {
            PersonalSession::getInstance().stop();
            RoomSession::getInstance().join(stringAt(rooms[idx],"id"));
            browsing = false;
            message.clear();
        } else {
            if (PersonalSession::getInstance().enqueue({catalog[idx]},!add)) {
                if (!add) browsing = false;
                message = add ? "Pista anadida a tu cola." : "";
            } else message = store().active() ? "Anade esta pista a la lista activa primero." : "La cola admite hasta 500 pistas.";
        }
        redraw(0);
    }
    void claim(bool manual) {
        if (claiming || code.empty()) return;
        claiming = true;
        nextClaim = Clock::now() + std::chrono::seconds(4);
        auto body = matjson::Value::object();
        body["code"] = code; body["pollKey"] = pollKey;
        post("/pair/claim",std::move(body),false,[self = Ref(this), manual](web::WebResponse reply) {
            if (self->closed) return;
            self->claiming = false;
            auto data = reply.json().unwrapOrDefault();
            if (reply.code() == 202) {
                if (manual) self->message = "Aprueba el codigo en EdgaBot.";
            } else if (!reply.ok()) {
                self->message = responseError(reply,data);
                if (reply.code() == 404) { self->code.clear(); self->pollKey.clear(); }
            } else {
                const auto provided = stringAt(data,"token");
                token = mr::device::valid(provided) ? provided : std::string();
                discordProfile = valueAt(data,"profile");
                self->code.clear(); self->pollKey.clear();
                bool saved = !token.empty() && data.get<bool>("remembered").unwrapOrDefault() && mr::device::remember(token);
                identityStatus.clear();
                self->message = token.empty() ? "No se pudo vincular." : saved ? "Discord vinculado en este equipo." : "Vinculado solo por esta sesion. Revisa la version del servidor.";
                if (!token.empty()) RoomSession::getInstance().retry();
            }
            self->redraw(0);
        });
    }
    void launchPair(CCObject*) {
        if (claiming || !token.empty()) return;
        if (!code.empty()) { claim(true); return; }
        claiming = true;
        post("/pair",matjson::Value::object(),false,[self = Ref(this)](web::WebResponse reply) {
            if (self->closed) return;
            self->claiming = false;
            auto data = reply.json().unwrapOrDefault();
            if (!reply.ok()) self->message = responseError(reply,data);
            else {
                self->code = stringAt(data,"code");
                self->pollKey = stringAt(data,"pollKey");
                self->nextClaim = Clock::now() + std::chrono::seconds(4);
                if (!self->code.empty() && !self->pollKey.empty()) {
                    self->message = "Copia y confirma el codigo en EdgaBot.";
                    web::openLinkInBrowser(connect);
                } else { self->code.clear(); self->message = "No se pudo generar el codigo."; }
            }
            self->redraw(0);
        });
    }
    void copy(CCObject*) {
        if (code.empty()) return;
        message = geode::utils::clipboard::write(code) ? "Codigo copiado." : "No se pudo copiar.";
        redraw(0);
    }
    void onAccount(CCObject* sender) {
        if (token.empty()) { launchPair(sender); return; }
        auto self = Ref(this);
        auto confirmation = geode::createQuickPopup("Cuenta de Discord", "Si desvinculas este equipo, deberas volver a conectarlo para escuchar con EdgaBot.",
            "Cancelar","Desvincular",[self](auto, bool confirmed) {
                if (!confirmed || token.empty()) return;
                post("/unlink",matjson::Value::object(),true,[self,used=token](web::WebResponse response) {
                    if (used != token) return;
                    if (response.ok() || response.code() == 401) {
                        unlinkExpired();
                        identityStatus.clear();
                        RoomSession::getInstance().leave();
                        PersonalSession::getInstance().stop();
                        self->message = "Cuenta desvinculada de este equipo.";
                    } else self->message = responseError(response,response.json().unwrapOrDefault());
                    if (!self->closed) self->redraw(0);
                },12);
            },false);
        if (confirmation) addChild(confirmation,1000);
    }
    void onMode(CCObject* sender) { showMode(static_cast<Mode>(static_cast<CCNode*>(sender)->getTag())); }
    void onSource(CCObject* sender) { provider = static_cast<CCNode*>(sender)->getTag(); redraw(0); }
    void onCloseButton(CCObject* sender) { onClose(sender); }
    void closeSettings() {
        if (!quickSettings) return;
        quickSettings->setVisible(false);
        m_buttonMenu->setVisible(true);
        input->setEnabled(true);
    }
    void onSettings(CCObject*) {
        if (!quickSettings) {
            quickSettings = mr::ui::QuickSettings::create(W,H,[this] { closeSettings(); });
            if (!quickSettings) return;
            m_mainLayer->addChild(quickSettings,100);
        }
        mr::compat::blur(input);
        input->setEnabled(false);
        m_buttonMenu->setVisible(false);
        quickSettings->refresh();
        quickSettings->setVisible(true);
    }
    bool listenList(bool localMode,std::string const& id,std::string const& key) {
        if (!localMode) return PersonalSession::getInstance().selectPlaylist(id,key);
        int first=0;
        if (key.starts_with("local:")) {
            auto idText=std::string_view(key).substr(6);
            (void)std::from_chars(idText.data(),idText.data()+idText.size(),first);
            if (first && !LocalCatalog::get().find(first)) { LocalCatalog::get().refresh(); return false; }
        }
        if (!LocalMusic::get().selectPlaylist(id,first)) return false;
        PersonalSession::getInstance().stop();
        RoomSession::getInstance().leave();
        LocalMusic::get().apply();
        return true;
    }
    void closePlaylists() {
        if (!playlistPane) return;
        playlistPane->blur();
        playlistPane->setVisible(false);
        m_buttonMenu->setVisible(true);
        input->setEnabled(true);
    }
    void addToList(std::string id) {
        closePlaylists();
        ++view; searching=false;
        listTarget=std::move(id);
        browsing=true; page=0;
        if (mode==Mode::Local) refreshLocal(false);
        message="Busca y pulsa + para guardar. Usa Volver a lista al terminar.";
        redraw(0);
    }
    void showPlaylists(std::string id = {}) {
        if (mode==Mode::Rooms) return;
        const bool isLocal=mode==Mode::Local;
        if (playlistPane && paneLocal!=isLocal) {
            playlistPane->removeFromParent(); playlistPane=nullptr;
        }
        if (!playlistPane) {
            paneLocal=isLocal;
            playlistPane=mr::ui::PlaylistPane::create(W,H,isLocal,store(),{
                [this,isLocal](auto const& list,auto const& key) { return listenList(isLocal,list,key); },
                [this](auto const& list) { addToList(list); },
                [isLocal] {
                    if (isLocal) LocalMusic::get().clearPlaylist();
                    else PersonalSession::getInstance().clearPlaylist();
                },
                [this] { closePlaylists(); redraw(0); }
            });
            if (!playlistPane) return;
            m_mainLayer->addChild(playlistPane,100);
        }
        listTarget.clear(); ++view; searching=false; message.clear();
        mr::compat::blur(input); input->setEnabled(false); m_buttonMenu->setVisible(false);
        playlistPane->setVisible(true);
        playlistPane->open(std::move(id));
    }
    void onPlaylists(CCObject*) { showPlaylists(std::exchange(listTarget,{})); }
    void mark(mr::lists::Shelf& shelf,matjson::Value const& item) {
        const auto key=stringAt(item,"key");
        if (key.empty()) return;
        if (shelf.toggleFavorite(item)) message=shelf.liked(key)?"Guardada en Favoritos.":"Quitada de Favoritos.";
        else message="No hay espacio para otro favorito.";
        redraw(0);
    }
    void onCurrentFavorite(CCObject*) { if (!roomSelected) mark(mr::lists::Shelf::get(!onlineAudio()),nowItem()); }
    void onItemFavorite(CCObject* sender) {
        if (mode!=Mode::Rooms) mark(store(),resultItem(page*3+static_cast<CCNode*>(sender)->getTag()));
    }
    void onResumeRoom(CCObject*) {
        auto& session = RoomSession::getInstance();
        if (token.empty()) { message = "Vincula Discord para volver a la sala."; redraw(0); return; }
        if (!session.hasBookmark() || roomSelected) return;
        PersonalSession::getInstance().stop();
        session.joinBookmark();
        showMode(Mode::Rooms);
    }
    void onSearch(CCObject*) {
        if (mode == Mode::Personal) { find(false); return; }
        if (mode == Mode::Rooms) { fetchRooms(); redraw(0); return; }
        browsing = true; page = queuePage = 0; refreshLocal(true);
        message = local.empty() ? "Sin coincidencias entre las canciones descargadas." : "";
        redraw(0);
    }
    void startBrowserImport(bool playlist) {
        auto destination=listTarget;
        if (mode==Mode::Personal && destination.empty()) if (auto selected=store().active()) destination=selected->id;
        std::string room=mode==Mode::Rooms && roomSelected?RoomSession::getInstance().roomId:std::string();
        if (mode==Mode::Rooms && room.empty()) return;
        message.clear();
        mr::compat::blur(input);
        LinkImport::get().open(playlist,std::move(destination),std::move(room),input->getString());
        redraw(0);
    }
    void onImport(CCObject*) { startBrowserImport(true); }
    void onTrackLink(CCObject*) { startBrowserImport(false); }
    static void finishLocalImport(std::string destiny,std::string name,mr::local::ImportScan result) {
        localPickerOpen=false;
        auto& shelf=mr::lists::Shelf::get(true);
        auto tracks=LocalCatalog::get().import(result.files);
        std::string feedback;
        size_t inserted=0;
        if (tracks.empty()) {
            feedback=result.files.empty()?"No se encontraron archivos de audio compatibles.":"La biblioteca de archivos del PC esta llena.";
        } else {
            if (destiny.empty()) {
                name=mr::lists::cleanName(std::move(name));
                if (name.empty()) name="Archivos de mi PC";
                auto base=mr::save::limit(name,92);
                for (size_t i=0;i<mr::lists::maxLists && destiny.empty();++i)
                    destiny=shelf.create(i ? fmt::format("{} ({})",base,i+1):base);
            }
            inserted=destiny.empty()?0:shelf.add(destiny,tracks);
            feedback=inserted ? fmt::format("{} archivos anadidos.{}",inserted,(inserted<tracks.size() || result.limited)?" Se alcanzo un limite.":"") :
                "Archivos en biblioteca. No se anadieron pistas nuevas a la lista.";
        }
        if (opened && opened->mode==Mode::Local) {
            opened->filterLocal();
            if (inserted && !destiny.empty()) {
                opened->showPlaylists(destiny);
                if (opened->playlistPane) opened->playlistPane->inform(feedback);
            } else opened->message=std::move(feedback);
            opened->redraw(0);
        }
    }
    void queueLocalImport(std::vector<std::filesystem::path> selected,bool folders,std::string destination) {
        if (selected.empty()) {
            localPickerOpen=false;
            message.clear();
            if (!closed) redraw(0);
            return;
        }
        auto name=folders?mr::local::utf8(selected.front().lexically_normal().filename()):std::string("Archivos de mi PC");
        auto& worker=mr::local::Worker::get();
        worker.queue(mr::local::Worker::Import,[paths=std::move(selected),folders,destination=std::move(destination),name=std::move(name)]() mutable {
            mr::local::ImportScan scanned;
            try { scanned=mr::local::scanAudio(paths,folders,mr::save::queueLimit,[]{return mr::local::Worker::get().stopping();}); } catch (...) {}
            if (mr::local::Worker::get().stopping()) return;
            Loader::get()->queueInMainThread([destination=std::move(destination),name=std::move(name),scanned=std::move(scanned)]() mutable {
                finishLocalImport(std::move(destination),std::move(name),std::move(scanned));
            });
        });
        message="Leyendo los archivos seleccionados...";
    }
    void pickLocal(bool folder) {
        if (localPickerOpen) { message="Ya hay una seleccion de audio abierta."; redraw(0); return; }
        localPickerOpen=true;
        mr::compat::blur(input);
        auto destination=listTarget;
        if (destination.empty()) if (auto active=store().active()) destination=active->id;
        message=folder?"Elige una carpeta de audio en Windows.":"Elige archivos de audio en Windows.";
        using namespace geode::utils::file;
        FilePickOptions options;
        if (folder) {
            async::spawn(pick(PickMode::OpenFolder,std::move(options)),[self=Ref(this),destination=std::move(destination)](PickResult result) {
                std::vector<std::filesystem::path> paths;
                if (result.isOk()) if (auto selected=std::move(result).unwrap()) paths.push_back(mr::compat::nativePath(*selected));
                self->queueLocalImport(std::move(paths),true,destination);
            });
        } else {
            options.filters.push_back({"Audio: MP3, FLAC, OGG, WAV y AIFF",{"*.mp3","*.flac","*.ogg","*.wav","*.aiff","*.aif"}});
            async::spawn(pickMany(std::move(options)),[self=Ref(this),destination=std::move(destination)](PickManyResult result) {
                std::vector<std::filesystem::path> paths;
                if (result.isOk()) for (auto const& file : std::move(result).unwrap()) paths.push_back(mr::compat::nativePath(file));
                self->queueLocalImport(std::move(paths),false,destination);
            });
        }
        redraw(0);
    }
    void onLocalFiles(CCObject*) { pickLocal(false); }
    void onLocalFolder(CCObject*) { pickLocal(true); }
    void onRoomAdd(CCObject*) {
        auto query = input->getString();
        if (token.empty()) message = "Vincula Discord para encolar en la sala.";
        else if (query.size() < 2) message = "Escribe el titulo o pulsa Enlace.";
        else if (roomSelected) {
            message.clear(); browsing = false;
            RoomSession::getInstance().control("add", query);
        }
        redraw(0);
    }
    void onResult(CCObject* sender) { playResult(page*3+static_cast<CCNode*>(sender)->getTag(),false); }
    void onAppend(CCObject* sender) { playResult(page*3+static_cast<CCNode*>(sender)->getTag(),true); }
    void onQueue(CCObject* sender) {
        auto idx = queuePage*4+static_cast<CCNode*>(sender)->getTag();
        if (mode==Mode::Windows) {
            auto state=mr::system_media::snapshot();
            if (idx<state->sessions.size()) mr::system_media::request(mr::system_media::Command::Select,0,state->sessions[idx].id);
        } else if (mode == Mode::Local) {
            if (auto list=store().active()) {
                if (idx>=list->tracks.size()) return;
                if (listenList(true,list->id,stringAt(list->tracks[idx],"key"))) { message.clear(); browsing=false; }
                else message="Esa pista no esta descargada.";
                redraw(0);
            } else playLocal(idx);
        }
        else if (!token.empty() && mode == Mode::Personal && idx < PersonalSession::getInstance().queue().size()) {
            PersonalSession::getInstance().select(idx);
            browsing = false; message.clear(); redraw(0);
        }
    }
    void onPage(CCObject* sender) {
        bool next = static_cast<CCNode*>(sender)->getTag() != 0;
        if (next && (page+1)*3<results()) ++page;
        else if (!next && page) --page;
        redraw(0);
    }
    void onQueuePage(CCObject* sender) {
        bool next = static_cast<CCNode*>(sender)->getTag() != 0;
        if (!next && queuePage) --queuePage;
        else if (next) ++queuePage;
        redraw(0);
    }
    void onLibrary(CCObject*) { if (auto browser = MusicBrowser::create(0,GJSongType::Music)) browser->show(); }
    void onNCS(CCObject*) { if (auto browser = MusicBrowser::create(0,GJSongType::NCS)) browser->show(); }
    void onId(CCObject*) {
        auto value = input->getString();
        int id = 0;
        auto [end,error] = std::from_chars(value.data(),value.data()+value.size(),id);
        if (error != std::errc{} || end != value.data()+value.size() || id <= 0) message = "Escribe un ID numerico de cancion.";
        else {
            auto manager = MusicDownloadManager::sharedState();
            auto song = manager->getMusicObject(id);
            if (!song) song = manager->getSongInfoObject(id);
            if (!song || song->m_unloaded) { manager->getSongInfo(id,false); message = "Verificando el ID. Pulsa de nuevo en unos segundos."; }
            else if (song->m_isBlocked) message = "El juego no permite descargar esta pista.";
            else if (manager->isSongDownloaded(id)) {
                LocalCatalog::get().refresh(true);
                if (LocalMusic::get().playSelected({song->m_songName,song->m_artistName,manager->pathForSong(id),id})) {
                    PersonalSession::getInstance().stop(); RoomSession::getInstance().leave(); browsing=false; message.clear();
                } else message="Agrega esta pista a la lista activa para escucharla.";
            } else { manager->downloadSong(id); message = "Descarga solicitada desde Geometry Dash."; }
        }
        redraw(0);
    }
    void onPlayPause(CCObject*) {
        message.clear(); browsing = false;
        auto& room = RoomSession::getInstance();
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Toggle,0,mr::system_media::snapshot()->current.id);
        else if (roomSelected) room.control(room.playing() ? "pause" : "resume");
        else if (personalSelected || (mode == Mode::Personal && !PersonalSession::getInstance().queue().empty())) {
            if (token.empty()) message = "Vincula Discord para recuperar tu cola.";
            else PersonalSession::getInstance().toggle();
        }
        else LocalMusic::get().togglePause();
        redraw(0);
    }
    void onPrevious(CCObject*) {
        message.clear(); browsing = false;
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Previous,0,mr::system_media::snapshot()->current.id);
        else if (roomSelected) RoomSession::getInstance().control("previous");
        else if (personalSelected) PersonalSession::getInstance().previous();
        else LocalMusic::get().seek(0);
        redraw(0);
    }
    void onNext(CCObject*) {
        message.clear(); browsing = false;
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Next,0,mr::system_media::snapshot()->current.id);
        else if (roomSelected) RoomSession::getInstance().control("skip");
        else if (personalSelected) PersonalSession::getInstance().next();
        else LocalMusic::get().next();
        redraw(0);
    }
    void onLoop(CCObject*) {
        auto& session = PersonalSession::getInstance();
        session.setLoop(!session.loop);
        message = session.loop ? "Repetir cola activado." : "Repetir cola desactivado.";
        redraw(0);
    }
    void onSeek(CCObject* sender) {
        auto segment = static_cast<CCNode*>(sender)->getTag();
        auto set = [segment](unsigned duration) { return static_cast<unsigned>((static_cast<double>(duration) * segment) / 19.0); };
        if (windowsSelected) {
            auto state=mr::system_media::snapshot();
            if (state->current.seek) mr::system_media::request(mr::system_media::Command::Seek,
                static_cast<int>(set(state->current.duration)),state->current.id);
        } else if (roomSelected) {
            auto& room = RoomSession::getInstance();
            if (room.duration()) room.control("seek","",set(room.duration()));
        } else if (personalSelected) {
            auto& session = PersonalSession::getInstance();
            session.seek(set(session.duration()));
        } else {
            auto& library = LocalMusic::get();
            library.seek(set(library.duration()));
        }
        redraw(0);
    }
    void onVolume(CCObject* sender) {
        auto step=static_cast<CCNode*>(sender)->getTag();
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Volume,step,mr::system_media::snapshot()->current.id);
        else setMasterVolume(masterVolume+step);
        redraw(0);
    }
    void onWindowsRefresh(CCObject*) { mr::system_media::request(mr::system_media::Command::Refresh); }
    void onRetry(CCObject*) {
        message.clear();
        if (roomSelected) RoomSession::getInstance().retry();
        if (personalSelected && PersonalSession::getInstance().failed()) PersonalSession::getInstance().toggle();
        redraw(0);
    }
    void onLeave(CCObject*) {
        RoomSession::getInstance().leave();
        if (sceneAudio == SceneAudio::Menu) GameManager::get()->playMenuMusic();
        showMode(Mode::Rooms);
    }
    CCSprite* fallbackArt = nullptr;
    CCMenuItemSpriteExtra *linkBtn = nullptr, *moreBtn = nullptr;
public:
    static bool isOpen() { return opened != nullptr; }
    static Panel* create() {
        auto panel = new Panel();
        if (panel->init()) { panel->autorelease(); return panel; }
        delete panel;
        return nullptr;
    }
    static bool toggle(CCNode* pause = nullptr) {
        if (opened) { opened->onClose(nullptr); return true; }
        if (!pause && sceneAudio == SceneAudio::Paused) {
            pause = sceneLayer<PauseLayer>(effectiveScene());
            if (!pause) return false;
        }
        if (!pause && sceneAudio != SceneAudio::Menu &&
            !(sceneAudio == SceneAudio::Editor && Mod::get()->getSettingValue<bool>("play-in-editor"))) return false;
        if (auto panel = create()) {
            opened = panel;
            if (pause) pause->addChild(panel, 10'000);
            else panel->show();
            return true;
        }
        return false;
    }
    static void closeForGameplay() { if (opened) opened->onClose(nullptr); }

    bool init() {
        using namespace mr::skin;
        if (!Popup::init(W,H)) return false;
        auto size = CCDirector::sharedDirector()->getWinSize();
        m_mainLayer->setScale(std::min({1.24f,(size.width-12.f)/W,(size.height-12.f)/H}));
        m_bgSprite->setVisible(false);
        m_closeBtn->setVisible(false);
        m_buttonMenu->setAnchorPoint({0,0});
        m_buttonMenu->setPosition({0,0});
        auto shape = CCDrawNode::create();
        m_mainLayer->addChild(shape,-3);
        rounded(shape,0,0,W,H,13,surface,border);
        rounded(shape,9,242,W-18,37,10,side);
        rounded(shape,10,63,92,172,9,side);
        rounded(shape,112,69,244,115,8,card);
        rounded(shape,365,64,130,171,9,side);
        rounded(shape,9,8,W-18,48,10,side);
        rounded(shape,236,30,28,26,12.6f,accent);
        rounded(shape,351,247,111,26,7,secondary);
        rounded(shape,354,249,22,22,6,card);
        glyph(m_mainLayer,"user",365,260,15,accent);
        brand(m_mainLayer,26,260,26);
        label(m_mainLayer,"Music Rooms",43,263,.86f,text,true);
        label(m_mainLayer,"EDGABOT  /  GEOMETRY DASH",44,250,.41f,dim,true);
        profileName = label(m_mainLayer," ",382,264,.55f,text,true);
        profileDetail = label(m_mainLayer," ",382,253,.42f,dim,true);
        label(m_mainLayer,"REPRODUCTOR",21,226,.44f,dim,true);
        section = label(m_mainLayer," ",116,180,.48f,mint,true);
        title = label(m_mainLayer," ",205,147,.99f,text,true);
        artist = label(m_mainLayer," ",205,126,.61f,dim,true);
        details = label(m_mainLayer," ",205,106,.47f,mint,true);
        notice = label(m_mainLayer," ",116,69,.45f,dim,true);
        queueTitle = label(m_mainLayer," ",373,219,.65f,text,true);
        queueCount = label(m_mainLayer," ",373,206,.43f,dim,true);
        queuePageText = label(m_mainLayer," ",430,76,.42f,dim);
        footerTrack = label(m_mainLayer," ",21,38,.61f,text,true);
        footerArtist = label(m_mainLayer," ",21,24,.44f,dim,true);
        clockLeft = label(m_mainLayer," ",139,17,.39f,dim);
        clockRight = label(m_mainLayer," ",362,17,.39f,dim);
        volumeLabel = label(m_mainLayer," ",433,27,.49f,text);
        glyph(m_mainLayer,"volume",412,43,11,dim);
        label(m_mainLayer,"VOLUMEN",439,43,.41f,dim);
        label(m_mainLayer,"F8 / Geode",335,260,.40f,dim)->setAnchorPoint({1,.5f});
        resumeName = label(m_mainLayer," ",55,96,.4f,dim);
        heroInk = CCDrawNode::create();
        rounded(heroInk,122,91,74,74,8,0x432b61);
        m_mainLayer->addChild(heroInk,-1);
        fallbackArt = brand(m_mainLayer,159,128,57);
        mainArt = CCDrawNode::create();
        seekInk = CCDrawNode::create();
        m_mainLayer->addChild(mainArt,-1);
        m_mainLayer->addChild(seekInk,1);
        input = TextInput::create(188.f,"Titulo, artista o enlace","chatFont.fnt");
        input->setPosition({208,220});
        input->setMaxCharCount(500);
        m_mainLayer->addChild(input);
        button("",478,260,23,24,menu_selector(Panel::onCloseButton),"close",true);
        button("Ajustes",271,260,53,20,menu_selector(Panel::onSettings));
        button("",406,260,109,26,menu_selector(Panel::onAccount),{},true);
        searchBtn=button("Buscar",331,220,48,20,menu_selector(Panel::onSearch));
        windowsRefreshBtn=button("Actualizar fuentes",235,220,144,20,menu_selector(Panel::onWindowsRefresh),"volume");
        modeBtn[0] = button("Local",55,211,78,22,menu_selector(Panel::onMode),"music",true,0);
        modeBtn[1] = button("Personal",55,186,78,22,menu_selector(Panel::onMode),"headphones",true,1);
        modeBtn[2] = button("Salas publicas",55,161,78,22,menu_selector(Panel::onMode),"rooms",true,2);
        modeBtn[3] = button("Windows",55,136,78,22,menu_selector(Panel::onMode),"volume",true,3);
        importBtn = button("Playlist",343,198,35,17,menu_selector(Panel::onImport));
        trackLinkBtn = button("Enlace",307,198,35,17,menu_selector(Panel::onTrackLink));
        roomLinkBtn = button("Enlace",343,198,35,17,menu_selector(Panel::onTrackLink));
        roomAddBtn = button("Encolar en sala",278,198,83,17,menu_selector(Panel::onRoomAdd),"plus");
        localFilesBtn = button("Archivos",157,198,82,17,menu_selector(Panel::onLocalFiles),"plus");
        localFolderBtn = button("Carpeta",247,198,82,17,menu_selector(Panel::onLocalFolder),"list");
        std::array<std::string,4> sources = {"Todos","YouTube","SoundCloud","Spotify"};
        for (size_t i=0; i<sources.size(); ++i)
            sourceBtn[i] = button(sources[i],134.f+i*44.f,198,42,17,menu_selector(Panel::onSource),{},true,static_cast<int>(i));
        linkBtn = button("Vincular",55,108,75,19,menu_selector(Panel::launchPair));
        copyBtn = button("Copiar codigo",55,86,75,19,menu_selector(Panel::copy));
        libraryBtn = button("Biblioteca",55,90,76,17,menu_selector(Panel::onLibrary),{},true);
        playlistsBtn = button("Playlists",55,112,76,17,menu_selector(Panel::onPlaylists),"list");
        finishAddingBtn = button("Volver a lista",55,68,75,12,menu_selector(Panel::onPlaylists));
        favoriteBtn = button("",342,179,21,19,menu_selector(Panel::onCurrentFavorite));
        nowHeart = buttonGlyph(favoriteBtn,"heart",14,text);
        nowLiked = buttonGlyph(favoriteBtn,"heart-fill",14,0xf29cd1);
        ncsBtn = button("NCS",36,72,33,17,menu_selector(Panel::onNCS));
        idBtn = button("Por ID",74,72,37,17,menu_selector(Panel::onId));
        leaveBtn = button("Salir de sala",55,86,75,19,menu_selector(Panel::onLeave));
        resumeBtn = button("Volver a sala",55,114,75,18,menu_selector(Panel::onResumeRoom));
        backBtn = button("",317,69,18,15,menu_selector(Panel::onPage),"prev",true,0);
        moreBtn = button("",339,69,18,15,menu_selector(Panel::onPage),"next",true,1);
        for (int i=0; i<3; ++i) {
            auto y = 155.f - 28.f*i;
            rowTitle[i] = label(m_mainLayer," ",139,y+4,.61f,text,true);
            rowMeta[i] = label(m_mainLayer," ",139,y-5,.44f,dim,true);
            resultGlyph[i] = glyph(m_mainLayer,"play",126,y,12,accent);
            resultBtn[i] = button("",211,y,194,23,menu_selector(Panel::onResult),{},true,i);
            itemFavorite[i] = button("",319,y,19,20,menu_selector(Panel::onItemFavorite),{},false,i);
            itemHeart[i] = buttonGlyph(itemFavorite[i],"heart",13,text);
            itemLiked[i] = buttonGlyph(itemFavorite[i],"heart-fill",13,0xf29cd1);
            appendBtn[i] = button("",344,y,18,20,menu_selector(Panel::onAppend),"plus",false,i);
        }
        for (int i=0; i<4; ++i) {
            auto y = 187.f - 27.f*i;
            queueIndex[i] = label(m_mainLayer," ",380,y,.42f,dim);
            queueGrip[i] = glyph(m_mainLayer,"list",380,y,9,accent);
            queueRow[i] = label(m_mainLayer," ",391,y+4,.53f,text,true);
            queueMeta[i] = label(m_mainLayer," ",391,y-5,.42f,dim,true);
            queueBtn[i] = button("",439,y,102,23,menu_selector(Panel::onQueue),{},true,i);
        }
        button("",395,76,20,15,menu_selector(Panel::onQueuePage),"prev",false,0);
        button("",465,76,20,15,menu_selector(Panel::onQueuePage),"next",false,1);
        if (auto drag=mr::ui::OrderDrag::create({371,119,187,27,11,395,465,76,4},{
            [this] { return !closed && m_buttonMenu->isVisible() && (code.empty() || !token.empty()) && sortableQueueSize()>1; },
            [this] { return queuePage*4; },
            [this] { return sortableQueueSize(); },
            [this](int direction) { if (direction>0) ++queuePage; else if (queuePage) --queuePage; redraw(0); },
            [this](size_t from,size_t to) {
                auto selected=mode==Mode::Local?store().active():nullptr;
                const auto moved=selected ? store().move(selected->id,from,to) : PersonalSession::getInstance().reorder(from,to);
                if (moved) { message="Orden guardado."; redraw(0); }
            }
        })) m_mainLayer->addChild(drag,90);
        previousBtn=button("Anterior",202,43,57,19,menu_selector(Panel::onPrevious),"back",true);
        playbackBtn=button("",250,43,28,27,menu_selector(Panel::onPlayPause),{},true);
        playGlyph = buttonGlyph(playbackBtn,"play",16,surface);
        pauseGlyph = buttonGlyph(playbackBtn,"pause",16,surface);
        nextBtn=button("Siguiente",298,43,58,19,menu_selector(Panel::onNext),"skip",true);
        loopBtn = button("",55,89,76,18,menu_selector(Panel::onLoop),{},true);
        repeatIcon = glyph(m_mainLayer,"loop",30,89,13,mint);
        repeatState = label(m_mainLayer," ",44,89,.43f,mint,true);
        retryBtn = button("Reintentar",367,43,54,17,menu_selector(Panel::onRetry));
        for (int i=0; i<20; ++i)
            seekBtns[i]=button("",157.f+186.f*i/19.f,18,9.8f,12,menu_selector(Panel::onSeek),{},true,i);
        volumeDownBtn=button("",409,26,20,17,menu_selector(Panel::onVolume),"minus",true,-10);
        volumeUpBtn=button("",455,26,20,17,menu_selector(Panel::onVolume),"plus",true,10);
        mode = windowsSelected?Mode::Windows:roomSelected ? Mode::Rooms : personalSelected ? Mode::Personal :
            RoomSession::getInstance().hasBookmark() ? Mode::Rooms : Mode::Local;
        windowsVisible=mode==Mode::Windows;
        if (windowsVisible) refreshPlaybackOutput();
        else {
            if (stringAt(discordProfile,"name").empty()) loadProfile();
            refreshLocal(false);
        }
        if (mode == Mode::Rooms && !roomSelected) fetchRooms();
        redraw(0);
        schedule(schedule_selector(Panel::redraw), .30f);
        return true;
    }
    void keyBackClicked() override {
        if (quickSettings && quickSettings->isVisible()) { closeSettings(); return; }
        if (playlistPane && playlistPane->isVisible()) { closePlaylists(); redraw(0); return; }
        if (!listTarget.empty()) { onPlaylists(nullptr); return; }
        Popup::keyBackClicked();
    }
    void onClose(CCObject* sender) override {
        windowsVisible=false;
        if (windowsSelected) refreshPlaybackOutput();
        closed = true;
        if (opened == this) opened = nullptr;
        Popup::onClose(sender);
    }
    void onExit() override {
        windowsVisible=false;
        if (windowsSelected) refreshPlaybackOutput();
        closed = true;
        if (opened == this) opened = nullptr;
        Popup::onExit();
    }
};

class MusicDock final : public CCNode {
    bool m_pause = false, m_expand = true;
    float m_scanIn = 0.f, m_refreshIn = 0.f;
    mr::dock::Hover m_animation;
    std::optional<mr::dock::Slot> m_slot;
    std::vector<mr::dock::Box> m_occupied;
    CCSize m_window {};
    CCMenu *m_launcherMenu = nullptr, *m_mediaMenu = nullptr;
    CCMenuItemSpriteExtra* m_launcher = nullptr;
    std::array<CCMenuItemSpriteExtra*,4> m_controls {};
    CCClippingNode* m_tray = nullptr;
    CCDrawNode *m_mask = nullptr, *m_seek = nullptr;
    CCLabelBMFont *m_title = nullptr, *m_detail = nullptr;
    CCSprite *m_cover = nullptr, *m_playIcon = nullptr, *m_pauseIcon = nullptr, *m_volumeIcon = nullptr;
    std::string m_artwork;

    static mr::dock::Box bounds(CCNode* node) {
        const auto size = node->getContentSize();
        std::array points {node->convertToWorldSpace({0,0}),node->convertToWorldSpace({size.width,0}),
            node->convertToWorldSpace({0,size.height}),node->convertToWorldSpace({size.width,size.height})};
        float left = points[0].x, bottom = points[0].y, right = left, top = bottom;
        for (auto p : points) { left = std::min(p.x,left); bottom = std::min(p.y,bottom); right = std::max(p.x,right); top = std::max(p.y,top); }
        return {left,bottom,right-left,top-bottom};
    }
    void occupied(CCNode* node, int depth) {
        if (!node || node == this || !node->isVisible() || depth < 0) return;
        auto const& id = node->getID();
        if (typeinfo_cast<CCMenuItem*>(node) || typeinfo_cast<Slider*>(node) || typeinfo_cast<CCLabelBMFont*>(node) ||
            typeinfo_cast<CCLabelTTF*>(node) || typeinfo_cast<TextInput*>(node) ||
            id == "main-title" || id == "logo" || id == "progress-bar" || id == "normal-progress-bar" || id == "practice-progress-bar") {
            auto box = bounds(node);
            if (box.w > 1.f && box.h > 1.f) m_occupied.push_back(box);
            return;
        }
        if (auto children = node->getChildren()) {
            for (auto child : CCArrayExt<CCNode*>(children)) occupied(child,depth-1);
        }
    }
    void closeTray() {
        m_animation = {};
        m_refreshIn = 0.f;
        m_tray->setVisible(false);
        m_mediaMenu->setVisible(false);
    }
    void place(CCSize size, bool expand, bool resized) {
        m_occupied.clear();
        occupied(getParent(),7);
        using namespace mr::dock;
        if (!resized && expand == m_expand && m_slot && (!expand || m_slot->tray) &&
            fits(m_slot->button,size.width,size.height,m_occupied) &&
            (!m_slot->tray || fits(m_slot->tray->box,size.width,size.height,m_occupied))) return;
        auto next = mr::dock::place(size.width,size.height,m_occupied,m_pause,expand);
        const auto sameBox = [](Box a, Box b) { return a.x==b.x && a.y==b.y && a.w==b.w && a.h==b.h; };
        const bool moved = !m_slot || !next || !sameBox(m_slot->button,next->button) ||
            m_slot->tray.has_value() != next->tray.has_value() ||
            (m_slot->tray && next->tray && !sameBox(m_slot->tray->box,next->tray->box));
        if (moved) closeTray();
        m_expand = expand;
        m_slot = next;
        m_launcher->setVisible(m_slot.has_value());
        m_launcher->setEnabled(m_slot.has_value());
        if (!m_slot) return;
        auto const& button = m_slot->button;
        m_launcher->setPosition(m_launcherMenu->convertToNodeSpace({button.x+button.w/2.f,button.y+button.h/2.f}));
        m_launcher->setScale(m_slot->scale);
        if (auto const& tray = m_slot->tray) {
            m_tray->setPosition(convertToNodeSpace({tray->box.x,tray->box.y}));
            m_tray->setScale(tray->scale);
        }
    }
    void refresh() {
        using namespace mr::skin;
        if (windowsSelected) {
            auto state=mr::system_media::snapshot();
            auto const& current=state->current;
            put(m_title,current.title.empty()?"Audio de Windows":current.title,88.f,.59f,30);
            put(m_detail,current.app.empty()?state->status:current.app,88.f,.43f,30);
            if (m_playIcon) m_playIcon->setVisible(!current.playing);
            if (m_pauseIcon) m_pauseIcon->setVisible(current.playing);
            if (m_volumeIcon) m_volumeIcon->setColor(rgb(current.volume>0 && !current.muted?accent:dim));
            auto key=fmt::format("windows:{}",static_cast<void const*>(state->art.get()));
            if (m_artwork!=key) {
                m_artwork=std::move(key);
                if (m_cover) { m_cover->removeFromParent(); m_cover=nullptr; }
                if (state->art) if (auto image=decodeImage(*state->art)) {
                    m_cover=textureSprite(image,22,22,30,30);
                    if (m_cover) m_tray->addChild(m_cover,1);
                    image->release();
                }
            }
            m_seek->clear();
            rounded(m_seek,47,7,88,2,1,0x504366);
            if (current.duration) rounded(m_seek,47,7,88*std::clamp(static_cast<float>(current.position)/current.duration,0.f,1.f),2,1,accent);
            return;
        }
        auto& shared = RoomSession::getInstance();
        auto& personal = PersonalSession::getInstance();
        auto& local = LocalMusic::get();
        auto track = roomSelected ? shared.track() : personalSelected ? personal.track() : matjson::Value();
        const bool playing = roomSelected ? shared.playing() && shared.hasAudio() : personalSelected ? personal.playing() : local.playing();
        auto name = onlineAudio() ? stringAt(track,"title") : local.name();
        auto artist = onlineAudio() ? stringAt(track,"author") : local.artist();
        auto detail = roomSelected ? shared.status() : personalSelected ? personal.status() : std::string();
        const bool normal = detail == "Audio sincronizado con la sala." || detail == "Reproduccion personal.";
        if (m_pause && sceneVolume() == 0.f) detail = "Audio silenciado en pausa";
        else if (detail.empty() || normal) detail = artist.empty() ? (roomSelected ? "Sala EdgaBot" : personalSelected ? "Modo personal" : "Biblioteca local") : std::move(artist);
        put(m_title,name.empty() ? "Music Rooms" : std::move(name),88.f,.59f,30);
        put(m_detail,std::move(detail),88.f,.43f,30);
        if (m_playIcon) m_playIcon->setVisible(!playing);
        if (m_pauseIcon) m_pauseIcon->setVisible(playing);
        if (m_volumeIcon) m_volumeIcon->setColor(rgb(masterVolume ? accent : dim));
        const auto path=onlineAudio()?std::string():local.track().path;
        auto artwork = !path.empty()?"file:"+path:token.empty()?std::string():stringAt(track,"artwork");
        if (m_cover && m_artwork != artwork) { m_cover->removeFromParent(); m_cover = nullptr; }
        m_artwork = std::move(artwork);
        if (!m_cover && !m_artwork.empty()) {
            if (auto texture = !path.empty()?localArtwork(path).cover:playerArtwork(m_artwork)) {
                m_cover = textureSprite(texture,22.f,22.f,30.f,30.f);
                if (m_cover) m_tray->addChild(m_cover,1);
            }
        }
        const auto duration = roomSelected ? shared.duration() : personalSelected ? personal.duration() : local.duration();
        const auto position = roomSelected ? shared.position() : personalSelected ? personal.position() : local.position();
        m_seek->clear();
        rounded(m_seek,47,7,88,2,1,0x504366);
        if (duration) rounded(m_seek,47,7,88*std::clamp(static_cast<float>(position)/duration,0.f,1.f),2,1,accent);
    }
    void open(CCObject*) { Panel::toggle(m_pause ? typeinfo_cast<PauseLayer*>(getParent()) : nullptr); }
    void play(CCObject*) {
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Toggle,0,mr::system_media::snapshot()->current.id);
        else if (roomSelected) {
            auto& room = RoomSession::getInstance();
            if (room.audioError()) room.retry();
            else room.control(room.playing() ? "pause" : "resume");
        } else if (personalSelected) PersonalSession::getInstance().toggle();
        else LocalMusic::get().togglePause();
        refresh();
    }
    void previous(CCObject*) {
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Previous,0,mr::system_media::snapshot()->current.id);
        else if (roomSelected) RoomSession::getInstance().control("previous");
        else if (personalSelected) PersonalSession::getInstance().previous();
        else LocalMusic::get().seek(0);
        refresh();
    }
    void next(CCObject*) {
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Next,0,mr::system_media::snapshot()->current.id);
        else if (roomSelected) RoomSession::getInstance().control("skip");
        else if (personalSelected) PersonalSession::getInstance().next();
        else LocalMusic::get().next();
        refresh();
    }
    void mute(CCObject*) {
        if (windowsSelected) mr::system_media::request(mr::system_media::Command::Mute,0,mr::system_media::snapshot()->current.id);
        else setMasterVolume(masterVolume ? 0 : lastAudibleVolume);
        refresh();
    }
    CCMenuItemSpriteExtra* addMediaButton(float x, float width, std::string_view glyph, SEL_MenuHandler action) {
        auto item = CCMenuItemSpriteExtra::create(mr::skin::button("",width,26.f,false,glyph),this,action);
        item->setPosition({x,22.f});
        m_mediaMenu->addChild(item);
        return item;
    }
    bool build(bool pause) {
        if (!CCNode::init()) return false;
        using namespace mr::skin;
        m_pause = pause;
        setID("music-dock"_spr);
        m_launcherMenu = CCMenu::create();
        m_launcherMenu->setPosition({0,0});
        m_launcher = CCMenuItemSpriteExtra::create(launcher(mr::dock::buttonSize),this,menu_selector(MusicDock::open));
        m_launcher->setID(pause ? "open-pause"_spr : "open"_spr);
        m_launcher->setVisible(false);
        m_launcherMenu->addChild(m_launcher);
        addChild(m_launcherMenu,3);

        m_mask = CCDrawNode::create();
        m_tray = CCClippingNode::create(m_mask);
        m_tray->setAnchorPoint({0,0});
        m_tray->setID("hover-player"_spr);
        addChild(m_tray,1);
        auto frame = CCDrawNode::create();
        rounded(frame,0,0,mr::dock::trayWidth,mr::dock::trayHeight,8,surface,0x604a7d);
        rounded(frame,7,7,30,30,6,0x432b61);
        m_tray->addChild(frame);
        brand(m_tray,22,22,25);
        m_title = label(m_tray,"Music Rooms",47,29,.59f,text,true,88);
        m_detail = label(m_tray," ",47,16,.43f,dim,true,88);
        m_seek = CCDrawNode::create();
        m_tray->addChild(m_seek);
        m_mediaMenu = CCMenu::create();
        m_mediaMenu->setPosition({0,0});
        m_tray->addChild(m_mediaMenu,2);
        m_controls[0] = addMediaButton(150,20,"back",menu_selector(MusicDock::previous));
        m_controls[1] = addMediaButton(176,25,{},menu_selector(MusicDock::play));
        m_controls[2] = addMediaButton(202,20,"skip",menu_selector(MusicDock::next));
        m_controls[3] = addMediaButton(226,18,{},menu_selector(MusicDock::mute));
        m_playIcon = buttonGlyph(m_controls[1],"play",13,accent);
        m_pauseIcon = buttonGlyph(m_controls[1],"pause",13,accent);
        m_volumeIcon = buttonGlyph(m_controls[3],"volume",11,accent);
        closeTray();
        schedule(schedule_selector(MusicDock::update),1.f/32.f);
        return true;
    }
public:
    static void install(CCNode* layer, bool pause) {
        if (layer->getChildByID("music-dock"_spr)) return;
        auto node = new MusicDock();
        if (!node->build(pause)) { delete node; return; }
        layer->addChild(node,100);
        node->release();
    }
    void update(float dt) override {
        const bool shown = !Panel::isOpen() && (m_pause ? sceneAudio == SceneAudio::Paused : sceneAudio == SceneAudio::Menu);
        setVisible(shown);
        if (!shown) { if (m_animation.progress || m_animation.dwell) closeTray(); return; }
        using namespace mr::dock;
        const auto size = CCDirector::sharedDirector()->getWinSize();
        const bool expand = Mod::get()->getSettingValue<bool>(m_pause ? "mini-pause" : "mini-menu");
        const bool resized = size.width != m_window.width || size.height != m_window.height;
        m_scanIn -= dt;
        if (resized || expand != m_expand || m_scanIn <= 0.f) {
            place(size,expand,resized);
            m_window = size;
            m_scanIn = .45f;
        }
        if (!m_slot || !m_slot->tray) return;
        auto const mouse = geode::cocos::getMousePos();
        const auto& tray = *m_slot->tray;
        const bool overButton = m_slot->button.contains(mouse.x,mouse.y,2.f);
        const bool overTray = tray.box.contains(mouse.x,mouse.y,3.f);
        const auto last = m_animation.progress;
        m_animation.update(dt,overButton,overTray);
        const auto progress = m_animation.progress;
        m_tray->setVisible(progress > 0.f);
        m_mediaMenu->setVisible(progress > 0.f);
        if (windowsSelected && m_animation.controlsReady()) {
            auto media=mr::system_media::snapshot();
            auto const& current=media->current;
            m_controls[0]->setEnabled(current.previous);
            m_controls[1]->setEnabled(current.playing?current.pause:current.play);
            m_controls[2]->setEnabled(current.next);
            m_controls[3]->setEnabled(current.volume>=0);
        } else for (auto item : m_controls) item->setEnabled(m_animation.controlsReady());
        if (!progress) { m_refreshIn = 0.f; return; }
        if (last != progress) {
            const auto f = progress*progress*(3.f-2.f*progress);
            const auto x0 = tray.direction == Direction::Left ? trayWidth*(1.f-f) : 0.f;
            const auto x1 = tray.direction == Direction::Right ? trayWidth*f : trayWidth;
            const auto y0 = tray.direction == Direction::Below ? trayHeight*(1.f-f) : 0.f;
            const auto y1 = tray.direction == Direction::Above ? trayHeight*f : trayHeight;
            CCPoint rect[] {{x0,y0},{x1,y0},{x1,y1},{x0,y1}};
            const ccColor4F white {1,1,1,1};
            m_mask->clear();
            m_mask->drawPolygon(rect,4,white,0.f,white);
        }
        m_refreshIn -= dt;
        if (m_refreshIn <= 0.f) { refresh(); m_refreshIn = .30f; }
    }
};
} // namespace

$on_mod(Loaded) {
    token = mr::device::restore();
    masterVolume = static_cast<int>(std::clamp<int64_t>(Mod::get()->getSavedValue<int64_t>(mr::save::masterVolume,100),0,100));
    if (masterVolume) lastAudibleVolume = masterVolume;
    auto& room = RoomSession::getInstance();
    room.restoreBookmark();
    PersonalSession::getInstance().restore(room.hasBookmark());
    SceneObserver::install();
    listenForSettingChanges<bool>("play-in-pause", [](bool) { refreshPlaybackOutput(); });
    listenForSettingChanges<bool>("play-in-editor", [](bool) { refreshPlaybackOutput(); });
    listenForSettingChanges<int64_t>("menu-volume", [](int64_t) { refreshPlaybackOutput(); });
    listenForSettingChanges<int64_t>("pause-volume", [](int64_t) { refreshPlaybackOutput(); });
    listenForSettingChanges<bool>("duck-editor-preview", [](bool) { refreshPlaybackOutput(); });
    listenForSettingChanges<bool>("windows-media", [](bool enabled) { if (!enabled) useWindowsMedia(false); });
    listenForSettingChanges<bool>("windows-scene-volume", [](bool) { refreshPlaybackOutput(); });
    listenForKeybindSettingPresses("toggle-player", [](Keybind const&, bool down, bool repeat, double) {
        if (!down || repeat) return false;
        return Panel::toggle();
    });
}

$on_game(Loaded) {
    PersonalSession::getInstance().resumeOnMenu();
}

$on_game(Exiting) {
    PersonalSession::getInstance().checkpoint();
    if (Mod::get()->saveData().isErr()) log::warn("Could not save Music Rooms playback state.");
    PersonalSession::getInstance().releaseAudio();
    RoomSession::getInstance().leave(false);
    LocalMusic::get().closeAudio();
    mr::CompleteAudio::get().stop();
    mr::local::Worker::get().stop(mr::system_media::stopOnWorker);
    MusicBus::get().shutdown();
    mr::CompleteAudio::get().cleanup();
}

class $modify(MusicRoomsMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        MusicDock::install(this,false);
        return true;
    }
};

class $modify(MusicRoomsMenuAudio, GameManager) {
    void playMenuMusic() {
        if (!LocalMusic::get().menuRequest()) GameManager::playMenuMusic();
    }
    void fadeInMenuMusic() {
        if (!LocalMusic::get().menuRequest()) GameManager::fadeInMenuMusic();
    }
};

class $modify(MusicRoomsInLevel, PlayLayer) {
#if GEODE_COMP_GD_VERSION == 22081
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
#else
    bool init(GJGameLevel* level, bool dontCreateObjects) {
#endif
        const auto previous = sceneAudio;
        Panel::closeForGameplay();
        applyScene(SceneAudio::Playing);
#if GEODE_COMP_GD_VERSION == 22081
        if (PlayLayer::init(level,useReplay,dontCreateObjects)) return true;
#else
        if (PlayLayer::init(level,dontCreateObjects)) return true;
#endif
        applyScene(previous);
        return false;
    }
    void pauseGame(bool unfocused) {
        PlayLayer::pauseGame(unfocused);
        if (m_isPaused) applyScene(SceneAudio::Paused);
    }
    void resume() {
        Panel::closeForGameplay();
        applyScene(SceneAudio::Playing);
        PlayLayer::resume();
    }
    void onExit() {
        Panel::closeForGameplay();
        PlayLayer::onExit();
    }
};

class $modify(MusicRoomsInEditor, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        const auto previous = sceneAudio;
        Panel::closeForGameplay();
        applyScene(SceneAudio::Editor);
        if (LevelEditorLayer::init(level,noUI)) return true;
        applyScene(previous);
        return false;
    }
};

class $modify(MusicRoomsInPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        applyScene(SceneAudio::Paused);
        MusicDock::install(this,true);
    }
    void onResume(CCObject* sender) {
        Panel::closeForGameplay();
        applyScene(SceneAudio::Playing);
        PauseLayer::onResume(sender);
    }
    void onQuit(CCObject* sender) {
        Panel::closeForGameplay();
        PauseLayer::onQuit(sender);
    }
};
