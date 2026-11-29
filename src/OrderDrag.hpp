#pragma once

#include "Skin.hpp"
#include <functional>
#include <optional>

namespace mr::ui {
using namespace geode::prelude;

class OrderDrag final : public CCLayer {
public:
    struct Layout { float x,width,firstY,step,halfHeight,prevX,nextX,arrowY; size_t rows; };
    struct Actions {
        std::function<bool()> enabled;
        std::function<size_t()> start, size;
        std::function<void(int)> page;
        std::function<void(size_t,size_t)> place;
    };
private:
    Layout m_layout {};
    Actions m_actions;
    CCDrawNode* m_ink = nullptr;
    std::optional<size_t> m_grab, m_drop;
    CCPoint m_last {};
    float m_wait = 0;
    int m_direction = 0;

    bool available() {
        for (auto node=static_cast<CCNode*>(this);node;node=node->getParent())
            if (!node->isVisible()) return false;
        return m_actions.enabled();
    }
    std::optional<size_t> row(CCPoint point,bool handle) const {
        auto const& g=m_layout;
        if (point.x<g.x || point.x>g.x+(handle?15.f:g.width)) return {};
        auto start=m_actions.start(), size=m_actions.size();
        for (size_t i=0;i<g.rows && start+i<size;++i)
            if (std::abs(point.y-(g.firstY-i*g.step))<=g.halfHeight) return start+i;
        return {};
    }
    int arrow(CCPoint point) const {
        if (std::abs(point.y-m_layout.arrowY)>9.f) return 0;
        if (std::abs(point.x-m_layout.prevX)<=12.f && m_actions.start()>0) return -1;
        if (std::abs(point.x-m_layout.nextX)<=12.f && m_actions.start()+m_layout.rows<m_actions.size()) return 1;
        return 0;
    }
    void paint() {
        m_ink->clear();
        if (!m_grab || !m_drop) return;
        const auto start=m_actions.start();
        if (*m_drop<start || *m_drop>=start+m_layout.rows) return;
        const auto y=m_layout.firstY-(*m_drop-start)*m_layout.step;
        auto const& g=m_layout;
        skin::rounded(m_ink,g.x,y-g.halfHeight,g.width,g.halfHeight*2,4,0x623f8a,skin::accent,.30f);
        const auto line=*m_drop>*m_grab ? y-g.halfHeight : y+g.halfHeight-1.6f;
        skin::rounded(m_ink,g.x+2,line,g.width-4,1.6f,.8f,skin::accent);
    }
    void updateDrop() {
        auto direction=arrow(m_last);
        if (direction!=m_direction) { m_wait=0; m_direction=direction; }
        m_drop=row(m_last,false);
        paint();
    }
    void clearDrag() {
        m_grab.reset(); m_drop.reset(); m_wait=0; m_direction=0; m_ink->clear();
    }
public:
    static OrderDrag* create(Layout layout,Actions actions) {
        auto node=new OrderDrag();
        if (!node->init()) { delete node; return nullptr; }
        node->m_layout=layout;
        node->m_actions=std::move(actions);
        node->m_ink=CCDrawNode::create();
        node->addChild(node->m_ink);
        node->setTouchMode(kCCTouchesOneByOne);
        node->setTouchPriority(-180);
        node->setTouchEnabled(true);
        node->scheduleUpdate();
        node->autorelease();
        return node;
    }
    bool ccTouchBegan(CCTouch* touch,CCEvent*) override {
        if (m_grab || !available()) return false;
        m_last=convertToNodeSpace(touch->getLocation());
        m_grab=row(m_last,true);
        if (!m_grab) return false;
        updateDrop();
        return true;
    }
    void ccTouchMoved(CCTouch* touch,CCEvent*) override {
        if (!m_grab) return;
        m_last=convertToNodeSpace(touch->getLocation());
        updateDrop();
    }
    void ccTouchEnded(CCTouch* touch,CCEvent*) override {
        const auto grab=m_grab;
        const auto drop=available()?row(convertToNodeSpace(touch->getLocation()),false):std::nullopt;
        clearDrag();
        if (grab && drop && *grab!=*drop) m_actions.place(*grab,*drop);
    }
    void ccTouchCancelled(CCTouch*,CCEvent*) override { clearDrag(); }
    void update(float dt) override {
        if (!m_grab) return;
        if (!available()) { clearDrag(); return; }
        if (!m_direction) return;
        m_wait+=dt;
        if (m_wait<.48f) return;
        m_actions.page(m_direction);
        updateDrop();
        m_wait=0;
    }
};
}
