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

/** Also in a web address, beyond a path's characters. */
bool urlChar(char32_t c) {
    return pathChar(c) || (c < 0x80 && c != 0 && strchr("?&;!$'()*[]", int(c)) != nullptr);
}

struct Short { std::string name; bool number; };
std::vector<Short> &shortLinks() {
    static std::vector<Short> list = {{"go", false}, {"g", false}, {"who", false}, {"b", true}, {"cl", true},
                                      {"aosp", true}, {"ag", true}, {"crbug", true}, {"crrev", true}};
    return list;
}

/** Whether [word] is a short link: a known first part, a slash, then a name (no further slash) or a number. */
bool isShortLink(const std::string &word) {
    const size_t slash = word.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= word.size()) return false;
    const std::string name = word.substr(0, slash), rest = word.substr(slash + 1);
    for (const Short &s : shortLinks()) {
        if (s.name != name) continue;
        if (s.number) {
            // The number, and what may follow it in such a link (b/123#comment4, cl/123/2).
            size_t i = 0;
            while (i < rest.size() && isdigit(static_cast<unsigned char>(rest[i]))) i++;
            return i > 0 && (i == rest.size() || rest[i] == '#' || rest[i] == '/');
        }
        // A name: letters, digits, - _ . and a fragment; not a path that goes on (go/src/fmt).
        const size_t end = rest.find('#');
        const std::string id = rest.substr(0, end);
        if (id.empty() || !isalnum(static_cast<unsigned char>(id[0]))) return false;
        for (unsigned char c : id) if (!isalnum(c) && c != '-' && c != '_' && c != '.') return false;
        return true;
    }
    return false;
}

void appendUtf8(std::string &s, char32_t c) {
    if (c < 0x80) s += char(c);
    else if (c < 0x800) { s += char(0xC0 | (c >> 6)); s += char(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { s += char(0xE0 | (c >> 12)); s += char(0x80 | ((c >> 6) & 0x3F)); s += char(0x80 | (c & 0x3F)); }
    else { s += char(0xF0 | (c >> 18)); s += char(0x80 | ((c >> 12) & 0x3F)); s += char(0x80 | ((c >> 6) & 0x3F)); s += char(0x80 | (c & 0x3F)); }
}

} // namespace

void setShortLinks(const std::string &list) {
    shortLinks().clear();
    size_t at = 0;
    while (at <= list.size()) {
        size_t comma = list.find(',', at);
        if (comma == std::string::npos) comma = list.size();
        std::string name = list.substr(at, comma - at);
        const bool number = !name.empty() && name.back() == '#';
        if (number) name.pop_back();
        if (!name.empty()) shortLinks().push_back({name, number});
        at = comma + 1;
    }
}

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
    // A link to the web (http://…, https://…): all of it, to its end, without what closes a sentence after it.
    for (int i = a; i + 2 <= b; i++) {
        if (!(ch(i) == ':' && ch(i + 1) == '/' && ch(i + 2) == '/')) continue;
        int s = i;
        while (s > a && ch(s - 1) < 0x80 && isalpha(int(ch(s - 1)))) s--;
        std::string scheme;
        for (int k = s; k < i; k++) scheme += char(tolower(int(ch(k))));
        if (scheme != "http" && scheme != "https") { none.why = "an address, but not one for the browser (http, https)"; return none; }
        int e = b;
        while (e + 1 < int(text.size()) && urlChar(text[size_t(e) + 1].ch)) e++;
        while (e > i + 2 && ch(e) < 0x80 && strchr(".,:;!?'", int(ch(e)))) e--;
        // A closing bracket ends it unless the address opened one (…/Foo_(bar)).
        for (const char *pair : {"()", "[]"}) {
            while (e > i + 2 && ch(e) == char32_t(pair[1])) {
                int opened = 0, closed = 0;
                for (int k = i; k <= e; k++) { opened += ch(k) == char32_t(pair[0]); closed += ch(k) == char32_t(pair[1]); }
                if (closed <= opened) break;
                e--;
            }
        }
        if (at < s || at > e || e - i < 3) { none.why = "an address, but the click is beside it"; return none; }
        Link link;
        link.seen = none.seen;
        for (int k = s; k <= e; k++) appendUtf8(link.url, ch(k));
        link.path = link.url;
        link.found = true;
        link.from = text[size_t(s)].pos;
        link.to = text[size_t(e)].pos;
        return link;
    }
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
    if (isShortLink(link.path)) { // go/somedoc, b/123456789: the browser's, at that address
        link.url = "http://" + link.path;
        link.found = true;
        link.from = text[size_t(a)].pos;
        link.to = text[size_t(b)].pos;
        return link;
    }
    if (!viewable(link.path)) {
        none.path = link.path;
        none.why = "not a short link (go/name, b/123, …) nor a kind of file that is shown (pdf, png, jpg, jpeg, gif, webp, heic, tif, tiff, bmp, rc)";
        return none;
    }
    link.found = true;
    link.from = text[size_t(a)].pos;
    link.to = text[size_t(b)].pos;
    return link;
}

} // namespace glasswork
