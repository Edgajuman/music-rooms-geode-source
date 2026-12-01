#pragma once
#include <Geode/Geode.hpp>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

namespace mr::skin {
using namespace geode::prelude;
inline constexpr unsigned surface = 0x110e1b, side = 0x171222, card = 0x1e172b, border = 0x332843;
inline constexpr unsigned accent = 0xb085ff, secondary = 0x262035, text = 0xf8f2ff, dim = 0xb4a8c6, mint = 0x84e9d2;
inline ccColor4F rgba(unsigned hex, float a = 1.f) {
    return { ((hex >> 16) & 255) / 255.f, ((hex >> 8) & 255) / 255.f, (hex & 255) / 255.f, a };
}
inline ccColor3B rgb(unsigned hex) {
    return {static_cast<GLubyte>(hex >> 16), static_cast<GLubyte>(hex >> 8), static_cast<GLubyte>(hex)};
}
inline void rounded(CCDrawNode* node, float x, float y, float w, float h, float radius, unsigned fill, unsigned stroke = 0, float alpha = 1.f) {
    if (w <= 0 || h <= 0) return;
    auto r = std::min({radius, w/2.f, h/2.f});
    CCPoint centers[] = {{x + w-r, y+r}, {x+w-r, y+h-r}, {x+r, y+h-r}, {x+r, y+r}};
    std::vector<CCPoint> points;
    points.reserve(28);
    for (int q = 0; q < 4; ++q) for (int step = 0; step <= 6; ++step) {
        const auto t = ((q - 1) + step / 6.f) * std::numbers::pi_v<float> / 2.f;
        points.emplace_back(centers[q].x + std::cos(t)*r, centers[q].y + std::sin(t)*r);
    }
    node->drawPolygon(points.data(), static_cast<unsigned>(points.size()), rgba(fill, alpha),
        stroke ? .55f : 0.f, rgba(stroke, stroke ? .95f : 0.f));
}
inline CCLabelBMFont* label(CCNode* root, std::string const& value, float x, float y, float scale,
    unsigned color = text, bool left = false, float maxWidth = 0.f) {
    auto word = CCLabelBMFont::create(value.c_str(), "chatFont.fnt");
    if (left) word->setAnchorPoint({0.f, .5f});
    word->setColor(rgb(color));
    word->setPosition({x,y});
    if (maxWidth > 0) word->limitLabelWidth(maxWidth, scale, scale*.55f);
    else word->setScale(scale);
    root->addChild(word);
    return word;
}
inline void put(CCLabelBMFont* label, std::string value, float width, float scale, size_t maxChars = 52) {
    size_t chars = 0;
    for (size_t i=0; i<value.size(); ++i) {
        const auto c = static_cast<unsigned char>(value[i]);
        if ((c & 0xc0) != 0x80 && chars++ == maxChars) { value.replace(i,std::string::npos,"..."); break; }
        if (c < 0x20) value[i] = ' ';
    }
    if (value.empty()) value = " ";
    if (value == label->getString()) return;
    label->setString(value.c_str());
    label->setScale(std::min(scale,width/std::max(1.f,label->getContentWidth())));
}
inline CCSprite* textureSprite(CCTexture2D* texture, float x, float y, float w, float h) {
    const auto dimensions = texture->getContentSize();
    const auto cropWidth = std::min(dimensions.width,dimensions.height*w/h);
    const auto cropHeight = std::min(dimensions.height,dimensions.width*h/w);
    if (cropWidth <= 0 || cropHeight <= 0) return nullptr;
    auto sprite = CCSprite::createWithTexture(texture,{(dimensions.width-cropWidth)/2,(dimensions.height-cropHeight)/2,cropWidth,cropHeight});
    if (sprite) { sprite->setScale(w/cropWidth); sprite->setPosition({x,y}); }
    return sprite;
}
inline CCTexture2D* decodeImage(ByteVector& bytes) {
    if (bytes.empty() || bytes.size() > 2u*1024*1024) return nullptr;
    CCImage image;
    if (!image.initWithImageData(bytes.data(),static_cast<int>(bytes.size())) ||
        image.getWidth() < 1 || image.getHeight() < 1 || image.getWidth() > 2048 || image.getHeight() > 2048) return nullptr;
    auto texture = new CCTexture2D();
    if (!texture->initWithImage(&image)) { texture->release(); return nullptr; }
    return texture;
}
inline CCTexture2D* decodeImage(ByteVector const& bytes) {
    if (bytes.empty() || bytes.size()>2u*1024*1024) return nullptr;
    auto decoderInput=bytes;
    return decodeImage(decoderInput);
}
inline CCSprite* brand(CCNode* parent, float x, float y, float size) {
    auto sprite = CCSprite::create("mr-brand.png"_spr);
    if (sprite) {
        sprite->setScale(size / std::max(sprite->getContentWidth(), sprite->getContentHeight()));
        sprite->setPosition({x,y});
        parent->addChild(sprite);
    }
    return sprite;
}
inline CCSprite* glyph(CCNode* parent, std::string_view name, float x, float y, float size, unsigned color = text) {
    const auto file = Mod::get()->expandSpriteName(fmt::format("mr-ui-{}.png", name));
    auto sprite = CCSprite::create(file.c_str());
    if (!sprite) sprite = CCSprite::create("mr-brand.png"_spr);
    if (!sprite) return nullptr;
    sprite->setScale(size / std::max(sprite->getContentWidth(), sprite->getContentHeight()));
    sprite->setColor(rgb(color));
    sprite->setPosition({x,y});
    parent->addChild(sprite);
    return sprite;
}
inline CCSprite* buttonGlyph(CCMenuItemSpriteExtra* button, std::string_view icon, float size, unsigned color = text) {
    auto face = button->getNormalImage();
    if (!face) return nullptr;
    const auto bounds = face->getContentSize();
    return glyph(face,icon,bounds.width*.5f,bounds.height*.5f,size,color);
}
inline CCNode* button(std::string const& title, float w, float h, bool primary = false, std::string_view glyph = {}, bool quiet = false) {
    auto node = CCNode::create();
    node->setContentSize({w,h});
    auto shape = CCDrawNode::create();
    if (!quiet) rounded(shape, 0, 0, w, h, 5.5f, primary ? accent : secondary);
    node->addChild(shape);
    const auto foreground = primary ? surface : text;
    if (!glyph.empty()) mr::skin::glyph(node, glyph, title.empty() ? w*.5f : 13.f, h*.5f, title.empty() ? 13.f : 11.f, foreground);
    if (!title.empty()) label(node, title, glyph.empty() ? w*.5f : 23.f, h*.5f, .47f, foreground, !glyph.empty(), w-(glyph.empty() ? 8.f : 26.f));
    return node;
}
inline CCNode* launcher(float size = 31.f) {
    auto root = CCNode::create();
    auto shape = CCDrawNode::create();
    root->setContentSize({size,size});
    rounded(shape,0,0,size,size,8,0x241a36,0x604a7d);
    root->addChild(shape);
    brand(root,size/2,size/2,size-3);
    return root;
}
} // namespace mr::skin
