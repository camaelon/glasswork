// A file's pages as pictures: a PDF's pages, or an image as its one page.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace glasswork {

struct PageImage {
    std::vector<uint8_t> bytes; // PNG, or JPEG for a photo
    int width = 0, height = 0;
};

class Pages {
public:
    ~Pages();
    /** Opens [path]; false (with [error] said) if it cannot be read. */
    bool open(const std::string &path);
    int count() const { return count_; }
    const std::string &error() const { return error_; }
    /** A page's width over its height, as shown (turned as the file says). */
    double aspect(int page) const;
    /** The page (from 0) drawn [longSide] pixels along its longer side. */
    PageImage render(int page, int longSide) const;

private:
    void *pdf_ = nullptr;   // CGPDFDocumentRef
    void *image_ = nullptr; // CGImageSourceRef
    int count_ = 0;
    std::string error_;
};

} // namespace glasswork
