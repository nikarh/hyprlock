#include "Privileges.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <unistd.h>
#ifdef __linux__
#include <sys/auxv.h>
#include <sys/prctl.h>
#endif

static std::vector<std::pair<std::string, std::string>> removed;

static bool                                             isHarmless(std::string_view name) {
    static constexpr std::array KEEP = {
        "DBUS_SESSION_BUS_ADDRESS", "GREETD_SOCK",    "HOME",         "LANG",          "LANGUAGE", "LOGNAME", "NOTIFY_SOCKET", "PATH", "SHELL", "TZ", "USER", "WAYLAND_DEBUG",
        "WAYLAND_DISPLAY",          "WAYLAND_SOCKET", "XCURSOR_SIZE", "XCURSOR_THEME",
    };
    return name.starts_with("LC_") || name.starts_with("XDG_") || std::ranges::find(KEEP, name) != KEEP.end();
}

void Privileges::cleanEnvironment() {
#ifdef __linux__
    if (!getauxval(AT_SECURE))
        return;

    std::vector<std::pair<std::string, std::string>> kept;
    for (char** env = environ; env && *env; ++env) {
        const std::string_view VAR = *env;
        const auto             EQ  = VAR.find('=');
        if (EQ == 0 || EQ == std::string_view::npos)
            continue;
        auto& list = isHarmless(VAR.substr(0, EQ)) ? kept : removed;
        list.emplace_back(VAR.substr(0, EQ), VAR.substr(EQ + 1));
    }

    bool ok = clearenv() == 0;
    for (const auto& [name, value] : kept) {
        ok = ok && setenv(name.c_str(), value.c_str(), 1) == 0;
    }
    if (!ok) {
        fputs("Can't clean the environment\n", stderr);
        _exit(1);
    }
#endif
}

void Privileges::drop() {
#ifdef __linux__
    const auto GID = getgid();
    if (getegid() == GID)
        return;

    // The saved group too, so that there's no way back
    if (setresgid(GID, GID, GID) != 0) {
        fputs("Can't give up the group\n", stderr);
        _exit(1);
    }
    // The kernel has just set it to its default
    prctl(PR_SET_DUMPABLE, 0);
#endif
}

const std::vector<std::pair<std::string, std::string>>& Privileges::removedEnvironment() {
    return removed;
}
