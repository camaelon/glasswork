// glasswork: a terminal whose screen is RemoteCompose. A program runs on a pseudo-terminal, its
// output drives a VT/xterm screen, and every change of the screen becomes a RemoteCompose
// document that the kobento-libs engine plays in the window.
//
//   glasswork [options] [-- program args…]     (the login shell when no program is given)
//
//   --font-size PT        text size in points (13)
//   --size COLSxROWS      the window's size in characters (100x30)
//   --record DIR          also write every frame to DIR as NNNNNN.rc
//   --cpu                 software rendering
//   --snapshot FILE       write the window to FILE (PNG) and quit, after --after S seconds (3)
//   --type TEXT@S         type TEXT S seconds in (\n, \r, \e, \t and \xNN understood); repeatable
//   --space HOST:PORT     no window: show the screens in an rcspace (and take its input)
//   --share               show the connection code at once (as the button at the top right does)
//   --in-use              shown in a space, the window says "In use" and keeps the screen to it
//                         (as the second button does, there while it is shown in a space)
//
// The button at the top right shows a connection code (a QR code, RCP:HOST[:PORT]/MM: this
// computer's address and the code's size on the screen): glasses running rcspace read it,
// connect here, and show the terminal as a panel, while the window goes on. The button again
// takes it back.
//
// Keys: as a terminal's. Drag to select (double-click a word, triple-click a line; Shift when
// the program has the mouse), Cmd-C copies, Cmd-A selects all, Cmd-V pastes, Cmd-+ / Cmd-- / Cmd-0 change the text size, Shift-Page
// Up / Down and the wheel scroll back, Cmd-Q quits.

#include "frame.h"
#include "pty.h"
#include "terminal.h"

#include "rccore/WireBuffer.h"
#include "rcplayer/CpuRenderBackend.h"
#include "rcplayer/Player.h"
#ifdef __APPLE__
#include "rcplayer/MetalRenderBackend.h"
#endif

#include "include/core/SkBitmap.h"
#include "include/core/SkFont.h"
#include "include/core/SkFontMetrics.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkStream.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTypeface.h"
#include "include/encode/SkPngEncoder.h"
#ifdef __APPLE__
#include "include/ports/SkFontMgr_mac_ct.h"
#endif

#include <GLFW/glfw3.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

using namespace glasswork;
using namespace rcplayer;

namespace {

GLFWwindow *window = nullptr; // none in an rcspace
Pty pty;
Terminal *term = nullptr;
Look look;
FrameState frameState;
float pointSize = 13;
float pixelScale = 1;

std::mutex inputLock;
std::string pending;          // read from the program, not yet given to the terminal
std::atomic<bool> ended{false};

std::string recordDir;
int recorded = 0;
size_t frameBytes = 0;
double buildMs = 0, loadMs = 0;

bool dirty = true;            // the screen changed: a new document is due
double blinkAt = 0;           // when the cursor blinks next
bool mouseHeld[3] = {};
bool ctrlHeld = false;
double mouseX = 0, mouseY = 0;
double wheelRest = 0;         // scroll amounts below a line, kept for the next event

// ── Metrics ──────────────────────────────────────────────────────────────────────────────

/** The cell size for the text size, from the face the engine draws with (Menlo first). */
void measure() {
#ifdef __APPLE__
    static sk_sp<SkFontMgr> mgr = SkFontMgr_New_CoreText(nullptr);
#else
    static sk_sp<SkFontMgr> mgr = SkFontMgr::RefEmpty();
#endif
    sk_sp<SkTypeface> face;
    for (const char *family : {"Menlo", "SF Mono", "Courier New", "DejaVu Sans Mono"}) {
        if ((face = mgr->matchFamilyStyle(family, SkFontStyle::Normal()))) break;
    }
    const float px = std::round(pointSize * pixelScale);
    SkFont font(face, px);
    SkFontMetrics m;
    font.getMetrics(&m);
    const SkGlyphID glyph = font.unicharToGlyph('M');
    float advance = 0;
    font.getWidths({&glyph, 1}, {&advance, 1});
    look.fontSize = px;
    look.cellW = advance > 0 ? advance : px * 0.6f;
    look.cellH = std::ceil((m.fDescent - m.fAscent) * 1.12f);
    look.baseline = std::round((look.cellH - (m.fDescent - m.fAscent)) / 2 - m.fAscent);
    look.pad = std::round(8 * pixelScale);
}

void gridFor(int widthPx, int heightPx, int &cols, int &rows) {
    cols = std::max(2, int((float(widthPx) - 2 * look.pad) / look.cellW));
    rows = std::max(1, int((float(heightPx) - 2 * look.pad) / look.cellH));
}

// ── The host: a window of our own, or a panel of an rcspace ─────────────────────────────

std::atomic<int> spaceFd{-1}; // the connection to the space: in --space, or one that read our code
std::atomic<bool> spaceLeft{false}; // a space that read our code went (the window goes on)
int spaceW = 0, spaceH = 0;   // the panel's size there, pixels
std::mutex spaceLock;

double now() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

/** Sends one frame of rcspace's protocol (type:u8 length:i32 payload, big-endian). */
void spaceSend(uint8_t type, const std::vector<uint8_t> &payload) {
    if (spaceFd < 0) return;
    std::vector<uint8_t> b;
    b.reserve(payload.size() + 5);
    const uint32_t n = uint32_t(payload.size());
    b.insert(b.end(), {type, uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)});
    b.insert(b.end(), payload.begin(), payload.end());
    std::lock_guard<std::mutex> lock(spaceLock);
    size_t at = 0;
    while (at < b.size()) {
        const ssize_t w = ::send(spaceFd, b.data() + at, b.size() - at, 0);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            if (window) { // a space beside the window: it went, the window goes on
                const int fd = spaceFd.exchange(-1);
                if (fd >= 0) { ::shutdown(fd, SHUT_RDWR); ::close(fd); }
                spaceLeft = true;
            } else {
                ended = true;
            }
            return;
        }
        at += size_t(w);
    }
}

void putI32(std::vector<uint8_t> &b, int32_t v) {
    const uint32_t u = uint32_t(v);
    b.insert(b.end(), {uint8_t(u >> 24), uint8_t(u >> 16), uint8_t(u >> 8), uint8_t(u)});
}

void putStr(std::vector<uint8_t> &b, const std::string &s) {
    putI32(b, int32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}

enum SpaceType : uint8_t {
    S_HELLO = 1, S_DOC = 2, S_TITLE = 3, S_CLIPBOARD = 4, S_BELL = 5,
    S_WELCOME = 20, S_KEY = 21, S_CHAR = 22, S_BUTTON = 23, S_MOVE = 24, S_SCROLL = 25, S_FOCUS = 26, S_RESIZE = 27, S_PASTE = 28,
};

/** The size of what we draw on, in pixels. */
void surfaceSize(int &w, int &h) {
    if (window) glfwGetFramebufferSize(window, &w, &h);
    else w = spaceW, h = spaceH;
}

/** In a space, the panel fits the grid: its size follows the text size. */
void fitSpaceToGrid(int cols, int rows) {
    spaceW = int(std::ceil(float(cols) * look.cellW + 2 * look.pad));
    spaceH = int(std::ceil(float(rows) * look.cellH + 2 * look.pad));
}

void setClipboard(const std::string &text) {
    if (window) glfwSetClipboardString(window, text.c_str());
    else {
        std::vector<uint8_t> b;
        putStr(b, text);
        spaceSend(S_CLIPBOARD, b);
    }
}

std::string lastTitle = "glasswork";

void setTitle(const std::string &title) {
    lastTitle = title.empty() ? "glasswork" : title;
    if (window) glfwSetWindowTitle(window, lastTitle.c_str());
    if (!window || spaceFd >= 0) {
        std::vector<uint8_t> b;
        putStr(b, lastTitle);
        spaceSend(S_TITLE, b);
    }
}

// ── The connection code: the terminal brought to a space that reads it ──────────────────

constexpr int SHARE_PORT = 47910;   // where we wait for the space (the code leaves it out)
std::atomic<int> listenFd{-1};
int listenPort = 0;
bool codeShown = false;
bool screenHidden = false;          // shown in a space: the window keeps the screen to it ("In use")
std::string codeText, codeError;
QrCode code;
std::atomic<bool> spaceJoined{false};
std::mutex spaceInLock;
std::vector<std::pair<uint8_t, std::vector<uint8_t>>> spaceIn; // what the space sent, for the main loop

bool readAll(int fd, uint8_t *p, size_t n);

/** This computer's address on the local network (the first IPv4 of an interface that is up, en* first). */
std::string localAddress() {
    ifaddrs *all = nullptr;
    if (getifaddrs(&all) != 0) return "";
    std::string best;
    for (ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        char text[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(i->ifa_addr)->sin_addr, text, sizeof text)) continue;
        const bool wired = strncmp(i->ifa_name, "en", 2) == 0;
        if (best.empty() || wired) best = text;
        if (wired) break;
    }
    freeifaddrs(all);
    return best;
}

/** Reads what a space that read our code sends, until it goes: handed to the main loop. */
void spaceReader(int fd) {
    for (;;) {
        uint8_t head[5];
        if (!readAll(fd, head, 5)) break;
        const uint32_t n = uint32_t(head[1]) << 24 | uint32_t(head[2]) << 16 | uint32_t(head[3]) << 8 | head[4];
        if (n > (64u << 20)) break;
        std::vector<uint8_t> payload(n);
        if (n && !readAll(fd, payload.data(), n)) break;
        {
            std::lock_guard<std::mutex> lock(spaceInLock);
            spaceIn.emplace_back(head[0], std::move(payload));
        }
        glfwPostEmptyEvent();
    }
    int mine = fd;
    if (spaceFd.compare_exchange_strong(mine, -1)) ::close(fd);
    spaceLeft = true;
    glfwPostEmptyEvent();
}

void stopListening() {
    const int fd = listenFd.exchange(-1);
    if (fd >= 0) { ::shutdown(fd, SHUT_RDWR); ::close(fd); }
}

/** Waits for a space on [SHARE_PORT] (or the next free one); false if none can be had. */
bool startListening() {
    if (listenFd >= 0) return true;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    int port = 0;
    for (int p = SHARE_PORT; p < SHARE_PORT + 10 && !port; p++) {
        a.sin_port = htons(uint16_t(p));
        if (::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0) port = p;
    }
    if (!port || ::listen(fd, 2) != 0) {
        ::close(fd);
        return false;
    }
    listenPort = port;
    listenFd = fd;
    std::thread([fd] {
        for (;;) {
            const int c = ::accept(fd, nullptr, nullptr);
            if (c < 0) {
                if (errno == EINTR) continue;
                break; // closed: no longer waiting
            }
            if (spaceFd >= 0) { ::close(c); continue; } // one space at a time
            int nodelay = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);
#ifdef SO_NOSIGPIPE
            setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &nodelay, sizeof nodelay);
#endif
            // A space greets first (WELCOME, its pixel scale), within a moment: anything else
            // that finds the port is let go, and the code stays up.
            timeval wait{3, 0};
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
            uint8_t head[5], scale[4];
            if (!readAll(c, head, 5) || head[0] != S_WELCOME || head[1] || head[2] || head[3] || head[4] != 4 || !readAll(c, scale, 4)) {
                ::close(c);
                continue;
            }
            wait = {0, 0};
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
            spaceFd = c;
            std::thread(spaceReader, c).detach();
            spaceJoined = true;
            glfwPostEmptyEvent();
        }
    }).detach();
    return true;
}

/** The terminal no longer shown in the space that read our code. */
void leaveSpace() {
    const int fd = spaceFd.exchange(-1);
    if (fd >= 0) { ::shutdown(fd, SHUT_RDWR); ::close(fd); }
    dirty = true;
}

void hideCode() {
    if (!codeShown) return;
    codeShown = false;
    stopListening();
    dirty = true;
}

void showCode() {
    codeError.clear();
    if (!startListening()) codeError = "No port to wait for the glasses on";
    else if (localAddress().empty()) codeError = "This computer is on no network";
    codeShown = true;
    dirty = true;
}

/** Millimeters a framebuffer pixel of the window, from the monitor it is on (0 if it does not say). */
float mmPerPixel() {
    if (!window) return 0;
    int wx, wy, ww, wh, count = 0;
    glfwGetWindowPos(window, &wx, &wy);
    glfwGetWindowSize(window, &ww, &wh);
    GLFWmonitor **monitors = glfwGetMonitors(&count);
    GLFWmonitor *on = glfwGetPrimaryMonitor();
    for (int i = 0; i < count; i++) {
        int mx, my;
        glfwGetMonitorPos(monitors[i], &mx, &my);
        const GLFWvidmode *mode = glfwGetVideoMode(monitors[i]);
        if (!mode) continue;
        const int cx = wx + ww / 2, cy = wy + wh / 2;
        if (cx >= mx && cx < mx + mode->width && cy >= my && cy < my + mode->height) on = monitors[i];
    }
    if (!on) return 0;
    int mmW = 0, mmH = 0;
    glfwGetMonitorPhysicalSize(on, &mmW, &mmH);
    const GLFWvidmode *mode = glfwGetVideoMode(on);
    if (!mode || mmW <= 0 || mode->width <= 0) return 0;
    return float(mmW) / float(mode->width) / pixelScale; // the mode's width is in screen points
}

/** What the window draws over the screen now, for a frame of [fw] × [fh] pixels. */
Overlay overlayNow(int fw, int fh) {
    Overlay o;
    o.lit = spaceFd >= 0;
    o.hideButton = o.lit;
    o.hidden = o.lit && screenHidden;
    if (!codeShown) return o;
    if (!codeError.empty()) {
        static const QrCode none;
        o.caption = codeError;
        (void)none;
        return o;
    }
    // As large as fits in the middle of the window, at most 60 mm: glasses read it from a seat away.
    const float mm = mmPerPixel();
    const int modules = 21 + 2 * Overlay::QUIET;
    float m = std::floor(std::min(float(fw) * 0.8f, float(fh) * 0.78f - 3 * look.cellH) / float(modules));
    if (mm > 0) m = std::min(m, std::floor(60.0f / mm / 21.0f));
    m = std::max(m, 3.0f);
    // The address, the port if not the usual one, and the code's side (its modules, no quiet
    // zone) in millimeters: the glasses place it from how large it shows.
    std::string text = "RCP:" + localAddress();
    if (listenPort != SHARE_PORT) text += ":" + std::to_string(listenPort);
    if (mm > 0) text += "/" + std::to_string(int(std::lround(m * 21 * mm)));
    if (text != codeText) {
        codeText = text;
        code = makeQr(text);
    }
    if (code.size > 21 && mm > 0) { // a longer text: more modules, the size said for them
        const size_t slash = text.rfind('/');
        text = text.substr(0, slash) + "/" + std::to_string(int(std::lround(m * float(code.size) * mm)));
        if (text != codeText) {
            codeText = text;
            code = makeQr(text);
        }
    }
    o.code = &code;
    o.module = m;
    o.caption = "Look at this code with the glasses";
    o.caption2 = codeText.substr(4, codeText.rfind('/') == std::string::npos ? std::string::npos : codeText.rfind('/') - 4);
    return o;
}

/** Whether the window's point (x, y) is on the share button (or, [hide], on the hide button). */
bool onShareButton(double x, double y, bool hide = false) {
    int fw, fh;
    glfwGetFramebufferSize(window, &fw, &fh);
    float l, t, r, b;
    if (hide) hideButton(look, fw, l, t, r, b);
    else shareButton(look, fw, l, t, r, b);
    const float px = float(x) * pixelScale, py = float(y) * pixelScale;
    return px >= l && px <= r && py >= t && py <= b;
}

// ── Frames ───────────────────────────────────────────────────────────────────────────────

void play(std::vector<uint8_t> bytes) {
    g.doc.reset();
    g.context.reset();
    g.paintCtx.reset();
    g.fileData = std::move(bytes);
    g.doc = std::make_unique<rccore::CoreDocument>();
    rccore::WireBuffer buffer(g.fileData.data(), g.fileData.size());
    bool ok = false;
    try {
        ok = g.doc->initFromBuffer(buffer);
    } catch (const std::exception &e) {
        std::cerr << "glasswork: frame: " << e.what() << "\n";
    }
    if (!ok) {
        g.doc.reset();
        return;
    }
    initDocument();
}

void buildAndPlay() {
    int fw, fh;
    surfaceSize(fw, fh);
    const auto t0 = std::chrono::steady_clock::now();
    Overlay overlay;
    if (window) overlay = overlayNow(fw, fh);
    auto bytes = buildFrame(*term, look, frameState, fw, fh, window ? &overlay : nullptr);
    const auto t1 = std::chrono::steady_clock::now();
    frameBytes = bytes.size();
    if (!recordDir.empty()) {
        std::ostringstream name;
        name << recordDir << "/" << std::setw(6) << std::setfill('0') << recorded++ << ".rc";
        std::ofstream(name.str(), std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), long(bytes.size()));
    }
    if (!window) { // to the space, which plays it
        std::vector<uint8_t> b;
        b.reserve(bytes.size() + 8);
        putI32(b, fw);
        putI32(b, fh);
        b.insert(b.end(), bytes.begin(), bytes.end());
        spaceSend(S_DOC, b);
    } else {
        if (spaceFd >= 0) { // and to the space that read our code: the screen alone
            const auto plain = buildFrame(*term, look, frameState, fw, fh);
            std::vector<uint8_t> b;
            b.reserve(plain.size() + 8);
            putI32(b, fw);
            putI32(b, fh);
            b.insert(b.end(), plain.begin(), plain.end());
            spaceSend(S_DOC, b);
        }
        play(std::move(bytes));
    }
    const auto t2 = std::chrono::steady_clock::now();
    buildMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    loadMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
}

int benchRuns = 0;       // --bench N: time each stage of a screen N times, then quit
std::string allInput;    // everything the program wrote, for the parser's timing

/** Times fn n times; prints the mean, median, 95th percentile and best, in milliseconds. */
template <class F>
void timeStage(const char *name, int n, F fn) {
    std::vector<double> ms;
    ms.reserve(size_t(n));
    for (int i = 0; i < n; i++) {
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::vector<double> sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : ms) sum += v;
    std::fprintf(stderr, "  %-28s mean %8.3f  median %8.3f  p95 %8.3f  best %8.3f ms\n", name, sum / n,
                 sorted[sorted.size() / 2], sorted[size_t(double(sorted.size()) * 0.95)], sorted.front());
}

void bench(Terminal &terminal, int n) {
    int fw, fh;
    glfwGetFramebufferSize(window, &fw, &fh);
    frameState.cursorOn = true;
    std::vector<uint8_t> bytes = buildFrame(terminal, look, frameState, fw, fh);
    size_t textRuns = 0, rects = 0, paints = 0, texts = 0;
    {
        // Count the operations (the opcode byte of each; sizes as RcWriter writes them).
        size_t i = 0;
        while (i < bytes.size()) {
            const int op = bytes[i++];
            auto i32 = [&](size_t at) { return int32_t(uint32_t(bytes[at]) << 24 | uint32_t(bytes[at + 1]) << 16 | uint32_t(bytes[at + 2]) << 8 | bytes[at + 3]); };
            if (op == 0) { i += 12; const int tags = i32(i); i += 4 + size_t(tags) * 8; }
            else if (op == 102) { texts++; i += 4; i += 4 + size_t(i32(i)); }
            else if (op == 40) { paints++; i += 4 + 4 * size_t(i32(i)); }
            else if (op == 42) { rects++; i += 16; }
            else if (op == 43) { textRuns++; i += 29; }
            else break;
        }
    }
    std::fprintf(stderr, "screen %dx%d at %dx%d px: %zu bytes, %zu texts, %zu text runs, %zu rects, %zu paint changes\n",
                 terminal.cols(), terminal.rows(), fw, fh, bytes.size(), texts, textRuns, rects, paints);

    std::fprintf(stderr, "  program output: %zu bytes\n", allInput.size());
    if (!allInput.empty()) {
        timeStage("parse output (Terminal)", n, [&] {
            Terminal t(terminal.cols(), terminal.rows());
            t.feed(allInput.data(), allInput.size());
        });
    }
    timeStage("build document (buildFrame)", n, [&] { bytes = buildFrame(terminal, look, frameState, fw, fh); });
    timeStage("engine: parse document", n, [&] {
        rccore::CoreDocument doc;
        rccore::WireBuffer buffer(bytes.data(), bytes.size());
        doc.initFromBuffer(buffer);
    });
    timeStage("engine: parse + context", n, [&] { play(bytes); });
    ensureSurface(fw, fh);
    timeStage("engine: paint", n, [&] { renderFrame(0); });
    timeStage("paint + present + swap", n, [&] {
        renderFrame(0);
        g.backend->present();
        glfwSwapBuffers(window);
    });
    timeStage("whole frame", n, [&] {
        buildAndPlay();
        renderFrame(0);
        g.backend->present();
        glfwSwapBuffers(window);
    });
}

bool saveSnapshot(const std::string &path) {
    SkSurface *surface = g.backend ? g.backend->surface() : nullptr;
    if (!surface) return false;
    SkBitmap bitmap;
    bitmap.allocN32Pixels(surface->width(), surface->height());
    if (!surface->readPixels(bitmap.pixmap(), 0, 0)) return false;
    SkFILEWStream out(path.c_str());
    return out.isValid() && SkPngEncoder::Encode(&out, bitmap.pixmap(), {});
}

// ── Input to the program ─────────────────────────────────────────────────────────────────

void clearSelection();
void copySelection();
void selectAll();

void send(const std::string &s) {
    if (s.empty()) return;
    clearSelection(); // typing puts the selection away, as in Terminal
    if (frameState.scrolledBack) {
        frameState.scrolledBack = 0;
        dirty = true;
    }
    frameState.cursorOn = true;
    blinkAt = now() + 0.6;
    pty.write(s);
}

/** xterm's modifier parameter: 1 + shift + 2·alt + 4·ctrl. */
int modifierParam(int mods) {
    return 1 + ((mods & GLFW_MOD_SHIFT) ? 1 : 0) + ((mods & GLFW_MOD_ALT) ? 2 : 0) + ((mods & GLFW_MOD_CONTROL) ? 4 : 0);
}

std::string cursorKey(char final, int mods) {
    const int m = modifierParam(mods);
    if (m > 1) return "\x1b[1;" + std::to_string(m) + final;
    return std::string(term->appCursorKeys() ? "\x1bO" : "\x1b[") + final;
}

std::string tildeKey(int code, int mods) {
    const int m = modifierParam(mods);
    if (m > 1) return "\x1b[" + std::to_string(code) + ";" + std::to_string(m) + "~";
    return "\x1b[" + std::to_string(code) + "~";
}

void paste(const std::string &text) {
    std::string s = text;
    for (auto &c : s) if (c == '\n') c = '\r';
    if (term->bracketedPaste()) s = "\x1b[200~" + s + "\x1b[201~";
    send(s);
}

void setPointSize(float pt) {
    pointSize = std::clamp(pt, 6.0f, 72.0f);
    measure();
    int fw, fh, cols, rows;
    if (!window) fitSpaceToGrid(term->cols(), term->rows()); // the panel grows, the grid stays
    surfaceSize(fw, fh);
    gridFor(fw, fh, cols, rows);
    clearSelection();
    frameState.scrolledBack = 0;
    term->resize(cols, rows);
    pty.resize(cols, rows, fw, fh);
    dirty = true;
}

void scrollBack(int lines) {
    if (term->altScreen()) return;
    const int to = std::clamp(frameState.scrolledBack + lines, 0, term->historySize());
    if (to != frameState.scrolledBack) {
        frameState.scrolledBack = to;
        dirty = true;
    }
}

void onKey(GLFWwindow *, int key, int, int action, int mods) {
    if (key == GLFW_KEY_LEFT_CONTROL || key == GLFW_KEY_RIGHT_CONTROL) ctrlHeld = action != GLFW_RELEASE;
    if (action == GLFW_RELEASE) return;
    if (codeShown && key == GLFW_KEY_ESCAPE) { hideCode(); return; } // the code put away
    if (mods & GLFW_MOD_SUPER) {
        switch (key) {
        case GLFW_KEY_Q: case GLFW_KEY_W: if (window) glfwSetWindowShouldClose(window, GLFW_TRUE); break;
        case GLFW_KEY_V:
            if (window) {
                if (const char *text = glfwGetClipboardString(window)) paste(text);
            }
            break;
        case GLFW_KEY_C: copySelection(); break;
        case GLFW_KEY_A: selectAll(); break;
        case GLFW_KEY_EQUAL: case GLFW_KEY_KP_ADD: setPointSize(pointSize + 1); break;
        case GLFW_KEY_MINUS: case GLFW_KEY_KP_SUBTRACT: setPointSize(pointSize - 1); break;
        case GLFW_KEY_0: setPointSize(13); break;
        case GLFW_KEY_K: // clear the history
            send("\x0c");
            break;
        default: break;
        }
        return;
    }
    const bool ctrl = mods & GLFW_MOD_CONTROL, alt = mods & GLFW_MOD_ALT, shift = mods & GLFW_MOD_SHIFT;
    const int rows = term->rows();
    std::string out;
    switch (key) {
    case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER: out = "\r"; break;
    case GLFW_KEY_TAB: out = shift ? "\x1b[Z" : "\t"; break;
    case GLFW_KEY_BACKSPACE: out = ctrl ? "\x08" : "\x7f"; break;
    case GLFW_KEY_ESCAPE: out = "\x1b"; break;
    case GLFW_KEY_UP: out = cursorKey('A', mods); break;
    case GLFW_KEY_DOWN: out = cursorKey('B', mods); break;
    case GLFW_KEY_RIGHT: out = cursorKey('C', mods); break;
    case GLFW_KEY_LEFT: out = cursorKey('D', mods); break;
    case GLFW_KEY_HOME: out = cursorKey('H', mods); break;
    case GLFW_KEY_END: out = cursorKey('F', mods); break;
    case GLFW_KEY_INSERT: out = tildeKey(2, mods); break;
    case GLFW_KEY_DELETE: out = tildeKey(3, mods); break;
    case GLFW_KEY_PAGE_UP:
        if (shift && !term->altScreen()) { scrollBack(rows - 1); return; }
        out = tildeKey(5, mods);
        break;
    case GLFW_KEY_PAGE_DOWN:
        if (shift && !term->altScreen()) { scrollBack(-(rows - 1)); return; }
        out = tildeKey(6, mods);
        break;
    case GLFW_KEY_F1: case GLFW_KEY_F2: case GLFW_KEY_F3: case GLFW_KEY_F4: {
        const char final = char('P' + (key - GLFW_KEY_F1));
        const int m = modifierParam(mods);
        out = m > 1 ? "\x1b[1;" + std::to_string(m) + final : std::string("\x1bO") + final;
        break;
    }
    default:
        if (key >= GLFW_KEY_F5 && key <= GLFW_KEY_F12) {
            static const int codes[] = {15, 17, 18, 19, 20, 21, 23, 24};
            out = tildeKey(codes[key - GLFW_KEY_F5], mods);
        } else if (ctrl) {
            // Control characters; the printable keys themselves come through onChar.
            if (key >= GLFW_KEY_A && key <= GLFW_KEY_Z) out = std::string(1, char(key - GLFW_KEY_A + 1));
            else if (key == GLFW_KEY_SPACE || key == GLFW_KEY_2) out = std::string(1, '\0');
            else if (key == GLFW_KEY_LEFT_BRACKET || key == GLFW_KEY_3) out = "\x1b";
            else if (key == GLFW_KEY_BACKSLASH || key == GLFW_KEY_4) out = "\x1c";
            else if (key == GLFW_KEY_RIGHT_BRACKET || key == GLFW_KEY_5) out = "\x1d";
            else if (key == GLFW_KEY_6) out = "\x1e";
            else if (key == GLFW_KEY_MINUS || key == GLFW_KEY_SLASH || key == GLFW_KEY_7) out = "\x1f";
            if (!out.empty() && alt) out = "\x1b" + out;
        }
        break;
    }
    send(out);
}

void onChar(GLFWwindow *, unsigned int codepoint) {
    if (ctrlHeld) return; // sent by onKey
    std::string s;
    const char32_t c = codepoint;
    if (c < 0x80) s += char(c);
    else if (c < 0x800) { s += char(0xC0 | (c >> 6)); s += char(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { s += char(0xE0 | (c >> 12)); s += char(0x80 | ((c >> 6) & 0x3F)); s += char(0x80 | (c & 0x3F)); }
    else { s += char(0xF0 | (c >> 18)); s += char(0x80 | ((c >> 12) & 0x3F)); s += char(0x80 | ((c >> 6) & 0x3F)); s += char(0x80 | (c & 0x3F)); }
    send(s);
}

// ── Mouse ────────────────────────────────────────────────────────────────────────────────

/** The cell under the mouse, 1-based, from window coordinates. */
void cellAt(double x, double y, int &col, int &row) {
    const float sx = pixelScale, sy = pixelScale;
    col = std::clamp(int((float(x) * sx - look.pad) / look.cellW), 0, term->cols() - 1) + 1;
    row = std::clamp(int((float(y) * sy - look.pad) / look.cellH), 0, term->rows() - 1) + 1;
}

// ── Selection ────────────────────────────────────────────────────────────────────────────

struct Selection {
    bool dragging = false;
    int clicks = 0;          // 1 by character, 2 by word, 3 by line
    double lastClickAt = -1;
    TextPos anchor, anchorFrom, anchorTo; // where it began, and the word or line there
} sel;

/** The cell under window point (x, y), as a position in the history and screen. */
TextPos posAt(double x, double y) {
    const float sx = pixelScale, sy = pixelScale;
    const int col = std::clamp(int(std::floor((float(x) * sx - look.pad) / look.cellW)), 0, term->cols() - 1);
    const int row = std::clamp(int(std::floor((float(y) * sy - look.pad) / look.cellH)), 0, term->rows() - 1);
    return {term->lineOfRow(row, frameState.scrolledBack), col};
}

void clearSelection() {
    if (!frameState.selected && !sel.dragging) return;
    frameState.selected = false;
    sel.dragging = false;
    dirty = true;
}

void unitAt(TextPos p, TextPos &from, TextPos &to) {
    if (sel.clicks == 2) term->wordAt(p, from, to);
    else if (sel.clicks == 3) term->lineAround(p, from, to);
    else from = to = p;
}

/** The selection from its anchor to p, by the unit the clicks chose. */
void extendSelection(TextPos p) {
    if (sel.clicks == 1) {
        if (p == sel.anchor && !frameState.selected) return; // no further than a click yet
        frameState.selFrom = std::min(sel.anchor, p);
        frameState.selTo = std::max(sel.anchor, p);
    } else {
        TextPos from, to;
        unitAt(p, from, to);
        frameState.selFrom = std::min(sel.anchorFrom, from);
        frameState.selTo = std::max(sel.anchorTo, to);
    }
    frameState.selected = true;
    dirty = true;
}

void startSelection(TextPos p) {
    const double t = now();
    sel.clicks = (t - sel.lastClickAt < 0.4 && p == sel.anchor) ? sel.clicks % 3 + 1 : 1;
    sel.lastClickAt = t;
    sel.anchor = p;
    sel.dragging = true;
    frameState.selected = false;
    unitAt(p, sel.anchorFrom, sel.anchorTo);
    if (sel.clicks > 1) extendSelection(p);
    dirty = true;
}

void copySelection() {
    if (!frameState.selected) return;
    const std::string text = term->text(frameState.selFrom, frameState.selTo);
    if (!text.empty()) setClipboard(text);
}

void selectAll() {
    frameState.selFrom = {term->firstLine(), 0};
    frameState.selTo = {term->endLine() - 1, term->cols() - 1};
    frameState.selected = true;
    dirty = true;
}

void reportMouse(int button, bool press, int mods, bool motion) {
    int col, row;
    cellAt(mouseX, mouseY, col, row);
    int b = button + (motion ? 32 : 0);
    if (mods & GLFW_MOD_SHIFT) b += 4;
    if (mods & GLFW_MOD_ALT) b += 8;
    if (mods & GLFW_MOD_CONTROL) b += 16;
    if (term->mouseSgr()) {
        send("\x1b[<" + std::to_string(b) + ";" + std::to_string(col) + ";" + std::to_string(row) + (press ? "M" : "m"));
    } else {
        if (!press) b = 3 + (b & ~3);
        if (col > 222 || row > 222) return;
        send(std::string("\x1b[M") + char(32 + b) + char(32 + col) + char(32 + row));
    }
}

void onMouseButton(GLFWwindow *, int button, int action, int mods) {
    if (button > 2) return;
    const int xb = button == GLFW_MOUSE_BUTTON_LEFT ? 0 : button == GLFW_MOUSE_BUTTON_MIDDLE ? 1 : 2;
    mouseHeld[xb] = action == GLFW_PRESS;
    // The program has the mouse when it asks for it, unless Shift is held: then it selects.
    const bool selecting = sel.dragging || !term->mouseMode() || (mods & GLFW_MOD_SHIFT);
    if (xb == 0 && selecting) {
        if (action == GLFW_PRESS) startSelection(posAt(mouseX, mouseY));
        else sel.dragging = false;
        return;
    }
    if (term->mouseMode()) reportMouse(xb, action == GLFW_PRESS, mods, false);
}

/** The window's own clicks: the share button and the code first, then the terminal's. */
void onWindowButton(GLFWwindow *w, int button, int action, int mods) {
    static bool swallowed = false;
    if (button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS) {
        if (codeShown) { // a click anywhere puts the code away
            hideCode();
            swallowed = true;
            return;
        }
        if (onShareButton(mouseX, mouseY)) { // the code, or (shown in a space) back from it
            if (spaceFd >= 0) leaveSpace();
            else showCode();
            swallowed = true;
            return;
        }
        if (spaceFd >= 0 && onShareButton(mouseX, mouseY, true)) { // the screen kept to the space, or not
            screenHidden = !screenHidden;
            dirty = true;
            swallowed = true;
            return;
        }
        if (spaceFd >= 0 && screenHidden) { // nothing to select or click in a screen not shown
            swallowed = true;
            return;
        }
    }
    if (swallowed && button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_RELEASE) {
        swallowed = false;
        return;
    }
    onMouseButton(w, button, action, mods);
}

void onCursor(GLFWwindow *, double x, double y) {
    int c0, r0, c1, r1;
    cellAt(mouseX, mouseY, c0, r0);
    mouseX = x;
    mouseY = y;
    cellAt(x, y, c1, r1);
    if (sel.dragging) {
        // Past the top or bottom of the window, the history scrolls under the selection.
        int w, h;
        surfaceSize(w, h);
        h = int(float(h) / pixelScale);
        if (y < 0) scrollBack(1);
        else if (y > h) scrollBack(-1);
        extendSelection(posAt(x, y));
        return;
    }
    if (c0 == c1 && r0 == r1) return;
    const int mode = term->mouseMode();
    const int held = mouseHeld[0] ? 0 : mouseHeld[1] ? 1 : mouseHeld[2] ? 2 : -1;
    if (mode == 1003 || (mode == 1002 && held >= 0)) reportMouse(held >= 0 ? held : 3, true, 0, true);
}

void onScroll(GLFWwindow *, double, double dy) {
    wheelRest += dy;
    const int lines = int(wheelRest);
    if (!lines) return;
    wheelRest -= lines;
    if (term->mouseMode()) {
        for (int i = 0; i < std::abs(lines); i++) reportMouse(lines > 0 ? 64 : 65, true, 0, false);
    } else if (term->altScreen()) { // a pager or an editor: the wheel moves as the arrows do
        std::string keys;
        for (int i = 0; i < std::abs(lines); i++) keys += cursorKey(lines > 0 ? 'A' : 'B', 0);
        send(keys);
    } else {
        scrollBack(lines);
    }
}

void onFocus(GLFWwindow *, int focused) {
    frameState.focused = focused != 0;
    if (term->focusEvents()) pty.write(focused ? "\x1b[I" : "\x1b[O");
    dirty = true;
}

void onFramebufferSize(GLFWwindow *, int w, int h) {
    if (w <= 0 || h <= 0) return;
    int cols, rows;
    gridFor(w, h, cols, rows);
    if (cols != term->cols() || rows != term->rows()) {
        clearSelection(); // the text moves when it rewraps
        frameState.scrolledBack = 0;
    }
    term->resize(cols, rows);
    pty.resize(cols, rows, w, h);
    if (g.backend) g.backend->onFramebufferResize(w, h);
    dirty = true;
}

void onContentScale(GLFWwindow *, float sx, float) {
    pixelScale = sx;
    setPointSize(pointSize);
}

/** \n, \r, \t, \e and \xNN in a --type argument. */
std::string unescape(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '\\' || i + 1 == s.size()) { out += s[i]; continue; }
        const char c = s[++i];
        if (c == 'n') out += '\n';
        else if (c == 'r') out += '\r';
        else if (c == 't') out += '\t';
        else if (c == 'e') out += '\x1b';
        else if (c == 'x' && i + 2 < s.size()) { out += char(std::stoi(s.substr(i + 1, 2), nullptr, 16)); i += 2; }
        else out += c;
    }
    return out;
}

struct Typed { std::string text; double at; bool done = false; };

// ── In an rcspace ────────────────────────────────────────────────────────────────────────

bool readAll(int fd, uint8_t *p, size_t n) {
    while (n > 0) {
        const ssize_t r = ::recv(fd, p, n, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        p += r;
        n -= size_t(r);
    }
    return true;
}

int32_t getI32(const uint8_t *&p, const uint8_t *end) {
    if (end - p < 4) { p = end; return 0; }
    const int32_t v = int32_t(uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]);
    p += 4;
    return v;
}

float getF32(const uint8_t *&p, const uint8_t *end) {
    const uint32_t u = uint32_t(getI32(p, end));
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/** One frame from the space, read whole (blocking); false when it has gone. */
bool spaceRead(uint8_t &type, std::vector<uint8_t> &payload) {
    uint8_t head[5];
    if (!readAll(spaceFd, head, 5)) return false;
    const uint32_t n = uint32_t(head[1]) << 24 | uint32_t(head[2]) << 16 | uint32_t(head[3]) << 8 | head[4];
    if (n > (64u << 20)) return false;
    type = head[0];
    payload.resize(n);
    return n == 0 || readAll(spaceFd, payload.data(), n);
}

/** What the space sends: the input aimed at the panel, its focus, a size, the clipboard. */
void spaceInput(uint8_t type, const std::vector<uint8_t> &payload) {
    const uint8_t *p = payload.data(), *end = p + payload.size();
    switch (type) {
    case S_KEY: {
        const int key = getI32(p, end), scancode = getI32(p, end), action = getI32(p, end), mods = getI32(p, end);
        onKey(nullptr, key, scancode, action, mods);
        break;
    }
    case S_CHAR: {
        const int cp = getI32(p, end), mods = getI32(p, end);
        if (!(mods & GLFW_MOD_CONTROL)) onChar(nullptr, unsigned(cp));
        break;
    }
    case S_BUTTON: {
        const int button = getI32(p, end), action = getI32(p, end), mods = getI32(p, end);
        onMouseButton(nullptr, button, action, mods);
        break;
    }
    case S_MOVE: { // pixels; the handlers take points
        const float x = getF32(p, end), y = getF32(p, end);
        onCursor(nullptr, x / pixelScale, y / pixelScale);
        break;
    }
    case S_SCROLL: {
        const float dx = getF32(p, end), dy = getF32(p, end);
        onScroll(nullptr, dx, dy);
        break;
    }
    case S_FOCUS: onFocus(nullptr, p < end ? *p : 0); break;
    case S_RESIZE: {
        const int w = getI32(p, end), h = getI32(p, end);
        if (w > 0 && h > 0) {
            spaceW = w;
            spaceH = h;
            onFramebufferSize(nullptr, w, h);
        }
        break;
    }
    case S_PASTE: {
        const int32_t n = getI32(p, end);
        if (n >= 0 && end - p >= n) paste(std::string(reinterpret_cast<const char *>(p), size_t(n)));
        break;
    }
    default: break;
    }
}

bool spaceConnect(const std::string &address) {
    const auto colon = address.rfind(':');
    const std::string host = colon == std::string::npos ? address : address.substr(0, colon);
    const std::string port = colon == std::string::npos ? "47900" : address.substr(colon + 1);
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0) return false;
    for (addrinfo *a = found; a; a = a->ai_next) {
        const int fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (::connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
            const int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            spaceFd = fd;
            break;
        }
        ::close(fd);
    }
    freeaddrinfo(found);
    return spaceFd >= 0;
}

/**
 * glasswork as a panel of an rcspace: no window. The screens go to the space as documents, sized
 * for the grid; the keys and the mouse come back from it.
 */
int runSpace(const std::string &address, int cols, int rows, const std::vector<std::string> &program, std::vector<Typed> typed) {
    signal(SIGPIPE, SIG_IGN);
    if (!spaceConnect(address)) {
        std::cerr << "glasswork: no rcspace at " << address << "\n";
        return 1;
    }
    {
        std::vector<uint8_t> hello;
        putStr(hello, "glasswork");
        putI32(hello, 1);
        spaceSend(S_HELLO, hello);
    }
    // The space says how many pixels to the point first.
    uint8_t type = 0;
    std::vector<uint8_t> payload;
    if (!spaceRead(type, payload) || type != S_WELCOME) {
        std::cerr << "glasswork: the space did not answer\n";
        return 1;
    }
    {
        const uint8_t *p = payload.data();
        pixelScale = std::max(1.0f, getF32(p, p + payload.size()));
    }
    measure();
    fitSpaceToGrid(cols, rows);
    frameState.focused = false;

    Terminal terminal(cols, rows);
    term = &terminal;
    terminal.reply = [](const std::string &s) { pty.write(s); };
    terminal.titleChanged = [](const std::string &t) { setTitle(t); };
    terminal.bell = [] { spaceSend(S_BELL, {}); };
    if (!pty.start(program, cols, rows, spaceW, spaceH)) {
        std::cerr << "glasswork: could not start the program\n";
        return 1;
    }
    setTitle(program.empty() ? "shell" : program[0]);

    const double start = now();
    uint64_t shownGeneration = ~0ull;
    blinkAt = start + 0.6;
    bool spaceGone = false;
    char buffer[65536];
    while (!ended && !spaceGone) {
        const double t0 = now();
        const int wait = int(std::max(0.0, std::min(blinkAt, t0 + 0.25) - t0) * 1000) + 1;
        pollfd fds[2] = {{pty.fd(), POLLIN, 0}, {spaceFd, POLLIN, 0}};
        poll(fds, 2, wait);
        if (fds[0].revents) {
            // All there is now, then one frame for it.
            for (;;) {
                const long n = pty.read(buffer, sizeof buffer);
                if (n < 0) { ended = true; break; }
                if (n == 0) break;
                terminal.feed(buffer, size_t(n));
                frameState.cursorOn = true;
                blinkAt = now() + 0.6;
                pollfd again{pty.fd(), POLLIN, 0};
                if (poll(&again, 1, 0) <= 0) break;
            }
        }
        if (fds[1].revents) {
            do {
                if (!spaceRead(type, payload)) { spaceGone = true; break; }
                spaceInput(type, payload);
                fds[1].revents = 0;
            } while (poll(&fds[1], 1, 0) > 0 && fds[1].revents);
        }
        static bool wasAlt = false;
        if (terminal.altScreen() != wasAlt) {
            wasAlt = terminal.altScreen();
            clearSelection();
        }
        const double t = now();
        for (auto &k : typed) {
            if (!k.done && t - start >= k.at) {
                k.done = true;
                send(k.text);
            }
        }
        if (t >= blinkAt) {
            blinkAt = t + 0.6;
            if (terminal.cursorBlinks() && frameState.focused && frameState.scrolledBack == 0) {
                frameState.cursorOn = !frameState.cursorOn;
                dirty = true;
            }
        }
        if (terminal.generation() != shownGeneration || dirty) {
            shownGeneration = terminal.generation();
            dirty = false;
            buildAndPlay();
        }
    }
    const bool programEnded = ended && !spaceGone;
    ended = true;
    const int status = programEnded ? pty.exitStatus() : 0;
    ::close(spaceFd);
    return status > 0 ? status : 0;
}

} // namespace

int main(int argc, char **argv) {
    int cols = 100, rows = 30;
    bool cpu = false;
    std::string snapshot;
    double snapshotAfter = 3;
    std::vector<Typed> typed;
    // Scripted actions for testing: --drag X1,Y1,X2,Y2@S (window points), --click X,Y,N@S (N
    // clicks), --resize COLSxROWS@S, --print-selection@S (to stderr).
    struct Action { char kind; float a = 0, b = 0, c = 0, d = 0; double at; bool done = false; };
    std::vector<Action> actions;
    std::vector<std::string> program;
    std::string spaceAddress;
    bool share = false;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--") {
            for (i++; i < argc; i++) program.push_back(argv[i]);
        } else if (a == "--font-size") pointSize = std::stof(next());
        else if (a == "--size") sscanf(next().c_str(), "%dx%d", &cols, &rows);
        else if (a == "--record") recordDir = next();
        else if (a == "--cpu") cpu = true;
        else if (a == "--snapshot") snapshot = next();
        else if (a == "--after") snapshotAfter = std::stod(next());
        else if (a == "--bench") benchRuns = std::stoi(next());
        else if (a == "--space") spaceAddress = next();
        else if (a == "--share") share = true;
        else if (a == "--in-use") screenHidden = true;
        else if (a == "--type") {
            const std::string v = next();
            const size_t at = v.rfind('@');
            if (at != std::string::npos) typed.push_back({unescape(v.substr(0, at)), std::stod(v.substr(at + 1))});
        } else if (a == "--drag") {
            Action x{'d'};
            if (sscanf(next().c_str(), "%f,%f,%f,%f@%lf", &x.a, &x.b, &x.c, &x.d, &x.at) == 5) actions.push_back(x);
        } else if (a == "--click") {
            Action x{'c'};
            if (sscanf(next().c_str(), "%f,%f,%f@%lf", &x.a, &x.b, &x.c, &x.at) == 4) actions.push_back(x);
        } else if (a == "--resize") {
            Action x{'r'};
            if (sscanf(next().c_str(), "%fx%f@%lf", &x.a, &x.b, &x.at) == 3) actions.push_back(x);
        } else if (a.rfind("--print-selection@", 0) == 0) {
            Action x{'p'};
            x.at = std::stod(a.substr(18));
            actions.push_back(x);
        } else {
            std::cerr << "usage: glasswork [--font-size PT] [--size COLSxROWS] [--record DIR] [--cpu]\n"
                         "              [--snapshot FILE [--after S]] [--type TEXT@S] [-- program args…]\n";
            return 2;
        }
    }
    if (!recordDir.empty()) std::system(("mkdir -p '" + recordDir + "'").c_str());
    if (!spaceAddress.empty()) return runSpace(spaceAddress, cols, rows, program, typed);

    if (!glfwInit()) return 1;
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
    window = glfwCreateWindow(800, 600, "glasswork", nullptr, nullptr);
    if (!window) return 1;
    float sx = 1, sy = 1;
    glfwGetWindowContentScale(window, &sx, &sy);
    pixelScale = sx;
    measure();
    // The window for the size asked for, in screen points.
    glfwSetWindowSize(window, int(std::ceil((float(cols) * look.cellW + 2 * look.pad) / sx)),
                      int(std::ceil((float(rows) * look.cellH + 2 * look.pad) / sx)));
    glfwShowWindow(window);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

#ifdef __APPLE__
    if (!cpu) g.backend = MetalRenderBackend::Create(window);
#endif
    if (!g.backend) g.backend = std::make_unique<CpuRenderBackend>();

    int fw, fh;
    glfwGetFramebufferSize(window, &fw, &fh);
    g.backend->onFramebufferResize(fw, fh);
    gridFor(fw, fh, cols, rows);

    Terminal terminal(cols, rows);
    term = &terminal;
    terminal.reply = [](const std::string &s) { pty.write(s); };
    terminal.titleChanged = [](const std::string &t) { setTitle(t); };

    if (!pty.start(program, cols, rows, fw, fh)) {
        std::cerr << "glasswork: could not start the program\n";
        return 1;
    }
    std::thread reader([] {
        char buffer[65536];
        while (!ended) {
            pollfd p{pty.fd(), POLLIN, 0};
            if (poll(&p, 1, 250) <= 0) continue;
            const long n = pty.read(buffer, sizeof buffer);
            if (n < 0) {
                ended = true;
            } else if (n > 0) {
                std::lock_guard<std::mutex> lock(inputLock);
                pending.append(buffer, size_t(n));
            }
            glfwPostEmptyEvent();
        }
    });

    glfwSetKeyCallback(window, onKey);
    glfwSetCharCallback(window, onChar);
    glfwSetMouseButtonCallback(window, onWindowButton);
    if (share) showCode();
    glfwSetCursorPosCallback(window, onCursor);
    glfwSetScrollCallback(window, onScroll);
    glfwSetWindowFocusCallback(window, onFocus);
    glfwSetFramebufferSizeCallback(window, onFramebufferSize);
    glfwSetWindowContentScaleCallback(window, onContentScale);

    static const bool debug = getenv("GLASSWORK_DEBUG") != nullptr;
    const double start = now();
    uint64_t shownGeneration = ~0ull;
    blinkAt = start + 0.6;
    while (!glfwWindowShouldClose(window)) {
        const double t0 = now();
        const double wait = std::max(0.0, std::min(blinkAt, t0 + 0.25) - t0);
        glfwWaitEventsTimeout(std::max(wait, 0.001));

        std::string input;
        {
            std::lock_guard<std::mutex> lock(inputLock);
            input.swap(pending);
        }
        if (!input.empty()) {
            terminal.feed(input.data(), input.size());
            if (benchRuns) allInput += input;
            frameState.cursorOn = true;
            blinkAt = now() + 0.6;
        }
        if (ended && input.empty()) break;
        // A space read our code and connected: it is told who we are, and gets the screen from
        // now on; what it sends is input as the window's (its size and scale are not ours to follow).
        if (spaceJoined.exchange(false)) {
            std::vector<uint8_t> hello;
            putStr(hello, "glasswork");
            putI32(hello, 1);
            spaceSend(S_HELLO, hello);
            std::vector<uint8_t> title;
            putStr(title, lastTitle);
            spaceSend(S_TITLE, title);
            std::cerr << "glasswork: shown in a space too\n";
            hideCode();
            dirty = true;
        }
        {
            std::vector<std::pair<uint8_t, std::vector<uint8_t>>> in;
            {
                std::lock_guard<std::mutex> lock(spaceInLock);
                in.swap(spaceIn);
            }
            for (auto &[type, payload] : in) {
                if (type == S_WELCOME || type == S_RESIZE || type == S_FOCUS) continue;
                spaceInput(type, payload);
            }
        }
        if (spaceLeft.exchange(false)) {
            std::cerr << "glasswork: the space went\n";
            dirty = true;
        }
        static bool wasAlt = false;
        if (terminal.altScreen() != wasAlt) {
            wasAlt = terminal.altScreen();
            clearSelection();
        }

        const double t = now();
        for (auto &k : typed) {
            if (!k.done && t - start >= k.at) {
                k.done = true;
                send(k.text);
            }
        }
        for (auto &k : actions) {
            if (k.done || t - start < k.at) continue;
            k.done = true;
            if (k.kind == 'd') {
                onCursor(window, k.a, k.b);
                onMouseButton(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
                for (int i = 1; i <= 10; i++) onCursor(window, k.a + (k.c - k.a) * i / 10, k.b + (k.d - k.b) * i / 10);
                onMouseButton(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
            } else if (k.kind == 'c') {
                onCursor(window, k.a, k.b);
                for (int i = 0; i < int(k.c); i++) {
                    onMouseButton(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
                    onMouseButton(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
                }
            } else if (k.kind == 'r') {
                glfwSetWindowSize(window, int(std::ceil((k.a * look.cellW + 2 * look.pad) / pixelScale)),
                                  int(std::ceil((k.b * look.cellH + 2 * look.pad) / pixelScale)));
            } else if (k.kind == 'p') {
                std::cerr << "selection: " << (frameState.selected ? "[" + terminal.text(frameState.selFrom, frameState.selTo) + "]" : "none") << "\n";
            }
        }
        if (t >= blinkAt) {
            blinkAt = t + 0.6;
            if (terminal.cursorBlinks() && frameState.focused && frameState.scrolledBack == 0) {
                frameState.cursorOn = !frameState.cursorOn;
                dirty = true;
            }
        }
        if (benchRuns && t - start >= snapshotAfter) {
            bench(terminal, benchRuns);
            break;
        }
        const bool snapshotDue = !snapshot.empty() && t - start >= snapshotAfter;
        if (snapshotDue) frameState.cursorOn = true;
        if (terminal.generation() != shownGeneration || dirty || snapshotDue) {
            shownGeneration = terminal.generation();
            dirty = false;
            buildAndPlay();
            glfwGetFramebufferSize(window, &fw, &fh);
            ensureSurface(fw, fh);
            renderFrame(0);
            if (debug) {
                std::cerr << "frame " << terminal.cols() << "x" << terminal.rows() << " · " << frameBytes << " bytes · build "
                          << std::fixed << std::setprecision(2) << buildMs << " ms, load " << loadMs << " ms\n";
            }
            if (snapshotDue) {
                const bool ok = saveSnapshot(snapshot);
                std::cerr << (ok ? "snapshot: " : "snapshot failed: ") << snapshot << "\n";
                break;
            }
            g.backend->present();
            glfwSwapBuffers(window);
        }
    }
    const bool programEnded = ended;
    ended = true;
    reader.join();
    const int status = programEnded ? pty.exitStatus() : 0; // else the Pty hangs it up
    g.paintCtx.reset();
    g.context.reset();
    g.doc.reset();
    g.backend.reset();
    glfwDestroyWindow(window);
    glfwTerminate();
    return status > 0 ? status : 0;
}
