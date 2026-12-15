#include "rcwriter.h"

#include <cstring>

namespace glasswork {

int32_t floatBits(float f) {
    int32_t bits;
    std::memcpy(&bits, &f, sizeof bits);
    return bits;
}

void RcWriter::i16(int v) {
    b_.push_back(uint8_t(v >> 8));
    b_.push_back(uint8_t(v));
}

void RcWriter::i32(int32_t v) {
    const uint32_t u = uint32_t(v);
    b_.push_back(uint8_t(u >> 24));
    b_.push_back(uint8_t(u >> 16));
    b_.push_back(uint8_t(u >> 8));
    b_.push_back(uint8_t(u));
}

void RcWriter::f32(float v) { i32(floatBits(v)); }

void RcWriter::header(int width, int height) {
    constexpr int32_t MAGIC = 0x048c0000;
    constexpr int DOC_WIDTH = 5, DOC_HEIGHT = 6, DATA_TYPE_INT = 0;
    op(HEADER);
    i32(1 | MAGIC); // major
    i32(1);         // minor
    i32(0);         // patch
    i32(2);         // tags, sorted by number
    for (auto [tag, value] : {std::pair<int, int>{DOC_WIDTH, width}, {DOC_HEIGHT, height}}) {
        i16(tag | (DATA_TYPE_INT << 10));
        i16(4);
        i32(value);
    }
}

int RcWriter::text(const std::string &utf8) {
    const int id = nextId_++;
    op(DATA_TEXT);
    i32(id);
    i32(int32_t(utf8.size()));
    b_.insert(b_.end(), utf8.begin(), utf8.end());
    return id;
}

void RcWriter::paint(const std::vector<int32_t> &values) {
    op(PAINT_VALUES);
    i32(int32_t(values.size()));
    for (int32_t v : values) i32(v);
}

void RcWriter::color(uint32_t argb) {
    if (hasColor_ && argb == color_) return;
    paint({COLOR, int32_t(argb)});
    color_ = argb;
    hasColor_ = true;
}

std::vector<int32_t> RcWriter::textPaint(float size) {
    return {TEXT_SIZE, floatBits(size), STYLE /* fill */, ANTI_ALIAS | (1 << 16)};
}

void RcWriter::typeface(int weight, bool italic) {
    if (weight == weight_ && italic == italic_) return;
    paint({TYPEFACE | ((weight | (italic ? 1 << 10 : 0)) << 16), FONT_MONOSPACE});
    weight_ = weight;
    italic_ = italic;
}

void RcWriter::rect(float left, float top, float right, float bottom) {
    op(DRAW_RECT);
    f32(left);
    f32(top);
    f32(right);
    f32(bottom);
}

int RcWriter::bitmap(const std::vector<uint8_t> &encoded, int width, int height) {
    const int id = nextId_++;
    op(DATA_BITMAP);
    i32(id);
    i32(width);  // its type (the bits above 16): 0, an encoded file
    i32(height); // its encoding: 0, the bytes here
    i32(int32_t(encoded.size()));
    b_.insert(b_.end(), encoded.begin(), encoded.end());
    return id;
}

int RcWriter::bitmapNamed(const std::string &name, int width, int height) {
    const int id = nextId_++;
    op(DATA_BITMAP);
    i32(id);
    i32(width);
    i32(height | (1 << 16)); // its encoding: 1, a URL the host serves
    i32(int32_t(name.size()));
    b_.insert(b_.end(), name.begin(), name.end());
    return id;
}

void RcWriter::drawBitmap(int bitmapId, float left, float top, float right, float bottom) {
    op(DRAW_BITMAP);
    i32(bitmapId);
    f32(left);
    f32(top);
    f32(right);
    f32(bottom);
    i32(0); // no description
}

void RcWriter::drawBitmapPart(int bitmapId, float srcL, float srcT, float srcR, float srcB, float left, float top, float right, float bottom) {
    op(DRAW_BITMAP_SCALED);
    i32(bitmapId);
    for (float v : {srcL, srcT, srcR, srcB, left, top, right, bottom}) f32(v);
    i32(6);    // fill the rectangle
    f32(1);    // no scale factor of its own
    i32(0);    // no description
}

void RcWriter::textRun(int textId, int start, int end, float x, float y) {
    op(DRAW_TEXT_RUN);
    i32(textId);
    i32(start);
    i32(end);
    i32(start); // context
    i32(end);
    f32(x);
    f32(y);
    i8(0); // left to right
}

} // namespace glasswork
