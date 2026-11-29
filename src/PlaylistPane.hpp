#pragma once

#include "GeodeCompat.hpp"
#include "OrderDrag.hpp"
#include "Playlists.hpp"
#include "Skin.hpp"
#include <Geode/ui/TextInput.hpp>
#include <array>
#include <functional>

namespace mr::ui {
using namespace geode::prelude;

class PlaylistPane final : public CCNode {
public:
    struct Actions {
        std::function<bool(std::string const&,std::string const&)> listen;
        std::function<void(std::string const&)> addTracks;
        std::function<void()> stop,close;
    };
private:
    static constexpr size_t folderCount = 5, trackCount = 4;
    mr::lists::Shelf* m_shelf = nullptr;
    Actions m_actions;
    std::string m_id = std::string(mr::lists::favorites), m_message;
    size_t m_page = 0, m_trackPage = 0;
    CCMenu* m_menu = nullptr;
    TextInput* m_name = nullptr;
    CCDrawNode* m_ink = nullptr;
    CCSprite* m_favoriteIcon = nullptr;
    CCLabelBMFont *m_title = nullptr, *m_count = nullptr, *m_status = nullptr, *m_foldersPage = nullptr, *m_tracksPage = nullptr,
        *m_shuffle = nullptr,*m_loop = nullptr;
    CCMenuItemSpriteExtra *m_rename = nullptr,*m_delete = nullptr,*m_listen = nullptr,*m_stop = nullptr;
    std::array<CCMenuItemSpriteExtra*,folderCount> m_folderButtons {};
    std::array<CCMenuItemSpriteExtra*,trackCount> m_tracks {},m_remove {};
    std::array<CCLabelBMFont*,folderCount> m_folderLabels {};
    std::array<CCLabelBMFont*,trackCount> m_trackTitle {},m_artist {};
    std::array<CCSprite*,trackCount> m_grips {};

    mr::lists::List* list() const { return m_shelf->find(m_id); }
    static void show(CCMenuItemSpriteExtra* item,bool visible) { item->setVisible(visible); item->setEnabled(visible); }
    static int tag(CCObject* obj) { return static_cast<CCNode*>(obj)->getTag(); }
    CCMenuItemSpriteExtra* button(std::string title,float x,float y,float w,float h,SEL_MenuHandler handler,
        int index=0,std::string_view glyph={},bool quiet=false) {
        auto result = CCMenuItemSpriteExtra::create(skin::button(title,w,h,false,glyph,quiet),this,handler);
        result->setTag(index);
        result->setPosition({x,y});
        m_menu->addChild(result);
        return result;
    }
    void pick(std::string id) {
        m_id = std::move(id);
        m_trackPage = 0;
        m_message.clear();
        if (auto selected=list()) m_name->setString(selected->id == mr::lists::favorites ? "" : selected->name);
        refresh();
    }
    void folder(CCObject* sender) {
        auto index = m_page*folderCount+static_cast<size_t>(tag(sender));
        if (index < m_shelf->all().size()) pick(m_shelf->all()[index].id);
    }
    void newList(CCObject*) {
        auto id = m_shelf->create(m_name->getString());
        if (id.empty()) { m_message = "Escribe un nombre distinto. Maximo 24 listas propias."; refresh(); return; }
        m_page = (m_shelf->all().size()-1)/folderCount;
        pick(std::move(id));
    }
    void rename(CCObject*) {
        m_message = m_shelf->rename(m_id,m_name->getString()) ? "Nombre guardado." : "El nombre esta vacio o ya existe.";
        refresh();
    }
    void removeList(CCObject*) {
        if (!list() || m_id==mr::lists::favorites) return;
        auto popup = geode::createQuickPopup("Eliminar playlist","Solo se elimina la lista. Tus archivos y favoritos se conservan.",
            "Cancelar","Eliminar",[self=Ref(this),id=m_id](auto,bool confirmed) {
                if (!confirmed || !self->getParent()) return;
                if (auto active=self->m_shelf->active(); active && active->id==id && self->m_actions.stop) self->m_actions.stop();
                self->m_shelf->erase(id);
                self->m_page = 0;
                self->pick(std::string(mr::lists::favorites));
            },false);
        if (popup) {
            // The pane lives inside the scaled player, but Geode's dialog needs screen coordinates.
            if (auto root=getParent(); root && root->getParent()) root->getParent()->addChild(popup,1000);
        }
    }
    void listen(std::string const& track = {}) {
        if (!list() || list()->tracks.empty()) { m_message = "Anade al menos una pista a esta lista."; refresh(); return; }
        m_message = m_actions.listen && m_actions.listen(m_id,track) ? "Lista activa: solo se reproduciran estas pistas." : "Comprueba la vinculacion o los archivos locales.";
        refresh();
    }
    void playAll(CCObject*) { listen(); }
    void playRow(CCObject* sender) {
        auto selected = list();
        const auto i = m_trackPage*trackCount+static_cast<size_t>(tag(sender));
        if (selected && i<selected->tracks.size()) listen(mr::lists::field(selected->tracks[i],"key"));
    }
    void removeRow(CCObject* sender) {
        auto selected = list();
        const auto i = m_trackPage*trackCount+static_cast<size_t>(tag(sender));
        if (selected && i<selected->tracks.size()) {
            m_shelf->remove(m_id,mr::lists::field(selected->tracks[i],"key"));
            m_message = "Pista retirada de la lista.";
            refresh();
        }
    }
    void addTracks(CCObject*) { if (list() && m_actions.addTracks) m_actions.addTracks(m_id); }
    void stop(CCObject*) { if (m_actions.stop) m_actions.stop(); m_message = "Lista desactivada."; refresh(); }
    void order(CCObject* sender) {
        if (auto selected=list()) m_shelf->order(m_id,tag(sender) ? selected->shuffle : !selected->shuffle,
            tag(sender) ? !selected->loop : selected->loop);
        refresh();
    }
    void pages(CCObject* sender) {
        auto code = tag(sender);
        auto& page = code < 2 ? m_page : m_trackPage;
        if (code%2) ++page;
        else if (page) --page;
        refresh();
    }
    void close(CCObject*) { blur(); if (m_actions.close) m_actions.close(); }

    bool build(float width,float height,bool local,mr::lists::Shelf& shelf,Actions actions) {
        if (!CCNode::init()) return false;
        using namespace skin;
        m_shelf = &shelf;
        m_actions = std::move(actions);
        auto veil = CCDrawNode::create();
        rounded(veil,0,0,width,height,13,surface,0,.86f);
        addChild(veil);
        auto cardLayer = CCNode::create();
        cardLayer->setPosition({(width-474)*.5f,(height-248)*.5f});
        addChild(cardLayer,1);
        auto chrome = CCDrawNode::create();
        rounded(chrome,0,0,474,248,13,side,border);
        rounded(chrome,9,62,139,142,8,card);
        rounded(chrome,156,61,309,143,8,card);
        cardLayer->addChild(chrome);
        label(cardLayer,local ? "Playlists locales" : "Playlists personales",16,228,.82f,text,true);
        label(cardLayer,local ? "Biblioteca descargada" : "YouTube / Spotify / SoundCloud",17,213,.43f,dim,true);
        m_title = label(cardLayer," ",168,188,.68f,text,true);
        m_count = label(cardLayer," ",449,188,.43f,mint); m_count->setAnchorPoint({1,.5f});
        m_status = label(cardLayer," ",163,12,.44f,dim,true);
        m_foldersPage = label(cardLayer," ",78,71,.42f,dim);
        m_tracksPage = label(cardLayer," ",320,72,.42f,dim);
        m_ink = CCDrawNode::create(); cardLayer->addChild(m_ink);
        m_menu = CCMenu::create(); m_menu->setPosition({0,0}); cardLayer->addChild(m_menu,2);
        button("",450,226,22,20,menu_selector(PlaylistPane::close),0,"close");
        for (size_t i=0;i<folderCount;++i) {
            float y = 189-i*24.f;
            m_folderLabels[i] = label(cardLayer," ",34,y,.51f,text,true);
            m_folderButtons[i] = button("",78,y,129,20,menu_selector(PlaylistPane::folder),static_cast<int>(i),{},true);
        }
        m_favoriteIcon=glyph(cardLayer,"heart",21,189,12,accent);
        for (size_t i=0;i<trackCount;++i) {
            auto y = 164-i*25.f;
            m_grips[i] = glyph(cardLayer,"list",173,y,9,accent);
            m_trackTitle[i] = label(cardLayer," ",186,y+3,.53f,text,true);
            m_artist[i] = label(cardLayer," ",186,y-6,.41f,dim,true);
            m_tracks[i] = button("",309,y,254,21,menu_selector(PlaylistPane::playRow),static_cast<int>(i),{},true);
            m_remove[i] = button("",449,y,18,18,menu_selector(PlaylistPane::removeRow),static_cast<int>(i),"minus");
        }
        button("",29,71,20,13,menu_selector(PlaylistPane::pages),0,"prev",true);
        button("",127,71,20,13,menu_selector(PlaylistPane::pages),1,"next",true);
        button("",280,72,22,13,menu_selector(PlaylistPane::pages),2,"prev",true);
        button("",360,72,22,13,menu_selector(PlaylistPane::pages),3,"next",true);
        m_name = TextInput::create(135.f,"Nombre de la lista","chatFont.fnt");
        m_name->setMaxCharCount(38); m_name->setPosition({78,45}); cardLayer->addChild(m_name,3);
        button("Nueva",28,18,38,17,menu_selector(PlaylistPane::newList));
        m_rename=button("Renombrar",78,18,54,17,menu_selector(PlaylistPane::rename));
        m_delete=button("Quitar",129,18,42,17,menu_selector(PlaylistPane::removeList));
        m_listen=button("Escuchar",196,43,70,20,menu_selector(PlaylistPane::playAll),0,"play");
        button("Anadir",267,43,62,20,menu_selector(PlaylistPane::addTracks),0,"plus");
        button("",335,43,62,20,menu_selector(PlaylistPane::order),0,{},true);
        button("",403,43,59,20,menu_selector(PlaylistPane::order),1,{},true);
        glyph(cardLayer,"shuffle",310,44,11,dim);
        glyph(cardLayer,"loop",380,44,11,dim);
        m_shuffle=label(cardLayer," ",342,43,.40f,dim);
        m_loop=label(cardLayer," ",409,43,.40f,dim);
        m_stop=button("",447,43,20,20,menu_selector(PlaylistPane::stop),0,"close");
        if (auto drag=OrderDrag::create({164,272,164,25,10,280,360,72,trackCount},{
            [this] { return list() && list()->tracks.size()>1; },
            [this] { return m_trackPage*trackCount; },
            [this] { auto selected=list(); return selected?selected->tracks.size():size_t{}; },
            [this](int direction) { if (direction>0) ++m_trackPage; else if (m_trackPage) --m_trackPage; refresh(); },
            [this](size_t from,size_t to) {
                if (m_shelf->move(m_id,from,to)) { m_message="Orden guardado."; refresh(); }
            }
        })) cardLayer->addChild(drag,4);
        open();
        return true;
    }
public:
    static PlaylistPane* create(float width,float height,bool local,mr::lists::Shelf& shelf,Actions actions) {
        auto pane = new PlaylistPane();
        if (!pane->build(width,height,local,shelf,std::move(actions))) { delete pane; return nullptr; }
        pane->autorelease(); return pane;
    }
    void open(std::string id = {}) {
        if (id.empty()) if (auto active=m_shelf->active()) id=active->id;
        if (id.empty() || !m_shelf->find(id)) id=m_id;
        if (!m_shelf->find(id)) id=std::string(mr::lists::favorites);
        auto const& all=m_shelf->all();
        auto at=std::ranges::find_if(all,[&](auto const& item) { return item.id==id; });
        m_page=static_cast<size_t>(at-all.begin())/folderCount;
        pick(std::move(id));
    }
    void blur() { mr::compat::blur(m_name); }
    void inform(std::string message) { m_message=std::move(message); refresh(); }
    void refresh() {
        using namespace skin;
        auto const& shelf=m_shelf->all();
        if (m_page*folderCount>=shelf.size()) m_page=(shelf.size()-1)/folderCount;
        auto selected=list();
        if (!selected) { m_id=std::string(mr::lists::favorites); selected=list(); }
        const auto total=selected->tracks.size();
        if (m_trackPage*trackCount>=total) m_trackPage=total ? (total-1)/trackCount : 0;
        auto active=m_shelf->active();
        if (m_favoriteIcon) m_favoriteIcon->setVisible(m_page==0);
        m_ink->clear();
        rounded(m_ink,304,33,62,20,6,selected->shuffle?0x46325e:secondary);
        rounded(m_ink,373,33,59,20,6,selected->loop?0x46325e:secondary);
        for (size_t i=0;i<folderCount;++i) {
            auto j=m_page*folderCount+i;
            bool exists=j<shelf.size(); show(m_folderButtons[i],exists); m_folderLabels[i]->setVisible(exists);
            if (!exists) continue;
            auto const& row=shelf[j];
            rounded(m_ink,13,179-i*24.f,131,20,5,row.id==m_id?0x422f59:side);
            put(m_folderLabels[i],row.name,104,.51f,25);
            m_folderLabels[i]->setColor(rgb(active&&row.id==active->id?mint:text));
        }
        for (size_t i=0;i<trackCount;++i) {
            auto j=m_trackPage*trackCount+i;
            bool exists=j<total; show(m_tracks[i],exists); show(m_remove[i],exists);
            m_trackTitle[i]->setVisible(exists); m_artist[i]->setVisible(exists);
            if (m_grips[i]) m_grips[i]->setVisible(exists && selected->tracks.size()>1);
            if (!exists) continue;
            rounded(m_ink,164,153-i*25.f,273,22,5,side);
            auto const& item=selected->tracks[j];
            put(m_trackTitle[i],mr::lists::field(item,"title"),243,.53f,62);
            put(m_artist[i],mr::lists::field(item,"author"),243,.41f,55);
        }
        show(m_rename,m_id!=mr::lists::favorites); show(m_delete,m_id!=mr::lists::favorites);
        m_listen->setEnabled(total!=0);
        show(m_stop,active!=nullptr);
        put(m_title,selected->name,198,.68f,36);
        put(m_count,active&&active->id==m_id?fmt::format("Activa / {}",total):fmt::format("{} pistas",total),100,.43f);
        put(m_shuffle,selected->shuffle?"Mezcla: SI":"Mezcla: NO",47,.4f);
        put(m_loop,selected->loop?"Bucle: SI":"Bucle: NO",41,.4f);
        put(m_foldersPage,fmt::format("{} / {}",m_page+1,(shelf.size()+folderCount-1)/folderCount),37,.42f);
        put(m_tracksPage,total?fmt::format("{} / {}",m_trackPage+1,(total+trackCount-1)/trackCount):"--",42,.42f);
        put(m_status,m_message.empty()?(total>1?"Arrastra por el icono; mantenlo sobre una flecha para cambiar de pagina.":
            total?"Pulsa la pista para empezar.":"Anade pistas o marca un corazon en el reproductor."):m_message,296,.44f,105);
    }
};
} // namespace mr::ui
