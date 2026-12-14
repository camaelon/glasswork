#include "qr.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace glasswork {
namespace {

const char *ALNUM = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:";

/** The codes a single Reed-Solomon block holds: version, level (0 M, 1 L), data and correction codewords. */
struct Fit { int version; int level; int data; int ec; };
const Fit FITS[] = {
    {1, 0, 16, 10}, {1, 1, 19, 7}, {2, 0, 28, 16}, {2, 1, 34, 10}, {3, 0, 44, 26}, {3, 1, 55, 15}, {4, 1, 80, 20}, {5, 1, 108, 26},
};

struct Bits {
    std::vector<uint8_t> bytes;
    int count = 0;
    void put(uint32_t value, int n) {
        for (int i = n - 1; i >= 0; i--) {
            if (count % 8 == 0) bytes.push_back(0);
            if ((value >> i) & 1) bytes.back() |= uint8_t(0x80 >> (count % 8));
            count++;
        }
    }
};

// GF(256), the polynomial x^8 + x^4 + x^3 + x^2 + 1.
uint8_t gfMul(uint8_t a, uint8_t b) {
    int r = 0;
    for (int i = 7; i >= 0; i--) {
        r = (r << 1) ^ ((r >> 7) * 0x11D);
        if ((b >> i) & 1) r ^= a;
    }
    return uint8_t(r);
}

/** The [n] Reed-Solomon correction codewords of [data]. */
std::vector<uint8_t> correction(const std::vector<uint8_t> &data, int n) {
    // The generator: (x - 2^0)(x - 2^1)…(x - 2^(n-1)), its leading 1 left out.
    std::vector<uint8_t> gen(size_t(n), 0);
    gen[size_t(n) - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            gen[size_t(j)] = gfMul(gen[size_t(j)], root);
            if (j + 1 < n) gen[size_t(j)] ^= gen[size_t(j) + 1];
        }
        root = gfMul(root, 2);
    }
    std::vector<uint8_t> rem(size_t(n), 0);
    for (uint8_t d : data) {
        const uint8_t f = d ^ rem[0];
        rem.erase(rem.begin());
        rem.push_back(0);
        for (int j = 0; j < n; j++) rem[size_t(j)] ^= gfMul(gen[size_t(j)], f);
    }
    return rem;
}

/** The format bits for a level (0 M, 1 L) and a mask: 5 bits, 10 of BCH, masked. */
int formatBits(int level, int mask) {
    const int data = ((level == 1 ? 1 : 0) << 3) | mask; // L is 01, M is 00
    int rem = data;
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    return ((data << 10) | rem) ^ 0x5412;
}

bool maskAt(int mask, int x, int y) {
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}

struct Grid {
    int n;
    std::vector<uint8_t> dark, fixed; // fixed: a function module (not data, not masked)
    explicit Grid(int size) : n(size), dark(size_t(size) * size_t(size), 0), fixed(dark) {}
    void set(int x, int y, bool d) {
        if (x < 0 || y < 0 || x >= n || y >= n) return;
        dark[size_t(y) * size_t(n) + size_t(x)] = d;
        fixed[size_t(y) * size_t(n) + size_t(x)] = 1;
    }
    bool at(int x, int y) const { return dark[size_t(y) * size_t(n) + size_t(x)] != 0; }
    bool isFixed(int x, int y) const { return fixed[size_t(y) * size_t(n) + size_t(x)] != 0; }

    /** A finder with its separator, its center at (cx, cy). */
    void finder(int cx, int cy) {
        for (int dy = -4; dy <= 4; dy++) {
            for (int dx = -4; dx <= 4; dx++) {
                const int d = std::max(std::abs(dx), std::abs(dy));
                set(cx + dx, cy + dy, d != 2 && d != 4);
            }
        }
    }

    void format(int bits) {
        // Around the top left finder.
        for (int i = 0; i <= 5; i++) set(8, i, (bits >> i) & 1);
        set(8, 7, (bits >> 6) & 1);
        set(8, 8, (bits >> 7) & 1);
        set(7, 8, (bits >> 8) & 1);
        for (int i = 9; i < 15; i++) set(14 - i, 8, (bits >> i) & 1);
        // Its copy: under the top right finder, beside the bottom left one.
        for (int i = 0; i < 8; i++) set(n - 1 - i, 8, (bits >> i) & 1);
        for (int i = 8; i < 15; i++) set(8, n - 15 + i, (bits >> i) & 1);
        set(8, n - 8, true); // always dark
    }

    /** The penalty of the pattern: runs of a color, blocks of one, finder look-alikes, balance. */
    int penalty() const {
        int p = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int a = 0; a < n; a++) {
                int run = 0;
                bool last = false;
                unsigned history = 0;
                for (int b = 0; b < n; b++) {
                    const bool d = pass ? at(a, b) : at(b, a);
                    if (b > 0 && d == last) {
                        run++;
                        if (run == 5) p += 3;
                        else if (run > 5) p++;
                    } else {
                        run = 1;
                    }
                    last = d;
                    history = ((history << 1) | (d ? 1u : 0u)) & 0x7FF;
                    if (b >= 10 && (history == 0x05D || history == 0x5D0)) p += 40;
                }
            }
        }
        for (int y = 0; y + 1 < n; y++) {
            for (int x = 0; x + 1 < n; x++) {
                const bool d = at(x, y);
                if (d == at(x + 1, y) && d == at(x, y + 1) && d == at(x + 1, y + 1)) p += 3;
            }
        }
        int darks = 0;
        for (uint8_t d : dark) darks += d;
        p += 10 * (std::abs(darks * 20 - n * n * 10) / (n * n));
        return p;
    }
};

} // namespace

QrCode makeQr(const std::string &text) {
    bool alnum = !text.empty();
    for (char c : text) alnum = alnum && c != 0 && strchr(ALNUM, c) != nullptr;
    const Fit *fit = nullptr;
    Bits bits;
    for (const Fit &f : FITS) {
        // Versions 1 to 9: an alphanumeric count is 9 bits, a byte count 8.
        const int need = alnum ? 4 + 9 + 11 * int(text.size() / 2) + 6 * int(text.size() % 2) : 4 + 8 + 8 * int(text.size());
        if (need <= f.data * 8) { fit = &f; break; }
    }
    if (!fit) return {};
    if (alnum) {
        bits.put(2, 4);
        bits.put(uint32_t(text.size()), 9);
        for (size_t i = 0; i + 1 < text.size(); i += 2) {
            bits.put(uint32_t((strchr(ALNUM, text[i]) - ALNUM) * 45 + (strchr(ALNUM, text[i + 1]) - ALNUM)), 11);
        }
        if (text.size() % 2) bits.put(uint32_t(strchr(ALNUM, text.back()) - ALNUM), 6);
    } else {
        bits.put(4, 4);
        bits.put(uint32_t(text.size()), 8);
        for (char c : text) bits.put(uint8_t(c), 8);
    }
    bits.put(0, std::min(4, fit->data * 8 - bits.count)); // the terminator
    bits.put(0, (8 - bits.count % 8) % 8);
    for (int pad = 0; int(bits.bytes.size()) < fit->data; pad ^= 1) bits.bytes.push_back(pad ? 0x11 : 0xEC);
    std::vector<uint8_t> words = bits.bytes;
    const std::vector<uint8_t> ec = correction(words, fit->ec);
    words.insert(words.end(), ec.begin(), ec.end());

    const int n = 17 + 4 * fit->version;
    Grid base(n);
    base.finder(3, 3);
    base.finder(n - 4, 3);
    base.finder(3, n - 4);
    for (int i = 8; i < n - 8; i++) { // the timing lines
        base.set(i, 6, i % 2 == 0);
        base.set(6, i, i % 2 == 0);
    }
    if (fit->version >= 2) { // one alignment pattern
        const int c = n - 7;
        for (int dy = -2; dy <= 2; dy++) {
            for (int dx = -2; dx <= 2; dx++) base.set(c + dx, c + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
        }
    }
    base.format(0); // reserved; written per mask

    // The codewords, in columns of two from the bottom right, going up then down.
    size_t bit = 0;
    bool up = true;
    for (int right = n - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5; // the vertical timing line's column is skipped
        for (int i = 0; i < n; i++) {
            const int y = up ? n - 1 - i : i;
            for (int k = 0; k < 2; k++) {
                const int x = right - k;
                if (base.isFixed(x, y)) continue;
                const bool d = bit < words.size() * 8 && ((words[bit / 8] >> (7 - bit % 8)) & 1);
                base.dark[size_t(y) * size_t(n) + size_t(x)] = d;
                bit++;
            }
        }
        up = !up;
    }

    // The mask that leaves the pattern easiest to read.
    Grid best(n);
    int bestPenalty = -1;
    for (int mask = 0; mask < 8; mask++) {
        Grid g = base;
        for (int y = 0; y < n; y++) {
            for (int x = 0; x < n; x++) {
                if (!g.isFixed(x, y) && maskAt(mask, x, y)) g.dark[size_t(y) * size_t(n) + size_t(x)] ^= 1;
            }
        }
        g.format(formatBits(fit->level, mask));
        const int p = g.penalty();
        if (bestPenalty < 0 || p < bestPenalty) {
            bestPenalty = p;
            best = g;
        }
    }
    QrCode code;
    code.size = n;
    code.modules = best.dark;
    return code;
}

} // namespace glasswork
