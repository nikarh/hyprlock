#pragma once

#include <string>
#include <cstdlib>

// What --standby and hyprlock-client agree on. The client doesn't link to anything but the C++ library, so it starts fast.
//
// Connecting is the request to lock. The answer is ACCEPTED right away, and LOCKED once the session is locked and the fade in
// is over. Without both of them the client has to lock on its own.
namespace Standby {
    inline constexpr char ACCEPTED = 'A';
    inline constexpr char LOCKED   = 'L';

    // The compositor is gone, there is nothing to restart for
    inline constexpr int EXIT_NO_COMPOSITOR = 75;

    // Empty if there can't be one
    inline std::string socketPath(std::string display = "") {
        const auto RUNTIMEDIR = getenv("XDG_RUNTIME_DIR");
        const auto WLDISPLAY  = getenv("WAYLAND_DISPLAY");

        if (display.empty() && WLDISPLAY)
            display = WLDISPLAY;

        // It can be a path
        display = display.substr(display.find_last_of('/') + 1);

        if (!RUNTIMEDIR || display.empty())
            return "";

        return std::string{RUNTIMEDIR} + "/hyprlock-standby." + display + ".sock";
    }
};
