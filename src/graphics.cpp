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

bool pngSize(const std::vector<uint8_t> &b, int &w, int &h) {
    if (b.size() < 33 || memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    w = int(b[16]) << 24 | int(b[17]) << 16 | int(b[18]) << 8 | b[19];
    h = int(b[20]) << 24 | int(b[21]) << 16 | int(b[22]) << 8 | b[23];
    return w > 0 && h > 0;
}

} // namespace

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
    if (action == 'd') {
        graphicsDelete(k);
        return;
    }
    if (action != 't' && action != 'T' && action != 'p' && action != 'q') {
        graphicsReply(k, "ENOTSUP:animation is not done here", uint32_t(k.get('i')));
        return;
    }
    uint32_t id = uint32_t(k.get('i'));
    if (id && k.has[int('I')]) {
        graphicsReply(k, "EINVAL:a picture is named by i or by I, not both", id);
        return;
    }

    if (action != 'p') {
        // The data: in the command, or in a file or shared memory of this machine.
        std::vector<uint8_t> data;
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
                if (action != 'q') shm_unlink(path.c_str());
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
                if (medium == 't' && action != 'q' && path.find("tty-graphics-protocol") != std::string::npos) unlink(path.c_str());
            }
            if (!read) {
                graphicsReply(k, "EBADF:the file or memory cannot be read on this machine", id);
                return;
            }
        } else {
            graphicsReply(k, "EINVAL:unknown medium", id);
            return;
        }
        if (k.get('o') == 'z') {
            std::vector<uint8_t> plain;
            if (!inflateAll(data, plain, MAX_PIXELS * 4 + 1024)) {
                graphicsReply(k, "EINVAL:the data does not inflate", id);
                return;
            }
            data.swap(plain);
        }
        TermImage image;
        const long format = k.get('f', 32);
        if (format == 100) {
            if (!pngSize(data, image.width, image.height)) {
                graphicsReply(k, "EINVAL:not a PNG", id);
                return;
            }
            image.png.swap(data);
        } else if (format == 24 || format == 32) {
            const long w = k.get('s'), h = k.get('v');
            const size_t bpp = format == 32 ? 4 : 3;
            if (w <= 0 || h <= 0 || size_t(w) * size_t(h) > MAX_PIXELS || data.size() < size_t(w) * size_t(h) * bpp) {
                graphicsReply(k, "EINVAL:the pixels do not match the size said (s, v)", id);
                return;
            }
            image.width = int(w);
            image.height = int(h);
            if (action != 'q') image.png = encodePng(data.data(), int(w), int(h), int(bpp));
        } else {
            graphicsReply(k, "EINVAL:unknown format", id);
            return;
        }
        if (action == 'q') {
            graphicsReply(k, "OK", id);
            return;
        }
        if (id == 0) id = gfxNextId_++; // not named, or named by a number: an id of ours
        else {
            // The name taken again: the picture it was, and where it showed, go.
            placements_.erase(std::remove_if(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == id; }), placements_.end());
        }
        image.id = id;
        image.number = uint32_t(k.get('I'));
        image.serial = ++gfxSerial_;
        images_[id] = std::move(image);
        // Within the quota: the oldest pictures shown nowhere go first, then the oldest.
        size_t total = 0;
        for (const auto &e : images_) total += e.second.png.size();
        for (int pass = 0; pass < 2 && total > QUOTA; pass++) {
            while (total > QUOTA) {
                uint32_t victim = 0;
                uint64_t oldest = ~0ull;
                for (const auto &e : images_) {
                    if (e.first == id || e.second.serial >= oldest) continue;
                    const bool shown = std::any_of(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == e.first; });
                    if (pass == 0 && shown) continue;
                    victim = e.first;
                    oldest = e.second.serial;
                }
                if (!victim) break;
                total -= images_[victim].png.size();
                images_.erase(victim);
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

    // Shown at the cursor.
    const auto found = images_.find(id);
    if (found == images_.end()) {
        graphicsReply(k, "ENOENT:no such picture", id);
        return;
    }
    const TermImage &image = found->second;
    if (k.get('U') == 1 || k.has[int('P')]) {
        graphicsReply(k, "ENOTSUP:only placements at the cursor are done here", id);
        return;
    }
    Placement p;
    p.image = id;
    p.id = uint32_t(k.get('p'));
    p.alt = alt_;
    p.line = lineOfRow(cy_, 0);
    p.col = cx_;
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
    // The cursor goes past the picture: to its last row (the screen scrolls as it must), after its columns.
    if (k.get('C') != 1) {
        for (int i = 1; i < p.rows; i++) index();
        cx_ = std::min(cols_ - 1, cx_ + p.cols);
        pendingWrap_ = false;
    }
    changed();
    graphicsReply(k, "OK", id);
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
    if (free) {
        if (kind == 'i') touched.push_back(uint32_t(k.get('i')));
        if (kind == 'n' && byNumber) touched.push_back(byNumber);
        if (kind == 'r') for (const auto &e : images_) if (long(e.first) >= k.get('x') && long(e.first) <= k.get('y')) touched.push_back(e.first);
        for (uint32_t id : touched) {
            if (std::none_of(placements_.begin(), placements_.end(), [&](const Placement &p) { return p.image == id; })) images_.erase(id);
        }
    }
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
