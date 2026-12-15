#pragma once

#include "../defines.hpp"
#include "wayland.hpp"
#include "fractional-scale-v1.hpp"
#include "wlr-layer-shell-unstable-v1.hpp"
#include "../helpers/Math.hpp"

class COutput;

// An invisible overlay used before the session is locked. It tells the size and scale a lock surface is going to get,
// and when the compositor renders a frame.
class CPrelockSurface {
  public:
    CPrelockSurface(const SP<COutput>& pOutput);
    ~CPrelockSurface();

    void     requestFrame();
    bool     framePending() const;

    bool     configured      = false;
    float    fractionalScale = 1.0;
    Vector2D logicalSize;

  private:
    SP<CCWlSurface>           surface      = nullptr;
    SP<CCWpFractionalScaleV1> fractional   = nullptr;
    SP<CCZwlrLayerSurfaceV1>  layerSurface = nullptr;
    SP<CCWlBuffer>            buffer       = nullptr;
    SP<CCWlCallback>          frameCallback = nullptr;
};
