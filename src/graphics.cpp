// Images in the terminal: the kitty graphics protocol. A program sends a picture in an
// application command (ESC _ G keys ; data ESC \), in one piece or in chunks: PNG, or RGB(A)
// pixels, perhaps deflated; in the command itself, or in a file or shared memory when the
// program runs on this machine. It is kept as a PNG and placed over cells, where it scrolls
// with the text. Not done: animation, placements by Unicode placeholders or relative to another.
#include "terminal.h"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace glasswork {
namespace {

constexpr size_t MAX_COMMAND = 400u << 20; // a picture's data, as sent
constexpr size_t MAX_PIXELS = 100u << 20;  // 10000 × 10000
constexpr size_t QUOTA = 256u << 20;       // the pictures kept, as PNG

std::vector<uint8_t> base64(const std::string &s) {
    std::vector<uint8_t> out;
    out.reserve(s.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : s) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else continue; // padding, white space
        acc = acc << 6 | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t(acc >> bits));
        }
    }
    return out;
}

bool inflateAll(const std::vector<uint8_t> &in, std::vector<uint8_t> &out, size_t limit) {
    z_stream z{};
    if (inflateInit(&z) != Z_OK) return false;
    z.next_in = const_cast<Bytef *>(in.data());
    z.avail_in = uInt(in.size());
    uint8_t buffer[65536];
    int rc = Z_OK;
    while (rc == Z_OK) {
        z.next_out = buffer;
        z.avail_out = sizeof buffer;
        rc = inflate(&z, Z_NO_FLUSH);
        out.insert(out.end(), buffer, buffer + (sizeof buffer - z.avail_out));
        if (out.size() > limit) break;
        if (rc == Z_OK && z.avail_in == 0 && z.avail_out != 0) break;
    }
    inflateEnd(&z);
    return rc == Z_STREAM_END;
}

void put32(std::vector<uint8_t> &b, uint32_t v) {
    b.push_back(uint8_t(v >> 24));
    b.push_back(uint8_t(v >> 16));
    b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v));
}

void chunk(std::vector<uint8_t> &png, const char *type, const uint8_t *data, size_t size) {
    put32(png, uint32_t(size));
    const size_t at = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data, data + size);
    put32(png, uint32_t(crc32(0, png.data() + at, uInt(size + 4))));
}

/** Pixels (3 or 4 bytes each) as a PNG. */

const char32_t MARKS[] = {
#include "placeholders.inc"
};

bool pngSize(const std::vector<uint8_t> &b, int &w, int &h) {
    if (b.size() < 33 || memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    w = int(b[16]) << 24 | int(b[17]) << 16 | int(b[18]) << 8 | b[19];
    h = int(b[20]) << 24 | int(b[21]) << 16 | int(b[22]) << 8 | b[23];
    return w > 0 && h > 0;
}

} // namespace

std::vector<uint8_t> encodePng(const uint8_t *pixels, int w, int h, int bpp) {
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (size_t(w) * size_t(bpp) + 1));
    for (int y = 0; y < h; y++) {
        raw.push_back(0); // no filter
        const uint8_t *row = pixels + size_t(y) * size_t(w) * size_t(bpp);
        raw.insert(raw.end(), row, row + size_t(w) * size_t(bpp));
    }
    uLongf packedSize = compressBound(uLong(raw.size()));
    std::vector<uint8_t> packed(packedSize);
    if (compress2(packed.data(), &packedSize, raw.data(), uLong(raw.size()), Z_BEST_SPEED) != Z_OK) return {};
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<uint8_t> head;
    put32(head, uint32_t(w));
    put32(head, uint32_t(h));
    head.insert(head.end(), {8, uint8_t(bpp == 4 ? 6 : 2), 0, 0, 0});
    chunk(png, "IHDR", head.data(), head.size());
    chunk(png, "IDAT", packed.data(), packedSize);
    chunk(png, "IEND", nullptr, 0);
    return png;
}

/** A command's keys: letters, each a number or (the action, the medium…) a letter. */
struct Terminal::GraphicsKeys {
    long v[128] = {};
    bool has[128] = {};
    long get(char k, long fallback = 0) const { return has[int(k)] ? v[int(k)] : fallback; }

    void parse(const std::string &control) {
        size_t i = 0;
        while (i < control.size()) {
            const char key = control[i];
            const size_t end = std::min(control.find(',', i), control.size());
            if (i + 1 < control.size() && control[i + 1] == '=' && key > 0) {
                const std::string value = control.substr(i + 2, end - i - 2);
                if (!value.empty()) {
                    const bool letter = strchr("atod", key) != nullptr;
                    v[int(key)] = letter ? value[0] : strtol(value.c_str(), nullptr, 10);
                    has[int(key)] = true;
                }
            }
            i = end + 1;
        }
    }
};

void Terminal::graphicsReply(const GraphicsKeys &k, const std::string &message, uint32_t id) {
    if (!reply) return;
    const long quiet = k.get('q');
    const bool ok = message == "OK";
    if (quiet == 2 || (quiet == 1 && ok)) return;
    if (!k.has[int('i')] && !k.has[int('I')]) return; // a picture with no name: nothing to answer about
    std::string out = "\x1b_G";
    if (id) out += "i=" + std::to_string(id);
    if (k.has[int('I')]) out += std::string(id ? "," : "") + "I=" + std::to_string(k.get('I'));
    if (k.has[int('p')] && k.get('p') > 0) out += ",p=" + std::to_string(k.get('p'));
    reply(out + ";" + message + "\x1b\\");
}

/** A picture as a command brought it: a PNG, or pixels (3 or 4 bytes each). */
struct Terminal::Loaded {
    std::vector<uint8_t> data;
    bool png = false;
    int width = 0, height = 0, bpp = 4;
};

/** The data of a command: from the command, a file or shared memory; inflated; checked. [probe]: nothing is removed. */
bool Terminal::graphicsLoad(const GraphicsKeys &k, const std::string &payload, bool probe, Loaded &out, std::string &error) {
    std::vector<uint8_t> &data = out.data;
    const char medium = char(k.get('t', 'd'));
    if (medium == 'd') {
        data = base64(payload);
    } else if (medium == 'f' || medium == 't' || medium == 's') {
        const std::vector<uint8_t> name = base64(payload);
        const std::string path(name.begin(), name.end());
        const size_t offset = size_t(std::max(0L, k.get('O'))), size = size_t(std::max(0L, k.get('S')));
        bool read = false;
        if (medium == 's') {
            const int fd = shm_open(path.c_str(), O_RDONLY, 0);
            struct stat st{};
            if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0 && size_t(st.st_size) <= MAX_COMMAND) {
                void *m = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    const size_t from = std::min(offset, size_t(st.st_size));
                    const size_t n = size ? std::min(size, size_t(st.st_size) - from) : size_t(st.st_size) - from;
                    data.assign(static_cast<uint8_t *>(m) + from, static_cast<uint8_t *>(m) + from + n);
                    munmap(m, size_t(st.st_size));
                    read = true;
                }
            }
            if (fd >= 0) close(fd);
            if (!probe) shm_unlink(path.c_str());
        } else {
            struct stat st{};
            if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && size_t(st.st_size) <= MAX_COMMAND) {
                std::ifstream in(path, std::ios::binary);
                in.seekg(std::streamoff(offset));
                data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                if (size && data.size() > size) data.resize(size);
                read = in.good() || in.eof();
            }
            // A temporary file is ours to remove, if it is one made for this.
            if (medium == 't' && !probe && path.find("tty-graphics-protocol") != std::string::npos) unlink(path.c_str());
        }
        if (!read) { error = "EBADF:the file or memory cannot be read on this machine"; return false; }
    } else {
        error = "EINVAL:unknown medium";
        return false;
    }
    if (k.get('o') == 'z') {
        std::vector<uint8_t> plain;
        if (!inflateAll(data, plain, MAX_PIXELS * 4 + 1024)) { error = "EINVAL:the data does not inflate"; return false; }
        data.swap(plain);
    }
    const long format = k.get('f', 32);
    if (format == 100) {
        out.png = true;
        if (!pngSize(data, out.width, out.height)) { error = "EINVAL:not a PNG"; return false; }
    } else if (format == 24 || format == 32) {
        const long w = k.get('s'), h = k.get('v');
        out.bpp = format == 32 ? 4 : 3;
        if (w <= 0 || h <= 0 || size_t(w) * size_t(h) > MAX_PIXELS || data.size() < size_t(w) * size_t(h) * size_t(out.bpp)) {
            error = "EINVAL:the pixels do not match the size said (s, v)";
            return false;
        }
        out.width = int(w);
        out.height = int(h);
    } else {
        error = "EINVAL:unknown format";
        return false;
    }
    return true;
}

void Terminal::graphics(const std::string &command) {
    const size_t semi = command.find(';');
    GraphicsKeys k;
    k.parse(command.substr(0, semi));
    std::string payload = semi == std::string::npos ? std::string() : command.substr(semi + 1);

    // A picture sent in chunks: the first has the keys, the others only more of the data.
    if (gfxChunked_) {
        gfxData_ += payload;
        if (gfxData_.size() > MAX_COMMAND) { gfxChunked_ = false; gfxData_.clear(); return; }
        if (k.get('m') == 1) return;
        gfxChunked_ = false;
        k = GraphicsKeys();
        k.parse(gfxKeys_);
        payload.swap(gfxData_);
        gfxData_.clear();
    } else if (k.get('m') == 1) {
        gfxChunked_ = true;
        gfxKeys_ = command.substr(0, semi);
        gfxData_ = payload;
        return;
    }

    const char action = char(k.get('a', 't'));
    if (action == 'd') { graphicsDelete(k); return; }
    if (action == 'f') { graphicsFrame(k, payload); return; }
    if (action == 'a') { graphicsAnimate(k); return; }
    if (action != 't' && action != 'T' && action != 'p' && action != 'q') {
        graphicsReply(k, "ENOTSUP:not done here", uint32_t(k.get('i')));
        return;
    }
    uint32_t id = uint32_t(k.get('i'));
    if (id && k.has[int('I')]) {
        graphicsReply(k, "EINVAL:a picture is named by i or by I, not both", id);
        return;
    }

    if (action != 'p') {
        Loaded loaded;
        std::string error;
        if (!graphicsLoad(k, payload, action == 'q', loaded, error)) {
            graphicsReply(k, error, id);
            return;
        }
        if (action == 'q') {
            graphicsReply(k, "OK", id);
            return;
        }
        TermImage image;
        image.width = loaded.width;
        image.height = loaded.height;
        if (loaded.png) image.png.swap(loaded.data);
        else image.png = encodePng(loaded.data.data(), loaded.width, loaded.height, loaded.bpp);
        if (id == 0) id = gfxNextId_++; // not named, or named by a number: an id of ours
        else {
            // The name taken again: the picture it was, and where it showed, go.
            placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == id; }), placements_.end());
            virtuals_.erase(std::remove_if(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &p) { return p.image == id; }), virtuals_.end());
        }
        // Its pixels, should frames follow (an animation's are drawn over the one before).
        canvasImage_ = 0;
        canvas_.clear();
        if (!loaded.png && size_t(loaded.width) * size_t(loaded.height) <= (16u << 20)) {
            canvasImage_ = id;
            canvasFrame_ = 1;
            canvas_.resize(size_t(loaded.width) * size_t(loaded.height) * 4);
            for (size_t i = 0, n = size_t(loaded.width) * size_t(loaded.height); i < n; i++) {
                const uint8_t *s = loaded.data.data() + i * size_t(loaded.bpp);
                uint8_t *d = canvas_.data() + i * 4;
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = loaded.bpp == 4 ? s[3] : 255;
            }
        }
        image.id = id;
        image.number = uint32_t(k.get('I'));
        image.serial = ++gfxSerial_;
        images_[id] = std::move(image);
        // Within the quota: the oldest pictures shown nowhere go first, then the oldest.
        auto weight = [](const TermImage &i) {
            size_t n = i.png.size();
            for (const auto &f : i.more) n += f.png.size();
            return n;
        };
        size_t total = 0;
        for (const auto &e : images_) total += weight(e.second);
        for (int pass = 0; pass < 2 && total > QUOTA; pass++) {
            while (total > QUOTA) {
                uint32_t victim = 0;
                uint64_t oldest = ~0ull;
                for (const auto &e : images_) {
                    if (e.first == id || e.second.serial >= oldest) continue;
                    const bool shown = std::any_of(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == e.first; })
                                       || std::any_of(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &p) { return p.image == e.first; });
                    if (pass == 0 && shown) continue;
                    victim = e.first;
                    oldest = e.second.serial;
                }
                if (!victim) break;
                total -= weight(images_[victim]);
                images_.erase(victim);
                virtuals_.erase(std::remove_if(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &p) { return p.image == victim; }), virtuals_.end());
                placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == victim; }), placements_.end());
            }
        }
        changed();
        if (action == 't') {
            graphicsReply(k, "OK", id);
            return;
        }
    } else if (id == 0 && k.has[int('I')]) {
        // Shown again by its number: the newest picture with it.
        uint64_t newest = 0;
        for (const auto &e : images_) {
            if (e.second.number == uint32_t(k.get('I')) && e.second.serial > newest) {
                newest = e.second.serial;
                id = e.first;
            }
        }
    }

    const auto found = images_.find(id);
    if (found == images_.end()) {
        graphicsReply(k, "ENOENT:no such picture", id);
        return;
    }
    const TermImage &image = found->second;
    if (k.get('U') == 1) {
        // Shown where its placeholders are written, fitted in the cells said (else those it takes at its size).
        VirtualPlacement v;
        v.image = id;
        v.id = uint32_t(k.get('p'));
        v.cols = int(std::clamp(k.get('c'), 0L, 4096L));
        v.rows = int(std::clamp(k.get('r'), 0L, 4096L));
        if (!v.cols) v.cols = std::max(1, int(std::ceil(float(image.width) / cellW_)));
        if (!v.rows) v.rows = std::max(1, int(std::ceil(float(image.height) / cellH_)));
        virtuals_.erase(std::remove_if(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &o) { return o.image == id && o.id == v.id; }), virtuals_.end());
        virtuals_.push_back(v);
        changed();
        graphicsReply(k, "OK", id);
        return;
    }

    // Shown at the cursor, or (P, Q: another placement; H, V: cells from its corner) by another.
    Placement p;
    p.image = id;
    p.id = uint32_t(k.get('p'));
    p.alt = alt_;
    p.line = lineOfRow(cy_, 0);
    p.col = cx_;
    const bool relative = k.has[int('P')];
    if (relative) {
        const Placement *parent = nullptr;
        for (const Placement &o : placements_) {
            if (o.alt == alt_ && o.image == uint32_t(k.get('P')) && (k.get('Q') <= 0 || o.id == uint32_t(k.get('Q')))) parent = &o;
        }
        if (!parent) {
            graphicsReply(k, "ENOPARENT:no such placement to place it by", id);
            return;
        }
        if (parent->image == id && parent->id == p.id) {
            graphicsReply(k, "EINVAL:a placement cannot be placed by itself", id);
            return;
        }
        p.parentImage = parent->image;
        p.parentId = parent->id;
        p.line = parent->line + k.get('V');
        p.col = int(std::clamp(long(parent->col) + k.get('H'), 0L, long(cols_ - 1)));
    }
    p.sx = int(std::clamp(k.get('x'), 0L, long(image.width - 1)));
    p.sy = int(std::clamp(k.get('y'), 0L, long(image.height - 1)));
    p.sw = k.get('w') > 0 ? int(std::min(k.get('w'), long(image.width - p.sx))) : image.width - p.sx;
    p.sh = k.get('h') > 0 ? int(std::min(k.get('h'), long(image.height - p.sy))) : image.height - p.sy;
    p.offX = int(std::clamp(k.get('X'), 0L, long(cellW_)));
    p.offY = int(std::clamp(k.get('Y'), 0L, long(cellH_)));
    p.askedCols = int(std::clamp(k.get('c'), 0L, 4096L));
    p.askedRows = int(std::clamp(k.get('r'), 0L, 4096L));
    p.z = int(k.get('z'));
    float w, h;
    p.size(cellW_, cellH_, w, h);
    p.cols = p.askedCols ? p.askedCols : std::max(1, int(std::ceil((w + float(p.offX)) / cellW_)));
    p.rows = p.askedRows ? p.askedRows : std::max(1, int(std::ceil((h + float(p.offY)) / cellH_)));
    if (p.id) { // the same placement of the same picture: it moves
        placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [&](const Placement &o) { return o.image == id && o.id == p.id; }), placements_.end());
    }
    placements_.push_back(p);
    if (placements_.size() > 4096) placements_.erase(placements_.begin());
    // The cursor goes past the picture: to its last row (the screen scrolls as it must), after
    // its columns. Not for one placed by another: the cursor has no part in it.
    if (k.get('C') != 1 && !relative) {
        for (int i = 1; i < p.rows; i++) index();
        cx_ = std::min(cols_ - 1, cx_ + p.cols);
        pendingWrap_ = false;
    }
    changed();
    graphicsReply(k, "OK", id);
}

/**
 * A frame added to a picture (a=f): pixels, drawn at (x, y) over the frame before (c: which,
 * from 1; none: a ground of one color, Y) and kept whole; z: how long it shows, milliseconds.
 * Frames are drawn over the frame added last only (its pixels are the ones kept).
 */
void Terminal::graphicsFrame(const GraphicsKeys &k, const std::string &payload) {
    uint32_t id = uint32_t(k.get('i'));
    if (!id && k.has[int('I')]) {
        uint64_t newest = 0;
        for (const auto &e : images_) if (e.second.number == uint32_t(k.get('I')) && e.second.serial > newest) { newest = e.second.serial; id = e.first; }
    }
    const auto found = images_.find(id);
    if (found == images_.end()) { graphicsReply(k, "ENOENT:no such picture", id); return; }
    TermImage &image = found->second;
    Loaded loaded;
    std::string error;
    if (!graphicsLoad(k, payload, false, loaded, error)) { graphicsReply(k, error, id); return; }
    const int gap = k.has[int('z')] ? int(std::clamp(k.get('z'), -1L, 600000L)) : 40;
    const long edit = k.get('r'); // a frame there already, drawn over (from 1)
    const long x = std::max(0L, k.get('x')), y = std::max(0L, k.get('y'));
    const bool whole = x == 0 && y == 0 && loaded.width == image.width && loaded.height == image.height;
    std::vector<uint8_t> png;
    if (loaded.png) {
        if (!whole) { graphicsReply(k, "ENOTSUP:a frame sent as a PNG must be the whole picture", id); return; }
        png.swap(loaded.data);
        if (canvasImage_ == id) { canvasImage_ = 0; canvas_.clear(); }
    } else {
        const size_t n = size_t(image.width) * size_t(image.height);
        const long base = edit > 0 ? edit : k.get('c');
        std::vector<uint8_t> canvas;
        if (base > 0) {
            if (canvasImage_ != id || canvasFrame_ != base || canvas_.size() != n * 4) {
                if (!whole || loaded.bpp == 4) { // (opaque pixels over all of it need no ground)
                    graphicsReply(k, "ENOTSUP:a frame is drawn over the frame added last, or none", id);
                    return;
                }
                canvas.assign(n * 4, 0);
            } else {
                canvas = canvas_;
            }
        } else {
            canvas.resize(n * 4);
            const uint32_t ground = uint32_t(k.get('Y'));
            for (size_t i = 0; i < n; i++) {
                canvas[i * 4] = uint8_t(ground >> 24); canvas[i * 4 + 1] = uint8_t(ground >> 16);
                canvas[i * 4 + 2] = uint8_t(ground >> 8); canvas[i * 4 + 3] = uint8_t(ground);
            }
        }
        const bool replace = k.get('X') == 1; // else blended over what is there
        for (long row = 0; row < loaded.height && y + row < image.height; row++) {
            for (long col = 0; col < loaded.width && x + col < image.width; col++) {
                const uint8_t *s = loaded.data.data() + (size_t(row) * size_t(loaded.width) + size_t(col)) * size_t(loaded.bpp);
                uint8_t *d = canvas.data() + (size_t(y + row) * size_t(image.width) + size_t(x + col)) * 4;
                const unsigned a = loaded.bpp == 4 ? s[3] : 255;
                if (replace || a == 255) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = uint8_t(a);
                } else if (a) {
                    const unsigned da = d[3], outA = a + da * (255 - a) / 255;
                    for (int c = 0; c < 3; c++) d[c] = uint8_t(outA ? (s[c] * a + d[c] * da * (255 - a) / 255) / outA : 0);
                    d[3] = uint8_t(outA);
                }
            }
        }
        png = encodePng(canvas.data(), image.width, image.height, 4);
        canvasImage_ = id;
        canvas_.swap(canvas);
    }
    int at; // which frame it is, from 1
    if (edit > 0 && edit <= image.frames()) {
        at = int(edit);
        if (at == 1) image.png.swap(png);
        else image.more[size_t(at) - 2].png.swap(png);
        if (k.has[int('z')]) (at == 1 ? image.gap : image.more[size_t(at) - 2].gap) = gap;
        image.serial = ++gfxSerial_; // a frame's pixels changed: those who keep them by name must take them again
    } else {
        if (image.more.size() >= 4096) { graphicsReply(k, "ENOSPC:too many frames", id); return; }
        image.more.push_back({std::move(png), gap});
        at = image.frames();
    }
    canvasFrame_ = at;
    changed();
    graphicsReply(k, "OK", id);
}

/** An animation run, stopped, or set (a=a): s (1 stop, 2 or 3 run), v (times round: 1 for ever), c (the frame shown), r and z (a frame's time). */
void Terminal::graphicsAnimate(const GraphicsKeys &k) {
    uint32_t id = uint32_t(k.get('i'));
    if (!id && k.has[int('I')]) {
        uint64_t newest = 0;
        for (const auto &e : images_) if (e.second.number == uint32_t(k.get('I')) && e.second.serial > newest) { newest = e.second.serial; id = e.first; }
    }
    const auto found = images_.find(id);
    if (found == images_.end()) { graphicsReply(k, "ENOENT:no such picture", id); return; }
    TermImage &image = found->second;
    const long frame = k.get('r');
    if (frame > 0 && frame <= image.frames() && k.has[int('z')]) {
        (frame == 1 ? image.gap : image.more[size_t(frame) - 2].gap) = int(std::clamp(k.get('z'), -1L, 600000L));
    }
    if (k.get('c') > 0 && k.get('c') <= image.frames()) {
        image.current = int(k.get('c')) - 1;
        image.shownAt = clock_;
    }
    if (k.get('v') == 1) image.loopsLeft = -1;
    else if (k.get('v') > 1) image.loopsLeft = int(k.get('v')) - 1;
    if (k.get('s') == 1) image.running = false;
    else if (k.get('s') == 2 || k.get('s') == 3) {
        if (!image.running) image.shownAt = clock_;
        image.running = true;
    }
    changed();
}

double Terminal::animate(double now) {
    clock_ = now;
    double next = 0;
    for (auto &e : images_) {
        TermImage &image = e.second;
        if (!image.running || image.frames() < 2) continue;
        const bool shown = std::any_of(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == e.first; })
                           || std::any_of(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &p) { return p.image == e.first; });
        if (!shown) continue;
        if (image.shownAt <= 0 || now - image.shownAt > 60) image.shownAt = now; // just started, or long asleep
        for (int guard = 0; guard < 10000 && image.running; guard++) {
            const double due = image.shownAt + image.gapOf(image.current) / 1000.0;
            if (now < due) break;
            image.shownAt = due;
            if (image.current + 1 >= image.frames()) {
                if (image.loopsLeft > 0 && --image.loopsLeft == 0) { image.running = false; break; } // stays on its last frame
                image.current = 0;
            } else {
                image.current++;
            }
            changed();
        }
        if (image.running) {
            const double due = image.shownAt + image.gapOf(image.current) / 1000.0;
            if (next == 0 || due < next) next = due;
        }
    }
    return next;
}

void Terminal::graphicsDelete(const GraphicsKeys &k) {
    const char what = char(k.get('d', 'a'));
    const char kind = char(tolower(what));
    const bool free = what >= 'A' && what <= 'Z'; // the pictures too, once shown nowhere
    const int64_t top = lineOfRow(0, 0);
    uint32_t byNumber = 0;
    if (kind == 'n') {
        uint64_t newest = 0;
        for (const auto &e : images_) {
            if (e.second.number == uint32_t(k.get('I')) && e.second.serial > newest) { newest = e.second.serial; byNumber = e.first; }
        }
    }
    auto goes = [&](const Placement &p) {
        if (p.alt != alt_) return false;
        const int row = int(p.line - top);
        const long x = k.get('x') - 1, y = k.get('y') - 1; // cells, from 1
        switch (kind) {
        case 'a': return row + p.rows > 0 && row < rows_;
        case 'i': return p.image == uint32_t(k.get('i')) && (k.get('p') <= 0 || p.id == uint32_t(k.get('p')));
        case 'n': return byNumber && p.image == byNumber && (k.get('p') <= 0 || p.id == uint32_t(k.get('p')));
        case 'c': return cx_ >= p.col && cx_ < p.col + p.cols && cy_ >= row && cy_ < row + p.rows;
        case 'p': return x >= p.col && x < p.col + p.cols && y >= row && y < row + p.rows;
        case 'q': return x >= p.col && x < p.col + p.cols && y >= row && y < row + p.rows && p.z == k.get('z');
        case 'x': return x >= p.col && x < p.col + p.cols;
        case 'y': return y >= row && y < row + p.rows;
        case 'z': return p.z == k.get('z');
        case 'r': return long(p.image) >= k.get('x') && long(p.image) <= k.get('y');
        default: return false;
        }
    };
    std::vector<uint32_t> touched;
    for (const Placement &p : placements_) if (goes(p)) touched.push_back(p.image);
    placements_.erase(std::remove_if(placements_.begin(), placements_.end(), goes), placements_.end());
    // Those placed by one that went go with it, and so on down.
    for (bool again = true; again;) {
        again = false;
        for (size_t i = 0; i < placements_.size(); i++) {
            const Placement &c = placements_[i];
            if (!c.parentImage) continue;
            const bool there = std::any_of(placements_.begin(), placements_.end(), [&](const Placement &o) { return o.image == c.parentImage && o.id == c.parentId && &o != &c; });
            if (!there) {
                touched.push_back(c.image);
                placements_.erase(placements_.begin() + long(i));
                again = true;
                break;
            }
        }
    }
    // Placements by placeholders go with their picture's name (they are on no cell of their own).
    if (kind == 'i' || kind == 'n' || kind == 'r') {
        virtuals_.erase(std::remove_if(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &v) {
            if (k.get('p') > 0 && v.id != uint32_t(k.get('p'))) return false;
            if (kind == 'i') return v.image == uint32_t(k.get('i'));
            if (kind == 'n') return byNumber && v.image == byNumber;
            return long(v.image) >= k.get('x') && long(v.image) <= k.get('y');
        }), virtuals_.end());
    }
    if (free) {
        if (kind == 'i') touched.push_back(uint32_t(k.get('i')));
        if (kind == 'n' && byNumber) touched.push_back(byNumber);
        if (kind == 'r') for (const auto &e : images_) if (long(e.first) >= k.get('x') && long(e.first) <= k.get('y')) touched.push_back(e.first);
        for (uint32_t id : touched) {
            if (std::none_of(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == id; })
                && std::none_of(virtuals_.begin(), virtuals_.end(), [&](const VirtualPlacement &p) { return p.image == id; })) images_.erase(id);
        }
    }
    changed();
}

const VirtualPlacement *Terminal::virtualPlacement(uint32_t image, uint32_t id) const {
    const VirtualPlacement *any = nullptr;
    for (const VirtualPlacement &v : virtuals_) {
        if (v.image != image) continue;
        if (v.id == id) return &v;
        any = &v;
    }
    return any;
}

/** A mark after a placeholder: the first numbers its row, the second its column, the third is the id's top byte. */
void Terminal::placeholderMark(char32_t c) {
    const char32_t *end = MARKS + sizeof MARKS / sizeof MARKS[0];
    const char32_t *at = std::lower_bound(MARKS, end, c);
    if (at == end || *at != c) return;
    auto &scr = screen();
    if (phY_ < 0 || phY_ >= rows_ || phX_ < 0 || phX_ >= cols_) return;
    Cell &cell = scr[size_t(phY_)][size_t(phX_)];
    if (cell.ch != PLACEHOLDER) return;
    const uint16_t n = uint16_t(at - MARKS);
    if (!(cell.phHas & 1)) { cell.phRow = n; cell.phHas |= 1; }
    else if (!(cell.phHas & 2)) { cell.phCol = n; cell.phHas |= 2; }
    else if (!(cell.phHas & 4)) { cell.phMsb = uint8_t(n); cell.phHas |= 4; }
    changed();
}

void Placement::size(float cellW, float cellH, float &w, float &h) const {
    if (askedCols && askedRows) {
        w = float(askedCols) * cellW;
        h = float(askedRows) * cellH;
    } else if (askedCols) {
        w = float(askedCols) * cellW;
        h = w * float(sh) / float(std::max(1, sw));
    } else if (askedRows) {
        h = float(askedRows) * cellH;
        w = h * float(sw) / float(std::max(1, sh));
    } else {
        w = float(sw);
        h = float(sh);
    }
}

/** Rows [top, bottom] of the screen moved by [by] rows (no history took them): the pictures on them too. */
void Terminal::graphicsScrolled(int top, int bottom, int by) {
    if (placements_.empty()) return;
    const int64_t first = lineOfRow(top, 0), last = lineOfRow(bottom, 0);
    for (Placement &p : placements_) {
        if (p.alt != alt_ || p.line < first || p.line > last) continue;
        p.line += by;
        if (p.line < first || p.line > last) p.image = 0; // off the region: gone
    }
    placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [](const Placement &p) { return p.image == 0; }), placements_.end());
}

/** The pictures on the screen now (and, [history], those above it) go: the screen was cleared. */
void Terminal::graphicsCleared(bool history) {
    const int64_t top = lineOfRow(0, 0);
    placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [&](const Placement &p) {
        return p.alt == alt_ && (history || p.line + p.rows > top);
    }), placements_.end());
}

} // namespace glasswork
