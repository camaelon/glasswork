// What the clipboard holds that is no text: a picture, or files.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace glasswork {

struct ClipboardThing {
    std::vector<uint8_t> png;       // a picture, as a PNG file's bytes
    std::vector<std::string> files; // or files (copied in the Finder, say): their paths
};

/** The picture or the files on the clipboard; false if it holds neither. ([board]: another pasteboard, by name, for testing.) */
bool clipboardThing(ClipboardThing &out, const char *board = nullptr);

} // namespace glasswork
