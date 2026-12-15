// A small RemoteCompose writer: the handful of operations a terminal frame needs (header, text
// data, paint changes, rectangles, text runs), encoded as the engine reads them (big-endian,
// one opcode byte per operation, no length fields).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace glasswork {

class RcWriter {
public:
    // Opcodes (rccore/Operations.h).
    static constexpr int HEADER = 0;
    static constexpr int PAINT_VALUES = 40;
    static constexpr int DRAW_RECT = 42;
    static constexpr int DRAW_TEXT_RUN = 43;
    static constexpr int DRAW_BITMAP = 44;
    static constexpr int DATA_BITMAP = 101;
    static constexpr int DRAW_BITMAP_SCALED = 149;
    static constexpr int DATA_TEXT = 102;

    // Paint bundle tags (rccore/PaintBundle.h); a command is tag | (upper << 16).
    static constexpr int TEXT_SIZE = 1;
    static constexpr int COLOR = 4;
    static constexpr int STYLE = 8;
    static constexpr int ANTI_ALIAS = 14;
    static constexpr int TYPEFACE = 16;
    static constexpr int FONT_MONOSPACE = 3;

    /** The header: a modern (magic-numbered) one, version 1.1.0, with the document's size. */
    void header(int width, int height);

    /** Text data, as UTF-8; returns its id. Text runs index it in UTF-16 units. */
    int text(const std::string &utf8);

    /** Paint changes: the color (ARGB), the text size, the monospace face at a weight. */
    void paint(const std::vector<int32_t> &values);
    void color(uint32_t argb);
    static std::vector<int32_t> textPaint(float size);
    void typeface(int weight, bool italic);

    void rect(float left, float top, float right, float bottom);
    void textRun(int textId, int start, int end, float x, float y);

    /** A picture, as an encoded file (PNG, JPEG) of width × height pixels; returns its id. */
    int bitmap(const std::vector<uint8_t> &encoded, int width, int height);
    /** A picture the host has, by its name (the document carries the name only); returns its id. */
    int bitmapNamed(const std::string &name, int width, int height);
    void drawBitmap(int bitmapId, float left, float top, float right, float bottom);
    /** Part of a picture (in its pixels), stretched over a rectangle. */
    void drawBitmapPart(int bitmapId, float srcL, float srcT, float srcR, float srcB, float left, float top, float right, float bottom);

    const std::vector<uint8_t> &bytes() const { return b_; }
    std::vector<uint8_t> take() { return std::move(b_); }

private:
    void op(int code) { b_.push_back(uint8_t(code)); }
    void i8(int v) { b_.push_back(uint8_t(v)); }
    void i16(int v);
    void i32(int32_t v);
    void f32(float v);

    std::vector<uint8_t> b_;
    int nextId_ = 42; // as the reference writers number their data
    uint32_t color_ = 0;
    bool hasColor_ = false;
    int weight_ = -1;
    bool italic_ = false;
};

int32_t floatBits(float f);

} // namespace glasswork
