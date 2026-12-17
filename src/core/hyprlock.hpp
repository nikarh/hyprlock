#pragma once

#include "../helpers/Secret.hpp"
#include "../defines.hpp"
#include "wayland.hpp"
#include "ext-session-lock-v1.hpp"
#include "fractional-scale-v1.hpp"
#include "wlr-screencopy-unstable-v1.hpp"
#include "alpha-modifier-v1.hpp"
#include "linux-dmabuf-v1.hpp"
#include "viewporter.hpp"
#include "hyprland-surface-v1.hpp"
#include "Output.hpp"
#include "Timer.hpp"
#include <vector>
#include <atomic>
#include <condition_variable>
#include <optional>
#include <string_view>

#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

#include <gbm.h>
#include <xf86drm.h>

struct SDMABUFModifier {
    uint32_t fourcc = 0;
    uint64_t mod    = 0;
};

class CHyprlock {
  public:
    CHyprlock(std::string_view wlDisplay, const bool immediateRender, const int gracePeriod, const bool greeter, const bool standby);
    ~CHyprlock();

    void                       run();

    void                       fadeOutAndUnlock();

    // Logged in: the compositor exits with the last frame still on the screen, for the session to take over
    void                       finishGreeter();

    bool                       isFadingOutOrTerminating();
    bool                       isTerminating();
    bool                       isLockAquired();

    // Writes to fd and closes it once the session is locked and the fade in, which starts with the desktop, is over
    void                       notifyWhenLocked(int fd);
    void                       onFadeInFinished();

    ASP<CTimer>                addTimer(const std::chrono::system_clock::duration& timeout, std::function<void(ASP<CTimer> self, void* data)> cb_, void* data, bool force = false);
    // Also calls the ones that are due in less than `ahead`
    void                             processTimers(std::chrono::system_clock::duration ahead = {});

    void                       enqueueForceUpdateTimers();

    void                       onLockLocked();
    void                       onLockFinished();

    bool                       acquireSessionLock();
    void                       releaseSessionLock();

    void                       onKey(uint32_t key, bool down);
    void                       onClick(uint32_t button, bool down, const Vector2D& pos);
    void                       onHover(const Vector2D& pos);
    void                       startKeyRepeat(xkb_keysym_t sym);
    void                       repeatKey(xkb_keysym_t sym);
    void                       handleKeySym(xkb_keysym_t sym, bool compose);
    void                       onPasswordCheckTimer();
    void                       clearPasswordBuffer();
    bool                       passwordCheckWaiting();
    std::optional<std::string> passwordLastFailReason();

    void                       renderOutput(const std::string& stringPort);
    void                       renderAllOutputs();

    size_t                     getPasswordBufferLen();
    size_t                     getPasswordBufferDisplayLen();

    SP<CCExtSessionLockManagerV1>    getSessionLockMgr();
    SP<CCExtSessionLockV1>           getSessionLock();
    SP<CCWlCompositor>               getCompositor();
    wl_display*                      getDisplay();
    SP<CCWpFractionalScaleManagerV1> getFractionalMgr();
    SP<CCWpViewporter>               getViewporter();
    SP<CCHyprlandSurfaceManagerV1>   getHyprlandSurfaceMgr();
    SP<CCWpAlphaModifierV1>          getAlphaModifier();
    SP<CCZwlrScreencopyManagerV1>    getScreencopy();
    SP<CCZwlrLayerShellV1>           getLayerShell();
    SP<CCWlShm>                      getShm();

    int32_t                          m_iKeebRepeatRate  = 25;
    int32_t                          m_iKeebRepeatDelay = 600;

    xkb_layout_index_t               m_uiActiveLayout = 0;

    bool                             m_bCapsLock = false;
    bool                             m_bNumLock  = false;
    bool                             m_bCtrl     = false;

    bool                             m_bImmediateRender   = false;
    bool                             m_greeter            = false;
    bool                             m_screencopyRequired = false;
    bool                             m_standby            = false;

    // Empty for the one from the environment
    std::string                      m_displayName = "";

    std::string                      m_sCurrentDesktop = "";

    //
    void                                  startGrace();
    int                                   m_graceSeconds = 0;
    std::chrono::system_clock::time_point m_tGraceEnds;
    Vector2D                              m_vLastEnterCoords = {};
    WP<COutput>                           m_focusedOutput;

    Vector2D                              m_vMouseLocation = {};

    ASP<CTimer>                           m_pKeyRepeatTimer = nullptr;

    std::vector<SP<COutput>>              m_vOutputs;
    std::vector<ASP<CTimer>>              getTimers();

    struct {
        SP<CCZwpLinuxDmabufV1>         linuxDmabuf         = nullptr;
        SP<CCZwpLinuxDmabufFeedbackV1> linuxDmabufFeedback = nullptr;

        gbm_bo*                        gbm       = nullptr;
        gbm_device*                    gbmDevice = nullptr;

        void*                          formatTable     = nullptr;
        size_t                         formatTableSize = 0;
        bool                           deviceUsed      = false;

        std::vector<SDMABUFModifier>   dmabufMods;
    } dma;
    gbm_device* createGBMDevice(drmDevice* dev);

    void        addDmabufListener();
    void        removeDmabufListener();

  private:
    void             createPrelockSurfaces();
    void             prerender();
    void             waitForFrame();

    // --standby: everything is loaded and drawn, returns when hyprlock-client asks to lock. Exits when what was loaded is
    // outdated, to be started again.
    void waitForRequest();
    // What the surfaces and the widgets were created for
    std::string describeOutputs();
    std::string describeFiles();
    std::string m_loadedFiles;
    // Dispatches wayland events and timers until the condition holds. Returns false on a timeout.
    bool             dispatchUntil(const std::function<bool()>& condition, std::chrono::milliseconds timeout);

    bool             m_lockAquired        = false;
    int              m_lockedFd           = -1;
    void             notifyLocked();
    std::atomic_bool m_fadeOutOrTerminate = false;
    std::atomic_bool m_bTerminate         = false;
    std::atomic_bool m_greeterFinished    = false;

    struct {
        wl_display*                      display         = nullptr;
        SP<CCWlRegistry>                 registry        = nullptr;
        SP<CCExtSessionLockManagerV1>    sessionLock     = nullptr;
        SP<CCWlCompositor>               compositor      = nullptr;
        SP<CCWpFractionalScaleManagerV1> fractional      = nullptr;
        SP<CCWpViewporter>               viewporter      = nullptr;
        SP<CCHyprlandSurfaceManagerV1>   hyprlandSurface = nullptr;
        SP<CCWpAlphaModifierV1>          alphaModifier   = nullptr;
        SP<CCZwlrScreencopyManagerV1>    screencopy      = nullptr;
        SP<CCZwlrLayerShellV1>           layerShell      = nullptr;
        SP<CCWlShm>                      shm             = nullptr;
        uint32_t                         dmabufName      = 0;
        uint32_t                         dmabufVersion   = 0;
    } m_sWaylandState;

    struct {
        SP<CCExtSessionLockV1> lock   = nullptr;
        bool                   locked = false;
        bool                   unlock = false; // as soon as it's locked
    } m_sLockState;

    struct {
        CSecret passBuffer;
        size_t      failedAttempts  = 0;
        bool        displayFailText = false;
    } m_sPasswordState;

    struct {
        std::mutex              timersMutex;
        std::mutex              eventRequestMutex;
        std::mutex              eventLoopMutex;
        std::condition_variable loopCV;
        bool                    event = false;

        std::condition_variable wlDispatchCV;
        bool                    wlDispatched = false;

        std::condition_variable timerCV;
        std::mutex              timerRequestMutex;
        bool                    timerEvent = false;
    } m_sLoopState;

    std::vector<ASP<CTimer>> m_vTimers;

    std::vector<uint32_t>    m_vPressedKeys;
};

inline UP<CHyprlock> g_pHyprlock;
