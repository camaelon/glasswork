// The terminal: a screen of styled cells and the VT100 / xterm escape sequences that change it.
// It knows nothing of drawing; frame.cpp turns what it holds into a RemoteCompose document.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace glasswork {

/** A color as the program asked for it: the default, one of the 256 indexed, or RGB. */
struct Color {
    enum Kind : uint8_t { Default, Indexed, Rgb };
    Kind kind = Default;
    uint32_t value = 0; // the index, or 0xRRGGBB
    bool operator==(const Color &o) const { return kind == o.kind && value == o.value; }
    bool operator!=(const Color &o) const { return !(*this == o); }
};

enum Attr : uint16_t {
    BOLD = 1, DIM = 2, ITALIC = 4, UNDERLINE = 8, BLINK = 16, INVERSE = 32, HIDDEN = 64, STRIKE = 128,
};

struct Style {
    Color fg, bg;
    uint16_t attrs = 0;
    bool operator==(const Style &o) const { return fg == o.fg && bg == o.bg && attrs == o.attrs; }
    bool operator!=(const Style &o) const { return !(*this == o); }
};

struct Cell {
    char32_t ch = ' ';
    Style style;
    uint8_t width = 1; // 2 for the first half of a wide character, 0 for its second half
};

/** A row of cells, and whether it runs on into the next row (the program wrote past its end). */
struct Line : std::vector<Cell> {
    using std::vector<Cell>::vector;
    bool wrapped = false;
};

/** A cell anywhere in the history and the screen: line numbers keep counting as lines scroll. */
struct TextPos {
    int64_t line = 0;
    int col = 0;
    bool operator<(const TextPos &o) const { return line < o.line || (line == o.line && col < o.col); }
    bool operator==(const TextPos &o) const { return line == o.line && col == o.col; }
};

enum class CursorShape { Block, Underline, Bar };

/** A picture a program sent (the kitty graphics protocol), kept as a PNG. */
struct TermImage {
    uint32_t id = 0, number = 0;
    int width = 0, height = 0;
    std::vector<uint8_t> png;
    uint64_t serial = 0; // counts up: the newer the larger
};

/** A picture shown: part of it (sx, sy, sw, sh) from a cell on, scrolling with the text. */
struct Placement {
    uint32_t image = 0, id = 0;
    bool alt = false;      // on the alternate screen
    int64_t line = 0;      // its top row, as lines are numbered (TextPos)
    int col = 0;
    int cols = 1, rows = 1; // the cells it covers
    int sx = 0, sy = 0, sw = 0, sh = 0;
    int offX = 0, offY = 0; // pixels into its first cell
    int askedCols = 0, askedRows = 0; // the cells it was asked to fill (0: its own size, or in proportion)
    int z = 0;              // below 0: under the text
    /** Its size on the screen, pixels, for cells of this size. */
    void size(float cellW, float cellH, float &w, float &h) const;
};

class Terminal {
public:
    Terminal(int cols, int rows);

    /** Bytes from the program. */
    void feed(const char *data, size_t size);
    void resize(int cols, int rows);

    int cols() const { return cols_; }
    int rows() const { return rows_; }

    /** Row y of what is shown, `scrolledBack` lines up into the history (main screen only). */
    const Line &visibleLine(int y, int scrolledBack) const;
    int historySize() const { return alt_ ? 0 : int(history_.size()); }

    // Lines by absolute number: the history's first line is firstLine(), the screen's first
    // row is firstLine() + historySize(). Numbers stay with their lines as they scroll.
    int64_t firstLine() const { return alt_ ? 0 : dropped_; }
    int64_t endLine() const { return firstLine() + historySize() + rows_; }
    const Line *lineAt(int64_t line) const;
    /** The absolute number of row y as shown, `scrolledBack` lines into the history. */
    int64_t lineOfRow(int y, int scrolledBack) const { return firstLine() + historySize() - scrolledBack + y; }

    /** The text from a to b (inclusive, in reading order), wrapped rows joined, others ended by \n. */
    std::string text(TextPos a, TextPos b) const;
    /** The word around p (letters, digits and _-./~:@%+), as its first and last cell. */
    void wordAt(TextPos p, TextPos &from, TextPos &to) const;
    /** The line around p, across the rows it wraps on. */
    void lineAround(TextPos p, TextPos &from, TextPos &to) const;

    int cursorX() const { return cx_; }
    int cursorY() const { return cy_; }
    bool cursorVisible() const { return cursorVisible_; }
    CursorShape cursorShape() const { return cursorShape_; }
    bool cursorBlinks() const { return cursorBlinks_; }

    bool appCursorKeys() const { return appCursor_; }
    bool bracketedPaste() const { return bracketedPaste_; }
    bool altScreen() const { return alt_; }
    bool reverseVideo() const { return reverseVideo_; }
    /** Mouse reporting: 0 off, 1000 clicks, 1002 drags, 1003 all motion; SGR encoding or not. */
    int mouseMode() const { return mouseMode_; }
    bool mouseSgr() const { return mouseSgr_; }
    bool focusEvents() const { return focusEvents_; }

    const std::string &title() const { return title_; }

    /** What the terminal answers the program (device attributes, cursor position). */
    std::function<void(const std::string &)> reply;
    std::function<void()> bell;
    std::function<void(const std::string &)> titleChanged;

    /** Bumped on every change, so a frame is built only when something changed. */
    uint64_t generation() const { return generation_; }

    /** A cell's size in pixels: pictures are placed and sized by it, and programs ask for it. */
    void setCellSize(float w, float h) { cellW_ = std::max(1.0f, w); cellH_ = std::max(1.0f, h); }
    const std::vector<Placement> &placements() const { return placements_; }
    const TermImage *image(uint32_t id) const {
        const auto it = images_.find(id);
        return it == images_.end() ? nullptr : &it->second;
    }

private:
    struct Saved {
        int x = 0, y = 0;
        Style style;
        bool originMode = false, pendingWrap = false;
        int charset = 0;
        bool g0Lines = false, g1Lines = false;
    };

    // Parser
    enum class State { Ground, Escape, EscapeIntermediate, Csi, Osc, OscEscape, Ignore, IgnoreEscape, Apc, ApcEscape };
    // Pictures (graphics.cpp).
    struct GraphicsKeys;
    void graphics(const std::string &command);
    void graphicsDelete(const GraphicsKeys &k);
    void graphicsReply(const GraphicsKeys &k, const std::string &message, uint32_t id);
    void graphicsScrolled(int top, int bottom, int by);
    void graphicsCleared(bool history);
    std::map<uint32_t, TermImage> images_;
    std::vector<Placement> placements_;
    float cellW_ = 8, cellH_ = 16;
    std::string apc_;
    bool gfxChunked_ = false;
    std::string gfxKeys_, gfxData_;
    uint32_t gfxNextId_ = 0x40000000; // ids of ours, clear of those programs pick
    uint64_t gfxSerial_ = 0;
    void byte(uint8_t c);
    void codepoint(char32_t c);
    void control(uint8_t c);
    void escape(uint8_t c);
    void csi(uint8_t final);
    void osc();
    void sgr();
    void setMode(int mode, bool priv, bool on);
    int param(size_t i, int fallback) const;

    // Screen
    std::vector<Line> &screen() { return alt_ ? altLines_ : lines_; }
    const std::vector<Line> &screen() const { return alt_ ? altLines_ : lines_; }
    Line blankLine() const;
    Cell blank() const;
    void put(char32_t c);
    void newline();
    void index();
    void reverseIndex();
    void scrollUp(int top, int bottom, int n);
    void scrollDown(int top, int bottom, int n);
    void eraseInLine(int mode);
    void eraseInDisplay(int mode);
    void moveTo(int x, int y);
    void clampCursor();
    void saveCursor();
    void restoreCursor();
    void switchScreen(bool alt, bool saveRestore, bool clear);
    void reset();
    void changed() { generation_++; }

    int cols_, rows_;
    std::vector<Line> lines_, altLines_;
    std::deque<Line> history_;
    size_t historyLimit_ = 10000;
    int64_t dropped_ = 0; // lines let go off the history's top
    void trimHistory();
    void reflow(int cols, int rows);
    bool alt_ = false;

    int cx_ = 0, cy_ = 0;
    bool pendingWrap_ = false;
    Style style_;
    int top_ = 0, bottom_ = 0; // the scroll region, inclusive
    std::vector<bool> tabs_;
    Saved saved_, savedAlt_;
    char32_t lastPrinted_ = ' ';

    bool autowrap_ = true, originMode_ = false, insertMode_ = false, newlineMode_ = false;
    bool cursorVisible_ = true, cursorBlinks_ = true;
    CursorShape cursorShape_ = CursorShape::Block;
    bool appCursor_ = false, bracketedPaste_ = false, reverseVideo_ = false;
    int mouseMode_ = 0;
    bool mouseSgr_ = false, focusEvents_ = false;
    int charset_ = 0; // G0 or G1
    bool g0Lines_ = false, g1Lines_ = false;

    State state_ = State::Ground;
    std::vector<int> params_;      // -1 for a parameter left out
    std::vector<bool> subParam_;   // params_[i] followed a ':' (a sub-parameter of the one before)
    std::string intermediates_;
    char private_ = 0;
    std::string osc_;
    uint32_t utf8_ = 0;
    int utf8Left_ = 0;

    std::string title_;
    uint64_t generation_ = 0;
};

/** Columns a character takes: 0 (combining), 1 or 2 (wide). */
int charWidth(char32_t c);

} // namespace glasswork
