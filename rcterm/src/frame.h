// One frame: the terminal's screen as a RemoteCompose document, drawn by the engine as is.
#pragma once

#include "terminal.h"

#include <cstdint>
#include <vector>

namespace rcterm {

/** Cell metrics and colors, in document pixels. */
struct Look {
    float fontSize = 26;  // the text size
    float cellW = 15.6f;  // a column's advance
    float cellH = 32;     // a row's height
    float baseline = 24;  // from a row's top
    float pad = 12;       // around the grid
    uint32_t background = 0xFF0F1218;
    uint32_t foreground = 0xFFD6DCE4;
    uint32_t cursor = 0xFFF2C46D;
    uint32_t selection = 0xFF34507A;
    uint32_t palette[16] = {
        0xFF1C2129, 0xFFE2626B, 0xFF8FC27A, 0xFFE3BE6E, 0xFF62A6E8, 0xFFC584DF, 0xFF4FC1C9, 0xFFC9D0D9,
        0xFF5C6673, 0xFFF0828A, 0xFFAEDB97, 0xFFF2D38E, 0xFF8CC2F5, 0xFFDBA6F0, 0xFF78DCE2, 0xFFF4F6F9,
    };
    uint32_t resolve(const Color &c, bool foreground) const;
};

struct FrameState {
    int scrolledBack = 0; // lines of history shown above the screen
    bool focused = true;
    bool cursorOn = true; // the blink phase
    bool selected = false; // a selection, from selFrom to selTo (inclusive, in reading order)
    TextPos selFrom, selTo;
};

/** The document for the screen as it is now, sized width × height pixels. */
std::vector<uint8_t> buildFrame(const Terminal &term, const Look &look, const FrameState &state,
                                int width, int height);

} // namespace rcterm
