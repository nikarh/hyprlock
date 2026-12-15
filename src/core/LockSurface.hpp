#pragma once

#include "../defines.hpp"
#include "wayland.hpp"
#include "ext-session-lock-v1.hpp"
#include "viewporter.hpp"
#include "fractional-scale-v1.hpp"
#include "hyprland-surface-v1.hpp"
#include "wlr-layer-shell-unstable-v1.hpp"
#include "../helpers/Math.hpp"
#include <wayland-egl.h>
#include <EGL/egl.h>

class COutput;
class CRenderer;

class CSessionLockSurface {
  public:
    enum eRole : uint8_t {
        ROLE_LOCK = 0,
        // Overlay shown right before locking, see CHyprlock::prerender()
        ROLE_PRERENDER,
    };

    CSessionLockSurface(const SP<COutput>& pOutput, eRole role = ROLE_LOCK);
    ~CSessionLockSurface();

    void            configure(const Vector2D& size, uint32_t serial);

    bool            readyForFrame = false;

    float           fractionalScale = 1.0;

    void            render();
    void            onCallback();
    void            onScaleUpdate();
    SP<CCWlSurface> getWlSurface();

    // Render the first frame before the session is locked, it is presented by the first configure
    void            prepare(const CSessionLockSurface& prerendered);
    // Make it a lock surface, needs the session lock
    void            assignLockRole();

    // Stop rendering on frame callbacks
    void            hold();
    bool            hasPendingFrame() const;
    uint32_t        frames() const;

  private:
    bool                          resizeEglSurface();

    WP<COutput>                   m_outputRef;
    OUTPUTID                      m_outputID = OUTPUT_INVALID;

    SP<CCWlSurface>               surface     = nullptr;
    SP<CCExtSessionLockSurfaceV1> lockSurface = nullptr;
    SP<CCZwlrLayerSurfaceV1>      layerSurface = nullptr;
    uint32_t                      serial      = 0;
    wl_egl_window*                eglWindow   = nullptr;
    Vector2D                      size;
    Vector2D                      logicalSize;
    float                         appliedScale;
    EGLSurface                    eglSurface      = nullptr;
    SP<CCWpFractionalScaleV1>     fractional      = nullptr;
    SP<CCWpViewport>              viewport        = nullptr;
    SP<CCHyprlandSurfaceV1>       hyprlandSurface = nullptr;

    bool                          needsFrame = false;
    bool                          m_hold     = false;
    bool                          m_prepared = false;

    uint32_t                      m_lastFrameTime = 0;
    uint32_t                      m_frames        = 0;

    // wayland callbacks
    SP<CCWlCallback> frameCallback = nullptr;

    friend class CRenderer;
    friend class COutput;
};
