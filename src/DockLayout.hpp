#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <span>
#include <vector>

namespace mr::dock {
struct Box {
    float x, y, w, h;
    float right() const { return x+w; }
    float top() const { return y+h; }
    bool contains(float px, float py, float pad = 0.f) const {
        return px >= x-pad && py >= y-pad && px <= right()+pad && py <= top()+pad;
    }
};
inline constexpr float buttonSize = 30.f, trayWidth = 239.f, trayHeight = 44.f;
inline constexpr float margin = 8.f, gap = 5.f, cushion = 3.5f;
enum class Direction { Left, Right, Above, Below };
struct Tray { Box box; Direction direction; float scale; };
struct Slot { Box button; float scale; std::optional<Tray> tray; };

struct Hover {
    float dwell = 0.f, grace = 0.f, progress = 0.f;
    bool opening = false;
    void update(float dt, bool button, bool panel) {
        const auto step = std::clamp(dt,0.f,.05f);
        if (button) dwell = std::min(.14f,dwell+step);
        else if (!progress) dwell = 0.f;
        if (button || (progress && panel)) grace = .21f;
        else grace = std::max(0.f,grace-step);
        opening = dwell >= .14f && grace > 0.f;
        progress = std::clamp(progress+(opening ? step/.20f : -step/.15f),0.f,1.f);
        if (!progress && !button) dwell = 0.f;
    }
    bool controlsReady() const { return opening && progress >= .92f; }
};

inline bool overlaps(Box a, Box b, float pad = 0.f) {
    return a.x < b.right()+pad && a.right()+pad > b.x && a.y < b.top()+pad && a.top()+pad > b.y;
}
inline bool fits(Box b, float width, float height, std::span<Box const> occupied) {
    if (b.x < margin-.01f || b.y < margin-.01f || b.right() > width-margin+.01f || b.top() > height-margin+.01f) return false;
    return std::ranges::none_of(occupied,[&](auto other) { return overlaps(b,other,cushion); });
}

inline std::optional<Tray> extension(Box button, float scale, float width, float height, std::span<Box const> occupied) {
    const auto hasLeft = button.x+button.w/2.f >= width/2.f;
    const auto hasTop = button.y+button.h/2.f >= height/2.f;
    const std::array directions {hasLeft ? Direction::Left : Direction::Right, hasLeft ? Direction::Right : Direction::Left,
        hasTop ? Direction::Below : Direction::Above, hasTop ? Direction::Above : Direction::Below};
    for (auto s : { scale, std::min(scale,.78f) }) {
        const auto w = trayWidth*s, h = trayHeight*s;
        if (w > width-2*margin || h > height-2*margin) continue;
        const auto x = std::clamp(button.x+(button.w-w)/2.f,margin,width-margin-w);
        const auto y = std::clamp(button.y+(button.h-h)/2.f,margin,height-margin-h);
        for (auto dir : directions) {
            Box box {
                dir == Direction::Left ? button.x-gap-w : dir == Direction::Right ? button.right()+gap : x,
                dir == Direction::Below ? button.y-gap-h : dir == Direction::Above ? button.top()+gap : y,
                w,h
            };
            if (fits(box,width,height,occupied)) return Tray {box,dir,s};
        }
    }
    return {};
}

inline std::optional<Slot> place(float width, float height, std::span<Box const> occupied, bool pause, bool expand) {
    if (!std::isfinite(width) || !std::isfinite(height)) return {};
    auto scale = std::clamp(std::min(width/465.f,height/320.f),.76f,1.f);
    const auto size = buttonSize*scale;
    if (width < size+2*margin || height < size+2*margin) return {};
    auto right = width-margin-size, top = height-margin-size;
    const auto first = pause ? margin : right, second = pause ? right : margin;
    std::vector<Box> candidates {
        {first,top,size,size},{second,top,size,size},
        {first,margin,size,size},{second,margin,size,size},
    };
    for (int i=1; i<=12; ++i) {
        auto y = std::lerp(top,margin,i/13.f);
        auto x = std::lerp(first,second,i/13.f);
        candidates.push_back({first,y,size,size});
        candidates.push_back({second,y,size,size});
        candidates.push_back({x,top,size,size});
        candidates.push_back({x,margin,size,size});
    }
    std::optional<Slot> fallback;
    for (auto p : candidates) {
        if (!fits(p,width,height,occupied)) continue;
        if (!expand) return Slot {p,scale,{}};
        if (auto next = extension(p,scale,width,height,occupied)) return Slot {p,scale,next};
        if (!fallback) fallback = Slot {p,scale,{}};
    }
    return fallback;
}
} // namespace mr::dock
