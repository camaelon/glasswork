#include "pages.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sys/wait.h>
#include <unistd.h>

namespace glasswork {
namespace {

/** Runs a command to its end; what it wrote in [output]. Its exit status, -1 if it could not run. */
int runTool(const std::vector<std::string> &argv, std::string &output) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    std::vector<char *> args;
    for (const std::string &a : argv) args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        dup2(fds[1], 1);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(fds[1]);
    char buffer[4096];
    ssize_t n;
    while ((n = ::read(fds[0], buffer, sizeof buffer)) > 0) output.append(buffer, size_t(n));
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::vector<uint8_t> readFile(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/** A PNG's or a JPEG's size, from its header. */
bool pictureSize(const std::vector<uint8_t> &b, int &w, int &h) {
    if (b.size() > 24 && memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
        w = int(b[16]) << 24 | int(b[17]) << 16 | int(b[18]) << 8 | b[19];
        h = int(b[20]) << 24 | int(b[21]) << 16 | int(b[22]) << 8 | b[23];
        return w > 0 && h > 0;
    }
    if (b.size() > 4 && b[0] == 0xFF && b[1] == 0xD8) {
        for (size_t i = 2; i + 9 < b.size();) {
            if (b[i] != 0xFF) { i++; continue; }
            const uint8_t m = b[i + 1];
            if (m == 0xFF) { i++; continue; }
            if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += 2; continue; }
            const size_t len = size_t(b[i + 2]) << 8 | b[i + 3];
            // A start of frame (not the tables that share its range) has the size.
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                h = int(b[i + 5]) << 8 | b[i + 6];
                w = int(b[i + 7]) << 8 | b[i + 8];
                return w > 0 && h > 0;
            }
            i += 2 + len;
        }
    }
    return false;
}

} // namespace

bool Pages::openWithTools(const std::string &path, const std::string &ext) {
    tools_ = true;
    path_ = path;
    if (ext == "pdf") {
        std::string out;
        const int rc = runTool({"pdfinfo", path}, out);
        if (rc == 127 || rc < 0) { error_ = "needs poppler's tools to be shown (pdfinfo, pdftoppm: the poppler-utils package)"; return false; }
        const size_t at = out.find("Pages:");
        if (rc != 0 || at == std::string::npos) { error_ = "is not a PDF that can be read"; return false; }
        count_ = std::max(0, atoi(out.c_str() + at + 6));
        if (count_ == 0) error_ = "has no pages";
        return count_ > 0;
    }
    whole_.bytes = readFile(path);
    if (whole_.bytes.size() > (24u << 20)) { error_ = "is too large an image to show here"; whole_ = {}; return false; }
    if (!pictureSize(whole_.bytes, whole_.width, whole_.height)) {
        error_ = "is not a PNG or JPEG (the kinds of image shown on this system)";
        whole_ = {};
        return false;
    }
    count_ = 1;
    return true;
}

double Pages::toolsAspect(int page) const {
    if (!whole_.bytes.empty()) return double(whole_.width) / double(whole_.height);
    const std::string n = std::to_string(page + 1);
    std::string out;
    runTool({"pdfinfo", "-f", n, "-l", n, path_}, out);
    double w = 0, h = 0;
    int rot = 0;
    size_t at = out.find("size:");
    if (at != std::string::npos) sscanf(out.c_str() + at, "size: %lf x %lf", &w, &h);
    at = out.find("rot:");
    if (at != std::string::npos) rot = atoi(out.c_str() + at + 4);
    if (w <= 0 || h <= 0) return 1;
    return rot % 180 != 0 ? h / w : w / h;
}

PageImage Pages::toolsRender(int page, int longSide) const {
    if (!whole_.bytes.empty()) return whole_;
    PageImage image;
    const char *tmp = getenv("TMPDIR");
    std::string prefix = tmp && *tmp ? tmp : "/tmp";
    while (prefix.size() > 1 && prefix.back() == '/') prefix.pop_back();
    prefix += "/glasswork-page-" + std::to_string(getpid());
    const std::string n = std::to_string(page + 1);
    std::string out;
    if (runTool({"pdftoppm", "-png", "-singlefile", "-f", n, "-l", n, "-scale-to", std::to_string(longSide), path_, prefix}, out) == 0) {
        image.bytes = readFile(prefix + ".png");
        if (!pictureSize(image.bytes, image.width, image.height)) image = {};
    }
    unlink((prefix + ".png").c_str());
    return image;
}

} // namespace glasswork


#ifdef __APPLE__
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

namespace glasswork {
namespace {

CFURLRef urlFor(const std::string &path) {
    return CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8 *>(path.data()), CFIndex(path.size()), false);
}

std::vector<uint8_t> encode(CGImageRef image, CFStringRef type, double quality) {
    std::vector<uint8_t> out;
    CFMutableDataRef data = CFDataCreateMutable(nullptr, 0);
    if (CGImageDestinationRef dest = CGImageDestinationCreateWithData(data, type, 1, nullptr)) {
        const void *keys[] = {kCGImageDestinationLossyCompressionQuality};
        CFNumberRef q = CFNumberCreate(nullptr, kCFNumberDoubleType, &quality);
        const void *values[] = {q};
        CFDictionaryRef options = CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CGImageDestinationAddImage(dest, image, options);
        if (CGImageDestinationFinalize(dest)) out.assign(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
        CFRelease(options);
        CFRelease(q);
        CFRelease(dest);
    }
    CFRelease(data);
    return out;
}

/** A PDF page's size as shown: its crop box, turned as the page says. */
CGSize shownSize(CGPDFPageRef page) {
    const CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
    const int turn = ((CGPDFPageGetRotationAngle(page) % 360) + 360) % 360;
    return turn == 90 || turn == 270 ? CGSizeMake(box.size.height, box.size.width) : box.size;
}

} // namespace

Pages::~Pages() {
    if (pdf_) CGPDFDocumentRelease(CGPDFDocumentRef(pdf_));
    if (image_) CFRelease(CGImageSourceRef(image_));
}

bool Pages::open(const std::string &path) {
    CFURLRef url = urlFor(path);
    if (!url) { error_ = "cannot be read"; return false; }
    std::string ext = path.substr(path.rfind('.') == std::string::npos ? path.size() : path.rfind('.') + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(tolower(c)); });
    if (getenv("GLASSWORK_POPPLER")) { // as on other systems, to test it
        CFRelease(url);
        return openWithTools(path, ext);
    }
    if (ext == "pdf") {
        CGPDFDocumentRef pdf = CGPDFDocumentCreateWithURL(url);
        if (pdf && CGPDFDocumentIsUnlocked(pdf) && CGPDFDocumentGetNumberOfPages(pdf) > 0) {
            pdf_ = pdf;
            count_ = int(CGPDFDocumentGetNumberOfPages(pdf));
        } else {
            error_ = pdf && !CGPDFDocumentIsUnlocked(pdf) ? "is locked with a password" : "is not a PDF that can be read";
            if (pdf) CGPDFDocumentRelease(pdf);
        }
    } else {
        CGImageSourceRef source = CGImageSourceCreateWithURL(url, nullptr);
        if (source && CGImageSourceGetCount(source) > 0) {
            image_ = source;
            count_ = 1;
        } else {
            error_ = "is not an image that can be read";
            if (source) CFRelease(source);
        }
    }
    CFRelease(url);
    return count_ > 0;
}

double Pages::aspect(int page) const {
    if (tools_) return toolsAspect(page);
    if (pdf_) {
        CGPDFPageRef p = CGPDFDocumentGetPage(CGPDFDocumentRef(pdf_), size_t(page) + 1);
        if (!p) return 1;
        const CGSize s = shownSize(p);
        return s.height > 0 ? s.width / s.height : 1;
    }
    double a = 1;
    if (image_) {
        if (CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(CGImageSourceRef(image_), 0, nullptr)) {
            double w = 0, h = 0;
            int orientation = 1;
            if (auto n = CFNumberRef(CFDictionaryGetValue(props, kCGImagePropertyPixelWidth))) CFNumberGetValue(n, kCFNumberDoubleType, &w);
            if (auto n = CFNumberRef(CFDictionaryGetValue(props, kCGImagePropertyPixelHeight))) CFNumberGetValue(n, kCFNumberDoubleType, &h);
            if (auto n = CFNumberRef(CFDictionaryGetValue(props, kCGImagePropertyOrientation))) CFNumberGetValue(n, kCFNumberIntType, &orientation);
            if (w > 0 && h > 0) a = orientation >= 5 ? h / w : w / h; // 5 to 8: lying on its side
            CFRelease(props);
        }
    }
    return a;
}

PageImage Pages::render(int page, int longSide) const {
    PageImage out;
    if (tools_) return toolsRender(page, longSide);
    if (pdf_) {
        CGPDFPageRef p = CGPDFDocumentGetPage(CGPDFDocumentRef(pdf_), size_t(page) + 1);
        if (!p) return out;
        const CGSize s = shownSize(p);
        if (s.width <= 0 || s.height <= 0) return out;
        const double scale = double(longSide) / std::max(s.width, s.height);
        const int w = std::max(1, int(std::lround(s.width * scale))), h = std::max(1, int(std::lround(s.height * scale)));
        CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(nullptr, size_t(w), size_t(h), 8, 0, rgb, uint32_t(kCGImageAlphaNoneSkipLast));
        CGColorSpaceRelease(rgb);
        if (!ctx) return out;
        CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
        CGContextFillRect(ctx, CGRectMake(0, 0, w, h));
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        // The drawing transform turns and places the page, but never enlarges it: the scale is ours.
        CGContextScaleCTM(ctx, scale, scale);
        CGContextConcatCTM(ctx, CGPDFPageGetDrawingTransform(p, kCGPDFCropBox, CGRectMake(0, 0, s.width, s.height), 0, true));
        CGContextDrawPDFPage(ctx, p);
        if (CGImageRef image = CGBitmapContextCreateImage(ctx)) {
            out.bytes = encode(image, CFSTR("public.png"), 1);
            out.width = w;
            out.height = h;
            CGImageRelease(image);
        }
        CGContextRelease(ctx);
    } else if (image_) {
        // Scaled down to the size asked for, and turned upright as the file says.
        const void *keys[] = {kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform, kCGImageSourceThumbnailMaxPixelSize};
        CFNumberRef max = CFNumberCreate(nullptr, kCFNumberIntType, &longSide);
        const void *values[] = {kCFBooleanTrue, kCFBooleanTrue, max};
        CFDictionaryRef options = CFDictionaryCreate(nullptr, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (CGImageRef image = CGImageSourceCreateThumbnailAtIndex(CGImageSourceRef(image_), 0, options)) {
            const CGImageAlphaInfo alpha = CGImageGetAlphaInfo(image);
            const bool opaque = alpha == kCGImageAlphaNone || alpha == kCGImageAlphaNoneSkipFirst || alpha == kCGImageAlphaNoneSkipLast;
            out.bytes = opaque ? encode(image, CFSTR("public.jpeg"), 0.88) : encode(image, CFSTR("public.png"), 1);
            out.width = int(CGImageGetWidth(image));
            out.height = int(CGImageGetHeight(image));
            CGImageRelease(image);
        }
        CFRelease(options);
        CFRelease(max);
    }
    if (out.bytes.empty()) out.width = out.height = 0;
    return out;
}

} // namespace glasswork

#else

namespace glasswork {

Pages::~Pages() {}
bool Pages::open(const std::string &path) {
    std::string ext = path.substr(path.rfind('.') == std::string::npos ? path.size() : path.rfind('.') + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(tolower(c)); });
    return openWithTools(path, ext);
}
double Pages::aspect(int page) const { return toolsAspect(page); }
PageImage Pages::render(int page, int longSide) const { return toolsRender(page, longSide); }

} // namespace glasswork

#endif
