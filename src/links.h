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
    std::string url;   // not a file: an address to open in the browser (a web link, or a short link: go/name, b/123)
    std::string seen;  // the word read at the cell, a path or not
    std::string why;   // not found: why not
};

/** The path at [p], read across rows the program ran on into (a long path, wrapped). */
Link pathAt(const Terminal &term, TextPos p);

/**
 * The short links read as addresses, by their first part: names separated by commas, a name
 * followed by # when only a number may follow it. The default: "go,g,who,b#,cl#,aosp#,ag#,crbug#,crrev#"
 * (go/somedoc, b/123456789, aosp/123456: opened as http://go/somedoc and so on).
 */
void setShortLinks(const std::string &list);

/** Whether a file of this name can be shown (by its extension). */
bool viewable(const std::string &path);

} // namespace glasswork
