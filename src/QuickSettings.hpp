#pragma once

#include "Skin.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <utility>

namespace mr::ui {
using namespace geode::prelude;

class QuickSettings final : public CCNode {
    inline static constexpr std::array<char const*,7> keys {
        "play-in-pause", "play-in-editor", "duck-editor-preview", "smooth-scenes", "mini-menu", "mini-pause", "windows-media"
    };
    inline static constexpr std::array<float,7> rows {181,127,106,85,64,43,22};
    struct SwitchFace {
        CCDrawNode* track = nullptr;
        CCDrawNode* knob = nullptr;
        bool initialized = false, checked = false, enabled = false;

        void bind(CCNode* parent, float x, float y) {
            auto base = CCNode::create();
            base->setPosition({x,y});
            track = CCDrawNode::create();
            knob = CCDrawNode::create();
            base->addChild(track);
            base->addChild(knob,1);
            parent->addChild(base,1);
        }
        void set(bool on, bool available, bool animate) {
            using skin::rgba;
            if (initialized && checked == on && enabled == available) return;
            const bool slide = animate && initialized && checked != on && enabled && available;
            checked = on;
            enabled = available;
            initialized = true;

            track->clear();
            track->drawSegment({-11,0},{11,0},9.5f,rgba(!available ? 0x352c44 : on ? 0xb288ff : 0x544661));
            track->drawSegment({-11,0},{11,0},8.6f,rgba(!available ? 0x211b2b : on ? 0x8959de : 0x332a42));

            knob->clear();
            knob->drawDot({.25f,-.65f},7.25f,rgba(0x100a1a,.34f));
            knob->drawDot({0,0},6.75f,rgba(!available ? 0x82758f : on ? 0xfffaff : 0xd6c9e3));
            const CCPoint destination {on ? 10.8f : -10.8f,0.f};
            knob->stopAllActions();
            if (slide) knob->runAction(CCEaseSineOut::create(CCMoveTo::create(.14f,destination)));
            else knob->setPosition(destination);
        }
    };
    inline static constexpr float switchX = 286.f;
    std::array<SwitchFace,7> faces {};
    std::array<CCMenuItemSpriteExtra*,7> switches {};
    std::array<CCMenuItemSpriteExtra*,21> ticks {};
    CCMenu* m_menu = nullptr;
    CCLabelBMFont* m_percent = nullptr;
    CCDrawNode* m_values = nullptr;
    std::function<void()> m_close;

    CCMenuItemSpriteExtra* add(std::string title, float x, float y, float w, float h, SEL_MenuHandler action,
        int tag = 0, std::string_view icon = {}, bool quiet = false) {
        auto item = CCMenuItemSpriteExtra::create(skin::button(title,w,h,false,icon,quiet),this,action);
        item->setPosition({x,y});
        item->setTag(tag);
        m_menu->addChild(item);
        return item;
    }
    void toggle(CCObject* sender) {
        const auto i = static_cast<size_t>(static_cast<CCNode*>(sender)->getTag());
        auto mod = Mod::get();
        if (i >= keys.size() || (i == 2 && !mod->getSettingValue<bool>(keys[1]))) return;
        mod->setSettingValue<bool>(keys[i],!mod->getSettingValue<bool>(keys[i]));
        refresh(true);
    }
    void volume(CCObject* sender) {
        auto mod = Mod::get();
        if (!mod->getSettingValue<bool>(keys[0])) return;
        mod->setSettingValue<int64_t>("pause-volume",static_cast<CCNode*>(sender)->getTag()*5);
        refresh();
    }
    void dismiss(CCObject*) { if (m_close) m_close(); }

    bool build(float width, float height, std::function<void()> close) {
        if (!CCNode::init()) return false;
        using namespace skin;
        m_close = std::move(close);
        auto veil = CCDrawNode::create();
        rounded(veil,0,0,width,height,13,surface,0,.84f);
        addChild(veil);

        auto cardLayer = CCNode::create();
        cardLayer->setPosition({(width-330.f)*.5f,(height-244.f)*.5f});
        addChild(cardLayer,1);
        auto ink = CCDrawNode::create();
        rounded(ink,0,0,330,244,13,side,border);
        rounded(ink,10,146,310,48,8,card);
        rounded(ink,10,87,310,52,8,card);
        rounded(ink,10,9,310,78,8,card);
        cardLayer->addChild(ink);
        label(cardLayer,"Ajustes rapidos",19,220,.86f,text,true);
        label(cardLayer,"Los cambios se aplican al instante",20,202,.46f,dim,true);
        for (size_t i=0; i<rows.size(); ++i) {
            constexpr std::array names {"Musica durante la pausa","Musica en el editor","Bajar al oir la vista previa",
                "Fundidos de audio","Mini reproductor en el menu","Mini reproductor en pausa","Modo multimedia de Windows"};
            label(cardLayer,names[i],i == 2 ? 30.f : 20.f,rows[i],.53f,i == 2 ? dim : text,true);
        }
        label(cardLayer,"Volumen en pausa",30,157,.49f,dim,true);
        m_percent = label(cardLayer," ",282,157,.53f,text);
        m_values = CCDrawNode::create();
        cardLayer->addChild(m_values,1);

        m_menu = CCMenu::create();
        m_menu->setPosition({0,0});
        cardLayer->addChild(m_menu,2);
        add("",307,220,22,20,menu_selector(QuickSettings::dismiss),0,"close");
        for (size_t i=0; i<rows.size(); ++i) {
            faces[i].bind(cardLayer,switchX,rows[i]);
            switches[i] = add("",switchX,rows[i],56,22,menu_selector(QuickSettings::toggle),static_cast<int>(i),{},true);
        }
        for (int i=0; i<=20; ++i)
            ticks[i] = add("",146+i*5.65f,157,5.65f,18,menu_selector(QuickSettings::volume),i,{},true);
        refresh();
        return true;
    }
public:
    static QuickSettings* create(float width, float height, std::function<void()> close) {
        auto pane = new QuickSettings();
        if (!pane->build(width,height,std::move(close))) { delete pane; return nullptr; }
        pane->autorelease();
        return pane;
    }
    void refresh(bool animate = false) {
        using namespace skin;
        auto mod = Mod::get();
        m_values->clear();
        for (size_t i=0; i<keys.size(); ++i) {
            const bool enabled = i != 2 || mod->getSettingValue<bool>(keys[1]);
            const bool on = enabled && mod->getSettingValue<bool>(keys[i]);
            faces[i].set(on,enabled,animate);
            switches[i]->setEnabled(enabled);
        }
        const bool active = mod->getSettingValue<bool>(keys[0]);
        const auto gain = static_cast<float>(std::clamp<int64_t>(mod->getSettingValue<int64_t>("pause-volume"),0,100));
        m_values->drawSegment({146,157},{259,157},1.8f,rgba(active ? 0x504366 : 0x352d43));
        if (active) {
            const CCPoint tip {146.f+113.f*gain/100.f,157.f};
            if (gain > 0.f) m_values->drawSegment({146,157},tip,1.8f,rgba(accent));
            m_values->drawDot(tip,3.15f,rgba(0xf3e8ff));
        }
        put(m_percent,active ? fmt::format("{}%",static_cast<int>(gain)) : "--",28,.53f);
        for (auto item : ticks) item->setEnabled(active);
    }
};
} // namespace mr::ui
