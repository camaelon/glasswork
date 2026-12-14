// Paths in the terminal's text: the file path under a cell, if what is there reads as one that
// can be shown (a PDF, an image, a RemoteCompose document).
#pragma once

#include "terminal.h"

#include <string>

namespace glasswork {

struct Link {
    bool found = false;
    TextPos from, to;  // its first and last cells
    std::string path;  // as written: absolute, from the home (~/…) or relative
    std::string seen;  // the word read at the cell, a path or not
    std::string why;   // not found: why not
};

/** The path at [p], read across rows the program ran on into (a long path, wrapped). */
Link pathAt(const Terminal &term, TextPos p);

/** Whether a file of this name can be shown (by its extension). */
bool viewable(const std::string &path);

} // namespace glasswork
