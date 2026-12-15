// One frame: the terminal's screen as a RemoteCompose document, drawn by the engine as is.
#pragma once

#include "qr.h"
#include "terminal.h"

#include <cstdint>
#include <string>
#include <vector>

namespace glasswork {

/** Cell metrics and colors, in document pixels. */
struct Look {
    float fontSize = 26;  // the text size
    float cellW = 15.6f;  // a column's advance
    float cellH = 32;     // a row's height
    float baseline = 24;  // from a row's top
    float pad = 12;       // around the grid
    float top = 0;        // the tab bar's height, above the grid (0: no bar)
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
    bool link = false;     // a path under the pointer, underlined: from linkFrom to linkTo
    TextPos linkFrom, linkTo;
    std::string notice;    // a word on what is going on (a file being fetched), at the bottom right
    std::vector<std::string> tabs; // the tabs' names, in the bar at the top (when Look::top is not 0)
    int tabNow = 0;                // the one shown
    int pictureKey = 0;            // which terminal this is, in its pictures' names
    /**
     * Pictures are in the document by name only ([pictureName]): whoever plays it has them
     * (the window's player from the terminal, a space from the IMAGE frames sent before), so a
     * picture is not sent again with every frame. Else each is in the document, as a PNG.
     */
    bool namedPictures = false;
};

/**
 * What the window draws over the screen (its own frames only, not those sent to a space): the
 * share button at the top right (lit while the terminal shows in a space too), and the
 * connection code in the middle, on a white card over the dimmed screen, its captions under it.
 */
struct Overlay {
    bool button = true;
    bool lit = false;
    /**
     * Shown in a space: a second button, left of the share button, keeps the screen to the
     * space ([hidden]: the window says "In use" and shows nothing of it; keys typed in it
     * still go to the terminal).
     */
    bool hideButton = false;
    bool hidden = false;
    const QrCode *code = nullptr;
    float module = 0; // a module's side, pixels
    /** Modules of white around the code (half the standard's: the card is on a dark screen, clear of anything else). */
    static constexpr int QUIET = 2;
    std::string caption, caption2;
};

/** The name a picture goes by in a document: its id and which picture that id is now. */
std::string pictureName(const TermImage &image, int key);

/** The tab bar's parts, in pixels across: each tab, the × that closes the one shown, the + for another. */
struct TabBar {
    std::vector<std::pair<float, float>> tabs;
    float closeL = 0, closeR = 0, plusL = 0, plusR = 0;
};
TabBar tabBar(const Look &look, int width, int count, int current);

/** The share button's square, in pixels: left, top, right, bottom. */
void shareButton(const Look &look, int width, float &l, float &t, float &r, float &b);
/** The hide button's, left of it. */
void hideButton(const Look &look, int width, float &l, float &t, float &r, float &b);

/**
 * A page of a file being viewed, fitted in width × height pixels on a dark ground; [label]
 * (the page of how many) at the bottom, when there is one. [refresh]: 1 the refresh button at
 * the top right, 2 lit (the file is being taken again), 0 none.
 */
std::vector<uint8_t> buildPage(const Look &look, const std::vector<uint8_t> &picture, int pictureW, int pictureH,
                               int width, int height, const std::string &label, int refresh = 0);

/** The viewer's refresh button (the file taken again), in pixels: a square at the top right. */
void refreshButton(const Look &look, int width, float &l, float &t, float &r, float &b);

/** Pixels (3 or 4 bytes each) as a PNG file. */
std::vector<uint8_t> encodePng(const uint8_t *pixels, int w, int h, int bpp);

/** The document for the screen as it is now, sized width × height pixels. */
std::vector<uint8_t> buildFrame(const Terminal &term, const Look &look, const FrameState &state,
                                int width, int height, const Overlay *overlay = nullptr);

} // namespace glasswork
