#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace picker {
enum class Kind { Window, Screen, Workspace, Region };

struct Source {
    Kind kind;
    std::string name;
    std::string detail;
    std::string selection;
    uint64_t address = 0;
    std::vector<std::string> outputs;
};

std::vector<Source> portalSources();
bool launchedByPortal();
std::string selectRegion();
}
