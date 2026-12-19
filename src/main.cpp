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
//   --ssh HOST            a session on another machine (ssh HOST), its connection shared: a path
//                         clicked in its text is fetched from there and shown
//   --view FILE           no terminal: show a file (a PDF's pages, an image, a .rc document), in a
//                         window or, with --space, as a panel (--title NAME; --listen: in the
//                         space that connects to the port it says)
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
#include "links.h"
#include "pages.h"
#include "clipboard.h"
#include "pty.h"
#include "terminal.h"

#include "rccore/WireBuffer.h"
#include "rcplayer/CpuRenderBackend.h"
#include "rcplayer/Player.h"
#ifdef __APPLE__
#include "rcplayer/MetalRenderBackend.h"
#endif

#include "include/core/SkBitmap.h"
#include "include/core/SkData.h"
#include "include/core/SkImage.h"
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
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using namespace glasswork;
using namespace rcplayer;

namespace {

GLFWwindow *window = nullptr; // none in an rcspace
Pty soloPty;
Pty *pty = &soloPty;          // the program typed to: the tab shown's
Terminal *term = nullptr;     // and its terminal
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

// ── Tabs: each a program of its own and its terminal; one is shown ───────────────────────

struct Tab {
    int key = 0;                  // which it is, for good (in its pictures' names)
    Pty pty;
    std::unique_ptr<Terminal> terminal;
    std::thread reader;
    std::mutex lock;
    std::string pending;          // read from its program, not yet given to its terminal
    std::atomic<bool> ended{false}, closing{false};
    std::string title = "shell";  // as its program asked
    int scrolledBack = 0;         // kept while another is shown
};
std::vector<std::unique_ptr<Tab>> tabs; // none in a space (--space): one terminal there
int tabNow = 0;
std::vector<std::string> tabProgram;    // what a tab runs: the shell, or the ssh session
bool tabsAlways = false;                // --tabs: the bar even for one
int lastStatus = 0;                     // how the program that ended last did

/** A color as drawn, for the programs that ask (Terminal::colorOf). */
uint32_t screenColor(int which) {
    if (which == 256) return look.foreground & 0xFFFFFF;
    if (which == 257) return look.background & 0xFFFFFF;
    if (which == 258) return look.cursor & 0xFFFFFF;
    return look.resolve({Color::Indexed, uint32_t(which & 0xff)}, true) & 0xFFFFFF;
}

/** Every terminal and its program: the tabs', or the only one. */
template <typename F>
void eachTerminal(F fn) {
    if (tabs.empty()) {
        if (term) fn(*term, *pty);
        return;
    }
    for (auto &t : tabs) fn(*t->terminal, t->pty);
}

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
    eachTerminal([](Terminal &t, Pty &) { t.setCellSize(look.cellW, look.cellH); });
}

void gridFor(int widthPx, int heightPx, int &cols, int &rows) {
    cols = std::max(2, int((float(widthPx) - 2 * look.pad) / look.cellW));
    rows = std::max(1, int((float(heightPx) - 2 * look.pad - look.top) / look.cellH));
}

// ── The host: a window of our own, or a panel of an rcspace ─────────────────────────────

std::atomic<int> spaceFd{-1}; // the connection to the space: in --space, or one that read our code
std::atomic<bool> spaceLeft{false}; // a space that read our code went (the window goes on)
std::atomic<bool> spaceNamed{false}; // the space keeps pictures by name (its WELCOME said so): sent once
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
    S_OPEN = 6, // i32 port: another program of ours waits there, to be shown beside this one
    S_IMAGE = 7, // str name, then a picture (PNG) documents name from now on; none: forget it
    S_WELCOME = 20, S_KEY = 21, S_CHAR = 22, S_BUTTON = 23, S_MOVE = 24, S_SCROLL = 25, S_FOCUS = 26, S_RESIZE = 27, S_PASTE = 28,
    S_CAN = 29, // i32: what the space can do. 1: it keeps pictures by name (S_IMAGE)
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
std::string openWith;   // --open-with: the program addresses are opened with, in place of the browser
std::string givenTitle; // --title: the terminal's name, kept whatever its programs ask for

void setTitle(const std::string &title) {
    lastTitle = !givenTitle.empty() ? givenTitle : title.empty() ? "glasswork" : title;
    dirty = true; // (the tab bar says it too)
    if (window) glfwSetWindowTitle(window, lastTitle.c_str());
    if (!window || spaceFd >= 0) {
        std::vector<uint8_t> b;
        putStr(b, lastTitle);
        spaceSend(S_TITLE, b);
    }
}

/** Text a program copied itself (OSC 52): on the clipboard, as what is copied here is. */
void programCopied(const std::string &text) {
    if (text.empty()) return;
    setClipboard(text);
    std::cerr << "glasswork: the program put " << text.size() << " bytes on the clipboard\n";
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
            spaceNamed = false; // until it says so (S_CAN)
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

void updateHover();

// ── Pictures by name ─────────────────────────────────────────────────────────────────────

/** The terminal's picture a document names, for the window's player: decoded once, kept while it lives. */
sk_sp<SkImage> pictureFor(int, const std::string &name) {
    static std::map<std::string, sk_sp<SkImage>> decoded;
    const auto have = decoded.find(name);
    if (have != decoded.end()) return have->second;
    unsigned id = 0;
    unsigned long long serial = 0;
    int frame = 0, key = 0;
    if (!term || sscanf(name.c_str(), "gw:%d.%u-%llu-%d", &key, &id, &serial, &frame) != 4 || key != frameState.pictureKey) return nullptr;
    const TermImage *image = term->image(id);
    if (!image || image->serial != serial || frame < 0 || frame >= image->frames()) return nullptr;
    const std::vector<uint8_t> &png = frame == 0 ? image->png : image->more[size_t(frame) - 1].png;
    if (decoded.size() > 256) { // those of pictures that are no more, or of another tab
        for (auto it = decoded.begin(); it != decoded.end();) {
            unsigned i = 0;
            unsigned long long s = 0;
            int f = 0, k = 0;
            sscanf(it->first.c_str(), "gw:%d.%u-%llu-%d", &k, &i, &s, &f);
            const TermImage *still = k == frameState.pictureKey ? term->image(i) : nullptr;
            it = still && still->serial == s ? std::next(it) : decoded.erase(it);
        }
    }
    sk_sp<SkImage> picture = SkImages::DeferredFromEncodedData(SkData::MakeWithCopy(png.data(), png.size()));
    if (picture) {
        if (sk_sp<SkImage> raster = picture->makeRasterImage()) picture = raster; // decoded now, once
    }
    decoded[name] = picture;
    return picture;
}

/** The pictures on the screen the space does not have yet, sent to it; those that are no more, forgotten there. */
void sendPictures() {
    static std::set<std::string> has;
    static int hasFd = -1;
    if (hasFd != spaceFd) { // another connection: it has none
        has.clear();
        hasFd = spaceFd;
    }
    std::set<std::string> live;
    const int back = std::min(frameState.scrolledBack, term->historySize());
    const int64_t first = term->lineOfRow(0, back);
    for (const Placement &p : term->placements()) {
        const TermImage *image = term->image(p.image);
        if (!image || p.alt != term->altScreen()) continue;
        const std::string name = pictureName(*image, frameState.pictureKey);
        live.insert(name);
        const int row = int(p.line - first);
        if (row + p.rows <= 0 || row >= term->rows() || has.count(name)) continue;
        std::vector<uint8_t> b;
        putStr(b, name);
        b.insert(b.end(), image->shown().begin(), image->shown().end());
        spaceSend(S_IMAGE, b);
        has.insert(name);
    }
    for (const VirtualPlacement &v : term->virtualPlacements()) { // by placeholders: wherever they are written
        const TermImage *image = term->image(v.image);
        if (!image) continue;
        const std::string name = pictureName(*image, frameState.pictureKey);
        live.insert(name);
        if (has.count(name)) continue;
        std::vector<uint8_t> b;
        putStr(b, name);
        b.insert(b.end(), image->shown().begin(), image->shown().end());
        spaceSend(S_IMAGE, b);
        has.insert(name);
    }
    // Kept there while its picture shows (an animation's frames are sent once each, not at every turn).
    std::set<std::string> pictures;
    for (const std::string &name : live) pictures.insert(name.substr(0, name.rfind('-')));
    for (auto it = has.begin(); it != has.end();) {
        if (pictures.count(it->substr(0, it->rfind('-')))) { ++it; continue; }
        std::vector<uint8_t> b;
        putStr(b, *it);
        spaceSend(S_IMAGE, b);
        it = has.erase(it);
    }
}

void buildAndPlay() {
    int fw, fh;
    surfaceSize(fw, fh);
    updateHover(); // the text under the pointer may have changed
    const auto t0 = std::chrono::steady_clock::now();
    Overlay overlay;
    if (window) overlay = overlayNow(fw, fh);
    // By name for the window's own player (it has the terminal's pictures), unless frames are kept.
    frameState.namedPictures = window ? recordDir.empty() : spaceNamed.load();
    auto bytes = buildFrame(*term, look, frameState, fw, fh, window ? &overlay : nullptr);
    const auto t1 = std::chrono::steady_clock::now();
    frameBytes = bytes.size();
    if (!recordDir.empty()) {
        std::ostringstream name;
        name << recordDir << "/" << std::setw(6) << std::setfill('0') << recorded++ << ".rc";
        std::ofstream(name.str(), std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), long(bytes.size()));
    }
    if (!window) { // to the space, which plays it
        if (spaceNamed) sendPictures();
        std::vector<uint8_t> b;
        b.reserve(bytes.size() + 8);
        putI32(b, fw);
        putI32(b, fh);
        b.insert(b.end(), bytes.begin(), bytes.end());
        spaceSend(S_DOC, b);
    } else {
        if (spaceFd >= 0) { // and to the space that read our code: the screen alone
            FrameState forSpace = frameState;
            forSpace.namedPictures = spaceNamed;
            if (spaceNamed) sendPictures();
            const auto plain = buildFrame(*term, look, forSpace, fw, fh);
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
    pty->write(s);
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
    for (auto &t : tabs) t->scrolledBack = 0;
    eachTerminal([&](Terminal &t, Pty &p) {
        t.resize(cols, rows);
        p.resize(cols, rows, fw, fh);
    });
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

bool pasteThing();
void newTab();
void selectTab(int index);
void closeTab(int index);

void onKey(GLFWwindow *, int key, int, int action, int mods) {
    if (key == GLFW_KEY_LEFT_CONTROL || key == GLFW_KEY_RIGHT_CONTROL) ctrlHeld = action != GLFW_RELEASE;
    if (action == GLFW_RELEASE) return;
    if (codeShown && key == GLFW_KEY_ESCAPE) { hideCode(); return; } // the code put away
    if (mods & GLFW_MOD_SUPER) {
        switch (key) {
        case GLFW_KEY_Q: if (window) glfwSetWindowShouldClose(window, GLFW_TRUE); break;
        case GLFW_KEY_W: // the tab shown; the window with the last
            if (!tabs.empty()) closeTab(tabNow);
            else if (window) glfwSetWindowShouldClose(window, GLFW_TRUE);
            break;
        case GLFW_KEY_T: newTab(); break;
        case GLFW_KEY_LEFT_BRACKET: case GLFW_KEY_RIGHT_BRACKET: // (with Shift, as elsewhere: the tab before, the next)
            if ((mods & GLFW_MOD_SHIFT) && tabs.size() > 1) {
                selectTab((tabNow + (key == GLFW_KEY_RIGHT_BRACKET ? 1 : int(tabs.size()) - 1)) % int(tabs.size()));
            }
            break;
        case GLFW_KEY_1: case GLFW_KEY_2: case GLFW_KEY_3: case GLFW_KEY_4: case GLFW_KEY_5:
        case GLFW_KEY_6: case GLFW_KEY_7: case GLFW_KEY_8: case GLFW_KEY_9:
            if (key - GLFW_KEY_1 < int(tabs.size())) selectTab(key - GLFW_KEY_1);
            break;
        case GLFW_KEY_V: // the text; a picture or files when there is no text (with Shift: those first)
            if (window) {
                const char *text = (mods & GLFW_MOD_SHIFT) ? nullptr : glfwGetClipboardString(window);
                if (text && *text) paste(text);
                else if (!pasteThing()) {
                    if ((text = glfwGetClipboardString(window))) paste(text);
                }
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
    if (ctrl && key == GLFW_KEY_TAB && tabs.size() > 1) { // the next tab, or (Shift) the one before
        selectTab((tabNow + (shift ? int(tabs.size()) - 1 : 1)) % int(tabs.size()));
        return;
    }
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
    row = std::clamp(int((float(y) * sy - look.pad - look.top) / look.cellH), 0, term->rows() - 1) + 1;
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
    const int row = std::clamp(int(std::floor((float(y) * sy - look.pad - look.top) / look.cellH)), 0, term->rows() - 1);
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


// ── Files and pictures brought to the program ────────────────────────────────────────────

int runCommand(const std::vector<std::string> &argv, std::string *output);
void notice(const std::string &text, double seconds);
std::string sshHost;     // --ssh: the machine the session is on
std::string sshControl;  // its shared connection's socket: copies go through it, with no login of their own

std::mutex broughtLock;
std::vector<std::pair<int, std::string>> brought; // a tab's key, and the paths to paste into it

/**
 * Files of this machine (and a picture, kept as a file first) made the program's to read, and
 * their paths pasted where the program is: in an --ssh session they are copied to the other
 * machine (~/.cache/glasswork/pastes there, over the session's connection) and the paths are
 * those; else the paths are the files' own. Nothing is removed afterwards: what a program was
 * shown may be part of a conversation that is kept.
 */
void bringFiles(std::vector<std::string> files, std::vector<uint8_t> png) {
    if (tabs.empty() || !term) return;
    const int key = tabs[size_t(tabNow)]->key;
    const std::string host = sshHost, control = sshControl;
    std::thread([=]() mutable {
        auto fail = [](const std::string &why) {
            std::cerr << "glasswork: " << why << "\n";
            notice(why, 6);
        };
        char stamp[32];
        const time_t t = time(nullptr);
        strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&t));
        static std::atomic<int> count{0};
        std::vector<std::pair<std::string, std::string>> items; // the file here, and its name over there
        if (!png.empty()) { // the picture: a file here first, kept
            const char *home = getenv("HOME");
            std::string dir = std::string(home ? home : "/tmp");
            for (const char *part : {"/.cache", "/glasswork", "/pastes"}) {
                dir += part;
                mkdir(dir.c_str(), 0700);
            }
            const int n = ++count;
            const std::string name = std::string("paste-") + stamp + (n > 1 ? "-" + std::to_string(n) : "") + ".png";
            const std::string path = dir + "/" + name;
            std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(png.data()), long(png.size()));
            items.push_back({path, name});
        }
        for (const std::string &f : files) {
            std::string name = f.substr(f.rfind('/') == std::string::npos ? 0 : f.rfind('/') + 1);
            for (char &c : name) if (!isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') c = '_';
            items.push_back({f, std::string(stamp + 9) + "-" + name}); // (the time first: an earlier one of that name stays)
        }
        std::string text;
        if (!host.empty()) {
            notice("Uploading " + items[0].second + (items.size() > 1 ? " and " + std::to_string(items.size() - 1) + " more" : "") + " ...", 0);
            std::string dir;
            const int made = runCommand({"ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ControlPath=" + control, host,
                                         "mkdir -p ~/.cache/glasswork/pastes && cd ~/.cache/glasswork/pastes && pwd"}, &dir);
            while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r')) dir.pop_back();
            dir = dir.substr(dir.rfind('\n') == std::string::npos ? 0 : dir.rfind('\n') + 1);
            if (made != 0 || dir.empty() || dir[0] != '/') {
                fail("Not uploaded: no folder for it on " + host);
                return;
            }
            for (const auto &[local, name] : items) {
                std::string out;
                std::cerr << "glasswork: uploading " << local << " to " << host << ":" << dir << "/" << name << " (scp)\n";
                if (runCommand({"scp", "-q", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ControlPath=" + control,
                                local, host + ":" + dir + "/" + name}, &out) != 0) {
                    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
                    std::string why = out.substr(out.rfind('\n') == std::string::npos ? 0 : out.rfind('\n') + 1);
                    if (why.rfind("scp: ", 0) == 0) why = why.substr(5);
                    fail("Not uploaded: " + (why.empty() ? name : why));
                    return;
                }
                text += dir + "/" + name + " ";
            }
            notice("", 0);
        } else {
            for (const auto &[local, name] : items) {
                for (char c : local) { // as a shell reads it: what is no plain character, escaped
                    if (!isalnum(static_cast<unsigned char>(c)) && !strchr("/._-+,:@%=~", c) && !(static_cast<unsigned char>(c) & 0x80)) text += '\\';
                    text += c;
                }
                text += ' ';
            }
        }
        {
            std::lock_guard<std::mutex> lock(broughtLock);
            brought.push_back({key, text});
        }
        if (window) glfwPostEmptyEvent();
    }).detach();
}

/** The clipboard's picture or files, brought to the program; false if it holds neither. */
bool pasteThing() {
    ClipboardThing thing;
    if (!clipboardThing(thing)) return false;
    bringFiles(thing.files, thing.png);
    return true;
}

/** What was brought is pasted into its tab (by the window's loop: the copy was made elsewhere). */
void pasteBrought() {
    std::vector<std::pair<int, std::string>> ready;
    {
        std::lock_guard<std::mutex> lock(broughtLock);
        ready.swap(brought);
    }
    for (const auto &[key, text] : ready) {
        for (auto &t : tabs) {
            if (t->key != key) continue;
            t->pty.write(t->terminal->bracketedPaste() ? "\x1b[200~" + text + "\x1b[201~" : text);
        }
    }
}

void onDrop(GLFWwindow *, int count, const char **paths) {
    std::vector<std::string> files;
    for (int i = 0; i < count; i++) files.push_back(paths[i]);
    if (!files.empty()) bringFiles(files, {});
}

// ── Tabs made, shown, closed ─────────────────────────────────────────────────────────────

/** The bar's names and height brought up to date; the grid is cut again if the bar came or went. */
void syncTabs() {
    frameState.tabs.clear();
    for (auto &t : tabs) frameState.tabs.push_back(t->title);
    frameState.tabNow = tabNow;
    const float top = tabs.size() > 1 || (tabsAlways && !tabs.empty()) ? std::round(look.cellH * 1.5f) : 0;
    if (top != look.top) {
        look.top = top;
        int fw, fh, cols, rows;
        surfaceSize(fw, fh);
        gridFor(fw, fh, cols, rows);
        frameState.scrolledBack = 0;
        eachTerminal([&](Terminal &t, Pty &p) {
            t.resize(cols, rows);
            p.resize(cols, rows, fw, fh);
        });
    }
    dirty = true;
}

void selectTab(int index) {
    if (index < 0 || index >= int(tabs.size())) return;
    if (tabNow >= 0 && tabNow < int(tabs.size()) && tabs[size_t(tabNow)]->terminal.get() == term) tabs[size_t(tabNow)]->scrolledBack = frameState.scrolledBack;
    sel = Selection();
    frameState.selected = false;
    frameState.link = false;
    Tab &t = *tabs[size_t(index)];
    tabNow = index;
    term = t.terminal.get();
    pty = &t.pty;
    frameState.scrolledBack = std::min(t.scrolledBack, term->historySize());
    frameState.pictureKey = t.key;
    frameState.cursorOn = true;
    setTitle(t.title);
    syncTabs();
}

/** Another tab: the same program as the first (the shell, or the ssh session), shown at once. */
void newTab() {
    if (!window) return; // in a space as its own panel (--space): one terminal
    static int keys = 0;
    int fw, fh, cols, rows;
    surfaceSize(fw, fh);
    gridFor(fw, fh, cols, rows);
    auto tab = std::make_unique<Tab>();
    Tab *t = tab.get();
    t->key = ++keys;
    t->terminal = std::make_unique<Terminal>(cols, rows);
    t->terminal->setCellSize(look.cellW, look.cellH);
    t->terminal->colorOf = screenColor;
    t->terminal->clipboardSet = programCopied;
    t->terminal->reply = [t](const std::string &s) { t->pty.write(s); };
    t->terminal->titleChanged = [t](const std::string &title) {
        t->title = title.empty() ? "shell" : title;
        if (t->terminal.get() == term) setTitle(t->title);
        syncTabs();
    };
    if (!t->pty.start(tabProgram, cols, rows, fw, fh)) {
        std::cerr << "glasswork: could not start the program\n";
        return;
    }
    t->reader = std::thread([t] {
        char buffer[65536];
        while (!t->ended && !t->closing) {
            pollfd p{t->pty.fd(), POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            const long n = t->pty.read(buffer, sizeof buffer);
            if (n < 0) {
                t->ended = true;
            } else if (n > 0) {
                std::lock_guard<std::mutex> lock(t->lock);
                t->pending.append(buffer, size_t(n));
            }
            glfwPostEmptyEvent();
        }
    });
    tabs.push_back(std::move(tab));
    selectTab(int(tabs.size()) - 1);
}

/** A tab closed, its program hung up; the one beside it is shown. The last one: the window goes. */
void closeTab(int index) {
    if (index < 0 || index >= int(tabs.size())) return;
    Tab &t = *tabs[size_t(index)];
    const bool wasShown = t.terminal.get() == term;
    t.closing = true;
    if (t.reader.joinable()) t.reader.join();
    if (t.ended) lastStatus = t.pty.exitStatus();
    if (wasShown) {
        sel = Selection();
        frameState.selected = false;
        term = nullptr;
        pty = &soloPty;
    }
    tabs.erase(tabs.begin() + index);
    if (tabs.empty()) {
        if (window) glfwSetWindowShouldClose(window, GLFW_TRUE);
        return;
    }
    if (index < tabNow || (index == tabNow && tabNow >= int(tabs.size()))) tabNow--;
    selectTab(std::clamp(tabNow, 0, int(tabs.size()) - 1));
}

// ── Files shown beside the terminal ──────────────────────────────────────────────────────
//
// A path in the terminal's text that can be shown (a PDF, an image, a RemoteCompose document)
// is underlined under the pointer; a click on it (a tap, in a space) fetches the file (from
// the machine of an --ssh session, over its connection) and opens it in a viewer: another
// glasswork (--view), in a window of its own or, when the terminal shows in a space, as a
// panel beside it.

std::string spaceGiven;  // --space: where the space is, for the viewers too
std::mutex noticeLock;
std::string noticeText;
double noticeUntil = 0;
std::atomic<bool> noticeChanged{false};
bool pointerIn = false;  // the pointer has been over the screen

/** A word at the bottom right of the screen, for [seconds] (0: until the next). */
void notice(const std::string &text, double seconds) {
    {
        std::lock_guard<std::mutex> lock(noticeLock);
        noticeText = text;
        noticeUntil = seconds > 0 ? now() + seconds : 0;
    }
    noticeChanged = true;
    if (window) glfwPostEmptyEvent();
}

/** The notice as it is now, into the frame's state: called by the loops. */
void syncNotice() {
    std::lock_guard<std::mutex> lock(noticeLock);
    if (noticeUntil > 0 && now() > noticeUntil) {
        noticeText.clear();
        noticeUntil = 0;
        noticeChanged = true;
    }
    if (noticeChanged.exchange(false) && frameState.notice != noticeText) {
        frameState.notice = noticeText;
        dirty = true;
    }
}

/** Runs a command to its end; what it wrote (output and errors) in [output]. Its exit status, -1 if it could not run. */
int runCommand(const std::vector<std::string> &argv, std::string *output) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    std::vector<char *> args;
    for (const std::string &a : argv) args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        const int null = open("/dev/null", O_RDONLY);
        if (null >= 0) dup2(null, 0);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(fds[1]);
    char buffer[4096];
    for (;;) {
        const ssize_t n = ::read(fds[0], buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (output) output->append(buffer, size_t(n));
    }
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/** Starts a program of its own (not our child); [readFd], if asked for, reads what it writes. */
bool spawnDetached(const std::vector<std::string> &argv, int *readFd) {
    int fds[2] = {-1, -1};
    if (readFd && pipe(fds) != 0) return false;
    std::vector<char *> args;
    for (const std::string &a : argv) args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        if (readFd) dup2(fds[1], 1);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execvp(args[0], args.data()); // (found on the PATH: open, xdg-open)
        _exit(127);
    }
    if (readFd) {
        close(fds[1]);
        *readFd = fds[0];
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return true;
}

/** This program's own file. */
std::string selfPath() {
    char buffer[4096];
#ifdef __APPLE__
    uint32_t size = sizeof buffer;
    if (_NSGetExecutablePath(buffer, &size) == 0) {
        char real[PATH_MAX];
        return realpath(buffer, real) ? real : buffer;
    }
#else
    const ssize_t n = readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (n > 0) return std::string(buffer, size_t(n));
#endif
    return "glasswork";
}

/** A path written in a local session, as a file here: from the home, or from where the program in front is. */
std::string localPath(const std::string &written, int ptyFd) {
    if (written.rfind("~/", 0) == 0) {
        const char *home = getenv("HOME");
        return std::string(home ? home : "") + written.substr(1);
    }
    if (!written.empty() && written[0] == '/') return written;
#ifdef __APPLE__
    const pid_t front = tcgetpgrp(ptyFd);
    proc_vnodepathinfo info;
    if (front > 0 && proc_pidinfo(front, PROC_PIDVNODEPATHINFO, 0, &info, sizeof info) > 0) {
        return std::string(info.pvi_cdir.vip_path) + "/" + written;
    }
#else
    char link[64], dir[4096];
    snprintf(link, sizeof link, "/proc/%d/cwd", int(tcgetpgrp(ptyFd)));
    const ssize_t n = readlink(link, dir, sizeof dir - 1);
    if (n > 0) return std::string(dir, size_t(n)) + "/" + written;
#endif
    return written;
}

/** Fetches the file a path names and opens it in a viewer; says how it goes in the notice. */
void openLink(const std::string &written) {
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) return;
    const std::string host = sshHost, control = sshControl;
    const int ptyFd = pty->fd();
    // Where the viewer shows: in the space we were started for, in the one that read our
    // code (asked to connect to the viewer too), or in a window.
    const std::string space = window ? "" : spaceGiven;
    const bool inSpace = window && spaceFd >= 0;
    std::thread([=] {
        const size_t slash = written.rfind('/');
        const std::string name = slash == std::string::npos ? written : written.substr(slash + 1);
        std::string local;
        if (!host.empty()) {
            std::cerr << "glasswork: fetching " << written << " from " << host << " (scp)\n";
            notice("Fetching " + name + " ...", 0);
            const char *tmp = getenv("TMPDIR");
            std::string dir = tmp && *tmp ? tmp : "/tmp";
            while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
            dir += "/glasswork-view";
            mkdir(dir.c_str(), 0700);
            static std::atomic<int> count{0};
            local = dir + "/" + std::to_string(getpid()) + "-" + std::to_string(++count) + "-" + name;
            std::string out;
            const int rc = runCommand({"scp", "-q", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ControlPath=" + control,
                                       host + ":" + written, local}, &out);
            if (rc != 0) {
                // The last line of what scp said, without its own name.
                while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
                std::string why = out.substr(out.rfind('\n') == std::string::npos ? 0 : out.rfind('\n') + 1);
                if (why.rfind("scp: ", 0) == 0) why = why.substr(5);
                if (why.empty()) why = "could not be fetched";
                if (why.size() > 70) why = why.substr(0, 70);
                notice(name + ": " + why, 6);
                std::cerr << "glasswork: " << written << " from " << host << ": " << out << "\n";
                busy = false;
                return;
            }
        } else {
            local = localPath(written, ptyFd);
            std::cerr << "glasswork: no --ssh session, so a file of this machine: " << local << "\n";
            if (access(local.c_str(), R_OK) != 0) {
                std::cerr << "glasswork: " << local << " not found here\n";
                notice("Not found: " + written, 5);
                busy = false;
                return;
            }
        }
        if (!(local.size() > 3 && local.compare(local.size() - 3, 3, ".rc") == 0)) {
            Pages check;
            if (!check.open(local)) {
                notice(name + " " + check.error(), 8);
                std::cerr << "glasswork: " << local << " " << check.error() << "\n";
                busy = false;
                return;
            }
        }
        std::vector<std::string> argv = {selfPath(), "--view", local, "--title", name};
        if (!host.empty()) { // where it came from: the viewer's refresh button fetches it again
            argv.insert(argv.end(), {"--from", host + ":" + written, "--control", control});
        }
        bool ok = false;
        if (inSpace) {
            // The viewer waits on a port of its own, and says which: the space is asked to connect there.
            argv.push_back("--listen");
            int fd = -1;
            if (spawnDetached(argv, &fd)) {
                std::string line;
                pollfd p{fd, POLLIN, 0};
                char c;
                while (line.size() < 64 && poll(&p, 1, 5000) > 0 && ::read(fd, &c, 1) == 1 && c != '\n') line += c;
                close(fd);
                int port = 0;
                if (sscanf(line.c_str(), "port %d", &port) == 1 && port > 0) {
                    std::vector<uint8_t> b;
                    putI32(b, port);
                    spaceSend(S_OPEN, b);
                    ok = true;
                }
            }
        } else {
            if (!space.empty()) { argv.push_back("--space"); argv.push_back(space); }
            ok = spawnDetached(argv, nullptr);
        }
        std::cerr << "glasswork: viewer for " << local << (inSpace ? " (a panel in the space)" : !space.empty() ? " (a panel in the space)" : " (a window)")
                  << (ok ? " started\n" : " did not start\n");
        notice(ok ? "" : name + ": the viewer did not start", ok ? 0 : 5);
        busy = false;
    }).detach();
}

/** The path under the pointer, underlined (none while the program has the mouse, or a selection is dragged). */
void updateHover() {
    Link link;
    if (term && pointerIn && !sel.dragging && !term->mouseMode()) link = pathAt(*term, posAt(mouseX, mouseY));
    const bool same = link.found == frameState.link && (!link.found || (link.from == frameState.linkFrom && link.to == frameState.linkTo));
    if (same) return;
    frameState.link = link.found;
    frameState.linkFrom = link.from;
    frameState.linkTo = link.to;
    dirty = true;
}

void reportMouse(int button, bool press, int mods, bool motion) {
    int col, row;
    cellAt(mouseX, mouseY, col, row);
    // (Written as it is, not as typing is: a selection made here with Shift stays while the
    // pointer goes on moving over a program that follows it.)
    int b = button + (motion ? 32 : 0);
    if (mods & GLFW_MOD_SHIFT) b += 4;
    if (mods & GLFW_MOD_ALT) b += 8;
    if (mods & GLFW_MOD_CONTROL) b += 16;
    if (term->mouseSgr()) {
        pty->write("\x1b[<" + std::to_string(b) + ";" + std::to_string(col) + ";" + std::to_string(row) + (press ? "M" : "m"));
    } else {
        if (!press) b = 3 + (b & ~3);
        if (col > 222 || row > 222) return;
        pty->write(std::string("\x1b[M") + char(32 + b) + char(32 + col) + char(32 + row));
    }
}

/** An address opened in the browser of this machine (the one glasswork runs on). */
void openAddress(const std::string &url) {
    if (!openWith.empty()) { // for testing: said, not opened
        spawnDetached({openWith, url}, nullptr);
        return;
    }
#ifdef __APPLE__
    const bool ok = spawnDetached({"open", url}, nullptr);
#else
    const bool ok = spawnDetached({"xdg-open", url}, nullptr);
#endif
    if (!ok) notice("Could not open " + url, 6);
}

void onMouseButton(GLFWwindow *, int button, int action, int mods) {
    if (button > 2) return;
    // In the tab bar: a tab shown, the one shown closed (its ×), or another made (+).
    static bool inBar = false;
    if (button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS && look.top > 0 && !sel.dragging && mouseY * pixelScale < look.top) {
        inBar = true;
        int fw, fh;
        surfaceSize(fw, fh);
        const float x = float(mouseX) * pixelScale;
        const TabBar bar = tabBar(look, fw, int(tabs.size()), tabNow);
        if (x >= bar.plusL && x < bar.plusR) newTab();
        else if (tabs.size() > 1 && x >= bar.closeL && x < bar.closeR) closeTab(tabNow);
        else {
            for (size_t i = 0; i < bar.tabs.size(); i++) {
                if (x >= bar.tabs[i].first && x < bar.tabs[i].second) { selectTab(int(i)); break; }
            }
        }
        return;
    }
    if (inBar && button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_RELEASE) {
        inBar = false;
        return;
    }
    const int xb = button == GLFW_MOUSE_BUTTON_LEFT ? 0 : button == GLFW_MOUSE_BUTTON_MIDDLE ? 1 : 2;
    mouseHeld[xb] = action == GLFW_PRESS;
    // The program has the mouse when it asks for it, unless Shift is held: then it selects.
    // (Or Cmd: to open a path the program's own mouse handling would take the click from.)
    const bool selecting = sel.dragging || !term->mouseMode() || (mods & (GLFW_MOD_SHIFT | GLFW_MOD_SUPER));
    if (xb == 0 && selecting) {
        static TextPos pressed;
        static double pressedAt = 0;
        if (action == GLFW_PRESS) {
            pressed = posAt(mouseX, mouseY);
            pressedAt = now();
            startSelection(pressed);
        } else {
            sel.dragging = false;
            // A short click on a path, let go on the same path (a hand's tap in a space wavers
            // over a few cells: that is no selection): the file is opened.
            const TextPos let = posAt(mouseX, mouseY);
            const double held = now() - pressedAt;
            const Link link = pathAt(*term, pressed);
            const Link end = pathAt(*term, let);
            // What the click was read as, said on the error output.
            std::ostringstream say;
            say << "glasswork: click at row " << pressed.line - term->lineOfRow(0, frameState.scrolledBack) + 1 << ", column " << pressed.col + 1;
            if (!(let == pressed)) say << " (let go at row " << let.line - term->lineOfRow(0, frameState.scrolledBack) + 1 << ", column " << let.col + 1 << ")";
            say << ", held " << std::fixed << std::setprecision(2) << held << " s: ";
            if (!link.seen.empty()) say << "read \"" << link.seen << "\"";
            else say << "nothing read";
            bool open = false;
            if (!link.found) say << ": " << link.why;
            else if (sel.clicks != 1) say << ": a path, but a double or triple click (selects)";
            else if (held >= 0.8) say << ": a path, but held too long (0.8 s at most)";
            else if (!(end.found && link.from == end.from && link.to == end.to)) say << ": a path, but let go off it (a drag: selects)";
            else {
                if (link.url.empty()) say << ": the path " << link.path << ", opened";
                else say << ": the address " << link.url << ", opened in the browser";
                open = true;
            }
            std::cerr << say.str() << "\n";
            if (open) {
                if (frameState.selected) clearSelection();
                if (link.url.empty()) openLink(link.path);
                else openAddress(link.url);
            }
        }
        return;
    }
    if (term->mouseMode()) {
        if (xb == 0 && action == GLFW_PRESS) {
            std::cerr << "glasswork: click sent to the program, which has the mouse (Cmd-click opens a path)\n";
        }
        reportMouse(xb, action == GLFW_PRESS, mods, false);
    }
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
    pointerIn = true;
    cellAt(x, y, c1, r1);
    if (c0 != c1 || r0 != r1) updateHover();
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
    if (term->focusEvents()) pty->write(focused ? "\x1b[I" : "\x1b[O");
    dirty = true;
}

void onFramebufferSize(GLFWwindow *, int w, int h) {
    if (w <= 0 || h <= 0) return;
    int cols, rows;
    gridFor(w, h, cols, rows);
    if (cols != term->cols() || rows != term->rows()) {
        clearSelection(); // the text moves when it rewraps
        frameState.scrolledBack = 0;
        for (auto &t : tabs) t->scrolledBack = 0;
    }
    eachTerminal([&](Terminal &t, Pty &p) {
        t.resize(cols, rows);
        p.resize(cols, rows, w, h);
    });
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

// ── Text given at the start (--send): typed to the first program once it is there to take it ──
// A shell: once it has written (its prompt) and gone quiet. An --ssh session: once the
// connection is made (the login done: never typed into a question for a password), and the
// other machine's shell has written and gone quiet.

std::string startText;
int startKey = 1;                     // the tab it is for: the first
double startOutputAt = 0;             // when its program last wrote
std::atomic<bool> startConnected{false};
double startConnectedAt = 0;
bool startChecking = false;

void startTick(Pty &to, double t, double began) {
    if (startText.empty()) return;
    double since = startOutputAt;
    if (!sshHost.empty()) {
        if (!startChecking) {
            startChecking = true;
            // Whether the shared connection is up, asked of ssh itself, until it is.
            std::thread([host = sshHost, control = sshControl] {
                for (int n = 0; n < 4000 && !startConnected; n++) {
                    if (runCommand({"ssh", "-O", "check", "-o", "ControlPath=" + control, host}, nullptr) == 0) startConnected = true;
                    else usleep(250000);
                }
            }).detach();
        }
        if (!startConnected) return;
        if (startConnectedAt == 0) startConnectedAt = t;
        since = std::max(since, startConnectedAt);
        if (startOutputAt == 0 || t - since < 0.5) return;
    } else if (startOutputAt == 0 ? t - began < 3 : t - since < 0.3) {
        return; // (a program that writes nothing gets it after 3 s)
    }
    std::string text;
    text.swap(startText);
    for (char &c : text) if (c == '\n') c = '\r'; // a new line is the Enter key
    to.write(text);
    std::cerr << "glasswork: sent the text given at the start (" << text.size() << " bytes)\n";
}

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
    case S_CAN:
        spaceNamed = (getI32(p, end) & 1) != 0;
        dirty = true; // the frame again, its pictures by name
        break;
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
    terminal.setCellSize(look.cellW, look.cellH);
    terminal.colorOf = screenColor;
    terminal.clipboardSet = programCopied;
    terminal.reply = [](const std::string &s) { pty->write(s); };
    terminal.titleChanged = [](const std::string &t) { setTitle(t); };
    terminal.bell = [] { spaceSend(S_BELL, {}); };
    if (!pty->start(program, cols, rows, spaceW, spaceH)) {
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
        syncNotice();
        int wait = int(std::max(0.0, std::min(blinkAt, t0 + 0.25) - t0) * 1000) + 1;
        if (const double frameDue = terminal.animate(t0)) wait = std::clamp(int((frameDue - t0) * 1000) + 1, 1, wait);
        startTick(*pty, t0, start);
        pollfd fds[2] = {{pty->fd(), POLLIN, 0}, {spaceFd, POLLIN, 0}};
        poll(fds, 2, wait);
        if (fds[0].revents) {
            // All there is now, then one frame for it.
            for (;;) {
                const long n = pty->read(buffer, sizeof buffer);
                if (n < 0) { ended = true; break; }
                if (n == 0) break;
                terminal.feed(buffer, size_t(n));
                startOutputAt = now();
                frameState.cursorOn = true;
                blinkAt = now() + 0.6;
                pollfd again{pty->fd(), POLLIN, 0};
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
    const int status = programEnded ? pty->exitStatus() : 0;
    ::close(spaceFd);
    return status > 0 ? status : 0;
}

} // namespace


// ── The viewer: a file's pages, in a window or as a panel in a space ─────────────────────

struct Viewer {
    std::unique_ptr<Pages> pages = std::make_unique<Pages>();
    std::string file;              // the file shown (a copy, when it was fetched)
    std::string from, control;     // where it was fetched from (host:path), over which ssh connection
    int refresh = 0;               // taking the file again: 1 asked (said on the page first), 2 now
    std::string note;              // a word at the bottom in place of the page's number (what went wrong)
    std::vector<uint8_t> document; // a RemoteCompose file, shown as it is
    int page = 0;
    int w = 0, h = 0;              // the document's size, pixels
    std::string title;
    bool dirty = true;
    double wheel = 0;
    PageImage shown;               // the page drawn last, and for what
    int shownPage = -1, shownSide = 0;
} viewer;

constexpr int VIEW_SIDE = 1556; // a page's longer side in a space, pixels (A4: 1100 × 1556)

void viewerTurn(int by) {
    if (!viewer.note.empty()) { viewer.note.clear(); viewer.dirty = true; }
    const int to = std::clamp(viewer.page + by, 0, std::max(0, viewer.pages->count() - 1));
    if (to == viewer.page) return;
    viewer.page = to;
    viewer.dirty = true;
}

void viewerKey(int key, int action) {
    if (action == GLFW_RELEASE) return;
    switch (key) {
    case GLFW_KEY_RIGHT: case GLFW_KEY_DOWN: case GLFW_KEY_PAGE_DOWN: case GLFW_KEY_SPACE: case GLFW_KEY_ENTER: viewerTurn(1); break;
    case GLFW_KEY_LEFT: case GLFW_KEY_UP: case GLFW_KEY_PAGE_UP: case GLFW_KEY_BACKSPACE: viewerTurn(-1); break;
    case GLFW_KEY_HOME: viewerTurn(-viewer.page); break;
    case GLFW_KEY_END: viewerTurn(viewer.pages->count()); break;
    case GLFW_KEY_R: case GLFW_KEY_F5:
        if (action == GLFW_PRESS && !viewer.refresh) { viewer.refresh = 1; viewer.dirty = true; }
        break;
    case GLFW_KEY_ESCAPE: case GLFW_KEY_Q:
        if (window) glfwSetWindowShouldClose(window, GLFW_TRUE);
        else ended = true;
        break;
    default: break;
    }
}

/** The file read again into the viewer (its pages, or the document); false, with why, if it cannot be. */
bool viewerLoad(std::string &why) {
    const std::string &file = viewer.file;
    if (file.size() > 3 && file.compare(file.size() - 3, 3, ".rc") == 0) {
        std::ifstream in(file, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        rccore::CoreDocument doc;
        rccore::WireBuffer buffer(bytes.data(), bytes.size());
        bool ok = false;
        try { ok = !bytes.empty() && doc.initFromBuffer(buffer); } catch (const std::exception &) {}
        if (!ok || doc.getWidth() <= 0 || doc.getHeight() <= 0) { why = "is not a RemoteCompose document that can be read"; return false; }
        viewer.document.swap(bytes);
        viewer.w = doc.getWidth();
        viewer.h = doc.getHeight();
        return true;
    }
    auto pages = std::make_unique<Pages>();
    if (!pages->open(file)) { why = pages->error(); return false; }
    viewer.pages = std::move(pages);
    viewer.page = std::clamp(viewer.page, 0, std::max(0, viewer.pages->count() - 1));
    viewer.shownPage = -1;
    if (!window) { // in a space the panel is the page's size: the new first page's
        const double aspect = viewer.pages->aspect(0);
        viewer.w = aspect >= 1 ? VIEW_SIDE : int(std::lround(VIEW_SIDE * aspect));
        viewer.h = aspect >= 1 ? int(std::lround(VIEW_SIDE / aspect)) : VIEW_SIDE;
    }
    return true;
}

/** The file taken again: fetched from where it came (scp, over the session's connection), then read anew. */
void viewerRefresh() {
    viewer.note.clear();
    if (!viewer.from.empty()) {
        const std::string fresh = viewer.file + ".new"; // the copy shown stays if this fails
        std::vector<std::string> argv = {"scp", "-q", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"};
        if (!viewer.control.empty()) { argv.push_back("-o"); argv.push_back("ControlPath=" + viewer.control); }
        argv.push_back(viewer.from);
        argv.push_back(fresh);
        std::string out;
        std::cerr << "glasswork: fetching " << viewer.from << " again (scp)\n";
        if (runCommand(argv, &out) != 0 || rename(fresh.c_str(), viewer.file.c_str()) != 0) {
            unlink(fresh.c_str());
            while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
            std::string why = out.substr(out.rfind('\n') == std::string::npos ? 0 : out.rfind('\n') + 1);
            if (why.rfind("scp: ", 0) == 0) why = why.substr(5);
            viewer.note = "Not refreshed: " + (why.empty() ? std::string("the file could not be fetched") : why);
            std::cerr << "glasswork: " << viewer.note << "\n";
            return;
        }
    }
    std::string why;
    if (!viewerLoad(why)) {
        viewer.note = "Not refreshed: the file " + why;
        std::cerr << "glasswork: " << viewer.file << " " << why << "\n";
    } else {
        std::cerr << "glasswork: " << viewer.file << " read again\n";
    }
}

/** After a frame is out: a refresh asked for is done now (the page said so first), and shown. */
void viewerAfterFrame() {
    if (viewer.refresh == 1) {
        viewer.refresh = 2;
        viewerRefresh();
        viewer.refresh = 0;
        viewer.dirty = true;
    }
}

void viewerScroll(double dy) {
    viewer.wheel += dy;
    if (viewer.wheel <= -1) { viewerTurn(1); viewer.wheel = 0; }
    else if (viewer.wheel >= 1) { viewerTurn(-1); viewer.wheel = 0; }
}

/** A click at (x, y), pixels of the document: on the refresh button, else the page before in the left third, else the next. */
void viewerClick(double x, double y) {
    if (viewer.document.empty()) {
        float l, t, r, b;
        refreshButton(look, viewer.w, l, t, r, b);
        if (x >= l && x <= r && y >= t && y <= b) {
            if (!viewer.refresh) { viewer.refresh = 1; viewer.dirty = true; }
            return;
        }
    }
    viewerTurn(x < viewer.w / 3.0 ? -1 : 1);
}

std::string viewerTitle() {
    return viewer.pages->count() > 1 ? viewer.title + " · " + std::to_string(viewer.page + 1) + " / " + std::to_string(viewer.pages->count()) : viewer.title;
}

/** The document for the page shown, in the viewer's size. */
std::vector<uint8_t> viewerDoc() {
    if (!viewer.document.empty()) return viewer.document;
    const double a = viewer.pages->aspect(viewer.page);
    // The page's longer side once it fits.
    const double fitW = std::min(double(viewer.w), double(viewer.h) * a), fitH = fitW / a;
    const int side = std::clamp(int(std::lround(std::max(fitW, fitH))), 64, 4096);
    if (viewer.shownPage != viewer.page || viewer.shownSide != side) {
        viewer.shown = viewer.pages->render(viewer.page, side);
        viewer.shownPage = viewer.page;
        viewer.shownSide = side;
    }
    std::string label = viewer.pages->count() > 1 ? std::to_string(viewer.page + 1) + " / " + std::to_string(viewer.pages->count()) : "";
    if (viewer.refresh) label = "Refreshing ...";
    else if (!viewer.note.empty()) label = viewer.note;
    return buildPage(look, viewer.shown.bytes, viewer.shown.width, viewer.shown.height, viewer.w, viewer.h, label, viewer.refresh ? 2 : 1);
}

/** Shows [file]: in the space at [spaceAddress], in one that connects to us ([listen]), or in a window. */
int runViewer(const std::string &file, const std::string &title, const std::string &spaceAddress, bool listen, bool cpu,
              const std::string &snapshot, const std::string &from, const std::string &control) {
    viewer.file = file;
    viewer.from = from;
    viewer.control = control;
    viewer.title = title.empty() ? file.substr(file.rfind('/') == std::string::npos ? 0 : file.rfind('/') + 1) : title;
    const bool rc = file.size() > 3 && file.compare(file.size() - 3, 3, ".rc") == 0;
    double aspect = 1;
    if (rc) {
        std::ifstream in(file, std::ios::binary);
        viewer.document.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        rccore::CoreDocument doc;
        rccore::WireBuffer buffer(viewer.document.data(), viewer.document.size());
        bool ok = false;
        try { ok = !viewer.document.empty() && doc.initFromBuffer(buffer); } catch (const std::exception &) {}
        if (!ok || doc.getWidth() <= 0 || doc.getHeight() <= 0) {
            std::cerr << "glasswork: " << file << " is not a RemoteCompose document that can be read\n";
            return 1;
        }
        viewer.w = doc.getWidth();
        viewer.h = doc.getHeight();
    } else {
        if (!viewer.pages->open(file)) {
            std::cerr << "glasswork: " << file << " " << viewer.pages->error() << "\n";
            return 1;
        }
        aspect = viewer.pages->aspect(0);
        viewer.w = aspect >= 1 ? VIEW_SIDE : int(std::lround(VIEW_SIDE * aspect));
        viewer.h = aspect >= 1 ? int(std::lround(VIEW_SIDE / aspect)) : VIEW_SIDE;
    }

    if (listen || !spaceAddress.empty()) {
        signal(SIGPIPE, SIG_IGN);
        uint8_t type = 0;
        std::vector<uint8_t> payload;
        std::vector<uint8_t> hello;
        putStr(hello, "glasswork");
        putI32(hello, 1);
        if (listen) {
            // A port of our own, said on the output; the space connects, and greets first.
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_ANY);
            socklen_t len = sizeof a;
            if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0 || ::listen(fd, 1) != 0
                || getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len) != 0) return 1;
            printf("port %d\n", int(ntohs(a.sin_port)));
            fflush(stdout);
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, 20000) <= 0) return 1;
            const int c = ::accept(fd, nullptr, nullptr);
            ::close(fd);
            if (c < 0) return 1;
            int one = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
            setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            spaceFd = c;
            if (!spaceRead(type, payload) || type != S_WELCOME) return 1;
            spaceSend(S_HELLO, hello);
        } else {
            if (!spaceConnect(spaceAddress)) {
                std::cerr << "glasswork: no rcspace at " << spaceAddress << "\n";
                return 1;
            }
            spaceSend(S_HELLO, hello);
            if (!spaceRead(type, payload) || type != S_WELCOME) return 1;
        }
        double mx = 0, my = 0;
        std::string titled;
        while (!ended) {
            if (viewer.dirty) {
                viewer.dirty = false;
                const auto doc = viewerDoc();
                std::vector<uint8_t> b;
                b.reserve(doc.size() + 8);
                putI32(b, viewer.w);
                putI32(b, viewer.h);
                b.insert(b.end(), doc.begin(), doc.end());
                spaceSend(S_DOC, b);
                if (titled != viewerTitle()) {
                    titled = viewerTitle();
                    std::vector<uint8_t> t;
                    putStr(t, titled);
                    spaceSend(S_TITLE, t);
                }
                if (viewer.refresh == 1) { viewerAfterFrame(); continue; }
            }
            if (ended || !spaceRead(type, payload)) break;
            const uint8_t *p = payload.data(), *end = p + payload.size();
            switch (type) {
            case S_KEY: {
                const int key = getI32(p, end);
                getI32(p, end);
                viewerKey(key, getI32(p, end));
                break;
            }
            case S_MOVE: mx = getF32(p, end); my = getF32(p, end); break;
            case S_BUTTON: {
                const int button = getI32(p, end), action = getI32(p, end);
                if (button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS) viewerClick(mx, my);
                break;
            }
            case S_SCROLL: {
                getF32(p, end);
                viewerScroll(getF32(p, end));
                break;
            }
            default: break; // its size is the page's, not the space's to ask
            }
        }
        return 0;
    }

    if (!glfwInit()) return 1;
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
    window = glfwCreateWindow(600, 800, viewerTitle().c_str(), nullptr, nullptr);
    if (!window) return 1;
    float sx = 1, sy = 1;
    glfwGetWindowContentScale(window, &sx, &sy);
    pixelScale = sx;
    measure();
    // The page's size in points, within the screen.
    double ww = viewer.w / sx, wh = viewer.h / sx;
    if (const GLFWvidmode *mode = glfwGetVideoMode(glfwGetPrimaryMonitor())) {
        const double fit = std::min({1.0, mode->height * 0.85 / wh, mode->width * 0.85 / ww});
        ww *= fit;
        wh *= fit;
    }
    glfwSetWindowSize(window, int(std::lround(ww)), int(std::lround(wh)));
    if (!rc) glfwSetWindowAspectRatio(window, int(std::lround(ww)), int(std::lround(wh)));
    glfwShowWindow(window);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
#ifdef __APPLE__
    if (!cpu) g.backend = MetalRenderBackend::Create(window);
#endif
    if (!g.backend) g.backend = std::make_unique<CpuRenderBackend>();
    glfwSetKeyCallback(window, [](GLFWwindow *, int key, int, int action, int) { viewerKey(key, action); });
    glfwSetScrollCallback(window, [](GLFWwindow *, double, double dy) { viewerScroll(dy); });
    glfwSetMouseButtonCallback(window, [](GLFWwindow *w, int button, int action, int) {
        if (button != GLFW_MOUSE_BUTTON_LEFT || action != GLFW_PRESS) return;
        double x, y;
        int ww, wh;
        glfwGetCursorPos(w, &x, &y);
        glfwGetWindowSize(w, &ww, &wh);
        viewerClick(x / std::max(1, ww) * viewer.w, y / std::max(1, wh) * viewer.h);
    });
    glfwSetFramebufferSizeCallback(window, [](GLFWwindow *, int, int) { viewer.dirty = true; });
    std::string titled = viewerTitle();
    while (!glfwWindowShouldClose(window)) {
        if (viewer.dirty) {
            viewer.dirty = false;
            int fw, fh;
            glfwGetFramebufferSize(window, &fw, &fh);
            if (fw > 0 && fh > 0) {
                if (viewer.document.empty()) viewer.w = fw, viewer.h = fh;
                g.backend->onFramebufferResize(fw, fh);
                play(viewerDoc());
                ensureSurface(fw, fh);
                renderFrame(0);
                if (!snapshot.empty()) { // for testing: the first page drawn, kept, and no more
                    std::cerr << (saveSnapshot(snapshot) ? "snapshot: " : "snapshot failed: ") << snapshot << "\n";
                    break;
                }
                g.backend->present();
                glfwSwapBuffers(window);
            }
            if (titled != viewerTitle()) {
                titled = viewerTitle();
                glfwSetWindowTitle(window, titled.c_str());
            }
            if (viewer.refresh == 1) { viewerAfterFrame(); continue; }
        }
        glfwWaitEventsTimeout(0.5);
    }
    g.paintCtx.reset();
    g.context.reset();
    g.doc.reset();
    g.backend.reset();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}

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
    std::vector<std::string> actionFiles;
    std::vector<std::string> program;
    std::string spaceAddress;
    bool share = false;
    std::string viewFile, viewTitle, viewFrom, viewControl;
    bool viewListen = false;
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
        else if (a == "--ssh") sshHost = next();
        else if (a == "--view") viewFile = next();
        else if (a == "--title") viewTitle = next();
        else if (a == "--listen") viewListen = true;
        else if (a == "--from") viewFrom = next();
        else if (a == "--control") viewControl = next();
        else if (a == "--in-use") screenHidden = true;
        else if (a == "--send") startText += unescape(next());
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
        } else if (a == "--drop" || a == "--paste-png") { // for testing: FILE@S, as if dropped, or as the clipboard's picture
            const std::string v = next();
            const size_t at = v.rfind('@');
            if (at != std::string::npos) {
                Action x{a == "--drop" ? 'D' : 'P'};
                x.at = std::stod(v.substr(at + 1));
                x.a = float(actionFiles.size());
                actionFiles.push_back(v.substr(0, at));
                actions.push_back(x);
            }
        } else if (a == "--short-links") {
            setShortLinks(next());
        } else if (a == "--open-with") { // for testing: this program in place of the browser
            openWith = next();
        } else if (a == "--tabs") {
            tabsAlways = true;
        } else if (a.rfind("--tab-new@", 0) == 0 || a.rfind("--tab-next@", 0) == 0 || a.rfind("--tab-close@", 0) == 0) {
            Action x{a.rfind("--tab-new@", 0) == 0 ? 'T' : a.rfind("--tab-next@", 0) == 0 ? 'N' : 'W'};
            x.at = std::stod(a.substr(a.find('@') + 1));
            actions.push_back(x);
        } else if (a.rfind("--print-selection@", 0) == 0) {
            Action x{'p'};
            x.at = std::stod(a.substr(18));
            actions.push_back(x);
        } else {
            const bool help = a == "--help" || a == "-h";
            (help ? std::cout : std::cerr)
                << "usage: glasswork [options] [-- program args…]\n"
                   "  --title NAME        the terminal's name (the window's, the panel's in a space), kept\n"
                   "                      whatever its programs ask for\n"
                   "  --send TEXT         typed to the program once it is ready (a shell's prompt; with --ssh,\n"
                   "                      once connected and logged in); \\n is the Enter key\n"
                   "  --short-links LIST  what reads as a short link, opened in the browser as http://…:\n"
                   "                      first parts, a # after those only a number follows\n"
                   "                      (go,g,who,b#,cl#,aosp#,ag#,crbug#,crrev#)\n"
                   "  --tabs              the tab bar from the start (else from the second tab: Cmd-T)\n"
                   "  --ssh HOST          a session on another machine (ssh HOST); a path clicked in its\n"
                   "                      text is fetched from there and shown\n"
                   "  --share             show the connection code at once, for glasses running rcspace\n"
                   "  --in-use            shown on glasses, the window says \"In use\" and keeps the screen to them\n"
                   "  --space HOST:PORT   no window: show the terminal in an rcspace\n"
                   "  --view FILE         no terminal: show a file (PDF, image, .rc); --title NAME;\n"
                   "                      --from HOST:PATH: what its refresh button (or R) fetches again\n"
                   "  --font-size PT      the text's size (13)\n"
                   "  --size COLSxROWS    the terminal's size (100x30)\n"
                   "  --cpu               draw without the GPU\n"
                   "  --record DIR        keep every frame as DIR/NNNNNN.rc\n"
                   "  --snapshot FILE [--after S], --type TEXT@S, --click X,Y,N@S, --bench N: for testing\n";
            if (!help) std::cerr << "glasswork: unknown option " << a << "\n";
            return help ? 0 : 2;
        }
    }
    if (!recordDir.empty()) std::system(("mkdir -p '" + recordDir + "'").c_str());
    givenTitle = viewTitle;
    if (!viewFile.empty()) return runViewer(viewFile, viewTitle, spaceAddress, viewListen, cpu, snapshot, viewFrom, viewControl);
    if (!sshHost.empty()) {
        // The session, on a connection others can share: the files it names are copied over it.
        const char *home = getenv("HOME");
        const std::string dir = std::string(home ? home : "") + "/.ssh";
        mkdir(dir.c_str(), 0700);
        sshControl = dir + "/glasswork-%C";
        std::vector<std::string> ssh = {"ssh", "-o", "ControlMaster=auto", "-o", "ControlPath=" + sshControl, "-o", "ControlPersist=60"};
        if (!program.empty()) ssh.push_back("-t");
        ssh.push_back(sshHost);
        ssh.insert(ssh.end(), program.begin(), program.end());
        program = ssh;
    }
    spaceGiven = spaceAddress;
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

    tabProgram = program;
    newTab();
    if (tabs.empty()) return 1;

    glfwSetKeyCallback(window, onKey);
    glfwSetCharCallback(window, onChar);
    glfwSetMouseButtonCallback(window, onWindowButton);
    if (share) showCode();
    glfwSetCursorPosCallback(window, onCursor);
    glfwSetScrollCallback(window, onScroll);
    glfwSetWindowFocusCallback(window, onFocus);
    glfwSetFramebufferSizeCallback(window, onFramebufferSize);
    glfwSetWindowContentScaleCallback(window, onContentScale);
    glfwSetDropCallback(window, onDrop);

    static const bool debug = getenv("GLASSWORK_DEBUG") != nullptr;
    const double start = now();
    uint64_t shownGeneration = ~0ull;
    blinkAt = start + 0.6;
    while (!glfwWindowShouldClose(window)) {
        const double t0 = now();
        double wait = std::max(0.0, std::min(blinkAt, t0 + 0.25) - t0);
        if (const double frameDue = term->animate(t0)) wait = std::clamp(frameDue - t0, 0.0, wait); // an animated picture's next frame
        glfwWaitEventsTimeout(std::max(wait, 0.001));
        syncNotice();

        // What each tab's program wrote, to its terminal (shown or not); a tab whose program
        // ended closes, and with the last one the window.
        for (size_t i = 0; i < tabs.size();) {
            Tab &tab = *tabs[i];
            std::string input;
            {
                std::lock_guard<std::mutex> lock(tab.lock);
                input.swap(tab.pending);
            }
            if (!input.empty()) {
                if (tab.key == startKey) startOutputAt = now();
                tab.terminal->feed(input.data(), input.size());
                if (tab.terminal.get() == term) {
                    if (benchRuns) allInput += input;
                    frameState.cursorOn = true;
                    blinkAt = now() + 0.6;
                }
            }
            if (tab.ended && input.empty()) closeTab(int(i));
            else i++;
        }
        if (!startText.empty()) {
            Tab *first = nullptr;
            for (auto &tab : tabs) if (tab->key == startKey) first = tab.get();
            if (first) startTick(first->pty, now(), start);
            else startText.clear(); // its tab is gone
        }
        if (tabs.empty()) break;
        pasteBrought();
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
        if (term->altScreen() != wasAlt) {
            wasAlt = term->altScreen();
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
            } else if (k.kind == 'D') {
                bringFiles({actionFiles[size_t(k.a)]}, {});
            } else if (k.kind == 'P') {
                std::ifstream in(actionFiles[size_t(k.a)], std::ios::binary);
                bringFiles({}, std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
            } else if (k.kind == 'T') {
                newTab();
            } else if (k.kind == 'N') {
                if (!tabs.empty()) selectTab((tabNow + 1) % int(tabs.size()));
            } else if (k.kind == 'W') {
                closeTab(tabNow);
                if (tabs.empty()) break;
            } else if (k.kind == 'p') {
                std::cerr << "selection: " << (frameState.selected ? "[" + term->text(frameState.selFrom, frameState.selTo) + "]" : "none") << "\n";
            }
        }
        if (t >= blinkAt) {
            blinkAt = t + 0.6;
            if (term->cursorBlinks() && frameState.focused && frameState.scrolledBack == 0) {
                frameState.cursorOn = !frameState.cursorOn;
                dirty = true;
            }
        }
        if (benchRuns && t - start >= snapshotAfter) {
            bench(*term, benchRuns);
            break;
        }
        const bool snapshotDue = !snapshot.empty() && t - start >= snapshotAfter;
        if (snapshotDue) frameState.cursorOn = true;
        if (term->generation() != shownGeneration || dirty || snapshotDue) {
            shownGeneration = term->generation();
            dirty = false;
            buildAndPlay();
            glfwGetFramebufferSize(window, &fw, &fh);
            ensureSurface(fw, fh);
            if (g.paintCtx) g.paintCtx->setUrlImageResolver(pictureFor);
            renderFrame(0);
            if (debug) {
                std::cerr << "frame " << term->cols() << "x" << term->rows() << " · " << frameBytes << " bytes · build "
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
    ended = true;
    term = nullptr;
    for (auto &t : tabs) { // those still open: their programs are hung up
        t->closing = true;
        if (t->reader.joinable()) t->reader.join();
    }
    const int status = tabs.empty() ? lastStatus : 0;
    tabs.clear();
    g.paintCtx.reset();
    g.context.reset();
    g.doc.reset();
    g.backend.reset();
    glfwDestroyWindow(window);
    glfwTerminate();
    return status > 0 ? status : 0;
}
