
#include "config/ConfigManager.hpp"
#include "core/hyprlock.hpp"
#include "helpers/Log.hpp"
#include "core/AnimationManager.hpp"

#include <cerrno>
#include <fcntl.h>
#include <print>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/auxv.h>
#include <sys/prctl.h>
#endif
#include <string_view>

#include <hyprutils/cli/ArgumentParser.hpp>

static void printVersion() {
    constexpr bool ISTAGGEDRELEASE = std::string_view(HYPRLOCK_COMMIT) == HYPRLOCK_VERSION_COMMIT;
    if (ISTAGGEDRELEASE)
        std::println("Hyprlock version v{}", HYPRLOCK_VERSION);
    else
        std::println("Hyprlock version v{} (commit {})", HYPRLOCK_VERSION, HYPRLOCK_COMMIT);
}

// Continues in a child process and returns the fd it has to write to once the session is locked. The parent waits for that
// and exits, with 1 if the child fails before.
static int daemonize() {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0)
        return -1;

    const auto PID = fork();
    if (PID < 0)
        return -1;

    if (PID == 0) {
        close(fds[0]);
        setsid();
        return fds[1];
    }

    close(fds[1]);
    char    locked = 0;
    ssize_t len    = 0;
    do {
        len = read(fds[0], &locked, 1);
    } while (len < 0 && errno == EINTR);
    _exit(len == 1 ? 0 : 1);
}

int main(int argc, char** argv, char** envp) {
#ifdef __linux__
    // Passwords are typed here: no core dumps, which the user's other processes could cause and read, and no ptrace or
    // /proc/<pid>/mem for them. Programs that hyprlock starts are not affected.
    if (prctl(PR_SET_DUMPABLE, 0) != 0)
        std::println(stderr, "Can't turn off core dumps, other processes may be able to read the password");

    // libwayland prints every key with it. Not for someone who starts the real lock screen to read along: with an AppArmor
    // profile of its own ("Px") the linker ignores its variables for the same reason
    if (getauxval(AT_SECURE))
        unsetenv("WAYLAND_DEBUG");
#endif

    std::vector<const char*>        args(argv, argv + argc);

    Hyprutils::CLI::CArgumentParser argParser(args);

    ASSERT(argParser.registerBoolOption("help", "h", "Show this help message").has_value());
    ASSERT(argParser.registerBoolOption("version", "V", "Print hyprlock version, then exit").has_value());
    ASSERT(argParser.registerBoolOption("verbose", "v", "Enable verbose logging").has_value());
    ASSERT(argParser.registerBoolOption("quiet", "q", "Disable logging").has_value());
    ASSERT(argParser.registerStringOption("config", "c", "Specify config file to use").has_value());
    ASSERT(argParser.registerIntOption("grace", "g", "Seconds before authentication is required").has_value());
    ASSERT(argParser.registerBoolOption("immediate-render", "", "Draw background immediately (Don't wait for resources)").has_value());
    ASSERT(argParser.registerBoolOption("no-fade-in", "", "Disable the fade-in animation").has_value());
    ASSERT(argParser.registerBoolOption("daemonize", "", "Return once the session is locked, and keep running in the background").has_value());
    ASSERT(argParser.registerBoolOption("standby", "", "Load everything, and lock once when hyprlock-client asks for it").has_value());
    ASSERT(argParser.registerBoolOption("greeter", "", "Log in through greetd, as its greeter, instead of unlocking").has_value());
    ASSERT(argParser.registerStringOption("display", "", "Specify the Wayland display to connect to").has_value());
    ASSERT(argParser.registerIntOption("immediate", "", "[Deprecated] (Use \"--grace 0\" instead)").has_value());

    auto options = argParser.parse();

    if (!options.has_value()) {
        Log::logger->log(Log::ERR, "Invalid argument: {}", options.error());
        return 1;
    }

    if (argParser.getBool("help")) {
        std::print("{}", argParser.getDescription("Hyprlock CLI Arguments", 87));
        return 0;
    }

    if (argParser.getBool("version")) {
        printVersion();
        return 0;
    }

    if (argParser.getBool("verbose"))
        Log::logger->setVerbose();

    bool quiet = argParser.getBool("quiet").value_or(false);
    if (quiet)
        Log::logger->setQuiet();

    int graceSeconds = argParser.getInt("grace").value_or(0);
    if (argParser.getBool("immediate")) {
        graceSeconds = 0;
        Log::logger->log(Log::WARN, R"("--immediate" is deprecated. Use the "--grace" option instead.)");
    }

    bool immediateRender = argParser.getBool("immediate-render").value_or(false);
    bool noFadeIn        = argParser.getBool("no-fade-in").value_or(false);

    const bool greeter = argParser.getBool("greeter").value_or(false);
    const bool standby = argParser.getBool("standby").value_or(false) && !greeter;
    if (greeter) {
        graceSeconds = 0;
        if (!getenv("GREETD_SOCK")) {
            Log::logger->log(Log::CRIT, "--greeter only works when started by greetd, GREETD_SOCK is not set");
            return 1;
        }
    }

    // Before anything starts threads or connects to the compositor
    int lockedFd = -1;
    if (argParser.getBool("daemonize").value_or(false) && !greeter && !standby) {
        lockedFd = daemonize();
        if (lockedFd < 0) {
            Log::logger->log(Log::CRIT, "Couldn't start in the background");
            return 1;
        }
    }

    if (!quiet)
        printVersion();

    g_pAnimationManager = makeUnique<CHyprlockAnimationManager>();

    auto configPath = CConfigManager::resolveConfigPath(argParser.getString("config"));
    if (!configPath.has_value()) {
        Log::logger->log(Log::CRIT, " Config path error: {}", configPath.error());
        return 1;
    }

    try {
        g_pConfigManager = makeUnique<CConfigManager>(configPath.value().c_str());
        g_pConfigManager->init();
    } catch (const std::exception& ex) {
        Log::logger->log(Log::CRIT, "Config threw: {}", ex.what());
        return 1;
    }

    if (noFadeIn)
        g_pConfigManager->m_AnimationTree.setConfigForNode("fadeIn", false, 0.f, "default");

    try {
        g_pHyprlock = makeUnique<CHyprlock>(argParser.getString("display").value_or(""), immediateRender, graceSeconds, greeter, standby);
        g_pHyprlock->notifyWhenLocked(lockedFd);
        g_pHyprlock->run();
    } catch (const std::exception& ex) {
        Log::logger->log(Log::CRIT, "Hyprlock threw: {}", ex.what());
        return 1;
    }

    return 0;
}
