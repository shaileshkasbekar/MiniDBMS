#pragma once

#include <string>

namespace minidb {

// Absolute path of the folder that contains the running executable
// (empty if it cannot be determined).
std::string executableDirectory();

// Default data folder used when no folder is given on the command line:
// "<project>/data" when the program runs from "<project>/build/", otherwise
// "data" next to the executable. Independent of the current working
// directory, so starting the program from another folder never silently
// creates a new, empty database folder.
std::string defaultDataDirectory();

}  // namespace minidb
