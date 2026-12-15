#include "PrelockSurface.hpp"
#include "Output.hpp"
#include "hyprlock.hpp"
#include "../helpers/Log.hpp"
#include <sys/mman.h>
#include <unistd.h>

// A single transparent pixel
static SP<CCWlBuffer> createPixel() {
    const int FD = memfd_create("hyprlock-pixel", MFD_CLOEXEC);
    if (FD < 0)
        return nullptr;

    // ftruncate zeroes it
    SP<CCWlBuffer> buffer;
    if (ftruncate(FD, 4) == 0) {
        const auto POOL = makeShared<CCWlShmPool>(g_pHyprlock->getShm()->sendCreatePool(FD, 4));
        buffer          = makeShared<CCWlBuffer>(POOL->sendCreateBuffer(0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888));
    }

    close(FD);
    return buffer;
}

CPrelockSurface::CPrelockSurface(const SP<COutput>& pOutput) : surface(makeShared<CCWlSurface>(g_pHyprlock->getCompositor()->sendCreateSurface())), buffer(createPixel()) {
    if (const auto MGR = g_pHyprlock->getFractionalMgr()) {
        fractional = makeShared<CCWpFractionalScaleV1>(MGR->sendGetFractionalScale(surface->resource()));
        fractional->setPreferredScale([this](CCWpFractionalScaleV1*, uint32_t scale) { fractionalScale = scale / 120.0; });
    }

    layerSurface = makeShared<CCZwlrLayerSurfaceV1>(
        g_pHyprlock->getLayerShell()->sendGetLayerSurface(surface->resource(), pOutput->m_wlOutput->resource(), ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "hyprlock"));

    layerSurface->setConfigure([this](CCZwlrLayerSurfaceV1* r, uint32_t serial, uint32_t width, uint32_t height) {
        r->sendAckConfigure(serial);
        logicalSize = {(double)width, (double)height};
        configured  = width > 0 && height > 0;
    });
    layerSurface->setClosed([this](CCZwlrLayerSurfaceV1* r) {
        configured = false;
        frameCallback.reset();
    });

    // All of the output, like a lock surface
    layerSurface->sendSetSize(0, 0);
    layerSurface->sendSetAnchor((zwlrLayerSurfaceV1Anchor)(ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                                           ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT));
    layerSurface->sendSetExclusiveZone(-1);

    const auto REGION = makeShared<CCWlRegion>(g_pHyprlock->getCompositor()->sendCreateRegion());
    surface->sendSetInputRegion(REGION.get());

    surface->sendCommit();
}

CPrelockSurface::~CPrelockSurface() {
    frameCallback.reset();
    layerSurface.reset();
    fractional.reset();
    surface.reset();
}

void CPrelockSurface::requestFrame() {
    if (!configured || !buffer || frameCallback)
        return;

    frameCallback = makeShared<CCWlCallback>(surface->sendFrame());
    frameCallback->setDone([this](CCWlCallback* r, uint32_t) { frameCallback.reset(); });

    surface->sendAttach(buffer.get(), 0, 0);
    surface->sendDamageBuffer(0, 0, 1, 1);
    surface->sendCommit();
}

bool CPrelockSurface::framePending() const {
    return !!frameCallback;
}
