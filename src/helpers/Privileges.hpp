#pragma once

#include <string>
#include <utility>
#include <vector>

// hyprlock can be setgid, so that the compositor can tell it from other programs and show it windows that it hides from
// them. The group only has to be there while it connects. Nothing here does anything without setgid.
namespace Privileges {
    // First of all. Removes the variables that could make a library load someone else's code: the dynamic linker ignores
    // its own ones for a setgid program, graphics drivers have plenty more.
    void cleanEnvironment();

    // Right after connecting to the compositor
    void drop();

    // What cleanEnvironment removed, for the commands from the config
    const std::vector<std::pair<std::string, std::string>>& removedEnvironment();
}
