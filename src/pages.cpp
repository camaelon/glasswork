#include "pages.h"

#include <algorithm>
#include <cmath>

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
bool Pages::open(const std::string &) { error_ = "cannot be shown on this system yet"; return false; }
double Pages::aspect(int) const { return 1; }
PageImage Pages::render(int, int) const { return {}; }

} // namespace glasswork

#endif
