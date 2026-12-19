#include "terminal.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace glasswork {

namespace {

/** DEC special graphics (ESC ( 0): the line-drawing set, for 0x60..0x7e. */
const char32_t DEC_GRAPHICS[] = {
    U'◆', U'▒', U'␉', U'␌', U'␍', U'␊', U'°', U'±', U'␤', U'␋', U'┘', U'┐', U'┌', U'└', U'┼', U'⎺',
    U'⎻', U'─', U'⎼', U'⎽', U'├', U'┤', U'┴', U'┬', U'│', U'≤', U'≥', U'π', U'≠', U'£', U'·',
};

struct Range { char32_t from, to; };

const Range ZERO_WIDTH[] = {
    {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x0610, 0x061A}, {0x064B, 0x065F},
    {0x0E31, 0x0E31}, {0x0E34, 0x0E3A}, {0x0E47, 0x0E4E}, {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF},
    {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064}, {0x20D0, 0x20FF}, {0xFE00, 0xFE0F},
    {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF}, {0x1F3FB, 0x1F3FF}, {0xE0000, 0xE01EF},
};

const Range WIDE[] = {
    {0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0},
    {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F},
    {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5},
    {0x26CE, 0x26CE}, {0x26D4, 0x26D4}, {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5},
    {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728},
    {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797},
    {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55},
    {0x2E80, 0x303E}, {0x3041, 0x33FF}, {0x3400, 0x4DBF}, {0x4E00, 0x9FFF}, {0xA000, 0xA4CF},
    {0xA960, 0xA97F}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE10, 0xFE19}, {0xFE30, 0xFE6F},
    {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x16FE0, 0x16FE4}, {0x17000, 0x18AFF}, {0x1B000, 0x1B2FF},
    {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A},
    {0x1F200, 0x1F251}, {0x1F300, 0x1F320}, {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C},
    {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA}, {0x1F3CF, 0x1F3D3}, {0x1F3E0, 0x1F3F0},
    {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E}, {0x1F440, 0x1F440}, {0x1F442, 0x1F4FC},
    {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E}, {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A},
    {0x1F595, 0x1F596}, {0x1F5A4, 0x1F5A4}, {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5},
    {0x1F6CC, 0x1F6CC}, {0x1F6D0, 0x1F6D2}, {0x1F6D5, 0x1F6D7}, {0x1F6EB, 0x1F6EC},
    {0x1F6F4, 0x1F6FC}, {0x1F7E0, 0x1F7EB}, {0x1F90C, 0x1F93A}, {0x1F93C, 0x1F945},
    {0x1F947, 0x1F9FF}, {0x1FA70, 0x1FAFF}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD},
};

template <size_t N>
bool inRanges(const Range (&ranges)[N], char32_t c) {
    size_t lo = 0, hi = N;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (c < ranges[mid].from) hi = mid;
        else if (c > ranges[mid].to) lo = mid + 1;
        else return true;
    }
    return false;
}

} // namespace

int charWidth(char32_t c) {
    if (c < 0x300) return 1;
    if (inRanges(ZERO_WIDTH, c)) return 0;
    if (inRanges(WIDE, c)) return 2;
    return 1;
}

Terminal::Terminal(int cols, int rows) : cols_(std::max(cols, 1)), rows_(std::max(rows, 1)) {
    reset();
}

void Terminal::reset() {
    images_.clear();
    placements_.clear();
    virtuals_.clear();
    gfxChunked_ = false;
    lines_.assign(size_t(rows_), blankLine());
    altLines_.assign(size_t(rows_), blankLine());
    dropped_ += int64_t(history_.size());
    history_.clear();
    alt_ = false;
    cx_ = cy_ = 0;
    pendingWrap_ = false;
    style_ = {};
    top_ = 0;
    bottom_ = rows_ - 1;
    tabs_.assign(size_t(cols_), false);
    for (int x = 8; x < cols_; x += 8) tabs_[size_t(x)] = true;
    saved_ = savedAlt_ = {};
    autowrap_ = true;
    originMode_ = insertMode_ = newlineMode_ = false;
    cursorVisible_ = cursorBlinks_ = true;
    cursorShape_ = CursorShape::Block;
    appCursor_ = bracketedPaste_ = reverseVideo_ = false;
    mouseMode_ = 0;
    mouseSgr_ = focusEvents_ = false;
    charset_ = 0;
    g0Lines_ = g1Lines_ = false;
    changed();
}

Cell Terminal::blank() const {
    Cell c;
    c.style.bg = style_.bg; // erasing paints with the current background, as xterm does
    return c;
}

Line Terminal::blankLine() const { return Line(size_t(cols_), blank()); }

const Line &Terminal::visibleLine(int y, int scrolledBack) const {
    if (alt_ || scrolledBack <= 0) return screen()[size_t(y)];
    const int fromHistory = scrolledBack - y; // lines above the screen's top this row shows
    if (fromHistory > 0) return history_[history_.size() - size_t(fromHistory)];
    return lines_[size_t(y - scrolledBack)];
}

namespace {

/** A cell nothing was written to: a space with no background or decoration. */
bool emptyCell(const Cell &c) {
    return c.ch == ' ' && c.style.bg.kind == Color::Default && !(c.style.attrs & (INVERSE | UNDERLINE | STRIKE));
}

bool emptyLine(const Line &l) {
    for (const Cell &c : l) if (!emptyCell(c)) return false;
    return true;
}

} // namespace

void Terminal::trimHistory() {
    while (history_.size() > historyLimit_) {
        history_.pop_front();
        dropped_++;
    }
    // Pictures the history let go of.
    if (!placements_.empty()) {
        placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [&](const Placement &p) {
            return !p.alt && p.line + p.rows <= dropped_;
        }), placements_.end());
    }
}

/**
 * The main screen and its history at a new width: rows the program wrote past the end of are
 * joined back into their lines and cut again at the new width, so text wraps where it now ends.
 */
void Terminal::reflow(int cols, int rows) {
    Saved &cursor = saved_;
    int &cx = alt_ ? cursor.x : cx_;
    int &cy = alt_ ? cursor.y : cy_;

    // The lines, joined: the history, then the screen down to the cursor or the last row used.
    int lastUsed = cy;
    for (int y = rows_ - 1; y > cy; y--) {
        if (!emptyLine(lines_[size_t(y)])) { lastUsed = y; break; }
    }
    std::vector<Line> logical;
    Line acc;
    size_t cursorLine = 0, cursorOffset = 0;
    std::vector<size_t> rowLogical; // each row taken: the line it is part of (for the pictures)
    auto take = [&](Line &l, bool cursorRow) {
        rowLogical.push_back(logical.size());
        if (cursorRow) {
            cursorLine = logical.size();
            cursorOffset = acc.size() + size_t(cx);
        }
        const bool wrapped = l.wrapped;
        if (!wrapped) while (!l.empty() && emptyCell(l.back())) l.pop_back();
        acc.insert(acc.end(), l.begin(), l.end());
        if (!wrapped) {
            logical.push_back(std::move(acc));
            acc = Line();
        }
    };
    for (auto &l : history_) take(l, false);
    for (int y = 0; y <= lastUsed; y++) take(lines_[size_t(y)], y == cy);
    if (!acc.empty()) logical.push_back(std::move(acc));

    // Cut again at the new width; a wide character that does not fit goes to the next row.
    std::vector<Line> out;
    int newCx = 0, newCy = 0;
    std::vector<size_t> logicalStart(logical.size() + 1, 0);
    for (size_t i = 0; i < logical.size(); i++) {
        logicalStart[i] = out.size();
        const Line &l = logical[i];
        const bool hasCursor = i == cursorLine;
        size_t pos = 0;
        do {
            Line row;
            row.reserve(size_t(cols));
            while (pos < l.size() && int(row.size()) < cols) {
                const Cell &c = l[pos];
                if (c.width == 0 && row.empty()) { pos++; continue; } // half a character cut off
                const int w = c.width == 2 ? 2 : 1;
                if (int(row.size()) + w > cols) {
                    if (row.empty()) { pos += size_t(w); row.push_back(Cell{}); } // cannot fit at all
                    break;
                }
                if (hasCursor && pos == cursorOffset) { newCy = int(out.size()); newCx = int(row.size()); }
                row.push_back(c);
                if (w == 2 && pos + 1 < l.size()) row.push_back(l[pos + 1]);
                pos += size_t(w);
            }
            if (hasCursor && cursorOffset >= l.size() && pos >= l.size()) {
                // Past the text (after a prompt, say): as far past the end as it was.
                newCy = int(out.size());
                newCx = std::min(int(row.size() + (cursorOffset - l.size())), cols - 1);
            }
            row.wrapped = pos < l.size();
            row.resize(size_t(cols), Cell{});
            out.push_back(std::move(row));
        } while (pos < l.size());
    }
    if (out.empty()) out.push_back(Line(size_t(cols), Cell{}));
    // The pictures go where their lines went: as far into the line as they were.
    logicalStart[logical.size()] = out.size();
    for (Placement &p : placements_) {
        if (p.alt || p.line < dropped_) continue;
        const size_t k = size_t(p.line - dropped_);
        if (k >= rowLogical.size()) { p.line = dropped_ + int64_t(out.size() + (k - rowLogical.size())); continue; }
        const size_t li = std::min(rowLogical[k], logical.size());
        size_t firstRow = k;
        while (firstRow > 0 && rowLogical[firstRow - 1] == rowLogical[k]) firstRow--;
        p.line = dropped_ + int64_t(logicalStart[li] + (k - firstRow));
    }

    // The last rows are the screen; the cursor's row must be one of them.
    while (int(out.size()) > rows && newCy < int(out.size()) - rows && emptyLine(out.back())) out.pop_back();
    const size_t inHistory = out.size() > size_t(rows) ? out.size() - size_t(rows) : 0;
    history_.assign(std::make_move_iterator(out.begin()), std::make_move_iterator(out.begin() + long(inHistory)));
    lines_.assign(std::make_move_iterator(out.begin() + long(inHistory)), std::make_move_iterator(out.end()));
    while (int(lines_.size()) < rows) lines_.push_back(Line(size_t(cols), Cell{}));
    trimHistory();
    cy = std::clamp(newCy - int(inHistory), 0, rows - 1);
    cx = std::clamp(newCx, 0, cols - 1);
}

void Terminal::resize(int cols, int rows) {
    cols = std::max(cols, 1);
    rows = std::max(rows, 1);
    if (cols == cols_ && rows == rows_) return;

    if (cols != cols_) {
        reflow(cols, rows);
    } else {
        // Same width: rows taken away come off the top into the history when the cursor
        // would fall off, else off the bottom; rows added are blank.
        int &cy = alt_ ? saved_.y : cy_;
        while (int(lines_.size()) > rows) {
            if (cy >= rows) {
                history_.push_back(std::move(lines_.front()));
                lines_.erase(lines_.begin());
                cy--;
            } else {
                lines_.pop_back();
            }
        }
        while (int(lines_.size()) < rows) lines_.push_back(Line(size_t(cols), Cell{}));
        trimHistory();
    }

    // The alternate screen is the program's to redraw: cut or padded, and the cursor kept on it.
    if (alt_) {
        while (int(altLines_.size()) > rows) {
            if (cy_ >= rows) { altLines_.erase(altLines_.begin()); cy_--; }
            else altLines_.pop_back();
        }
    } else {
        altLines_.resize(size_t(std::min<int>(int(altLines_.size()), rows)));
    }
    for (auto &l : altLines_) { l.resize(size_t(cols), Cell{}); l.wrapped = false; }
    while (int(altLines_.size()) < rows) altLines_.push_back(Line(size_t(cols), Cell{}));

    cols_ = cols;
    rows_ = rows;
    top_ = 0;
    bottom_ = rows_ - 1;
    tabs_.assign(size_t(cols_), false);
    for (int x = 8; x < cols_; x += 8) tabs_[size_t(x)] = true;
    pendingWrap_ = false;
    clampCursor();
    savedAlt_.x = std::min(savedAlt_.x, cols_ - 1);
    savedAlt_.y = std::min(savedAlt_.y, rows_ - 1);
    saved_.x = std::min(saved_.x, cols_ - 1);
    saved_.y = std::min(saved_.y, rows_ - 1);
    changed();
}

// ── Text ─────────────────────────────────────────────────────────────────────────────────

const Line *Terminal::lineAt(int64_t line) const {
    const int64_t i = line - firstLine();
    if (i < 0) return nullptr;
    if (i < historySize()) return &history_[size_t(i)];
    const int64_t y = i - historySize();
    return y < rows_ ? &screen()[size_t(y)] : nullptr;
}

std::string Terminal::text(TextPos a, TextPos b) const {
    if (b < a) std::swap(a, b);
    std::string out;
    for (int64_t n = a.line; n <= b.line; n++) {
        const Line *l = lineAt(n);
        if (!l) continue;
        const int from = n == a.line ? a.col : 0;
        const int to = n == b.line ? std::min(b.col, int(l->size()) - 1) : int(l->size()) - 1;
        std::string row;
        int lastInk = -1;
        for (int x = from; x <= to; x++) {
            const Cell &c = (*l)[size_t(x)];
            if (c.width == 0) continue;
            const char32_t ch = c.ch;
            if (ch < 0x80) row += char(ch);
            else if (ch < 0x800) { row += char(0xC0 | (ch >> 6)); row += char(0x80 | (ch & 0x3F)); }
            else if (ch < 0x10000) { row += char(0xE0 | (ch >> 12)); row += char(0x80 | ((ch >> 6) & 0x3F)); row += char(0x80 | (ch & 0x3F)); }
            else { row += char(0xF0 | (ch >> 18)); row += char(0x80 | ((ch >> 12) & 0x3F)); row += char(0x80 | ((ch >> 6) & 0x3F)); row += char(0x80 | (ch & 0x3F)); }
            if (ch != ' ') lastInk = int(row.size());
        }
        const bool runsOn = l->wrapped && n < b.line;
        if (!runsOn) row.resize(size_t(std::max(lastInk, 0))); // trailing spaces are not text
        out += row;
        if (n < b.line && !runsOn) out += '\n';
    }
    return out;
}

namespace {
bool wordChar(char32_t c) {
    if (c >= 0x80) return c != 0x3000 && charWidth(c) > 0; // letters of other scripts
    return std::isalnum(int(c)) || std::strchr("_-./~:@%+#=?&", int(c));
}
}

void Terminal::wordAt(TextPos p, TextPos &from, TextPos &to) const {
    from = to = p;
    const Line *l = lineAt(p.line);
    if (!l || p.col >= int(l->size())) return;
    auto at = [&](TextPos q) -> const Cell * {
        const Line *line = lineAt(q.line);
        return line && q.col >= 0 && q.col < int(line->size()) ? &(*line)[size_t(q.col)] : nullptr;
    };
    const Cell *here = at(p);
    const bool word = here && wordChar(here->ch);
    auto same = [&](const Cell *c) {
        if (!c) return false;
        if (c->width == 0) return true;
        return word ? wordChar(c->ch) : (c->ch == here->ch);
    };
    // Back, across rows that wrapped into this one.
    while (true) {
        TextPos q = from;
        if (q.col > 0) q.col--;
        else {
            const Line *prev = lineAt(q.line - 1);
            if (!prev || !prev->wrapped) break;
            q = {q.line - 1, int(prev->size()) - 1};
        }
        if (!same(at(q))) break;
        from = q;
    }
    while (true) {
        TextPos q = to;
        const Line *line = lineAt(q.line);
        if (q.col + 1 < int(line->size())) q.col++;
        else {
            if (!line->wrapped || !lineAt(q.line + 1)) break;
            q = {q.line + 1, 0};
        }
        if (!same(at(q))) break;
        to = q;
    }
}

void Terminal::lineAround(TextPos p, TextPos &from, TextPos &to) const {
    from = {p.line, 0};
    while (const Line *prev = lineAt(from.line - 1)) {
        if (!prev->wrapped) break;
        from.line--;
    }
    to = p;
    while (const Line *l = lineAt(to.line)) {
        if (!l->wrapped || !lineAt(to.line + 1)) break;
        to.line++;
    }
    to.col = cols_ - 1;
}

// ── Input ────────────────────────────────────────────────────────────────────────────────

void Terminal::feed(const char *data, size_t size) {
    for (size_t i = 0; i < size; i++) byte(uint8_t(data[i]));
    changed();
}

void Terminal::byte(uint8_t c) {
    // Strings (OSC, DCS…) take bytes raw until their terminator.
    switch (state_) {
    case State::Osc:
        if (c == 0x07) { osc(true); state_ = State::Ground; }
        else if (c == 0x1b) state_ = State::OscEscape;
        else if (osc_.size() < (8u << 20)) osc_ += char(c); // (text for the clipboard can be long)
        return;
    case State::OscEscape:
        if (c == '\\') { osc(); state_ = State::Ground; return; }
        osc(); // the ESC began something else
        state_ = State::Escape;
        intermediates_.clear();
        break;
    case State::Apc: // an application command: a picture's (ESC _ G … ESC \), else nothing of ours
        if (c == 0x1b) state_ = State::ApcEscape;
        else if (apc_.size() < (64u << 20)) apc_ += char(c);
        return;
    case State::ApcEscape:
        if (c == '\\') {
            state_ = State::Ground;
            if (!apc_.empty() && apc_[0] == 'G') graphics(apc_.substr(1));
            apc_.clear();
            apc_.shrink_to_fit();
            return;
        }
        apc_.clear();
        state_ = State::Escape;
        break;
    case State::Ignore:
        if (c == 0x1b) state_ = State::IgnoreEscape;
        else if (c == 0x07) state_ = State::Ground;
        return;
    case State::IgnoreEscape:
        state_ = c == '\\' ? State::Ground : State::Ignore;
        return;
    default:
        break;
    }

    // C0 controls act in the middle of sequences too (except ESC, CAN and SUB, which abort).
    if (c < 0x20 || c == 0x7f) {
        if (c == 0x1b) {
            utf8Left_ = 0;
            state_ = State::Escape;
            intermediates_.clear();
            return;
        }
        if (c == 0x18 || c == 0x1a) { state_ = State::Ground; return; }
        if (c == 0x7f) return;
        control(c);
        return;
    }

    switch (state_) {
    case State::Ground:
        if (utf8Left_ > 0) {
            if ((c & 0xC0) == 0x80) {
                utf8_ = (utf8_ << 6) | (c & 0x3F);
                if (--utf8Left_ == 0) codepoint(char32_t(utf8_));
                return;
            }
            utf8Left_ = 0;
            codepoint(0xFFFD);
        }
        if (c < 0x80) codepoint(c);
        else if ((c & 0xE0) == 0xC0) { utf8_ = c & 0x1F; utf8Left_ = 1; }
        else if ((c & 0xF0) == 0xE0) { utf8_ = c & 0x0F; utf8Left_ = 2; }
        else if ((c & 0xF8) == 0xF0) { utf8_ = c & 0x07; utf8Left_ = 3; }
        else codepoint(0xFFFD);
        return;
    case State::Escape:
    case State::EscapeIntermediate:
        if (c >= 0x20 && c <= 0x2f) {
            intermediates_ += char(c);
            state_ = State::EscapeIntermediate;
            return;
        }
        if (state_ == State::Escape) {
            if (c == '[') {
                state_ = State::Csi;
                params_.clear();
                subParam_.clear();
                intermediates_.clear();
                private_ = 0;
                return;
            }
            if (c == ']') { state_ = State::Osc; osc_.clear(); return; }
            if (c == '_') { state_ = State::Apc; apc_.clear(); return; }
            if (c == 'P' || c == 'X' || c == '^') { state_ = State::Ignore; return; }
        }
        state_ = State::Ground;
        escape(c);
        return;
    case State::Csi:
        if (c >= '0' && c <= '9') {
            if (params_.empty()) { params_.push_back(-1); subParam_.push_back(false); }
            int &p = params_.back();
            p = (p < 0 ? 0 : p) * 10 + (c - '0');
            if (p > 65535) p = 65535;
        } else if (c == ';' || c == ':') {
            if (params_.empty()) { params_.push_back(-1); subParam_.push_back(false); }
            params_.push_back(-1);
            subParam_.push_back(c == ':');
        } else if (c >= '<' && c <= '?') {
            private_ = char(c);
        } else if (c >= 0x20 && c <= 0x2f) {
            intermediates_ += char(c);
        } else if (c >= 0x40 && c <= 0x7e) {
            state_ = State::Ground;
            csi(c);
        }
        return;
    default:
        return;
    }
}

void Terminal::control(uint8_t c) {
    switch (c) {
    case 0x07: if (bell) bell(); break;
    case 0x08: // backspace
        if (cx_ > 0) cx_--;
        pendingWrap_ = false;
        break;
    case 0x09: { // tab
        int x = cx_ + 1;
        while (x < cols_ - 1 && !tabs_[size_t(x)]) x++;
        cx_ = std::min(x, cols_ - 1);
        pendingWrap_ = false;
        break;
    }
    case 0x0a: case 0x0b: case 0x0c:
        if (newlineMode_) cx_ = 0;
        index();
        break;
    case 0x0d: cx_ = 0; pendingWrap_ = false; break;
    case 0x0e: charset_ = 1; break; // SO
    case 0x0f: charset_ = 0; break; // SI
    default: break;
    }
}

void Terminal::codepoint(char32_t c) {
    const bool lines = charset_ == 0 ? g0Lines_ : g1Lines_;
    if (lines && c >= 0x60 && c <= 0x7e) c = DEC_GRAPHICS[c - 0x60];
    put(c);
}

void Terminal::put(char32_t c) {
    const int w = charWidth(c);
    auto &scr = screen();
    if (w == 0) { // a combining mark: kept out (the cell holds one character), but for a placeholder's
        if (phOn_) placeholderMark(c);
        return;
    }
    phOn_ = false;
    if (pendingWrap_ && autowrap_) {
        scr[size_t(cy_)].wrapped = true;
        cx_ = 0;
        index();
    }
    pendingWrap_ = false;
    if (w == 2 && cx_ == cols_ - 1) { // a wide character does not fit: it goes on the next line
        if (autowrap_) {
            scr[size_t(cy_)][size_t(cx_)] = blank();
            scr[size_t(cy_)].wrapped = true;
            cx_ = 0;
            index();
        } else {
            return;
        }
    }
    Line &line = scr[size_t(cy_)];
    if (insertMode_) {
        line.insert(line.begin() + cx_, size_t(w), blank());
        line.resize(size_t(cols_));
    }
    // Writing over half of a wide character leaves the other half blank.
    if (line[size_t(cx_)].width == 0 && cx_ > 0) line[size_t(cx_ - 1)] = blank();
    if (cx_ + w < cols_ && line[size_t(cx_ + w - 1)].width == 2) line[size_t(cx_ + w)] = blank();

    Cell cell;
    cell.ch = c;
    cell.style = style_;
    cell.width = uint8_t(w);
    line[size_t(cx_)] = cell;
    if (c == PLACEHOLDER) {
        phOn_ = true;
        phX_ = cx_;
        phY_ = cy_;
    }
    if (w == 2) {
        Cell rest = cell;
        rest.ch = ' ';
        rest.width = 0;
        line[size_t(cx_ + 1)] = rest;
    }
    lastPrinted_ = c;
    if (cx_ + w >= cols_) {
        cx_ = cols_ - 1;
        pendingWrap_ = true;
    } else {
        cx_ += w;
    }
}

// ── Screen operations ────────────────────────────────────────────────────────────────────

void Terminal::scrollUp(int top, int bottom, int n) {
    auto &scr = screen();
    n = std::min(n, bottom - top + 1);
    // The pictures go with their rows. Rows the history takes keep their numbers (those under
    // the region, which stay, get later ones); else the region's rows move up by n.
    if (!placements_.empty()) {
        if (!alt_ && top == 0) {
            const int64_t under = lineOfRow(bottom, 0);
            for (Placement &p : placements_) if (!p.alt && p.line > under) p.line += n;
        } else {
            graphicsScrolled(top, bottom, -n);
        }
    }
    for (int i = 0; i < n; i++) {
        if (!alt_ && top == 0) {
            history_.push_back(std::move(scr[size_t(top)]));
            trimHistory();
        }
        scr.erase(scr.begin() + top);
        scr.insert(scr.begin() + bottom, blankLine());
    }
}

void Terminal::scrollDown(int top, int bottom, int n) {
    auto &scr = screen();
    n = std::min(n, bottom - top + 1);
    graphicsScrolled(top, bottom, n);
    for (int i = 0; i < n; i++) {
        scr.erase(scr.begin() + bottom);
        scr.insert(scr.begin() + top, blankLine());
    }
}

void Terminal::index() {
    pendingWrap_ = false;
    if (cy_ == bottom_) scrollUp(top_, bottom_, 1);
    else if (cy_ < rows_ - 1) cy_++;
}

void Terminal::reverseIndex() {
    pendingWrap_ = false;
    if (cy_ == top_) scrollDown(top_, bottom_, 1);
    else if (cy_ > 0) cy_--;
}

void Terminal::newline() {
    cx_ = 0;
    index();
}

void Terminal::moveTo(int x, int y) {
    pendingWrap_ = false;
    if (originMode_) {
        y += top_;
        cy_ = std::clamp(y, top_, bottom_);
    } else {
        cy_ = std::clamp(y, 0, rows_ - 1);
    }
    cx_ = std::clamp(x, 0, cols_ - 1);
}

void Terminal::clampCursor() {
    cx_ = std::clamp(cx_, 0, cols_ - 1);
    cy_ = std::clamp(cy_, 0, rows_ - 1);
}

void Terminal::eraseInLine(int mode) {
    Line &line = screen()[size_t(cy_)];
    int from = 0, to = cols_;
    if (mode == 0) from = cx_;
    else if (mode == 1) to = cx_ + 1;
    for (int x = from; x < to; x++) line[size_t(x)] = blank();
    pendingWrap_ = false;
}

void Terminal::eraseInDisplay(int mode) {
    auto &scr = screen();
    if (mode == 2 || mode == 3) graphicsCleared(mode == 3);
    if (mode == 0) {
        eraseInLine(0);
        for (int y = cy_ + 1; y < rows_; y++) scr[size_t(y)] = blankLine();
    } else if (mode == 1) {
        eraseInLine(1);
        for (int y = 0; y < cy_; y++) scr[size_t(y)] = blankLine();
    } else if (mode == 2) {
        for (auto &l : scr) l = blankLine();
    } else if (mode == 3 && !alt_) {
        dropped_ += int64_t(history_.size());
        history_.clear();
    }
}

void Terminal::saveCursor() {
    Saved &s = alt_ ? savedAlt_ : saved_;
    s.x = cx_;
    s.y = cy_;
    s.style = style_;
    s.originMode = originMode_;
    s.pendingWrap = pendingWrap_;
    s.charset = charset_;
    s.g0Lines = g0Lines_;
    s.g1Lines = g1Lines_;
}

void Terminal::restoreCursor() {
    const Saved &s = alt_ ? savedAlt_ : saved_;
    cx_ = s.x;
    cy_ = s.y;
    style_ = s.style;
    originMode_ = s.originMode;
    pendingWrap_ = s.pendingWrap;
    charset_ = s.charset;
    g0Lines_ = s.g0Lines;
    g1Lines_ = s.g1Lines;
    clampCursor();
}

void Terminal::switchScreen(bool alt, bool saveRestore, bool clear) {
    if (alt == alt_) return;
    // The alternate screen starts and ends with no pictures.
    placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [](const Placement &p) { return p.alt; }), placements_.end());
    if (alt) {
        if (saveRestore) saveCursor();
        alt_ = true;
        if (clear) for (auto &l : altLines_) l = blankLine();
    } else {
        if (clear) for (auto &l : altLines_) l = blankLine();
        alt_ = false;
        if (saveRestore) restoreCursor();
    }
    top_ = 0;
    bottom_ = rows_ - 1;
    pendingWrap_ = false;
}

// ── Sequences ────────────────────────────────────────────────────────────────────────────

int Terminal::param(size_t i, int fallback) const {
    // The i-th parameter that is not a sub-parameter.
    size_t n = 0;
    for (size_t k = 0; k < params_.size(); k++) {
        if (subParam_[k]) continue;
        if (n++ == i) return params_[k] < 0 ? fallback : params_[k];
    }
    return fallback;
}

void Terminal::escape(uint8_t c) {
    if (!intermediates_.empty()) {
        const char i = intermediates_[0];
        if (i == '(' || i == ')') {
            bool &lines = i == '(' ? g0Lines_ : g1Lines_;
            lines = c == '0';
        } else if (i == '#' && c == '8') { // DECALN: fill with E
            for (auto &l : screen())
                for (auto &cell : l) { cell = Cell{}; cell.ch = 'E'; }
        }
        return;
    }
    switch (c) {
    case '7': saveCursor(); break;
    case '8': restoreCursor(); break;
    case 'D': index(); break;
    case 'E': newline(); break;
    case 'H': tabs_[size_t(cx_)] = true; break;
    case 'M': reverseIndex(); break;
    case 'c': reset(); break;
    case '=': case '>': break; // keypad modes: the keypad sends what it is labelled with
    default: break;
    }
}

void Terminal::csi(uint8_t final) {
    const int n1 = std::max(param(0, 1), 1);
    auto &scr = screen();

    if (private_ == '?' && (final == 'h' || final == 'l')) {
        for (size_t i = 0; i < params_.size(); i++) setMode(params_[i], true, final == 'h');
        return;
    }
    if (private_ == '>' || private_ == '=') {
        if (final == 'c' && private_ == '>' && reply) reply("\x1b[>1;10;0c"); // secondary DA
        return; // modifyOtherKeys and friends: not supported
    }
    if (!intermediates_.empty()) {
        if (intermediates_ == " " && final == 'q') { // DECSCUSR
            const int s = param(0, 0);
            cursorBlinks_ = s == 0 || s % 2 == 1;
            cursorShape_ = s <= 2 ? CursorShape::Block : s <= 4 ? CursorShape::Underline : CursorShape::Bar;
        } else if (intermediates_ == "!" && final == 'p') { // DECSTR: soft reset
            style_ = {};
            insertMode_ = originMode_ = false;
            autowrap_ = cursorVisible_ = true;
            top_ = 0;
            bottom_ = rows_ - 1;
            saved_ = savedAlt_ = {};
        }
        return;
    }

    switch (final) {
    case '@': { // ICH
        Line &line = scr[size_t(cy_)];
        const int n = std::min(n1, cols_ - cx_);
        line.insert(line.begin() + cx_, size_t(n), blank());
        line.resize(size_t(cols_));
        break;
    }
    case 'A': case 'F': // CUU, CPL: up, stopping at the top margin when below it
        cy_ = std::max(cy_ - n1, cy_ >= top_ ? top_ : 0);
        if (final == 'F') cx_ = 0;
        pendingWrap_ = false;
        break;
    case 'B': case 'e': case 'E': // CUD, VPR, CNL
        cy_ = std::min(cy_ + n1, cy_ <= bottom_ ? bottom_ : rows_ - 1);
        if (final == 'E') cx_ = 0;
        pendingWrap_ = false;
        break;
    case 'C': case 'a': cx_ = std::min(cx_ + n1, cols_ - 1); pendingWrap_ = false; break;
    case 'D': cx_ = std::max(std::min(cx_, cols_ - 1) - n1, 0); pendingWrap_ = false; break;
    case 'G': case '`': cx_ = std::min(n1 - 1, cols_ - 1); pendingWrap_ = false; break;
    case 'H': case 'f': moveTo(std::max(param(1, 1), 1) - 1, n1 - 1); break;
    case 'I': for (int i = 0; i < n1; i++) control(0x09); break;
    case 'Z': // CBT
        for (int i = 0; i < n1 && cx_ > 0; i++) {
            do cx_--; while (cx_ > 0 && !tabs_[size_t(cx_)]);
        }
        pendingWrap_ = false;
        break;
    case 'J': eraseInDisplay(param(0, 0)); break;
    case 'K': eraseInLine(param(0, 0)); break;
    case 'L': // IL
        if (cy_ >= top_ && cy_ <= bottom_) { scrollDown(cy_, bottom_, n1); cx_ = 0; pendingWrap_ = false; }
        break;
    case 'M': // DL
        if (cy_ >= top_ && cy_ <= bottom_) {
            // deleted lines do not go to the history: only a scroll of the whole screen does
            for (int i = 0; i < std::min(n1, bottom_ - cy_ + 1); i++) {
                scr.erase(scr.begin() + cy_);
                scr.insert(scr.begin() + bottom_, blankLine());
            }
            cx_ = 0;
            pendingWrap_ = false;
        }
        break;
    case 'P': { // DCH
        Line &line = scr[size_t(cy_)];
        const int n = std::min(n1, cols_ - cx_);
        line.erase(line.begin() + cx_, line.begin() + cx_ + n);
        line.resize(size_t(cols_), blank());
        pendingWrap_ = false;
        break;
    }
    case 'S': scrollUp(top_, bottom_, n1); break;
    case 'T': scrollDown(top_, bottom_, n1); break;
    case 'X': { // ECH
        Line &line = scr[size_t(cy_)];
        for (int x = cx_; x < std::min(cols_, cx_ + n1); x++) line[size_t(x)] = blank();
        pendingWrap_ = false;
        break;
    }
    case 'b': // REP
        for (int i = 0; i < std::min(n1, 65535); i++) put(lastPrinted_);
        break;
    case 'c': if (reply) reply("\x1b[?62;22c"); break; // VT220 with ANSI color
    case 'd': moveTo(cx_, n1 - 1); break;
    case 'g':
        if (param(0, 0) == 0) tabs_[size_t(cx_)] = false;
        else if (param(0, 0) == 3) std::fill(tabs_.begin(), tabs_.end(), false);
        break;
    case 'h': case 'l':
        for (size_t i = 0; i < params_.size(); i++) setMode(params_[i], false, final == 'h');
        break;
    case 'm': sgr(); break;
    case 'n':
        if (!reply) break;
        if (private_ == '?') {
            // Whether the screen is dark or light (996): 997;1 dark, 997;2 light.
            if (param(0, 0) == 996 && colorOf) {
                const uint32_t g = colorOf(257);
                const float l = (0.2126f * float((g >> 16) & 0xff) + 0.7152f * float((g >> 8) & 0xff) + 0.0722f * float(g & 0xff)) / 255;
                reply(l < 0.5f ? "\x1b[?997;1n" : "\x1b[?997;2n");
            }
            break;
        }
        if (param(0, 0) == 5) reply("\x1b[0n");
        else if (param(0, 0) == 6) {
            const int y = originMode_ ? cy_ - top_ : cy_;
            reply("\x1b[" + std::to_string(y + 1) + ";" + std::to_string(cx_ + 1) + "R");
        }
        break;
    case 'r': { // DECSTBM
        const int t = std::max(param(0, 1), 1) - 1;
        const int b = (param(1, rows_) <= 0 ? rows_ : std::min(param(1, rows_), rows_)) - 1;
        if (t < b) {
            top_ = t;
            bottom_ = b;
            moveTo(0, 0);
        }
        break;
    }
    case 's': saveCursor(); break;
    case 'u': restoreCursor(); break;
    case 't': // window operations: report the size, in characters or pixels, and a cell's; ignore the rest
        if (!reply) break;
        if (param(0, 0) == 18) reply("\x1b[8;" + std::to_string(rows_) + ";" + std::to_string(cols_) + "t");
        else if (param(0, 0) == 14) reply("\x1b[4;" + std::to_string(int(cellH_ * float(rows_))) + ";" + std::to_string(int(cellW_ * float(cols_))) + "t");
        else if (param(0, 0) == 16) reply("\x1b[6;" + std::to_string(int(cellH_)) + ";" + std::to_string(int(cellW_)) + "t");
        break;
    default: break;
    }
}

void Terminal::setMode(int mode, bool priv, bool on) {
    if (!priv) {
        if (mode == 4) insertMode_ = on;
        else if (mode == 20) newlineMode_ = on;
        return;
    }
    switch (mode) {
    case 1: appCursor_ = on; break;
    case 3: // DECCOLM: 80/132 columns. The window decides the size: only clear, as xterm does
        for (auto &l : screen()) l = blankLine();
        moveTo(0, 0);
        break;
    case 5: reverseVideo_ = on; break;
    case 6: originMode_ = on; moveTo(0, 0); break;
    case 7: autowrap_ = on; break;
    case 12: cursorBlinks_ = on; break;
    case 25: cursorVisible_ = on; break;
    case 47: case 1047: switchScreen(on, false, mode == 1047); break;
    case 1048: if (on) saveCursor(); else restoreCursor(); break;
    case 1049: switchScreen(on, true, true); break;
    case 1000: case 1002: case 1003: mouseMode_ = on ? mode : 0; break;
    case 1004: focusEvents_ = on; break;
    case 1006: mouseSgr_ = on; break;
    case 2004: bracketedPaste_ = on; break;
    default: break;
    }
}

void Terminal::sgr() {
    if (params_.empty()) { style_ = {}; return; }
    for (size_t i = 0; i < params_.size(); i++) {
        const int p = params_[i] < 0 ? 0 : params_[i];
        // The extended colors: 38;5;n, 38;2;r;g;b, or with colons (38:5:n, 38:2::r:g:b).
        if (p == 38 || p == 48 || p == 58) {
            Color c;
            size_t j = i + 1;
            const bool colon = j < params_.size() && subParam_[j];
            auto at = [&](size_t k) { return k < params_.size() ? std::max(params_[k], 0) : 0; };
            if (j < params_.size() && params_[j] == 5) {
                c = {Color::Indexed, uint32_t(at(j + 1) & 0xff)};
                i = j + 1;
            } else if (j < params_.size() && params_[j] == 2) {
                size_t k = j + 1;
                if (colon) {
                    // 38:2:<colorspace>:r:g:b; the colorspace is often left out (38:2:r:g:b)
                    size_t count = 0;
                    while (j + 1 + count < params_.size() && subParam_[j + 1 + count]) count++;
                    if (count >= 4) k++;
                }
                c = {Color::Rgb, uint32_t((at(k) & 0xff) << 16 | (at(k + 1) & 0xff) << 8 | (at(k + 2) & 0xff))};
                i = k + 2;
            } else {
                continue;
            }
            if (colon) while (i + 1 < params_.size() && subParam_[i + 1]) i++;
            if (p == 38) style_.fg = c;
            else if (p == 48) style_.bg = c;
            continue;
        }
        if (i > 0 && subParam_[i]) continue; // e.g. 4:3 (curly underline): taken as underline
        switch (p) {
        case 0: style_ = {}; break;
        case 1: style_.attrs |= BOLD; break;
        case 2: style_.attrs |= DIM; break;
        case 3: style_.attrs |= ITALIC; break;
        case 4: style_.attrs |= UNDERLINE; break;
        case 5: case 6: style_.attrs |= BLINK; break;
        case 7: style_.attrs |= INVERSE; break;
        case 8: style_.attrs |= HIDDEN; break;
        case 9: style_.attrs |= STRIKE; break;
        case 21: style_.attrs |= UNDERLINE; break;
        case 22: style_.attrs &= ~(BOLD | DIM); break;
        case 23: style_.attrs &= ~ITALIC; break;
        case 24: style_.attrs &= ~UNDERLINE; break;
        case 25: style_.attrs &= ~BLINK; break;
        case 27: style_.attrs &= ~INVERSE; break;
        case 28: style_.attrs &= ~HIDDEN; break;
        case 29: style_.attrs &= ~STRIKE; break;
        case 39: style_.fg = {}; break;
        case 49: style_.bg = {}; break;
        default:
            if (p >= 30 && p <= 37) style_.fg = {Color::Indexed, uint32_t(p - 30)};
            else if (p >= 40 && p <= 47) style_.bg = {Color::Indexed, uint32_t(p - 40)};
            else if (p >= 90 && p <= 97) style_.fg = {Color::Indexed, uint32_t(p - 90 + 8)};
            else if (p >= 100 && p <= 107) style_.bg = {Color::Indexed, uint32_t(p - 100 + 8)};
            break;
        }
    }
}

void Terminal::osc(bool bell) {
    const size_t semi = osc_.find(';');
    const std::string code = osc_.substr(0, semi);
    const std::string value = semi == std::string::npos ? std::string() : osc_.substr(semi + 1);
    // Colors asked for (a ? in place of one): programs find out this way whether the screen
    // is dark, and choose their own colors by it. Answered in xterm's form, ended as the
    // question was. (Colors set this way are not taken: the screen keeps its own.)
    auto answer = [&](const std::string &what, int which) {
        if (!reply || !colorOf) return;
        const uint32_t c = colorOf(which);
        char rgb[40];
        snprintf(rgb, sizeof rgb, "rgb:%02x%02x/%02x%02x/%02x%02x", (c >> 16) & 0xff, (c >> 16) & 0xff, (c >> 8) & 0xff, (c >> 8) & 0xff, c & 0xff, c & 0xff);
        reply("\x1b]" + what + ";" + rgb + (bell ? "\x07" : "\x1b\\"));
    };
    if (code == "52") {
        // 52;<which>;<base64>: the text is put on the clipboard (whichever is named: there is
        // one). A ? in place of the text asks for the clipboard's: not answered, a program
        // (or a file shown with cat) has no business reading it.
        const size_t mid = value.find(';');
        const std::string data = mid == std::string::npos ? std::string() : value.substr(mid + 1);
        if (clipboardSet && data != "?") {
            std::string text;
            uint32_t acc = 0;
            int bits = 0;
            for (unsigned char ch : data) {
                int v;
                if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
                else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
                else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
                else if (ch == '+' || ch == '-') v = 62;
                else if (ch == '/' || ch == '_') v = 63;
                else continue;
                acc = acc << 6 | uint32_t(v);
                bits += 6;
                if (bits >= 8) { bits -= 8; text += char((acc >> bits) & 0xff); }
            }
            clipboardSet(text);
        }
    } else if (code == "10" || code == "11" || code == "12") {
        // 10;?;? asks for the text's color then the ground's: each ? is the next one's.
        int which = std::stoi(code);
        size_t at = 0;
        while (at <= value.size() && which <= 12) {
            size_t end = value.find(';', at);
            if (end == std::string::npos) end = value.size();
            if (value.compare(at, end - at, "?") == 0) answer(std::to_string(which), which == 10 ? 256 : which == 11 ? 257 : 258);
            which++;
            at = end + 1;
        }
    } else if (code == "4") { // 4;n;?;m;?…
        size_t at = 0;
        while (at < value.size()) {
            const size_t mid = value.find(';', at);
            if (mid == std::string::npos) break;
            size_t end = value.find(';', mid + 1);
            if (end == std::string::npos) end = value.size();
            const std::string index = value.substr(at, mid - at);
            if (value.compare(mid + 1, end - mid - 1, "?") == 0 && !index.empty() && index.size() <= 3 && index.find_first_not_of("0123456789") == std::string::npos) {
                const int n = std::stoi(index);
                if (n >= 0 && n < 256) answer("4;" + index, n);
            }
            at = end + 1;
        }
    }
    if (code == "0" || code == "2") {
        title_ = value;
        if (titleChanged) titleChanged(title_);
    }
    osc_.clear();
}

} // namespace glasswork
