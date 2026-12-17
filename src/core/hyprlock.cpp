#include "hyprlock.hpp"
#include "../helpers/Log.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../config/ConfigManager.hpp"
#include "../renderer/Renderer.hpp"
#include "../renderer/AsyncResourceManager.hpp"
#include "../auth/Auth.hpp"
#include "../auth/Greetd.hpp"
#include "../auth/Fingerprint.hpp"
#include "./Dbus.hpp"
#include "./Egl.hpp"
#include "./Seat.hpp"
#include "./Standby.hpp"
#include <array>
#include <chrono>
#include <hyprutils/memory/UniquePtr.hpp>
#include <sys/wait.h>
#include <sys/poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <fcntl.h>
#include <csignal>
#include <unistd.h>
#include <cassert>
#include <cstring>
#include <xf86drm.h>
#include <algorithm>
#include <sdbus-c++/sdbus-c++.h>
#include <hyprutils/os/Process.hpp>
#include <malloc.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

using namespace Hyprutils::OS;

static void setMallocThreshold() {
#ifdef M_TRIM_THRESHOLD
    // The default is 128 pages,
    // which is very large and can lead to a lot of memory used for no reason
    // because trimming hasn't happened
    static const int PAGESIZE = sysconf(_SC_PAGESIZE);
    mallopt(M_TRIM_THRESHOLD, 6 * PAGESIZE);
#endif
}

static bool screencopyRequired(bool clientFade = true) {
    static const auto ANIMATIONSENABLED = g_pConfigManager->getValue<Hyprlang::INT>("animations:enabled");
    static const auto DISABLESC = g_pConfigManager->getValue<Hyprlang::INT>("general:disable_screencopy");

    if (*DISABLESC)
        return false;

    const auto        FADEINCFG  = g_pConfigManager->m_AnimationTree.getConfig("fadeIn");
    const auto        FADEOUTCFG = g_pConfigManager->m_AnimationTree.getConfig("fadeOut");

    const bool        FADENEEDSSC = *ANIMATIONSENABLED &&
        ((FADEINCFG->pValues && FADEINCFG->pValues->internalEnabled) || // fadeIn or fadeOut enabled
         (FADEOUTCFG->pValues && FADEOUTCFG->pValues->internalEnabled));

    if (clientFade && FADENEEDSSC)
        return true;

    const auto BGSCREENSHOT = std::ranges::any_of(g_pConfigManager->getWidgetConfigs(), [](const auto& w) { //
        return w.type == "background" && std::string{std::any_cast<Hyprlang::STRING>(w.values.at("path"))} == "screenshot";
    });

    return BGSCREENSHOT;
}

CHyprlock::CHyprlock(std::string_view wlDisplay, const bool immediateRender, const int graceSeconds, const bool greeter, const bool standby) :
    m_greeter(greeter), m_screencopyRequired(screencopyRequired()), m_standby(standby), m_displayName(wlDisplay), m_graceSeconds(graceSeconds) {
    setMallocThreshold();

    // Before any of it is loaded
    if (m_standby)
        m_loadedFiles = describeFiles();

#ifdef __linux__
    // My sway checks that this is the real hyprlock, which needs /proc/<pid>/ns. That's closed along with the memory, see
    // main(), but there's no password in it yet. After the roundtrip sway is done with it
    prctl(PR_SET_DUMPABLE, 1);
#endif
    m_sWaylandState.display = wl_display_connect(wlDisplay.empty() ? nullptr : std::string{wlDisplay}.c_str());
#ifdef __linux__
    if (m_sWaylandState.display)
        wl_display_roundtrip(m_sWaylandState.display);
    prctl(PR_SET_DUMPABLE, 0);
#endif
    if (!m_sWaylandState.display && m_standby) {
        Log::logger->log(Log::CRIT, "Couldn't connect to a wayland compositor");
        _exit(Standby::EXIT_NO_COMPOSITOR);
    }
    RASSERT(m_sWaylandState.display, "Couldn't connect to a wayland compositor");

    startGrace();

    static const auto IMMEDIATERENDER = g_pConfigManager->getValue<Hyprlang::INT>("general:immediate_render");
    m_bImmediateRender                = immediateRender || *IMMEDIATERENDER;

    const auto CURRENTDESKTOP = getenv("XDG_CURRENT_DESKTOP");
    const auto SZCURRENTD     = std::string{CURRENTDESKTOP ? CURRENTDESKTOP : ""};
    m_sCurrentDesktop         = SZCURRENTD;

    static const auto ENABLEFINGERPRINT = g_pConfigManager->getValue<Hyprlang::INT>("auth:fingerprint:enabled");
    g_dbus                              = makeUnique<CDbus>(*ENABLEFINGERPRINT && !m_greeter);
}

void CHyprlock::startGrace() {
    if (m_graceSeconds > 0)
        m_tGraceEnds = std::chrono::system_clock::now() + std::chrono::seconds(m_graceSeconds);
    else
        m_tGraceEnds = std::chrono::system_clock::from_time_t(0);
}

CHyprlock::~CHyprlock() {
    if (dma.gbmDevice)
        gbm_device_destroy(dma.gbmDevice);
}

static void registerSignalAction(int sig, void (*handler)(int), int sa_flags = 0) {
    struct sigaction sa;
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = sa_flags;
    sigaction(sig, &sa, nullptr);
}

static void handleUnlockSignal(int sig) {
    if (sig == SIGUSR1) {
        Log::logger->log(Log::INFO, "Unlocking with a SIGUSR1");
        g_pAuth->enqueueUnlock();
    }
}

static void handleForceUpdateSignal(int sig) {
    if (sig == SIGUSR2) {
        for (auto& t : g_pHyprlock->getTimers()) {
            if (t->canForceUpdate()) {
                t->call(t);
                t->cancel();
            }
        }
    }
}

static void handlePollTerminate(int sig) {
    ;
}

static char* gbm_find_render_node(drmDevice* device) {
    drmDevice* devices[64];
    char*      render_node = nullptr;

    int        n = drmGetDevices2(0, devices, sizeof(devices) / sizeof(devices[0]));
    for (int i = 0; i < n; ++i) {
        drmDevice* dev = devices[i];
        if (device && !drmDevicesEqual(device, dev)) {
            continue;
        }
        if (!(dev->available_nodes & (1 << DRM_NODE_RENDER)))
            continue;

        render_node = strdup(dev->nodes[DRM_NODE_RENDER]);
        break;
    }

    drmFreeDevices(devices, n);
    return render_node;
}

gbm_device* CHyprlock::createGBMDevice(drmDevice* dev) {
    char* renderNode = gbm_find_render_node(dev);

    if (!renderNode) {
        Log::logger->log(Log::ERR, "[core] Couldn't find a render node");
        return nullptr;
    }

    Log::logger->log(Log::TRACE, "[core] createGBMDevice: render node {}", renderNode);

    int fd = open(renderNode, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        Log::logger->log(Log::ERR, "[core] couldn't open render node");
        free(renderNode);
        return nullptr;
    }

    free(renderNode);
    return gbm_create_device(fd);
}

void CHyprlock::addDmabufListener() {
    if (!dma.linuxDmabuf || !dma.linuxDmabufFeedback)
        return;

    dma.linuxDmabufFeedback->setTrancheDone([this](CCZwpLinuxDmabufFeedbackV1* r) {
        Log::logger->log(Log::TRACE, "[core] dmabufFeedbackTrancheDone");

        dma.deviceUsed = false;
    });

    dma.linuxDmabufFeedback->setTrancheFormats([this](CCZwpLinuxDmabufFeedbackV1* r, wl_array* indices) {
        Log::logger->log(Log::TRACE, "[core] dmabufFeedbackTrancheFormats");

        if (!dma.deviceUsed || !dma.formatTable)
            return;

        struct fm_entry {
            uint32_t format;
            uint32_t padding;
            uint64_t modifier;
        };
        // An entry in the table has to be 16 bytes long
        static_assert(sizeof(fm_entry) == 16);

        uint32_t  n_modifiers = dma.formatTableSize / sizeof(fm_entry);
        fm_entry* fm_entry    = (struct fm_entry*)dma.formatTable;
        uint16_t* idx;

        for (idx = (uint16_t*)indices->data; (const char*)idx < (const char*)indices->data + indices->size; idx++) {
            if (*idx >= n_modifiers)
                continue;

            Log::logger->log(Log::TRACE, "GPU Reports supported format {:x} with modifier {:x}", (fm_entry + *idx)->format, (fm_entry + *idx)->modifier);

            dma.dmabufMods.push_back({(fm_entry + *idx)->format, (fm_entry + *idx)->modifier});
        }
    });

    dma.linuxDmabufFeedback->setTrancheTargetDevice([this](CCZwpLinuxDmabufFeedbackV1* r, wl_array* device_arr) {
        Log::logger->log(Log::TRACE, "[core] dmabufFeedbackTrancheTargetDevice");

        dev_t device;
        assert(device_arr->size == sizeof(device));
        memcpy(&device, device_arr->data, sizeof(device));

        drmDevice* drmDev;
        if (drmGetDeviceFromDevId(device, /* flags */ 0, &drmDev) != 0)
            return;

        if (dma.gbmDevice) {
            drmDevice* drmDevRenderer = nullptr;
            drmGetDevice2(gbm_device_get_fd(dma.gbmDevice), /* flags */ 0, &drmDevRenderer);
            dma.deviceUsed = drmDevicesEqual(drmDevRenderer, drmDev);
        } else {
            dma.gbmDevice  = createGBMDevice(drmDev);
            dma.deviceUsed = dma.gbm;
        }
    });

    dma.linuxDmabufFeedback->setDone([this](CCZwpLinuxDmabufFeedbackV1* r) {
        Log::logger->log(Log::TRACE, "[core] dmabufFeedbackDone");

        if (dma.formatTable)
            munmap(dma.formatTable, dma.formatTableSize);

        dma.formatTable     = nullptr;
        dma.formatTableSize = 0;
    });

    dma.linuxDmabufFeedback->setFormatTable([this](CCZwpLinuxDmabufFeedbackV1* r, int fd, uint32_t size) {
        Log::logger->log(Log::TRACE, "[core] dmabufFeedbackFormatTable");

        dma.dmabufMods.clear();

        dma.formatTable = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);

        if (dma.formatTable == MAP_FAILED) {
            Log::logger->log(Log::ERR, "[core] format table failed to mmap");
            dma.formatTable     = nullptr;
            dma.formatTableSize = 0;
            return;
        }

        dma.formatTableSize = size;
    });

    dma.linuxDmabufFeedback->setMainDevice([this](CCZwpLinuxDmabufFeedbackV1* r, wl_array* device_arr) {
        Log::logger->log(Log::INFO, "[core] dmabufFeedbackMainDevice");

        RASSERT(!dma.gbm, "double dmabuf feedback");

        dev_t device;
        assert(device_arr->size == sizeof(device));
        memcpy(&device, device_arr->data, sizeof(device));

        drmDevice* drmDev;
        RASSERT(drmGetDeviceFromDevId(device, /* flags */ 0, &drmDev) == 0, "unable to open main device?");

        dma.gbmDevice = createGBMDevice(drmDev);
        drmFreeDevice(&drmDev);
    });

    dma.linuxDmabuf->setModifier([this](CCZwpLinuxDmabufV1* r, uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo) {
        dma.dmabufMods.push_back({format, (((uint64_t)modifier_hi) << 32) | modifier_lo});
    });
}

void CHyprlock::removeDmabufListener() {
    if (dma.linuxDmabufFeedback) {
        dma.linuxDmabufFeedback->sendDestroy();
        dma.linuxDmabufFeedback.reset();
    }

    if (dma.linuxDmabuf) {
        dma.linuxDmabuf->sendDestroy();
        dma.linuxDmabuf.reset();
    }
}

void CHyprlock::run() {
    // Images are decoded while EGL starts, both are slow
    g_asyncResourceManager = makeUnique<CAsyncResourceManager>();
    g_asyncResourceManager->enqueueStaticAssets();

    g_pEGL = makeUnique<CEGL>(m_sWaylandState.display);

    m_sWaylandState.registry = makeShared<CCWlRegistry>((wl_proxy*)wl_display_get_registry(m_sWaylandState.display));
    m_sWaylandState.registry->setGlobal([this](CCWlRegistry* r, uint32_t name, const char* interface, uint32_t version) {
        const std::string IFACE = interface;
        Log::logger->log(Log::INFO, "  | got iface: {} v{}", IFACE, version);

        if (IFACE == zwp_linux_dmabuf_v1_interface.name) {
            // Defer binding until all globals are known: compositor fade may
            // eliminate the need for screencopy regardless of registry order.
            m_sWaylandState.dmabufName    = name;
            m_sWaylandState.dmabufVersion = version;
            return;
        } else if (IFACE == wl_seat_interface.name) {
            if (g_pSeatManager->registered()) {
                Log::logger->log(Log::WARN, "Hyprlock does not support multi-seat configurations. Only binding to the first seat.");
                return;
            }

            g_pSeatManager->registerSeat(makeShared<CCWlSeat>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wl_seat_interface, 8)));
        } else if (IFACE == ext_session_lock_manager_v1_interface.name)
            m_sWaylandState.sessionLock =
                makeShared<CCExtSessionLockManagerV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &ext_session_lock_manager_v1_interface, 1));
        else if (IFACE == wl_output_interface.name) {
            const auto POUTPUT = makeShared<COutput>();
            POUTPUT->create(POUTPUT, makeShared<CCWlOutput>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wl_output_interface, 4)), name);
            m_vOutputs.emplace_back(POUTPUT);
        } else if (IFACE == wp_cursor_shape_manager_v1_interface.name)
            g_pSeatManager->registerCursorShape(
                makeShared<CCWpCursorShapeManagerV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wp_cursor_shape_manager_v1_interface, 1)));
        else if (IFACE == wl_compositor_interface.name)
            m_sWaylandState.compositor = makeShared<CCWlCompositor>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wl_compositor_interface, 4));
        else if (IFACE == wp_fractional_scale_manager_v1_interface.name)
            m_sWaylandState.fractional =
                makeShared<CCWpFractionalScaleManagerV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wp_fractional_scale_manager_v1_interface, 1));
        else if (IFACE == wp_viewporter_interface.name)
            m_sWaylandState.viewporter = makeShared<CCWpViewporter>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wp_viewporter_interface, 1));
        else if (IFACE == hyprland_surface_manager_v1_interface.name) {
            static const auto COMPOSITORFADE = g_pConfigManager->getValue<Hyprlang::INT>("general:compositor_fade");
            if (!*COMPOSITORFADE)
                return;
            m_sWaylandState.hyprlandSurface =
                makeShared<CCHyprlandSurfaceManagerV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &hyprland_surface_manager_v1_interface, 1));
        } else if (IFACE == wp_alpha_modifier_v1_interface.name) {
            static const auto COMPOSITORFADE = g_pConfigManager->getValue<Hyprlang::INT>("general:compositor_fade");
            if (!*COMPOSITORFADE)
                return;
            m_sWaylandState.alphaModifier = makeShared<CCWpAlphaModifierV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wp_alpha_modifier_v1_interface, 1));
        } else if (IFACE == zwlr_screencopy_manager_v1_interface.name)
            m_sWaylandState.screencopy =
                makeShared<CCZwlrScreencopyManagerV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &zwlr_screencopy_manager_v1_interface, 3));
        else if (IFACE == zwlr_layer_shell_v1_interface.name)
            m_sWaylandState.layerShell = makeShared<CCZwlrLayerShellV1>(
                (wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &zwlr_layer_shell_v1_interface, std::min(version, 4U)));
        else if (IFACE == wl_shm_interface.name)
            m_sWaylandState.shm = makeShared<CCWlShm>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wl_shm_interface, 1));
        else
            return;

        Log::logger->log(Log::INFO, "   > Bound to {} v{}", IFACE, version);
    });
    m_sWaylandState.registry->setGlobalRemove([this](CCWlRegistry* r, uint32_t name) {
        Log::logger->log(Log::INFO, "  | removed iface {}", name);
        auto outputIt = std::ranges::find_if(m_vOutputs, [id = name](const auto& other) { return other->m_ID == id; });
        if (outputIt != m_vOutputs.end()) {
            g_pRenderer->removeWidgetsFor((*outputIt)->m_ID);
            m_vOutputs.erase(outputIt);
        }

        if (m_vOutputs.empty())
            eglReleaseThread();
    });

    wl_display_roundtrip(m_sWaylandState.display);

    if (!m_sWaylandState.sessionLock) {
        Log::logger->log(Log::CRIT, "Couldn't bind to ext-session-lock-v1, does your compositor support it?");
        exit(1);
    }

    if (m_sWaylandState.hyprlandSurface || m_sWaylandState.alphaModifier) {
        // Fade the live compositor scene instead of a captured desktop frame.
        // An explicit background:path=screenshot still needs its image.
        m_screencopyRequired = screencopyRequired(false);
        Log::logger->log(Log::INFO, "Compositor fade enabled: surface content and live blur share one animation");
    } else if (*g_pConfigManager->getValue<Hyprlang::INT>("general:compositor_fade"))
        Log::logger->log(Log::WARN, "Compositor fade unavailable; using the standard client-side fade");

    static const auto SCMODE = g_pConfigManager->getValue<Hyprlang::INT>("general:screencopy_mode");
    if (m_screencopyRequired && *SCMODE != 1 && m_sWaylandState.dmabufVersion) {
        if (m_sWaylandState.dmabufVersion < 4)
            Log::logger->log(Log::ERR, "cannot use linux_dmabuf with ver < 4");
        else {
            dma.linuxDmabuf = makeShared<CCZwpLinuxDmabufV1>(
                (wl_proxy*)wl_registry_bind((wl_registry*)m_sWaylandState.registry->resource(), m_sWaylandState.dmabufName, &zwp_linux_dmabuf_v1_interface, 4));
            dma.linuxDmabufFeedback = makeShared<CCZwpLinuxDmabufFeedbackV1>(dma.linuxDmabuf->sendGetDefaultFeedback());
            addDmabufListener();
        }
    }

    // Gather monitor information and dmabuf feedback, if needed.
    wl_display_roundtrip(m_sWaylandState.display);

    g_pRenderer = makeUnique<CRenderer>();

    Log::logger->log(Log::INFO, "Running on {}", m_sCurrentDesktop);

    if (m_screencopyRequired && m_standby)
        g_asyncResourceManager->reserveScreencopyFrames(); // the desktop is captured when asked to lock
    else if (m_screencopyRequired)
        g_asyncResourceManager->enqueueScreencopyFrames();
    else
        Log::logger->log(Log::INFO, "Skipping screencopy");

    // Widgets read the auth state when they are rendered. It is started once the session is locked.
    g_pAuth = makeUnique<CAuth>();

    // Creates the widgets, so their text is loaded together with the images
    createPrelockSurfaces();
    prerender();

    if (!g_pHyprlock->m_bImmediateRender)
        // Gather background resources and screencopy frames before locking the screen.
        // We need to do this because as soon as we lock the screen, workspaces frames can no longer be captured. It either won't work at all, or we will capture hyprlock itself.
        // Bypass with --immediate-render (can cause the background first rendering a solid color and missing or inaccurate screencopy frames)
        g_asyncResourceManager->gatherInitialResources(m_sWaylandState.display);

    // Now with all the resources
    prerender();
    if (m_standby)
        waitForRequest();
    // With its own fade the compositor shows the desktop until the first frame is there, no matter when that is
    if (!m_sWaylandState.alphaModifier)
        waitForFrame();

    // Failed to lock the session
    if (!acquireSessionLock()) {
        m_sLoopState.timerEvent = true;
        m_sLoopState.timerCV.notify_all();
        // Not exit(), static destructors would destroy the prerendered widgets after what they depend on
        std::fflush(nullptr);
        _exit(1);
    }

    g_pAuth->start();

    // Nothing to unlock in a greeter
    registerSignalAction(SIGUSR1, m_greeter ? SIG_IGN : handleUnlockSignal, SA_RESTART);
    registerSignalAction(SIGUSR2, handleForceUpdateSignal);
    registerSignalAction(SIGRTMIN, handlePollTerminate);

    pollfd pollfds[2];
    pollfds[0] = {
        .fd     = wl_display_get_fd(m_sWaylandState.display),
        .events = POLLIN,
    };
    if (g_dbus->m_connection) {
        pollfds[1] = {
            .fd     = g_dbus->m_connection->getEventLoopPollData().fd,
            .events = POLLIN,
        };
    }
    size_t      fdcount = g_dbus->m_connection ? 2 : 1;

    std::thread pollThr([this, &pollfds, fdcount]() {
        while (!m_bTerminate) {
            bool preparedToRead = wl_display_prepare_read(m_sWaylandState.display) == 0;

            int  events = 0;
            if (preparedToRead) {
                events = poll(pollfds, fdcount, 5000);

                if (events < 0) {
                    RASSERT(errno == EINTR, "[core] Polling fds failed with {}", errno);
                    wl_display_cancel_read(m_sWaylandState.display);
                    continue;
                }

                // The compositor is gone, as it should be
                if (m_greeterFinished && (pollfds[0].revents & POLLHUP))
                    _exit(0);

                for (size_t i = 0; i < fdcount; ++i) {
                    RASSERT(!(pollfds[i].revents & POLLHUP), "[core] Disconnected from pollfd id {}", i);
                }

                wl_display_read_events(m_sWaylandState.display);
                m_sLoopState.wlDispatched = false;
            }

            if (events > 0 || !preparedToRead) {
                Log::logger->log(Log::TRACE, "[core] got poll event");
                std::unique_lock lk(m_sLoopState.eventLoopMutex);
                m_sLoopState.event = true;
                m_sLoopState.loopCV.notify_all();

                m_sLoopState.wlDispatchCV.wait_for(lk, std::chrono::milliseconds(100), [this] { return m_sLoopState.wlDispatched; });
            }
        }
    });

    std::thread timersThr([this]() {
        while (!m_bTerminate) {
            // calc nearest thing
            m_sLoopState.timersMutex.lock();

            float least = 10000;
            for (auto& t : m_vTimers) {
                const auto TIME = std::clamp(t->leftMs(), 1.f, INFINITY);
                least           = std::min(TIME, least);
            }

            m_sLoopState.timersMutex.unlock();

            std::unique_lock lk(m_sLoopState.timerRequestMutex);
            m_sLoopState.timerCV.wait_for(lk, std::chrono::milliseconds((int)least + 1), [this] { return m_sLoopState.timerEvent; });
            m_sLoopState.timerEvent = false;

            // notify main
            std::lock_guard<std::mutex> lg2(m_sLoopState.eventLoopMutex);
            Log::logger->log(Log::TRACE, "timer thread firing");
            m_sLoopState.event = true;
            m_sLoopState.loopCV.notify_all();
        }
    });

    m_sLoopState.event = true; // let it process once
    g_pRenderer->startFadeIn();

    while (!m_bTerminate) {
        std::unique_lock lk(m_sLoopState.eventRequestMutex);
        if (!m_sLoopState.event)
            m_sLoopState.loopCV.wait_for(lk, std::chrono::milliseconds(5000), [this] { return m_sLoopState.event; });

        if (m_bTerminate)
            break;

        std::lock_guard<std::mutex> lg(m_sLoopState.eventLoopMutex);

        m_sLoopState.event = false;

        wl_display_dispatch_pending(m_sWaylandState.display);
        wl_display_flush(m_sWaylandState.display);

        m_sLoopState.wlDispatched = true;
        m_sLoopState.wlDispatchCV.notify_all();

        if (pollfds[1].revents & POLLIN /* dbus */) {
            while (g_dbus->m_connection && g_dbus->m_connection->processPendingEvent()) {
                ;
            }
        }

        processTimers();
    }

    const auto DPY = m_sWaylandState.display;

    // Wake threads so they observe m_bTerminate and exit; pending timers are dropped
    m_sLoopState.timerEvent = true;
    m_sLoopState.timerCV.notify_all();

    pthread_kill(pollThr.native_handle(), SIGRTMIN);

    if (g_pAuth)
        g_pAuth->terminate();

    // Wait for threads to exit before destroying globals to prevent
    // use-after-free in timer callbacks referencing g_asyncResourceManager
    pollThr.join();
    timersThr.join();

    // Now safe to destroy globals — no more timer callbacks can fire
    m_sWaylandState = {};
    dma             = {};

    m_vOutputs.clear();
    g_pSeatManager.reset();
    g_asyncResourceManager.reset();
    g_pRenderer.reset();
    g_pEGL.reset();

    wl_display_disconnect(DPY);

    g_dbus.reset();

    Log::logger->log(Log::INFO, "Reached the end, exiting");
}

void CHyprlock::fadeOutAndUnlock() {
    if (!m_sLockState.locked) {
        Log::logger->log(Log::INFO, "Unlock called, but not locked yet. Unlocking once it is");
        m_sLockState.unlock = true;
        return;
    }

    m_fadeOutOrTerminate = true;

    g_pRenderer->startFadeOut(true);

    renderAllOutputs();
}

void CHyprlock::finishGreeter() {
    static const auto EXITCOMMAND = g_pConfigManager->getValue<Hyprlang::STRING>("greeter:exit_command");
    m_greeterFinished             = true;
    spawnAsync(*EXITCOMMAND);
}

bool CHyprlock::isFadingOutOrTerminating() {
    return m_fadeOutOrTerminate || m_bTerminate;
}

bool CHyprlock::isTerminating() {
    return m_bTerminate;
}

bool CHyprlock::isLockAquired() {
    return m_lockAquired;
}

void CHyprlock::clearPasswordBuffer() {
    if (m_sPasswordState.passBuffer.empty())
        return;

    m_sPasswordState.passBuffer.clear();

    renderAllOutputs();
}

void CHyprlock::renderOutput(const std::string& stringPort) {
    const auto MON = std::ranges::find_if(m_vOutputs, [stringPort](const auto& other) { return other->stringPort == stringPort; });

    if (MON == m_vOutputs.end() || !*MON)
        return;

    const auto& PMONITOR = *MON;

    if (!PMONITOR->m_sessionLockSurface)
        return;

    PMONITOR->m_sessionLockSurface->render();
}

void CHyprlock::renderAllOutputs() {
    for (auto& o : m_vOutputs) {
        if (!o->m_sessionLockSurface)
            continue;

        o->m_sessionLockSurface->render();
    }
}

void CHyprlock::startKeyRepeat(xkb_keysym_t sym) {
    if (m_pKeyRepeatTimer) {
        m_pKeyRepeatTimer->cancel();
        m_pKeyRepeatTimer.reset();
    }

    if (g_pSeatManager->m_pXKBComposeState)
        xkb_compose_state_reset(g_pSeatManager->m_pXKBComposeState);

    if (m_iKeebRepeatDelay <= 0)
        return;

    m_pKeyRepeatTimer = addTimer(std::chrono::milliseconds(m_iKeebRepeatDelay), [sym](ASP<CTimer> self, void* data) { g_pHyprlock->repeatKey(sym); }, nullptr);
}

void CHyprlock::repeatKey(xkb_keysym_t sym) {
    if (m_iKeebRepeatRate <= 0)
        return;

    handleKeySym(sym, false);

    // This condition is for backspace and delete keys, but should also be ok for other keysyms since our buffer won't be empty anyways
    if (bool CONTINUE = m_sPasswordState.passBuffer.size() > 0; CONTINUE)
        m_pKeyRepeatTimer = addTimer(std::chrono::milliseconds(m_iKeebRepeatRate), [sym](ASP<CTimer> self, void* data) { g_pHyprlock->repeatKey(sym); }, nullptr);

    renderAllOutputs();
}

void CHyprlock::onKey(uint32_t key, bool down) {
    // Not only once it's locked, which can be after the fade. Keys for the lock screen come before that
    if (!m_lockAquired)
        return;

    if (down && std::chrono::system_clock::now() < m_tGraceEnds) {
        fadeOutAndUnlock();
        return;
    }

    if (down && std::ranges::find(m_vPressedKeys, key) != m_vPressedKeys.end()) {
        Log::logger->log(Log::ERR, "Invalid key down event (key already pressed?)");
        return;
    } else if (!down && std::ranges::find(m_vPressedKeys, key) == m_vPressedKeys.end()) {
        Log::logger->log(Log::ERR, "Invalid key down event (stray release event?)");
        return;
    }

    if (down)
        m_vPressedKeys.push_back(key);
    else {
        std::erase(m_vPressedKeys, key);
        if (m_pKeyRepeatTimer) {
            m_pKeyRepeatTimer->cancel();
            m_pKeyRepeatTimer.reset();
        }
    }

    if (g_pAuth->checkWaiting()) {
        renderAllOutputs();
        return;
    }

    if (down) {
        if (g_pAuth->m_bDisplayFailText)
            g_pAuth->resetDisplayFail();

        m_bCapsLock = xkb_state_mod_name_is_active(g_pSeatManager->m_pXKBState, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED);
        m_bNumLock  = xkb_state_mod_name_is_active(g_pSeatManager->m_pXKBState, XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED);
        m_bCtrl     = xkb_state_mod_name_is_active(g_pSeatManager->m_pXKBState, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE);

        const auto              SYM = xkb_state_key_get_one_sym(g_pSeatManager->m_pXKBState, key + 8);

        enum xkb_compose_status composeStatus = XKB_COMPOSE_NOTHING;
        if (g_pSeatManager->m_pXKBComposeState) {
            xkb_compose_state_feed(g_pSeatManager->m_pXKBComposeState, SYM);
            composeStatus = xkb_compose_state_get_status(g_pSeatManager->m_pXKBComposeState);
        }

        handleKeySym(SYM, composeStatus == XKB_COMPOSE_COMPOSED);

        if (SYM == XKB_KEY_BackSpace || SYM == XKB_KEY_Delete) // keys allowed to repeat
            startKeyRepeat(SYM);

    } else if (g_pSeatManager->m_pXKBComposeState && xkb_compose_state_get_status(g_pSeatManager->m_pXKBComposeState) == XKB_COMPOSE_COMPOSED)
        xkb_compose_state_reset(g_pSeatManager->m_pXKBComposeState);

    renderAllOutputs();
}

void CHyprlock::handleKeySym(xkb_keysym_t sym, bool composed) {
    const auto SYM = sym;

    if (SYM == XKB_KEY_Escape || (m_bCtrl && (SYM == XKB_KEY_u || SYM == XKB_KEY_BackSpace || SYM == XKB_KEY_a))) {
        Log::logger->log(Log::INFO, "Clearing password buffer");

        m_sPasswordState.passBuffer.clear();
    } else if (SYM == XKB_KEY_Return || SYM == XKB_KEY_KP_Enter) {
        Log::logger->log(Log::INFO, "Authenticating");

        static const auto IGNOREEMPTY = g_pConfigManager->getValue<Hyprlang::INT>("general:ignore_empty_input");

        if (m_sPasswordState.passBuffer.empty() && *IGNOREEMPTY) {
            Log::logger->log(Log::INFO, "Ignoring empty input");
            return;
        }

        g_pAuth->submitInput(m_sPasswordState.passBuffer);
    } else if (SYM == XKB_KEY_BackSpace || SYM == XKB_KEY_Delete) {
        m_sPasswordState.passBuffer.popCodepoint();
    } else if (g_pGreetd && (SYM == XKB_KEY_Up || SYM == XKB_KEY_Down)) {
        g_pGreetd->selectUser(SYM == XKB_KEY_Up ? -1 : 1);
    } else if (g_pGreetd && (SYM == XKB_KEY_Left || SYM == XKB_KEY_Right)) {
        g_pGreetd->selectSession(SYM == XKB_KEY_Left ? -1 : 1);
    } else if (SYM == XKB_KEY_Caps_Lock) {
        m_bCapsLock = !m_bCapsLock;
    } else if (SYM == XKB_KEY_Num_Lock) {
        m_bNumLock = !m_bNumLock;
    } else {
        char buf[16] = {0};
        int  len     = (composed) ? xkb_compose_state_get_utf8(g_pSeatManager->m_pXKBComposeState, buf, sizeof(buf)) /* nullbyte */ + 1 :
                                    xkb_keysym_to_utf8(SYM, buf, sizeof(buf)) /* already includes a nullbyte */;

        if (len > 1)
            m_sPasswordState.passBuffer.append(std::string_view{buf, sc<size_t>(len - 1)});
        explicit_bzero(buf, sizeof(buf));
    }
}

void CHyprlock::onClick(uint32_t button, bool down, const Vector2D& pos) {
    if (!down)
        return;

    if (!m_focusedOutput.lock())
        return;

    // TODO: add the UNLIKELY marco from Hyprland
    if (!m_focusedOutput->m_sessionLockSurface)
        return;

    const auto SCALEDPOS = pos * m_focusedOutput->m_sessionLockSurface->fractionalScale;
    const auto widgets   = g_pRenderer->getOrCreateWidgetsFor(*m_focusedOutput->m_sessionLockSurface);
    for (const auto& widget : widgets) {
        if (widget->containsPoint(SCALEDPOS))
            widget->onClick(button, down, pos);
    }
}

void CHyprlock::onHover(const Vector2D& pos) {
    if (!m_focusedOutput.lock())
        return;

    if (!m_focusedOutput->m_sessionLockSurface)
        return;

    bool       outputNeedsRedraw = false;
    bool       cursorChanged     = false;

    const auto SCALEDPOS = pos * m_focusedOutput->m_sessionLockSurface->fractionalScale;
    const auto widgets   = g_pRenderer->getOrCreateWidgetsFor(*m_focusedOutput->m_sessionLockSurface);
    for (const auto& widget : widgets) {
        const bool CONTAINSPOINT = widget->containsPoint(SCALEDPOS);
        const bool HOVERED       = widget->isHovered();

        if (CONTAINSPOINT) {
            if (!HOVERED) {
                widget->setHover(true);
                widget->onHover(pos);
                outputNeedsRedraw = true;
            }

            if (!cursorChanged)
                cursorChanged = true;

        } else if (HOVERED) {
            widget->setHover(false);
            outputNeedsRedraw = true;
        }
    }

    if (!cursorChanged)
        g_pSeatManager->m_pCursorShape->setShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);

    if (outputNeedsRedraw)
        m_focusedOutput->m_sessionLockSurface->render();
}

bool CHyprlock::dispatchUntil(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
    const auto DEADLINE = std::chrono::steady_clock::now() + timeout;

    while (!condition()) {
        if (std::chrono::steady_clock::now() >= DEADLINE)
            return false;

        wl_display_flush(m_sWaylandState.display);

        if (wl_display_prepare_read(m_sWaylandState.display) == 0) {
            pollfd pfd = {.fd = wl_display_get_fd(m_sWaylandState.display), .events = POLLIN};
            // Short timeout, finished resources are only noticed through timers
            if (poll(&pfd, 1, 2) > 0)
                wl_display_read_events(m_sWaylandState.display);
            else
                wl_display_cancel_read(m_sWaylandState.display);
        }

        if (wl_display_dispatch_pending(m_sWaylandState.display) < 0)
            return false;

        processTimers();
    }

    return true;
}

// Compositors may blank the outputs as soon as they get the lock request (sway does) until the first lock surface
// frame. That frame is slow: widgets get created, textures uploaded. So it is rendered before locking.
void CHyprlock::createPrelockSurfaces() {
    const bool FADES = m_sWaylandState.alphaModifier || (m_screencopyRequired && !m_sWaylandState.hyprlandSurface);
    if (m_bImmediateRender || !FADES || !m_sWaylandState.layerShell || !m_sWaylandState.shm)
        return;

    for (auto& o : m_vOutputs) {
        if (o->done)
            o->m_prelockSurface = makeUnique<CPrelockSurface>(o);
    }

    // Answered right away
    dispatchUntil([this] { return std::ranges::all_of(m_vOutputs, [](const auto& o) { return !o->m_prelockSurface || o->m_prelockSurface->configured; }); },
                  std::chrono::milliseconds(100));
}

void CHyprlock::prerender() {
    for (auto& o : m_vOutputs) {
        if (!o->m_prelockSurface || !o->m_prelockSurface->configured)
            continue;

        if (!o->m_sessionLockSurface)
            o->createSessionLockSurface();

        o->m_sessionLockSurface->prepare(*o->m_prelockSurface);
    }
}

// Frame callbacks come right after the compositor has rendered a frame. Locking right after one leaves the whole refresh
// interval to present the lock surfaces before the compositor renders again.
void CHyprlock::waitForFrame() {
    // An idle compositor renders the first one immediately, anywhere between two refreshes. The next one is in sync.
    for (int i = 0; i < 2; ++i) {
        for (auto& o : m_vOutputs) {
            if (o->m_prelockSurface)
                o->m_prelockSurface->requestFrame();
        }

        // Outputs that are off never send one. Locking must not depend on it.
        const bool DONE = dispatchUntil([this] { return std::ranges::none_of(m_vOutputs, [](const auto& o) { return o->m_prelockSurface && o->m_prelockSurface->framePending(); }); },
                                        std::chrono::milliseconds(50));

        if (!DONE)
            break;
    }
}

std::string CHyprlock::describeOutputs() {
    std::string desc;
    for (const auto& o : m_vOutputs) {
        desc += std::format("{} {} {}x{} {} {} {}", o->m_ID, o->stringPort, o->size.x, o->size.y, o->scale, sc<int>(o->transform), o->done);
        if (const auto& P = o->m_prelockSurface)
            desc += std::format(" {} {}x{} {}", P->configured, P->logicalSize.x, P->logicalSize.y, P->fractionalScale);
        desc += "\n";
    }
    return desc;
}

std::string CHyprlock::describeFiles() {
    auto paths = g_pConfigManager->m_configPaths;
    for (const auto& c : g_pConfigManager->getWidgetConfigs()) {
        if (c.type == "background" || c.type == "image")
            paths.emplace_back(absolutePath(std::any_cast<Hyprlang::STRING>(c.values.at("path")), ""));
    }

    std::string desc;
    for (const auto& p : paths) {
        struct stat st = {};
        if (stat(p.c_str(), &st) == 0)
            desc += std::format("{} {} {} {}.{}\n", p, st.st_ino, st.st_size, st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    }
    return desc;
}

void CHyprlock::waitForRequest() {
    const auto  PATH = Standby::socketPath(m_displayName);
    sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = {}};
    RASSERT(!PATH.empty() && PATH.size() < sizeof(addr.sun_path), "No path for the socket, is XDG_RUNTIME_DIR set?");
    std::ranges::copy(PATH, addr.sun_path);

    CFileDescriptor listener{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
    CFileDescriptor minute{timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK)};
    unlink(PATH.c_str());
    RASSERT(listener.isValid() && minute.isValid() && bind(listener.get(), rc<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(listener.get(), 4) == 0, "Couldn't listen on {}: {}",
            PATH, std::strerror(errno));

    const auto OUTPUTS = describeOutputs();

    // Started again for the new state. Until then hyprlock-client starts a hyprlock of its own.
    const auto RESTART = [&](std::string_view why) {
        Log::logger->log(Log::INFO, "Standby is outdated: {}", why);
        unlink(PATH.c_str());
        listener.reset();
        // Changes of the outputs come in groups
        dispatchUntil([] { return false; }, std::chrono::milliseconds(300));
        std::fflush(nullptr);
        _exit(0);
    };

    // The time and the date have to be right when locking, but nobody sees them until then
    const auto ARMMINUTE = [&] {
        itimerspec next       = {};
        next.it_value.tv_sec  = (time(nullptr) / 60 + 1) * 60;
        next.it_value.tv_nsec = 10000000;
        timerfd_settime(minute.get(), TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &next, nullptr);
    };
    ARMMINUTE();

    Log::logger->log(Log::INFO, "Standing by on {}", PATH);

    int client = -1;
    while (client < 0) {
        while (wl_display_prepare_read(m_sWaylandState.display) != 0) {
            wl_display_dispatch_pending(m_sWaylandState.display);
        }
        wl_display_flush(m_sWaylandState.display);

        if (describeOutputs() != OUTPUTS) {
            wl_display_cancel_read(m_sWaylandState.display);
            RESTART("outputs changed");
        }

        std::array<pollfd, 3> fds = {{
            {.fd = wl_display_get_fd(m_sWaylandState.display), .events = POLLIN, .revents = 0},
            {.fd = listener.get(), .events = POLLIN, .revents = 0},
            {.fd = minute.get(), .events = POLLIN, .revents = 0},
        }};

        // Finished resources are only noticed through timers
        const bool LOADING = g_asyncResourceManager->pending();
        const int  RET     = poll(fds.data(), fds.size(), LOADING ? 2 : -1);

        if (RET > 0 && (fds[0].revents & POLLIN))
            wl_display_read_events(m_sWaylandState.display);
        else
            wl_display_cancel_read(m_sWaylandState.display);

        if (wl_display_dispatch_pending(m_sWaylandState.display) < 0 || (RET > 0 && (fds[0].revents & (POLLHUP | POLLERR)))) {
            Log::logger->log(Log::INFO, "The compositor is gone");
            unlink(PATH.c_str());
            _exit(Standby::EXIT_NO_COMPOSITOR);
        }

        if (LOADING)
            processTimers();

        if (RET <= 0)
            continue;

        if (fds[2].revents) {
            uint64_t expirations = 0;
            // Fails when the clock was changed, the time has to be updated then too
            [[maybe_unused]] const auto LEN = read(minute.get(), &expirations, sizeof(expirations));
            ARMMINUTE();

            if (describeFiles() != m_loadedFiles)
                RESTART("config or images changed");

            // Timers that were set a minute ago would be just about to fire
            processTimers(std::chrono::seconds(5));
        }

        if (!fds[1].revents)
            continue;

        client = accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0)
            continue;

        if (describeFiles() != m_loadedFiles) {
            close(client);
            RESTART("config or images changed");
        }

        // It gave up waiting and locked on its own, maybe the session is even unlocked again
        if (send(client, &Standby::ACCEPTED, 1, MSG_NOSIGNAL) != 1) {
            close(client);
            client = -1;
        }
    }

    Log::logger->log(Log::INFO, "Asked to lock");
    notifyWhenLocked(client);
    unlink(PATH.c_str());
    startGrace();

    if (m_screencopyRequired) {
        g_asyncResourceManager->enqueueScreencopyFrames();
        g_asyncResourceManager->gatherInitialResources(m_sWaylandState.display);
    }
    prerender();
}

bool CHyprlock::acquireSessionLock() {
    Log::logger->log(Log::INFO, "Locking session");
    m_sLockState.lock = makeShared<CCExtSessionLockV1>(m_sWaylandState.sessionLock->sendLock());
    if (!m_sLockState.lock) {
        Log::logger->log(Log::ERR, "Failed to create a lock object!");
        return false;
    }

    m_sLockState.lock->setLocked([this](CCExtSessionLockV1* r) { onLockLocked(); });

    m_sLockState.lock->setFinished([this](CCExtSessionLockV1* r) { onLockFinished(); });

    // roundtrip in case the compositor sends `finished` right away
    wl_display_roundtrip(m_sWaylandState.display);

    // recieved finished right away (probably already locked)
    if (m_bTerminate)
        return false;

    m_lockAquired = true;

    // create a session lock surface for existing outputs
    for (auto& o : m_vOutputs) {
        if (!o->done)
            continue;

        if (o->m_sessionLockSurface)
            o->m_sessionLockSurface->assignLockRole();
        else
            o->createSessionLockSurface();
    }

    // Get configured and present the first frame right away
    wl_display_roundtrip(m_sWaylandState.display);

    for (auto& o : m_vOutputs) {
        o->m_prelockSurface.reset();
    }

    return true;
}

void CHyprlock::releaseSessionLock() {
    Log::logger->log(Log::INFO, "Unlocking session");

    if (m_bTerminate) {
        Log::logger->log(Log::ERR, "Unlock already happend?");
        return;
    }

    if (!m_sLockState.lock) {
        Log::logger->log(Log::ERR, "Unlock without a lock object!");
        return;
    }

    if (!m_sLockState.locked) {
        // Would be a protocol error to allow this
        Log::logger->log(Log::ERR, "Trying to unlock the session, but never recieved the locked event!");
        return;
    }

    m_sLockState.lock->sendUnlockAndDestroy();
    m_sLockState.lock = nullptr;

    Log::logger->log(Log::INFO, "Unlocked, exiting!");

    m_bTerminate        = true;
    m_sLockState.locked = false;

    wl_display_roundtrip(m_sWaylandState.display);
}

void CHyprlock::onLockLocked() {
    Log::logger->log(Log::INFO, "onLockLocked called");

    m_sLockState.locked = true;

    // In case the fade in never finishes, e.g. because the outputs are off
    if (m_lockedFd >= 0)
        addTimer(std::chrono::seconds(1), [](ASP<CTimer> self, void* data) { g_pHyprlock->notifyLocked(); }, nullptr);

    if (m_sLockState.unlock)
        fadeOutAndUnlock();
}

void CHyprlock::notifyWhenLocked(int fd) {
    m_lockedFd = fd;
}

void CHyprlock::onFadeInFinished() {
    // The last frame of it is yet to be shown
    if (m_lockedFd >= 0)
        addTimer(std::chrono::milliseconds(50), [](ASP<CTimer> self, void* data) { g_pHyprlock->notifyLocked(); }, nullptr);
}

void CHyprlock::notifyLocked() {
    if (m_lockedFd < 0 || !m_sLockState.locked)
        return;

    // Not write(), a SIGPIPE would end the lock screen if nobody waits anymore
    if (send(m_lockedFd, &Standby::LOCKED, 1, MSG_NOSIGNAL) != 1)
        Log::logger->log(Log::WARN, "Couldn't report that the session is locked");
    close(m_lockedFd);
    m_lockedFd = -1;
}

void CHyprlock::onLockFinished() {
    Log::logger->log(Log::INFO, "onLockFinished called. Seems we got yeeten. Is another lockscreen running?");

    if (!m_sLockState.lock) {
        Log::logger->log(Log::ERR, "onLockFinished without a lock object!");
        return;
    }

    if (m_sLockState.locked)
        // The `finished` event specifies that whenever the `locked` event has been recieved and the compositor sends `finished`,
        // `unlock_and_destroy` should be called by the client.
        // This does not mean the session gets unlocked! That is ultimately the responsiblity of the compositor.
        m_sLockState.lock->sendUnlockAndDestroy();
    else
        m_sLockState.lock->sendDestroy();

    m_sLockState.lock   = nullptr;
    m_sLockState.locked = false;
    m_bTerminate        = true;
}

SP<CCExtSessionLockManagerV1> CHyprlock::getSessionLockMgr() {
    return m_sWaylandState.sessionLock;
}

SP<CCExtSessionLockV1> CHyprlock::getSessionLock() {
    return m_sLockState.lock;
}

SP<CCWlCompositor> CHyprlock::getCompositor() {
    return m_sWaylandState.compositor;
}

wl_display* CHyprlock::getDisplay() {
    return m_sWaylandState.display;
}

SP<CCWpFractionalScaleManagerV1> CHyprlock::getFractionalMgr() {
    return m_sWaylandState.fractional;
}

SP<CCWpViewporter> CHyprlock::getViewporter() {
    return m_sWaylandState.viewporter;
}

SP<CCWpAlphaModifierV1> CHyprlock::getAlphaModifier() {
    return m_sWaylandState.alphaModifier;
}

SP<CCHyprlandSurfaceManagerV1> CHyprlock::getHyprlandSurfaceMgr() {
    return m_sWaylandState.hyprlandSurface;
}

size_t CHyprlock::getPasswordBufferLen() {
    return m_sPasswordState.passBuffer.size();
}

size_t CHyprlock::getPasswordBufferDisplayLen() {
    // Counts utf-8 codepoints in the buffer. A byte is counted if it does not match 0b10xxxxxx.
    return std::ranges::count_if(m_sPasswordState.passBuffer.view(), [](char c) { return (c & 0xc0) != 0x80; });
}

ASP<CTimer> CHyprlock::addTimer(const std::chrono::system_clock::duration& timeout, std::function<void(ASP<CTimer> self, void* data)> cb_, void* data, bool force) {
    std::lock_guard<std::mutex> lg(m_sLoopState.timersMutex);
    const auto                  T = m_vTimers.emplace_back(makeAtomicShared<CTimer>(timeout, cb_, data, force));
    m_sLoopState.timerEvent       = true;
    m_sLoopState.timerCV.notify_all();
    return T;
}

void CHyprlock::processTimers(std::chrono::system_clock::duration ahead) {
    // do timers
    m_sLoopState.timersMutex.lock();
    auto timerscpy = m_vTimers;
    m_sLoopState.timersMutex.unlock();

    std::vector<ASP<CTimer>> passed;

    for (auto& t : timerscpy) {
        if (t->passed(ahead) && !t->cancelled()) {
            t->call(t);
            passed.push_back(t);
        }

        if (t->cancelled())
            passed.push_back(t);
    }

    m_sLoopState.timersMutex.lock();
    std::erase_if(m_vTimers, [passed](const auto& timer) { return std::find(passed.begin(), passed.end(), timer) != passed.end(); });
    m_sLoopState.timersMutex.unlock();

    passed.clear();
}

std::vector<ASP<CTimer>> CHyprlock::getTimers() {
    return m_vTimers;
}

void CHyprlock::enqueueForceUpdateTimers() {
    addTimer(
        std::chrono::milliseconds(1),
        [](ASP<CTimer> self, void* data) {
            for (auto& t : g_pHyprlock->getTimers()) {
                if (t->canForceUpdate()) {
                    t->call(t);
                    t->cancel();
                }
            }
        },
        nullptr, false);
}

SP<CCZwlrScreencopyManagerV1> CHyprlock::getScreencopy() {
    return m_sWaylandState.screencopy;
}

SP<CCZwlrLayerShellV1> CHyprlock::getLayerShell() {
    return m_sWaylandState.layerShell;
}

SP<CCWlShm> CHyprlock::getShm() {
    return m_sWaylandState.shm;
}
