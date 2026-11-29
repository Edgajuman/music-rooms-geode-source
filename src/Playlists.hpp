#pragma once

#include "PlaybackSave.hpp"
#include "LocalImport.hpp"
#include "TrackOrder.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace mr::lists {
using geode::Mod;
inline constexpr std::string_view favorites = "favorites";
inline constexpr size_t maxLists = 25, maxMemberships = 2500;
inline std::string field(matjson::Value const& item,std::string_view key) {
    return item.get<std::string>(key).unwrapOrDefault();
}
inline std::string key(int song) { return "local:"+std::to_string(song); }
inline matjson::Value localTrack(int song,std::string const& title,std::string const& author) {
    if (!song) return {};
    auto item = matjson::Value::object();
    item["key"] = key(song);
    item["songId"] = static_cast<int64_t>(song);
    item["title"] = mr::save::limit(title,880);
    item["author"] = mr::save::limit(author,480);
    return item;
}
inline std::string cleanName(std::string name) {
    std::erase_if(name,[](unsigned char c) { return c < 32 || c == 127; });
    auto first = name.find_first_not_of(' '), last = name.find_last_not_of(' ');
    return first == std::string::npos ? std::string() : mr::save::limit(name.substr(first,last-first+1),112);
}

struct List {
    std::string id, name;
    std::vector<matjson::Value> tracks;
    bool shuffle = false, loop = true;
    unsigned revision = 0;
};

class Shelf {
    bool m_local;
    std::vector<List> m_lists { List {std::string(favorites),"Favoritos",{},false,true,0} };
    std::string m_active;
    unsigned m_counter = 0;
    size_t m_items = 0;

    std::string_view storage() const { return m_local ? "local-playlists-v1" : "personal-playlists-v1"; }
    matjson::Value clean(matjson::Value const& item) const {
        if (!m_local) return mr::save::track(item);
        const auto song = item.get<int64_t>("songId").unwrapOrDefault();
        if (song < std::numeric_limits<int>::min() || song > std::numeric_limits<int>::max() || !song ||
            (song < -26 && !mr::local::externalId(static_cast<int>(song)))) return {};
        return localTrack(static_cast<int>(song),field(item,"title"),field(item,"author"));
    }
    void save() const {
        auto payload = matjson::Value::object();
        auto folders = matjson::Value::array();
        for (auto const& list : m_lists) {
            auto data = matjson::Value::object(), tracks = matjson::Value::array();
            data["id"] = list.id;
            data["name"] = list.name;
            data["shuffle"] = list.shuffle;
            data["loop"] = list.loop;
            for (auto const& item : list.tracks) tracks.push(item);
            data["tracks"] = std::move(tracks);
            folders.push(std::move(data));
        }
        payload["lists"] = std::move(folders);
        payload["active"] = m_active;
        payload["counter"] = static_cast<int64_t>(m_counter);
        Mod::get()->setSavedValue(storage(),payload);
    }
    void load() {
        auto payload = Mod::get()->getSavedValue<matjson::Value>(storage());
        auto folders = payload.get<matjson::Value>("lists").unwrapOrDefault().asArray().unwrapOrDefault();
        m_counter = static_cast<unsigned>(std::clamp<int64_t>(payload.get<int64_t>("counter").unwrapOrDefault(),0,1'000'000));
        for (auto const& data : folders) {
            auto id = field(data,"id");
            const auto isFavorite = id == favorites;
            if (!isFavorite && (!id.starts_with("list-") || id.size() > 20 ||
                !std::ranges::all_of(std::string_view(id).substr(5),[](char c) { return c >= '0' && c <= '9'; }) ||
                m_lists.size() >= maxLists || find(id))) continue;
            List list {id,isFavorite ? "Favoritos" : cleanName(field(data,"name")),{},
                data.get<bool>("shuffle").unwrapOrDefault(),data.get<bool>("loop").unwrapOr(true),0};
            if (list.name.empty() || (isFavorite && !m_lists.front().tracks.empty())) continue;
            auto items = data.get<matjson::Value>("tracks").unwrapOrDefault().asArray().unwrapOrDefault();
            for (auto const& item : items) {
                if (list.tracks.size() >= mr::save::queueLimit || m_items >= maxMemberships) break;
                auto track = clean(item);
                auto trackKey = field(track,"key");
                if (trackKey.empty() || contains(list,trackKey)) continue;
                list.tracks.push_back(std::move(track));
                ++m_items;
            }
            if (isFavorite) m_lists.front() = std::move(list);
            else m_lists.push_back(std::move(list));
        }
        auto saved = field(payload,"active");
        if (find(saved)) m_active = std::move(saved);
    }
    explicit Shelf(bool local) : m_local(local) { load(); }
public:
    static Shelf& get(bool local) {
        if (local) { static auto* shelf = new Shelf(true); return *shelf; }
        static auto* shelf = new Shelf(false);
        return *shelf;
    }
    static bool contains(List const& list,std::string_view key) {
        return std::ranges::any_of(list.tracks,[&](auto const& item) { return field(item,"key") == key; });
    }
    std::vector<List> const& all() const { return m_lists; }
    List* find(std::string_view id) {
        auto i = std::ranges::find_if(m_lists,[&](auto const& list) { return list.id==id; });
        return i == m_lists.end() ? nullptr : &*i;
    }
    List* active() { return find(m_active); }
    bool activate(std::string id) {
        if (!id.empty() && !find(id)) return false;
        if (m_active != id) { m_active = std::move(id); save(); }
        return true;
    }
    std::string create(std::string name) {
        name = cleanName(std::move(name));
        if (name.empty() || m_lists.size() >= maxLists || std::ranges::find(m_lists,name,&List::name) != m_lists.end()) return {};
        std::string id;
        do { id = "list-"+std::to_string(++m_counter); } while (find(id));
        m_lists.push_back(List {id,std::move(name),{},false,true,0});
        save();
        return id;
    }
    bool rename(std::string_view id,std::string name) {
        auto list = find(id);
        name = cleanName(std::move(name));
        if (!list || id == favorites || name.empty()) return false;
        if (list->name == name) return true;
        if (std::ranges::find(m_lists,name,&List::name) != m_lists.end()) return false;
        list->name = std::move(name);
        save();
        return true;
    }
    bool erase(std::string_view id) {
        auto i = std::ranges::find_if(m_lists,[&](auto const& list) { return list.id==id; });
        if (i == m_lists.end() || id == favorites) return false;
        if (m_active == id) m_active.clear();
        m_items -= i->tracks.size();
        m_lists.erase(i);
        save();
        return true;
    }
    void order(std::string_view id,bool shuffle,bool loop) {
        if (auto list = find(id); list && (list->shuffle != shuffle || list->loop != loop)) {
            if (list->shuffle != shuffle) ++list->revision;
            list->shuffle = shuffle;
            list->loop = loop;
            save();
        }
    }
    size_t add(std::string_view id,std::vector<matjson::Value> const& items) {
        auto list = find(id);
        if (!list) return 0;
        size_t added = 0;
        for (auto const& item : items) {
            if (list->tracks.size() >= mr::save::queueLimit || m_items >= maxMemberships) break;
            auto entry = clean(item);
            auto trackKey = field(entry,"key");
            if (trackKey.empty() || contains(*list,trackKey)) continue;
            list->tracks.push_back(std::move(entry));
            ++m_items;
            ++added;
        }
        if (added) { ++list->revision; save(); }
        return added;
    }
    bool move(std::string_view id,size_t from,size_t to) {
        auto list=find(id);
        if (!list || !mr::order::move(list->tracks,from,to)) return false;
        ++list->revision;
        save();
        return true;
    }
    bool remove(std::string_view id,std::string_view track) {
        auto list = find(id);
        if (!list || track.empty()) return false;
        auto count = std::erase_if(list->tracks,[&](auto const& item) { return field(item,"key") == track; });
        if (!count) return false;
        m_items -= count;
        ++list->revision;
        save();
        return true;
    }
    bool liked(std::string_view track) const { return contains(m_lists.front(),track); }
    bool toggleFavorite(matjson::Value const& item) {
        auto track = field(item,"key");
        if (liked(track)) return remove(favorites,track);
        return add(favorites,{item}) != 0;
    }
};
} // namespace mr::lists
