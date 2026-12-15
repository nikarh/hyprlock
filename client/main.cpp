// Locks with the running `hyprlock --standby`, or starts hyprlock if there is none that answers. Returns once the session is
// locked, like `hyprlock --daemonize`. The arguments are for the hyprlock it starts.

#include "../src/core/Standby.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace std::chrono_literals;

static int connectToStandby() {
    const auto  PATH = Standby::socketPath();
    sockaddr_un addr = {};
    addr.sun_family  = AF_UNIX;

    if (PATH.empty() || PATH.size() >= sizeof(addr.sun_path))
        return -1;

    std::memcpy(addr.sun_path, PATH.c_str(), PATH.size() + 1);

    const int FD = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (FD < 0)
        return -1;

    if (connect(FD, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
        return FD;

    close(FD);
    return -1;
}

static bool waitFor(int fd, char what, std::chrono::milliseconds timeout) {
    const auto DEADLINE = std::chrono::steady_clock::now() + timeout;

    while (true) {
        const auto LEFT = std::chrono::duration_cast<std::chrono::milliseconds>(DEADLINE - std::chrono::steady_clock::now()).count();
        if (LEFT <= 0)
            return false;

        pollfd    pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        const int RET = poll(&pfd, 1, static_cast<int>(LEFT));
        if (RET < 0 && errno == EINTR)
            continue;
        if (RET <= 0)
            return false;

        char answer = 0;
        return read(fd, &answer, 1) == 1 && answer == what;
    }
}

int main(int argc, char** argv) {
    const int FD = connectToStandby();

    // If it doesn't get to the end, hyprlock is started. If the session is locked after all, that one just exits.
    if (FD >= 0 && waitFor(FD, Standby::ACCEPTED, 500ms) && waitFor(FD, Standby::LOCKED, 5s))
        return 0;

    if (FD >= 0)
        close(FD);

    std::vector<char*> args = {const_cast<char*>("hyprlock"), const_cast<char*>("--daemonize")};
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    args.emplace_back(nullptr);

    execvp(args[0], args.data());
    std::perror("Couldn't start hyprlock");
    return 1;
}
