#include "LockSurface.hpp"
#include "hyprlock.hpp"
#include "Egl.hpp"
#include "../config/ConfigManager.hpp"
#include "../core/AnimationManager.hpp"
#include "../helpers/Log.hpp"
#include "../renderer/Renderer.hpp"
#include <GLES3/gl32.h>

CSessionLockSurface::~CSessionLockSurface() {
    if (frameCallback)
        frameCallback.reset();

    if (eglSurface)
        eglDestroySurface(g_pEGL->eglDisplay, eglSurface);

    if (eglWindow)
        wl_egl_window_destroy(eglWindow);
}

CSessionLockSurface::CSessionLockSurface(const SP<COutput>& pOutput, eRole role) :
    m_outputRef(pOutput), m_outputID(pOutput->m_ID), surface(makeShared<CCWlSurface>(g_pHyprlock->getCompositor()->sendCreateSurface())) {
    RASSERT(surface, "Couldn't create wl_surface");

    if (const auto manager = g_pHyprlock->getHyprlandSurfaceMgr())
        hyprlandSurface = makeShared<CCHyprlandSurfaceV1>(manager->sendGetHyprlandSurface(surface->resource()));

    static const auto FRACTIONALSCALING = g_pConfigManager->getValue<Hyprlang::INT>("general:fractional_scaling");
    const auto        ENABLE_FSV1       = *FRACTIONALSCALING == 1 || /* auto enable */ (*FRACTIONALSCALING == 2);
    const auto        PFRACTIONALMGR    = g_pHyprlock->getFractionalMgr();
    const auto        PVIEWPORTER       = g_pHyprlock->getViewporter();

    if (ENABLE_FSV1 && PFRACTIONALMGR && PVIEWPORTER) {
        fractional = makeShared<CCWpFractionalScaleV1>(PFRACTIONALMGR->sendGetFractionalScale(surface->resource()));

        fractional->setPreferredScale([this](CCWpFractionalScaleV1*, uint32_t scale) {
            const bool SAMESCALE = fractionalScale == scale / 120.0;
            fractionalScale      = scale / 120.0;

            Log::logger->log(Log::INFO, "Got fractional scale: {:.1f}%", fractionalScale * 100.F);

            if (!SAMESCALE && readyForFrame)
                onScaleUpdate();
        });

        viewport = makeShared<CCWpViewport>(PVIEWPORTER->sendGetViewport(surface->resource()));
    }

    if (!PFRACTIONALMGR)
        Log::logger->log(Log::INFO, "No fractional-scale support! Oops, won't be able to scale!");
    if (!PVIEWPORTER)
        Log::logger->log(Log::INFO, "No viewporter support! Oops, won't be able to scale!");

    if (role == ROLE_PRERENDER) {
        layerSurface = makeShared<CCZwlrLayerSurfaceV1>(
            g_pHyprlock->getLayerShell()->sendGetLayerSurface(surface->resource(), pOutput->m_wlOutput->resource(), ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "hyprlock"));
        RASSERT(layerSurface, "Couldn't create zwlr_layer_surface_v1");

        layerSurface->setConfigure([this](CCZwlrLayerSurfaceV1* r, uint32_t serial, uint32_t width, uint32_t height) { configure({(double)width, (double)height}, serial); });
        layerSurface->setClosed([this](CCZwlrLayerSurfaceV1* r) {
            readyForFrame = false;
            m_hold        = true;
            frameCallback.reset();
        });

        layerSurface->sendSetSize(0, 0);
        layerSurface->sendSetAnchor((zwlrLayerSurfaceV1Anchor)(ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                                               ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT));
        layerSurface->sendSetExclusiveZone(-1);

        // Input goes to whatever is below until the session is locked
        const auto REGION = makeShared<CCWlRegion>(g_pHyprlock->getCompositor()->sendCreateRegion());
        surface->sendSetInputRegion(REGION.get());

        surface->sendCommit();
        return;
    }

    if (g_pHyprlock->getSessionLock())
        assignLockRole();
}

void CSessionLockSurface::assignLockRole() {
    const auto POUTPUT = m_outputRef.lock();

    lockSurface = makeShared<CCExtSessionLockSurfaceV1>(g_pHyprlock->getSessionLock()->sendGetLockSurface(surface->resource(), POUTPUT->m_wlOutput->resource()));
    RASSERT(lockSurface, "Couldn't create ext_session_lock_surface_v1");

    lockSurface->setConfigure([this](CCExtSessionLockSurfaceV1* r, uint32_t serial, uint32_t width, uint32_t height) { configure({(double)width, (double)height}, serial); });
}

void CSessionLockSurface::prepare(const CSessionLockSurface& prerendered) {
    fractionalScale = prerendered.fractionalScale;
    appliedScale    = fractionalScale;
    logicalSize     = prerendered.logicalSize;
    size            = prerendered.size;

    if (!resizeEglSurface())
        return;

    g_pRenderer->renderLock(*this);
    glFlush();
    m_prepared = true;
}

bool CSessionLockSurface::resizeEglSurface() {
    if (eglWindow && eglSurface) {
        Log::logger->log(Log::INFO, "Resizing existing eglWindow");
        wl_egl_window_resize(eglWindow, size.x, size.y, 0, 0);
        return true;
    }

    if (eglWindow)
        wl_egl_window_destroy(eglWindow);

    eglWindow = wl_egl_window_create((wl_surface*)surface->resource(), size.x, size.y);
    if (!eglWindow) {
        // Only fails when unable to allocate the wl_egl_window structure or size x or y is <= 0.
        Log::logger->log(Log::WARN, "Failed to create wayland egl window (size {}x{}), waiting for valid configure", size.x, size.y);
        return false;
    }

    if (eglSurface)
        eglDestroySurface(g_pEGL->eglDisplay, eglSurface);

    eglSurface = g_pEGL->createPlatformWindowSurfaceEXT(eglWindow);
    if (eglSurface == EGL_NO_SURFACE)
        return false;

    // When wayland frame callbacks are used directly, eglSwapInterval should be 0,
    // otherwise eglSwapBuffers may block under some circumstances.
    g_pEGL->makeCurrent(eglSurface);
    eglSwapInterval(g_pEGL->eglDisplay, 0);
    return true;
}

void CSessionLockSurface::configure(const Vector2D& size_, uint32_t serial_) {
    Log::logger->log(Log::INFO, "configure with serial {}", serial_);

    const bool SAMESERIAL = serial == serial_;
    const bool SAMESIZE   = logicalSize == size_;
    const bool SAMESCALE  = appliedScale == fractionalScale;

    const auto POUTPUT = m_outputRef.lock();

    serial       = serial_;
    logicalSize  = size_;
    appliedScale = fractionalScale;

    if (!SAMESERIAL) {
        if (layerSurface)
            layerSurface->sendAckConfigure(serial);
        else
            lockSurface->sendAckConfigure(serial);
    }

    if (size_.x <= 0 || size_.y <= 0) {
        Log::logger->log(Log::WARN, "output {} configure with zero size, waiting for valid configure", m_outputID);
        readyForFrame = false;
        return;
    }

    if (fractional) {
        size = (size_ * fractionalScale).floor();
        viewport->sendSetDestination(logicalSize.x, logicalSize.y);
        surface->sendSetBufferScale(1);
    } else {
        size = size_ * POUTPUT->scale;
        surface->sendSetBufferScale(POUTPUT->scale);
    }

    Log::logger->log(Log::INFO, "Configuring surface for logical {} and pixel {}", logicalSize, size);

    surface->sendDamageBuffer(0, 0, 0xFFFF, 0xFFFF);

    if (!resizeEglSurface()) {
        readyForFrame = false;
        return;
    }

    // The prepared frame and the widgets have the wrong size
    if (m_prepared && !(SAMESIZE && SAMESCALE))
        m_prepared = false;

    if ((readyForFrame || lockSurface) && !(SAMESIZE && SAMESCALE)) {
        Log::logger->log(Log::INFO, "output {} changed, reloading widgets!", POUTPUT->stringPort);
        g_pRenderer->reconfigureWidgetsFor(POUTPUT->m_ID);
    }

    readyForFrame = true;

    render();
}

void CSessionLockSurface::onScaleUpdate() {
    configure(logicalSize, serial);
}

void CSessionLockSurface::render() {
    if (frameCallback || !readyForFrame) {
        needsFrame = true;
        return;
    }

    g_pAnimationManager->tick();
    CRenderer::SRenderFeedback feedback = {.needsFrame = true};
    if (m_prepared) {
        m_prepared = false;
        g_pEGL->makeCurrent(eglSurface);
    } else
        feedback = g_pRenderer->renderLock(*this);

    frameCallback = makeShared<CCWlCallback>(surface->sendFrame());
    frameCallback->setDone([this](CCWlCallback* r, uint32_t frameTime) {
        if (g_pHyprlock->isTerminating())
            return;

        if (Log::logger->verbose()) {
            const auto POUTPUT = m_outputRef.lock();
            Log::logger->log(Log::TRACE, "[{}] frame {}, Current fps: {:.2f}", POUTPUT->stringPort, m_frames, 1000.f / (frameTime - m_lastFrameTime));
        }

        m_lastFrameTime = frameTime;

        m_frames++;

        onCallback();
    });

    if (!g_pEGL->swapBuffers(eglSurface)) {
        frameCallback.reset();
        needsFrame = true;
        return;
    }

    needsFrame = feedback.needsFrame || g_pAnimationManager->shouldTickForNext();
}

void CSessionLockSurface::onCallback() {
    frameCallback.reset();

    if (needsFrame && !m_hold && !g_pHyprlock->isTerminating() && g_pEGL) {
        needsFrame = false;
        render();
    }
}

SP<CCWlSurface> CSessionLockSurface::getWlSurface() {
    return surface;
}

void CSessionLockSurface::hold() {
    m_hold = true;
}

bool CSessionLockSurface::hasPendingFrame() const {
    return !!frameCallback;
}

uint32_t CSessionLockSurface::frames() const {
    return m_frames;
}
