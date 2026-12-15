#include "frame.h"

#include <map>

#include "rcwriter.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace glasswork {

namespace {

uint32_t blend(uint32_t a, uint32_t b, float t) {
    auto ch = [&](int shift) {
        const float x = float((a >> shift) & 0xff), y = float((b >> shift) & 0xff);
        return uint32_t(std::lround(x + (y - x) * t)) << shift;
    };
    return 0xFF000000u | ch(16) | ch(8) | ch(0);
}

void appendUtf8(std::string &s, char32_t c) {
    if (c < 0x80) s += char(c);
    else if (c < 0x800) { s += char(0xC0 | (c >> 6)); s += char(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) {
        s += char(0xE0 | (c >> 12));
        s += char(0x80 | ((c >> 6) & 0x3F));
        s += char(0x80 | (c & 0x3F));
    } else {
        s += char(0xF0 | (c >> 18));
        s += char(0x80 | ((c >> 12) & 0x3F));
        s += char(0x80 | ((c >> 6) & 0x3F));
        s += char(0x80 | (c & 0x3F));
    }
}

// ── Box drawing and blocks, drawn as rectangles so lines meet across cells ──────────────
// Each arm (left, right, up, down): 0 none, 1 light, 2 heavy, 3 double.
struct Arms { uint8_t l, r, u, d; };

bool boxArms(char32_t c, Arms &a) {
    switch (c) {
    case U'─': case U'┄': case U'┈': case U'╌': a = {1, 1, 0, 0}; return true;
    case U'━': case U'┅': case U'┉': case U'╍': a = {2, 2, 0, 0}; return true;
    case U'│': case U'┆': case U'┊': case U'╎': a = {0, 0, 1, 1}; return true;
    case U'┃': case U'┇': case U'┋': case U'╏': a = {0, 0, 2, 2}; return true;
    case U'┌': case U'╭': a = {0, 1, 0, 1}; return true;
    case U'┐': case U'╮': a = {1, 0, 0, 1}; return true;
    case U'└': case U'╰': a = {0, 1, 1, 0}; return true;
    case U'┘': case U'╯': a = {1, 0, 1, 0}; return true;
    case U'┏': a = {0, 2, 0, 2}; return true;
    case U'┓': a = {2, 0, 0, 2}; return true;
    case U'┗': a = {0, 2, 2, 0}; return true;
    case U'┛': a = {2, 0, 2, 0}; return true;
    case U'├': a = {0, 1, 1, 1}; return true;
    case U'┤': a = {1, 0, 1, 1}; return true;
    case U'┬': a = {1, 1, 0, 1}; return true;
    case U'┴': a = {1, 1, 1, 0}; return true;
    case U'┼': a = {1, 1, 1, 1}; return true;
    case U'┣': a = {0, 2, 2, 2}; return true;
    case U'┫': a = {2, 0, 2, 2}; return true;
    case U'┳': a = {2, 2, 0, 2}; return true;
    case U'┻': a = {2, 2, 2, 0}; return true;
    case U'╋': a = {2, 2, 2, 2}; return true;
    case U'═': a = {3, 3, 0, 0}; return true;
    case U'║': a = {0, 0, 3, 3}; return true;
    case U'╔': a = {0, 3, 0, 3}; return true;
    case U'╗': a = {3, 0, 0, 3}; return true;
    case U'╚': a = {0, 3, 3, 0}; return true;
    case U'╝': a = {3, 0, 3, 0}; return true;
    case U'╠': a = {0, 3, 3, 3}; return true;
    case U'╣': a = {3, 0, 3, 3}; return true;
    case U'╦': a = {3, 3, 0, 3}; return true;
    case U'╩': a = {3, 3, 3, 0}; return true;
    case U'╬': a = {3, 3, 3, 3}; return true;
    case U'╴': a = {1, 0, 0, 0}; return true;
    case U'╶': a = {0, 1, 0, 0}; return true;
    case U'╵': a = {0, 0, 1, 0}; return true;
    case U'╷': a = {0, 0, 0, 1}; return true;
    default: return false;
    }
}

/** Draws c in the cell at (x, y) as rectangles, if it is one drawn so; false otherwise. */
bool drawShape(RcWriter &w, char32_t c, float x, float y, float cw, float ch, uint32_t fg, uint32_t bg) {
    const float light = std::max(1.0f, std::round(ch / 18.0f));
    const float heavy = light * 2;
    Arms a;
    if (boxArms(c, a)) {
        w.color(fg);
        // Centre lines, and the double line's strokes on either side of them.
        const float cxl = x + std::round(cw / 2 - light / 2) + light / 2;
        const float cyl = y + std::round(ch / 2 - light / 2) + light / 2;
        const float g = light * 1.5f;
        auto thickness = [&](int kind) { return kind == 2 ? heavy : light; };
        // One arm: from the cell's edge on side s (-1 left / up, +1 right / down) to the
        // middle, where it stops at, or runs through, the arms across it.
        auto arm = [&](int kind, bool horizontal, int s) {
            if (!kind) return;
            const int perpA = horizontal ? a.u : a.l, perpB = horizontal ? a.d : a.r;
            const int perp = std::max(perpA, perpB);
            const float c = horizontal ? cxl : cyl, across = horizontal ? cyl : cxl;
            const float edge = horizontal ? (s < 0 ? x : x + cw) : (s < 0 ? y : y + ch);
            const float t = thickness(kind), tp = perp ? thickness(perp) : light;
            const float offsets[2] = {kind == 3 ? -g : 0, g};
            for (int k = 0; k < (kind == 3 ? 2 : 1); k++) {
                const float o = offsets[k];
                float end;
                if (!perp) end = c - s * t / 2;                                        // straight on
                else if (perpA && perpB) end = perp == 3 ? c + s * (g - light / 2) : c - s * tp / 2; // a cross
                else {                                                                 // a corner or a tee
                    const int v = perpA ? -1 : 1;
                    end = c + o * float(s * v) - s * (perp == 3 ? light / 2 : tp / 2);
                }
                const float lo = std::min(edge, end), hi = std::max(edge, end);
                const float a0 = across + o - t / 2, a1 = across + o + t / 2;
                if (horizontal) w.rect(lo, a0, hi, a1);
                else w.rect(a0, lo, a1, hi);
            }
        };
        arm(a.l, true, -1);
        arm(a.r, true, 1);
        arm(a.u, false, -1);
        arm(a.d, false, 1);
        return true;
    }
    if (c >= U'▁' && c <= U'█') { // lower eighths, up to the full block
        const float h = ch * float(c - U'▁' + 1) / 8;
        w.color(fg);
        w.rect(x, y + ch - h, x + cw, y + ch);
        return true;
    }
    switch (c) {
    case U'▀': w.color(fg); w.rect(x, y, x + cw, y + std::round(ch / 2)); return true;
    case U'▌': w.color(fg); w.rect(x, y, x + std::round(cw / 2), y + ch); return true;
    case U'▐': w.color(fg); w.rect(x + std::round(cw / 2), y, x + cw, y + ch); return true;
    case U'▔': w.color(fg); w.rect(x, y, x + cw, y + ch / 8); return true;
    case U'▕': w.color(fg); w.rect(x + cw * 7 / 8, y, x + cw, y + ch); return true;
    case U'▏': w.color(fg); w.rect(x, y, x + cw / 8, y + ch); return true;
    case U'░': w.color(blend(bg, fg, 0.25f)); w.rect(x, y, x + cw, y + ch); return true;
    case U'▒': w.color(blend(bg, fg, 0.5f)); w.rect(x, y, x + cw, y + ch); return true;
    case U'▓': w.color(blend(bg, fg, 0.75f)); w.rect(x, y, x + cw, y + ch); return true;
    case U'▖': w.color(fg); w.rect(x, y + ch / 2, x + cw / 2, y + ch); return true;
    case U'▗': w.color(fg); w.rect(x + cw / 2, y + ch / 2, x + cw, y + ch); return true;
    case U'▘': w.color(fg); w.rect(x, y, x + cw / 2, y + ch / 2); return true;
    case U'▝': w.color(fg); w.rect(x + cw / 2, y, x + cw, y + ch / 2); return true;
    default: return false;
    }
}

uint32_t indexed256(const Look &look, uint32_t i) {
    if (i < 16) return look.palette[i];
    if (i < 232) {
        static const uint32_t steps[] = {0, 95, 135, 175, 215, 255};
        i -= 16;
        return 0xFF000000u | steps[i / 36] << 16 | steps[(i / 6) % 6] << 8 | steps[i % 6];
    }
    const uint32_t g = 8 + (i - 232) * 10;
    return 0xFF000000u | g << 16 | g << 8 | g;
}

/** A cell's colors as drawn: bold brightens the first eight, inverse swaps, dim fades. */
struct Resolved { uint32_t fg, bg; int weight; bool italic; };

Resolved resolveCell(const Cell &cell, const Look &look, bool reverseVideo) {
    const Style &s = cell.style;
    Color fgc = s.fg;
    if ((s.attrs & BOLD) && fgc.kind == Color::Indexed && fgc.value < 8) fgc.value += 8;
    uint32_t fg = look.resolve(fgc, true), bg = look.resolve(s.bg, false);
    if (reverseVideo) {
        if (s.fg.kind == Color::Default) fg = look.background;
        if (s.bg.kind == Color::Default) bg = look.foreground;
    }
    if (s.attrs & INVERSE) std::swap(fg, bg);
    if (s.attrs & DIM) fg = blend(fg, bg, 0.45f);
    if (s.attrs & HIDDEN) fg = bg;
    return {fg, bg, (s.attrs & BOLD) ? 700 : 400, (s.attrs & ITALIC) != 0};
}

} // namespace

uint32_t Look::resolve(const Color &c, bool fg) const {
    switch (c.kind) {
    case Color::Default: return fg ? foreground : background;
    case Color::Indexed: return indexed256(*this, c.value);
    case Color::Rgb: return 0xFF000000u | c.value;
    }
    return foreground;
}

std::string pictureName(const TermImage &image, int key) {
    return "gw:" + std::to_string(key) + "." + std::to_string(image.id) + "-" + std::to_string(image.serial) + "-" + std::to_string(image.current);
}

TabBar tabBar(const Look &look, int width, int count, int current) {
    TabBar bar;
    float l, t, r, b;
    hideButton(look, width, l, t, r, b); // the window's buttons are at the right: the tabs stop before
    const float plus = look.top;
    const float each = std::floor(std::min(look.cellW * 24, (l - look.pad - plus) / float(std::max(1, count))));
    for (int i = 0; i < count; i++) bar.tabs.push_back({float(i) * each, float(i + 1) * each});
    bar.plusL = float(count) * each;
    bar.plusR = bar.plusL + plus;
    if (current >= 0 && current < count) {
        bar.closeR = bar.tabs[size_t(current)].second - std::round(look.cellW * 0.5f);
        bar.closeL = bar.closeR - look.cellW * 2;
    }
    return bar;
}

void shareButton(const Look &look, int width, float &l, float &t, float &r, float &b) {
    const float side = std::round(look.cellH * 1.15f);
    r = float(width) - look.pad;
    l = r - side;
    t = std::round(look.pad * 0.5f);
    b = t + side;
}

void hideButton(const Look &look, int width, float &l, float &t, float &r, float &b) {
    shareButton(look, width, l, t, r, b);
    const float step = (r - l) + std::round(look.pad * 0.5f);
    l -= step;
    r -= step;
}

namespace {

/** The hide button: a screen, blank (lit) when the window keeps its screen to the space. */
void drawHideButton(RcWriter &w, const Look &look, int width, bool hidden) {
    float l, t, r, b;
    hideButton(look, width, l, t, r, b);
    const uint32_t ground = hidden ? 0xFF1E7FA8 : 0xE0283040;
    const uint32_t ink = hidden ? 0xFFFFFFFF : 0xFFB4BECB;
    w.color(ground);
    w.rect(l, t, r, b);
    const float u = (r - l) / 9;
    // A screen's outline on its foot; its lines of text when it shows them.
    w.color(ink);
    w.rect(l + 1.5f * u, t + 2 * u, r - 1.5f * u, t + 6 * u);
    w.rect(l + 3.5f * u, t + 6.6f * u, r - 3.5f * u, t + 7.2f * u);
    w.color(ground);
    w.rect(l + 2.1f * u, t + 2.6f * u, r - 2.1f * u, t + 5.4f * u);
    if (!hidden) {
        w.color(ink);
        w.rect(l + 2.7f * u, t + 3.1f * u, r - 3.5f * u, t + 3.6f * u);
        w.rect(l + 2.7f * u, t + 4.3f * u, r - 2.7f * u, t + 4.8f * u);
    }
}

/** The share button: three finder squares, as a code's corners. */
void drawShareButton(RcWriter &w, const Look &look, int width, bool lit) {
    float l, t, r, b;
    shareButton(look, width, l, t, r, b);
    const uint32_t ground = lit ? 0xFF1E7FA8 : 0xE0283040;
    const uint32_t ink = lit ? 0xFFFFFFFF : 0xFFB4BECB;
    w.color(ground);
    w.rect(l, t, r, b);
    const float u = (r - l) / 9; // a 7 × 7 grid of it inside, one of margin
    auto finder = [&](float x, float y) {
        w.color(ink);
        w.rect(x, y, x + 3 * u, y + 3 * u);
        w.color(ground);
        w.rect(x + u * 0.8f, y + u * 0.8f, x + u * 2.2f, y + u * 2.2f);
    };
    finder(l + u, t + u);
    finder(l + 5 * u, t + u);
    finder(l + u, t + 5 * u);
    w.color(ink);
    w.rect(l + 5.5f * u, t + 5.5f * u, l + 7.5f * u, t + 7.5f * u);
}

/** A line of text centered on [cx], its baseline at [y]. */
void drawCentered(RcWriter &w, const Look &look, const std::string &text, float cx, float y, uint32_t color) {
    if (text.empty()) return;
    const int id = w.text(text);
    w.color(color);
    w.typeface(400, false);
    w.textRun(id, 0, int(text.size()), std::round(cx - float(text.size()) * look.cellW / 2), y); // ASCII: one unit a character
}

/** The connection code: the screen dimmed, the code on a white card (its quiet zone), its captions under it. */
void drawCode(RcWriter &w, const Look &look, const Overlay &o, int width, int height) {
    const QrCode &q = *o.code;
    const float m = o.module;
    const float side = m * float(q.size + 2 * Overlay::QUIET);
    const float captions = look.cellH * (o.caption2.empty() ? 1.6f : 2.8f);
    const float l = std::round((float(width) - side) / 2), t = std::round((float(height) - side - captions) / 2);
    w.color(0xD0000000);
    w.rect(0, 0, float(width), float(height));
    w.color(0xFFFFFFFF);
    w.rect(l, t, l + side, t + side);
    w.color(0xFF000000);
    for (int y = 0; y < q.size; y++) {
        for (int x = 0; x < q.size;) { // runs of dark modules, one rectangle each
            if (!q.dark(x, y)) { x++; continue; }
            int end = x + 1;
            while (end < q.size && q.dark(end, y)) end++;
            w.rect(l + m * float(x + Overlay::QUIET), t + m * float(y + Overlay::QUIET), l + m * float(end + Overlay::QUIET), t + m * float(y + Overlay::QUIET + 1));
            x = end;
        }
    }
    drawCentered(w, look, o.caption, float(width) / 2, t + side + look.cellH * 1.3f, 0xFFF2F4F7);
    drawCentered(w, look, o.caption2, float(width) / 2, t + side + look.cellH * 2.5f, 0xFF9AA5B4);
}

} // namespace

void refreshButton(const Look &look, int width, float &l, float &t, float &r, float &b) {
    const float side = std::round(look.cellH * 1.9f);
    r = float(width) - look.pad;
    l = r - side;
    t = look.pad;
    b = t + side;
}

namespace {

/** The refresh sign, [side] pixels square: an open ring with an arrow head at its end, on a round ground. */
std::vector<uint8_t> refreshSign(int side, bool lit) {
    const int ss = 4; // samples a pixel, each way
    std::vector<uint8_t> px(size_t(side) * size_t(side) * 4);
    const float c = float(side) / 2, ring = float(side) * 0.27f, half = float(side) * 0.045f;
    const float gapFrom = -1.25f, gapTo = -0.25f; // the ring's opening, radians (up and to the right)
    // The arrow head: at the opening's far end, pointing on round (clockwise on screen).
    const float ex = c + ring * std::cos(gapTo), ey = c + ring * std::sin(gapTo);
    const float tx = -std::sin(gapTo), ty = std::cos(gapTo); // the way the ring goes there
    const float head = float(side) * 0.17f;
    const float ax = ex - tx * head * 1.15f, ay = ey - ty * head * 1.15f;                 // its point
    const float bx = ex + std::cos(gapTo) * head, by = ey + std::sin(gapTo) * head;       // its base, out
    const float dx = ex - std::cos(gapTo) * head, dy = ey - std::sin(gapTo) * head;       // and in
    auto side2 = [](float px, float py, float x1, float y1, float x2, float y2) { return (px - x2) * (y1 - y2) - (x1 - x2) * (py - y2); };
    const uint8_t gr = lit ? 0x3A : 0x28, gg = lit ? 0x6E : 0x30, gb = lit ? 0xB8 : 0x40;
    for (int y = 0; y < side; y++) {
        for (int x = 0; x < side; x++) {
            int ground = 0, sign = 0;
            for (int j = 0; j < ss; j++) {
                for (int i = 0; i < ss; i++) {
                    const float fx = float(x) + (float(i) + 0.5f) / ss, fy = float(y) + (float(j) + 0.5f) / ss;
                    const float d = std::hypot(fx - c, fy - c);
                    if (d <= c) ground++;
                    const float a = std::atan2(fy - c, fx - c);
                    const bool onRing = std::fabs(d - ring) <= half && !(a > gapFrom && a < gapTo);
                    const float s1 = side2(fx, fy, ax, ay, bx, by), s2 = side2(fx, fy, bx, by, dx, dy), s3 = side2(fx, fy, dx, dy, ax, ay);
                    const bool inHead = !((s1 < 0 || s2 < 0 || s3 < 0) && (s1 > 0 || s2 > 0 || s3 > 0));
                    if (onRing || inHead) sign++;
                }
            }
            const float g = float(ground) / (ss * ss), s = float(sign) / (ss * ss);
            uint8_t *o = px.data() + (size_t(y) * size_t(side) + size_t(x)) * 4;
            o[0] = uint8_t(gr + (0xF2 - gr) * s);
            o[1] = uint8_t(gg + (0xF4 - gg) * s);
            o[2] = uint8_t(gb + (0xF7 - gb) * s);
            o[3] = uint8_t(std::min(1.0f, std::max(g * 0.88f, s)) * 255);
        }
    }
    return encodePng(px.data(), side, side, 4);
}

} // namespace

std::vector<uint8_t> buildPage(const Look &look, const std::vector<uint8_t> &picture, int pictureW, int pictureH,
                               int width, int height, const std::string &label, int refresh) {
    RcWriter w;
    w.header(width, height);
    w.paint(RcWriter::textPaint(look.fontSize));
    w.typeface(400, false);
    w.color(0xFF1B1E24);
    w.rect(0, 0, float(width), float(height));
    if (!picture.empty() && pictureW > 0 && pictureH > 0) {
        const float s = std::min(float(width) / float(pictureW), float(height) / float(pictureH));
        const float pw = std::round(float(pictureW) * s), ph = std::round(float(pictureH) * s);
        const float l = std::round((float(width) - pw) / 2), t = std::round((float(height) - ph) / 2);
        const int id = w.bitmap(picture, pictureW, pictureH);
        w.color(0xFFFFFFFF);
        w.drawBitmap(id, l, t, l + pw, t + ph);
    }
    if (!label.empty()) {
        size_t n = 0;
        for (unsigned char c : label) n += (c & 0xC0) != 0x80;
        const float tw = float(n) * look.cellW, h = look.cellH * 1.3f;
        const float l = std::round((float(width) - tw) / 2 - look.cellW), b = float(height) - look.pad;
        w.color(0xE0283040);
        w.rect(l, b - h, l + tw + look.cellW * 2, b);
        const int id = w.text(label);
        w.color(0xFFF2F4F7);
        w.textRun(id, 0, int(n), l + look.cellW, b - h + look.baseline + (h - look.cellH) / 2);
    }
    if (refresh) {
        float l, t, r, b;
        refreshButton(look, width, l, t, r, b);
        const int side = int(r - l);
        static std::vector<uint8_t> signs[2];
        static int signSide[2] = {0, 0};
        const int which = refresh == 2 ? 1 : 0;
        if (signSide[which] != side) {
            signs[which] = refreshSign(side, which == 1);
            signSide[which] = side;
        }
        const int id = w.bitmap(signs[which], side, side);
        w.color(0xFFFFFFFF);
        w.drawBitmap(id, l, t, r, b);
    }
    return w.take();
}

std::vector<uint8_t> buildFrame(const Terminal &term, const Look &look, const FrameState &state,
                                int width, int height, const Overlay *overlay) {
    RcWriter w;
    w.header(width, height);
    w.paint(RcWriter::textPaint(look.fontSize));
    w.typeface(400, false);

    const uint32_t screenBg = term.reverseVideo() ? look.foreground : look.background;
    w.color(screenBg);
    w.rect(0, 0, float(width), float(height));

    const int cols = term.cols(), rows = term.rows();
    const int back = std::min(state.scrolledBack, term.historySize());

    // The pictures on the rows shown: each picture's data once, drawn under the text (z below
    // 0) or over it.
    std::map<uint32_t, int> bitmapIds;
    auto drawPictures = [&](bool under) {
        const int64_t first = term.lineOfRow(0, back);
        for (const Placement &p : term.placements()) {
            if (p.alt != term.altScreen() || (p.z < 0) != under) continue;
            const int row = int(p.line - first);
            if (row + p.rows <= 0 || row >= rows) continue;
            const TermImage *image = term.image(p.image);
            if (!image || image->png.empty()) continue;
            auto id = bitmapIds.find(p.image);
            if (id == bitmapIds.end()) {
                id = bitmapIds.emplace(p.image, state.namedPictures ? w.bitmapNamed(pictureName(*image, state.pictureKey), image->width, image->height)
                                                                    : w.bitmap(image->shown(), image->width, image->height)).first;
            }
            float pw, ph;
            p.size(look.cellW, look.cellH, pw, ph);
            const float l = std::round(look.pad + float(p.col) * look.cellW) + float(p.offX);
            const float t = look.pad + look.top + float(row) * look.cellH + float(p.offY);
            w.color(0xFFFFFFFF);
            if (p.sx == 0 && p.sy == 0 && p.sw == image->width && p.sh == image->height) w.drawBitmap(id->second, l, t, l + pw, t + ph);
            else w.drawBitmapPart(id->second, float(p.sx), float(p.sy), float(p.sx + p.sw), float(p.sy + p.sh), l, t, l + pw, t + ph);
        }
    };
    if (!term.placements().empty()) drawPictures(true);
    const bool cursorShown = back == 0 && term.cursorVisible();
    const bool blockCursor = cursorShown && state.focused && state.cursorOn
                             && term.cursorShape() == CursorShape::Block;
    const float cw = look.cellW, chh = look.cellH;
    const float line = std::max(1.0f, std::round(chh / 18.0f));
    // Cell edges on whole pixels, so rectangles that meet leave no seam. Text keeps the exact
    // advance, from the unrounded left edge.
    auto edge = [&](int x) { return std::round(look.pad + float(x) * cw); };

    std::vector<Resolved> res(static_cast<size_t>(cols));
    for (int y = 0; y < rows; y++) {
        const Line &cells = term.visibleLine(y, back);
        const float top = look.pad + look.top + float(y) * chh;
        for (int x = 0; x < cols; x++) {
            res[size_t(x)] = resolveCell(cells[size_t(x)], look, term.reverseVideo());
        }
        if (state.selected) {
            const int64_t n = term.lineOfRow(y, back);
            if (n >= state.selFrom.line && n <= state.selTo.line) {
                const int from = n == state.selFrom.line ? state.selFrom.col : 0;
                const int to = n == state.selTo.line ? state.selTo.col : cols - 1;
                for (int x = std::max(from, 0); x <= std::min(to, cols - 1); x++) {
                    Resolved &r = res[size_t(x)];
                    if (r.fg == r.bg) r.fg = look.foreground; // hidden text shows when selected
                    r.bg = look.selection;
                }
            }
        }
        if (blockCursor && y == term.cursorY()) {
            int x = term.cursorX();
            if (cells[size_t(x)].width == 0 && x > 0) x--;
            const int span = cells[size_t(x)].width == 2 ? 2 : 1;
            for (int k = x; k < std::min(cols, x + span); k++) {
                res[size_t(k)].bg = look.cursor;
                res[size_t(k)].fg = screenBg;
            }
        }

        // Backgrounds, in runs of one color.
        for (int x = 0; x < cols;) {
            const uint32_t bg = res[size_t(x)].bg;
            int end = x + 1;
            while (end < cols && res[size_t(end)].bg == bg) end++;
            if (bg != screenBg) {
                w.color(bg);
                w.rect(edge(x), top, edge(end), top + chh);
            }
            x = end;
        }

        // The row's text, once; runs index it in UTF-16 units.
        std::string text;
        std::vector<int> at(size_t(cols) + 1, 0); // UTF-16 index of each cell's character
        int units = 0;
        for (int x = 0; x < cols; x++) {
            at[size_t(x)] = units;
            const Cell &c = cells[size_t(x)];
            if (c.width == 0) continue;
            appendUtf8(text, c.ch);
            units += c.ch > 0xFFFF ? 2 : 1;
        }
        at[size_t(cols)] = units;
        int textId = -1;

        // Text, in runs of one look. Characters other than ASCII are placed one by one, so a
        // glyph from a fallback font, of its own width, cannot push the rest off the grid.
        for (int x = 0; x < cols;) {
            const Cell &c = cells[size_t(x)];
            const Resolved &r = res[size_t(x)];
            if (c.width == 0 || c.ch == ' ' || c.ch == PLACEHOLDER || r.fg == r.bg) { x++; continue; }
            const float left = look.pad + float(x) * cw;
            if (c.ch >= 0x80) {
                if (!drawShape(w, c.ch, edge(x), top, edge(x + c.width) - edge(x), chh, r.fg, r.bg)) {
                    if (textId < 0) textId = w.text(text);
                    w.color(r.fg);
                    w.typeface(r.weight, r.italic);
                    w.textRun(textId, at[size_t(x)], at[size_t(x)] + (c.ch > 0xFFFF ? 2 : 1), left, top + look.baseline);
                }
                x += std::max<int>(c.width, 1);
                continue;
            }
            int end = x + 1, lastInk = x;
            while (end < cols) {
                const Cell &n = cells[size_t(end)];
                const Resolved &nr = res[size_t(end)];
                if (n.ch >= 0x80 || n.width != 1) break;
                if (n.ch != ' ' && (nr.fg != r.fg || nr.weight != r.weight || nr.italic != r.italic)) break;
                if (n.ch != ' ') lastInk = end;
                end++;
            }
            if (textId < 0) textId = w.text(text);
            w.color(r.fg);
            w.typeface(r.weight, r.italic);
            w.textRun(textId, at[size_t(x)], at[size_t(lastInk) + 1], left, top + look.baseline);
            x = lastInk + 1;
        }

        // Pictures placed by placeholders: each run of cells that go on from one another in a
        // picture's row shows that strip of it, the picture fitted in its placement's cells.
        if (!term.virtualPlacements().empty()) {
            uint32_t prevId = 0;
            int prevRow = -1, prevCol = -1;
            for (int x = 0; x < cols;) {
                const Cell &c = cells[size_t(x)];
                if (c.ch != PLACEHOLDER) { prevRow = -1; x++; continue; }
                // What the cell shows: as its marks say, else going on from the cell on its left.
                auto resolve = [&](const Cell &cell, uint32_t &id, int &row, int &col) {
                    id = cell.style.fg.kind == Color::Default ? 0 : cell.style.fg.value & (cell.style.fg.kind == Color::Rgb ? 0xFFFFFFu : 0xFFu);
                    const bool follows = prevRow >= 0 && (id & 0xFFFFFF) == (prevId & 0xFFFFFF);
                    if ((cell.phHas & 3) == 3) { row = cell.phRow; col = cell.phCol; }
                    else if ((cell.phHas & 1) && follows && cell.phRow == prevRow) { row = prevRow; col = prevCol + 1; }
                    else if (cell.phHas & 1) { row = cell.phRow; col = 0; }
                    else if (follows) { row = prevRow; col = prevCol + 1; }
                    else { row = 0; col = 0; }
                    if (cell.phHas & 4) id |= uint32_t(cell.phMsb) << 24;
                    else if (follows) id |= prevId & 0xFF000000u;
                };
                uint32_t id;
                int prow, pcol;
                resolve(c, id, prow, pcol);
                int end = x + 1, lastCol = pcol;
                prevId = id; prevRow = prow; prevCol = pcol;
                while (end < cols && cells[size_t(end)].ch == PLACEHOLDER) {
                    uint32_t nid;
                    int nrow, ncol;
                    resolve(cells[size_t(end)], nid, nrow, ncol);
                    if (nid != id || nrow != prow || ncol != lastCol + 1) break;
                    lastCol = ncol;
                    prevCol = ncol;
                    end++;
                }
                const TermImage *image = term.image(id);
                const VirtualPlacement *v = image ? term.virtualPlacement(id, 0) : nullptr;
                if (image && v && !image->png.empty() && prow < v->rows) {
                    // The picture, fitted in the placement's cells and centered there.
                    const float boxW = float(v->cols) * cw, boxH = float(v->rows) * chh;
                    const float s = std::min(boxW / float(image->width), boxH / float(image->height));
                    const float iw = float(image->width) * s, ih = float(image->height) * s;
                    const float ox = (boxW - iw) / 2, oy = (boxH - ih) / 2;
                    // The strip these cells are, in the box; what of the picture is in it.
                    const float l = std::max(float(pcol) * cw, ox), r = std::min(float(lastCol + 1) * cw, ox + iw);
                    const float t = std::max(float(prow) * chh, oy), b = std::min(float(prow + 1) * chh, oy + ih);
                    if (r > l && b > t) {
                        auto bid = bitmapIds.find(id);
                        if (bid == bitmapIds.end()) {
                            bid = bitmapIds.emplace(id, state.namedPictures ? w.bitmapNamed(pictureName(*image, state.pictureKey), image->width, image->height)
                                                                            : w.bitmap(image->shown(), image->width, image->height)).first;
                        }
                        const float dx = edge(x) - float(pcol) * cw, dy = top - float(prow) * chh;
                        w.color(0xFFFFFFFF);
                        w.drawBitmapPart(bid->second, (l - ox) / s, (t - oy) / s, (r - ox) / s, (b - oy) / s, dx + l, dy + t, dx + r, dy + b);
                    }
                }
                x = end;
            }
        }

        // The path under the pointer, underlined.
        if (state.link) {
            const int64_t lineNo = term.lineOfRow(y, back);
            if (lineNo >= state.linkFrom.line && lineNo <= state.linkTo.line) {
                const int from = lineNo == state.linkFrom.line ? state.linkFrom.col : 0;
                const int to = lineNo == state.linkTo.line ? state.linkTo.col : cols - 1;
                const float uy = std::min(top + look.baseline + line * 2, top + chh - line * 2);
                w.color(0xFF62A6E8);
                w.rect(edge(from), uy, edge(std::min(cols, to + 1)), uy + std::max(2.0f, line * 2));
            }
        }

        // Underlines and strikes, in runs.
        for (int x = 0; x < cols;) {
            const uint16_t attrs = cells[size_t(x)].style.attrs & (UNDERLINE | STRIKE);
            const uint32_t fg = res[size_t(x)].fg;
            int end = x + 1;
            while (end < cols && (cells[size_t(end)].style.attrs & (UNDERLINE | STRIKE)) == attrs
                   && res[size_t(end)].fg == fg) end++;
            if (attrs) {
                w.color(fg);
                const float l = edge(x), r = edge(end);
                if (attrs & UNDERLINE) {
                    const float uy = std::min(top + look.baseline + line * 2, top + chh - line);
                    w.rect(l, uy, r, uy + line);
                }
                if (attrs & STRIKE) {
                    const float sy = std::round(top + look.baseline - look.fontSize * 0.3f);
                    w.rect(l, sy, r, sy + line);
                }
            }
            x = end;
        }
    }

    if (!term.placements().empty()) drawPictures(false);

    // The cursor when it is not a filled block: a bar, an underline, or an outline when the
    // window is not focused.
    if (cursorShown && !blockCursor && (state.cursorOn || !state.focused)) {
        const float x = edge(term.cursorX()), y = look.pad + look.top + float(term.cursorY()) * chh;
        const float cw = edge(term.cursorX() + 1) - x;
        const float t = std::max(2.0f, line * 2);
        w.color(look.cursor);
        if (!state.focused) {
            w.rect(x, y, x + cw, y + line);
            w.rect(x, y + chh - line, x + cw, y + chh);
            w.rect(x, y, x + line, y + chh);
            w.rect(x + cw - line, y, x + cw, y + chh);
        } else if (term.cursorShape() == CursorShape::Bar) {
            w.rect(x, y, x + t, y + chh);
        } else if (term.cursorShape() == CursorShape::Underline) {
            w.rect(x, y + chh - t, x + cw, y + chh);
        }
    }

    // The tabs, in a bar at the top: the one shown lit, with its × ; then + for another.
    if (look.top > 0 && !state.tabs.empty()) {
        const int count = int(state.tabs.size());
        const TabBar bar = tabBar(look, width, count, state.tabNow);
        const float line = std::max(1.0f, std::round(look.pad / 8));
        const float textY = std::round((look.top - look.cellH) / 2) + look.baseline;
        auto say = [&](const std::string &s, float x, uint32_t color) {
            size_t n = 0;
            for (unsigned char c : s) n += (c & 0xC0) != 0x80;
            const int id = w.text(s);
            w.color(color);
            w.textRun(id, 0, int(n), x, textY);
        };
        w.color(0xFF171B23);
        w.rect(0, 0, float(width), look.top);
        w.color(0xFF2A303A);
        w.rect(0, look.top - line, float(width), look.top);
        for (int i = 0; i < count; i++) {
            const float l = bar.tabs[size_t(i)].first, r = bar.tabs[size_t(i)].second;
            const bool shown = i == state.tabNow;
            if (shown) {
                w.color(screenBg);
                w.rect(l, 0, r, look.top);
                w.color(0xFF62A6E8);
                w.rect(l, 0, r, line * 2);
            } else {
                w.color(0xFF2A303A);
                w.rect(r - line, look.top * 0.25f, r, look.top * 0.75f);
            }
            // Its number and name, cut to what fits.
            std::string label = std::to_string(i + 1) + " " + state.tabs[size_t(i)];
            const int room = int((r - l) / look.cellW) - 2 - (shown ? 3 : 0);
            size_t bytes = 0;
            int cells = 0;
            while (bytes < label.size() && cells < room) {
                bytes++;
                while (bytes < label.size() && (static_cast<unsigned char>(label[bytes]) & 0xC0) == 0x80) bytes++;
                cells++;
            }
            if (bytes < label.size() && cells > 1) {
                bytes--; // its last character makes way for the mark that it is cut
                while (bytes > 0 && (static_cast<unsigned char>(label[bytes]) & 0xC0) == 0x80) bytes--;
                label = label.substr(0, bytes) + "\xE2\x80\xA6";
            } else {
                label.resize(bytes);
            }
            if (room > 0) say(label, l + look.cellW, shown ? look.foreground : 0xFF8A93A0);
            if (shown && count > 1) say("\xC3\x97", bar.closeL + look.cellW * 0.5f, 0xFF8A93A0);
        }
        say("+", std::round((bar.plusL + bar.plusR - look.cellW) / 2), 0xFFC9D0D9);
    }

    // Scrolled into the history: a thin bar at the right says where.
    if (back > 0) {
        const float total = float(term.historySize() + rows);
        const float h = float(height) - 2 * look.pad - look.top;
        const float barH = std::max(h * float(rows) / total, 24.0f);
        const float barTop = look.pad + look.top + (h - barH) * float(term.historySize() - back) / float(term.historySize());
        w.color(0x80FFFFFF & look.foreground);
        w.rect(float(width) - look.pad * 0.6f, barTop, float(width) - look.pad * 0.2f, barTop + barH);
    }
    if (!state.notice.empty()) { // what is going on, at the bottom right
        size_t n = 0;
        for (unsigned char c : state.notice) n += (c & 0xC0) != 0x80;
        const float tw = float(n) * look.cellW, h = look.cellH * 1.3f;
        const float r = float(width) - look.pad, b = float(height) - look.pad;
        w.color(0xF0283040);
        w.rect(r - tw - look.cellW * 2, b - h, r, b);
        const int id = w.text(state.notice);
        w.color(0xFFF2F4F7);
        w.typeface(400, false);
        w.textRun(id, 0, int(n), r - tw - look.cellW, b - h + look.baseline + (h - look.cellH) / 2);
    }
    if (overlay) {
        if (overlay->hidden) { // the screen kept to the space: nothing of it here
            w.color(look.background);
            w.rect(0, 0, float(width), float(height));
            drawCentered(w, look, "In use", float(width) / 2, float(height) / 2, 0xFFF2F4F7);
            drawCentered(w, look, "Shown on the glasses", float(width) / 2, float(height) / 2 + look.cellH * 1.3f, 0xFF9AA5B4);
        }
        if (overlay->code && overlay->code->size > 0) drawCode(w, look, *overlay, width, height);
        if (overlay->button) drawShareButton(w, look, width, overlay->lit);
        if (overlay->hideButton) drawHideButton(w, look, width, overlay->hidden);
    }
    return w.take();
}

} // namespace glasswork
