// A QR code for a short text: versions 1 to 5 (21 to 37 modules a side), error correction M
// where a single block holds it, else L; alphanumeric mode when the text allows (capitals,
// digits and " $%*+-./:"), else bytes. Enough for a connection code (RCP:HOST[:PORT]/MM).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace glasswork {

struct QrCode {
    int size = 0;                 // modules a side; 0: the text does not fit
    std::vector<uint8_t> modules; // size × size, row by row; 1: dark
    bool dark(int x, int y) const { return modules[size_t(y) * size_t(size) + size_t(x)] != 0; }
};

/** The smallest code that holds [text]. */
QrCode makeQr(const std::string &text);

} // namespace glasswork
