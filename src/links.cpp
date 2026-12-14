#include "links.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace glasswork {
namespace {

bool pathChar(char32_t c) {
    if (c < 0x80) return isalnum(int(c)) || (c != 0 && strchr("/._-~+@%=,:#", int(c)) != nullptr);
    // Letters of other scripts; not punctuation, arrows, box drawing, symbols.
    return !(c >= 0x2000 && c <= 0x2BFF) && c != 0xA0 && c != 0xAB && c != 0xBB && c != 0xB7 && c < 0xE000;
}

void appendUtf8(std::string &s, char32_t c) {
    if (c < 0x80) s += char(c);
    else if (c < 0x800) { s += char(0xC0 | (c >> 6)); s += char(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { s += char(0xE0 | (c >> 12)); s += char(0x80 | ((c >> 6) & 0x3F)); s += char(0x80 | (c & 0x3F)); }
    else { s += char(0xF0 | (c >> 18)); s += char(0x80 | ((c >> 12) & 0x3F)); s += char(0x80 | ((c >> 6) & 0x3F)); s += char(0x80 | (c & 0x3F)); }
}

} // namespace

bool viewable(const std::string &path) {
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos || path.find('/', dot) != std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(tolower(c)); });
    for (const char *e : {"pdf", "png", "jpg", "jpeg", "gif", "webp", "heic", "tif", "tiff", "bmp", "rc"}) {
        if (ext == e) return true;
    }
    return false;
}

Link pathAt(const Terminal &term, TextPos p) {
    Link none;
    if (!term.lineAt(p.line)) { none.why = "no line there"; return none; }
    // The logical line: back over the rows that ran on into this one, on over those it runs into.
    int64_t first = p.line, last = p.line;
    for (int n = 0; n < 16 && first > term.firstLine(); n++) {
        const Line *above = term.lineAt(first - 1);
        if (!above || !above->wrapped) break;
        first--;
    }
    for (int n = 0; n < 16; n++) {
        const Line *l = term.lineAt(last);
        if (!l || !l->wrapped || !term.lineAt(last + 1)) break;
        last++;
    }
    struct At { TextPos pos; char32_t ch; };
    std::vector<At> text;
    int at = -1;
    for (int64_t line = first; line <= last; line++) {
        const Line *l = term.lineAt(line);
        if (!l) { none.why = "no line there"; return none; }
        for (int x = 0; x < int(l->size()); x++) {
            const Cell &c = (*l)[size_t(x)];
            const bool here = line == p.line && (x == p.col || (c.width == 0 && x == p.col));
            if (c.width == 0) { // the second half of a wide character: its first half's
                if (here && !text.empty()) at = int(text.size()) - 1;
                continue;
            }
            if (here) at = int(text.size());
            text.push_back({{line, x}, c.ch});
        }
    }
    if (at < 0) { none.why = "no cell there"; return none; }
    if (!pathChar(text[size_t(at)].ch)) {
        none.why = text[size_t(at)].ch == ' ' ? "a blank" : "not a character of a path";
        return none;
    }
    int a = at, b = at;
    while (a > 0 && pathChar(text[size_t(a) - 1].ch)) a--;
    while (b + 1 < int(text.size()) && pathChar(text[size_t(b) + 1].ch)) b++;
    auto ch = [&](int i) { return text[size_t(i)].ch; };
    for (int i = a; i <= b; i++) appendUtf8(none.seen, ch(i));
    // Not a link to the web, nor a name=value's name, nor the punctuation after it.
    for (int i = a; i + 2 <= b; i++) if (ch(i) == ':' && ch(i + 1) == '/' && ch(i + 2) == '/') { none.why = "a link to the web, not a file"; return none; }
    for (int i = a; i < b; i++) if (ch(i) == '=') a = i + 1;
    while (b > a && strchr(".,:#", int(ch(b) < 0x80 ? ch(b) : 'x'))) b--;
    // A line and column after it (file.c:12:3) are not part of it.
    for (int pass = 0; pass < 2; pass++) {
        int d = b;
        while (d > a && ch(d) >= '0' && ch(d) <= '9') d--;
        if (d < b && d > a && ch(d) == ':') b = d - 1;
    }
    while (a < b && strchr(":,#=", int(ch(a) < 0x80 ? ch(a) : 'x'))) a++;
    if (at < a || at > b || b - a < 2) { none.why = "too short, or the click is on its punctuation"; return none; }
    Link link;
    link.seen = none.seen;
    for (int i = a; i <= b; i++) appendUtf8(link.path, ch(i));
    if (!viewable(link.path)) {
        none.path = link.path;
        none.why = "not a kind of file that is shown (pdf, png, jpg, jpeg, gif, webp, heic, tif, tiff, bmp, rc)";
        return none;
    }
    link.found = true;
    link.from = text[size_t(a)].pos;
    link.to = text[size_t(b)].pos;
    return link;
}

} // namespace glasswork
