#include "../src/DockLayout.hpp"
#include <cassert>

using namespace mr::dock;

static void check(Slot const& slot, float w, float h, std::span<Box const> obstacles) {
    assert(fits(slot.button,w,h,obstacles));
    if (slot.tray) {
        assert(fits(slot.tray->box,w,h,obstacles));
        assert(!overlaps(slot.button,slot.tray->box,cushion));
        auto const& box = slot.tray->box;
        assert(box.w >= trayWidth*.76f && box.h >= trayHeight*.76f);
        switch (slot.tray->direction) {
            case Direction::Left: assert(box.right() < slot.button.x); break;
            case Direction::Right: assert(box.x > slot.button.right()); break;
            case Direction::Above: assert(box.y > slot.button.top()); break;
            case Direction::Below: assert(box.top() < slot.button.y); break;
        }
    }
}

int main() {
    for (auto width : {320.f,426.f,568.f,760.f}) for (bool pause : {false,true}) {
        constexpr float height = 320.f;
        std::vector<Box> controls {
            {7,280,35,37},{width-44,277,40,40},{width*.27f,262,width*.46f,45},
            {10,15,86,21},{width*.29f,55,width*.42f,39},{width-112,19,100,35},
            {width*.24f,136,width*.52f,70},{12,152,35,49}
        };
        auto collapsed = place(width,height,controls,pause,false);
        assert(collapsed && !collapsed->tray);
        check(*collapsed,width,height,controls);
        auto expanded = place(width,height,controls,pause,true);
        assert(expanded && expanded->tray);
        check(*expanded,width,height,controls);
    }
    auto compact = place(160,65,{},true,true);
    assert(compact && !compact->tray);
    check(*compact,160,65,{});
    std::array full {Box {0,0,330,320}};
    assert(!place(330,320,full,true,true));
    assert(!place(20,20,{},false,false));

    Hover hover;
    hover.update(.05f,true,false);
    hover.update(.05f,true,false);
    assert(hover.progress == 0.f && !hover.controlsReady());
    for (int frame=0; frame<20; ++frame) hover.update(.02f,true,false);
    assert(hover.progress == 1.f && hover.controlsReady());
    for (int frame=0; frame<4; ++frame) hover.update(.02f,false,false);
    assert(hover.controlsReady()); // There is time to cross the gap from the icon.
    for (int frame=0; frame<30; ++frame) hover.update(.02f,false,true);
    assert(hover.controlsReady());
    for (int frame=0; frame<30; ++frame) hover.update(.02f,false,false);
    assert(!hover.controlsReady() && hover.progress == 0.f);
    for (int frame=0; frame<30; ++frame) hover.update(.02f,false,true);
    assert(!hover.controlsReady() && hover.progress == 0.f); // Hidden controls don't trigger the flyout.
}
