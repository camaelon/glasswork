#include "clipboard.h"

#include <cstdio>

#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#include <ImageIO/ImageIO.h>
#include <climits>
#endif

namespace glasswork {

#ifdef __APPLE__

namespace {

std::vector<uint8_t> bytesOf(CFDataRef data) {
    const UInt8 *p = CFDataGetBytePtr(data);
    return std::vector<uint8_t>(p, p + CFDataGetLength(data));
}

/** Any picture file's bytes (a TIFF, as screenshots are copied) as a PNG's. */
std::vector<uint8_t> asPng(CFDataRef data) {
    std::vector<uint8_t> out;
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    if (!source) return out;
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    if (!image) return out;
    CFMutableDataRef png = CFDataCreateMutable(nullptr, 0);
    CGImageDestinationRef to = CGImageDestinationCreateWithData(png, CFSTR("public.png"), 1, nullptr);
    if (to) {
        CGImageDestinationAddImage(to, image, nullptr);
        if (CGImageDestinationFinalize(to)) out = bytesOf(png);
        CFRelease(to);
    }
    CFRelease(png);
    CGImageRelease(image);
    return out;
}

} // namespace

bool clipboardThing(ClipboardThing &out, const char *named) {
    PasteboardRef board = nullptr;
    CFStringRef name = named ? CFStringCreateWithCString(nullptr, named, kCFStringEncodingUTF8) : nullptr;
    const OSStatus made = PasteboardCreate(name ? name : kPasteboardClipboard, &board);
    if (name) CFRelease(name);
    if (made != noErr || !board) return false;
    PasteboardSynchronize(board);
    ItemCount count = 0;
    PasteboardGetItemCount(board, &count);
    for (ItemCount i = 1; i <= count; i++) {
        PasteboardItemID item = nullptr;
        if (PasteboardGetItemIdentifier(board, i, &item) != noErr) continue;
        CFDataRef data = nullptr;
        if (PasteboardCopyItemFlavorData(board, item, CFSTR("public.file-url"), &data) == noErr && data) {
            CFURLRef url = CFURLCreateWithBytes(nullptr, CFDataGetBytePtr(data), CFDataGetLength(data), kCFStringEncodingUTF8, nullptr);
            CFRelease(data);
            if (url) {
                char path[PATH_MAX];
                if (CFURLGetFileSystemRepresentation(url, true, reinterpret_cast<UInt8 *>(path), sizeof path)) out.files.push_back(path);
                CFRelease(url);
            }
            continue;
        }
        if (!out.png.empty()) continue;
        if (PasteboardCopyItemFlavorData(board, item, CFSTR("public.png"), &data) == noErr && data) {
            out.png = bytesOf(data);
            CFRelease(data);
        } else if (PasteboardCopyItemFlavorData(board, item, CFSTR("public.tiff"), &data) == noErr && data) {
            out.png = asPng(data);
            CFRelease(data);
        }
    }
    CFRelease(board);
    if (!out.files.empty()) out.png.clear(); // files copied: theirs, not the icon that goes with them
    return !out.files.empty() || !out.png.empty();
}

#else

bool clipboardThing(ClipboardThing &out, const char *) {
    // Wayland's tool, then X11's: whichever is there and has a picture.
    for (const char *command : {"wl-paste --no-newline --type image/png 2>/dev/null", "xclip -selection clipboard -t image/png -o 2>/dev/null"}) {
        FILE *p = popen(command, "r");
        if (!p) continue;
        std::vector<uint8_t> data;
        uint8_t buffer[65536];
        size_t n;
        while ((n = fread(buffer, 1, sizeof buffer, p)) > 0 && data.size() < (64u << 20)) data.insert(data.end(), buffer, buffer + n);
        const int status = pclose(p);
        if (status == 0 && data.size() > 8 && data[0] == 0x89 && data[1] == 'P') {
            out.png.swap(data);
            return true;
        }
    }
    return false;
}

#endif

} // namespace glasswork
