#pragma once
#include <string>

struct SVersion {
    // Historical fields: the 3rd and 4th components of the file version.
    // GTA V uses these as the game build/revision (e.g. 1.0.3889.0 -> {3889, 0}).
    int Minor;
    int Build;
    // Full file-version prefix (1st and 2nd components), so GTAVXR builds
    // such as 1.1.1.0 can be told apart from 1.0.1.0 even though both have
    // {Minor=1, Build=0} in the historical fields.
    int FileMajor;
    int FileMinor;
};

bool operator==(const SVersion& a, const SVersion& b);

bool operator<=(const SVersion& a, const SVersion& b);

SVersion getExeVersion(const std::string& exe);
SVersion getExeInfo();
