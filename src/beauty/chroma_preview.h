#pragma once

#include "chroma_sampling.h"
#include "transform_filter.h"

namespace chroma {
// Freeze the geometry of the frame actually shown, not the next UI settings.
// TransformFilter is affine with quarter turns. Project the raw unit square,
// intersect with the placed crop and viewport, then invert the same basis.
struct Preview {
    float left = 0, top = 0, right = 0, bottom = 0;
    float x0 = 0, y0 = 0, ax = 0, ay = 0, bx = 0, by = 0;

    Preview() = default;
    Preview(const TransformParams& p, int w, int h, int origin, int viewWidth, bool portrait) {
        if (w <= 0 || h <= 0 || viewWidth <= 0 || viewWidth > w) return;
        if (viewWidth == w) origin = 0;
        auto output = [&](float& x, float& y) {
            x = (x*w - origin) / viewWidth;
            if (portrait) { const float tmp = x; x = y; y = 1 - tmp; }
        };
        auto project = [&](float x, float y, float& u, float& v) {
            TransformFilter::MapPointForward(p, float(w)/h, x, y);
            output(x, y);
            u = x; v = y;
        };
        project(0, 0, x0, y0);
        project(1, 0, ax, ay);
        project(0, 1, bx, by);
        ax -= x0; ay -= y0; bx -= x0; by -= y0;
        float l = 0, r = 1, t = 0, b = 1;
        if (!p.FrameIdentity()) {
            const float dx = (1 - p.cropL - p.cropR)*p.canvasScale*0.5f;
            const float dy = (1 - p.cropT - p.cropB)*p.canvasScale*0.5f;
            l = 0.5f+p.canvasOffX-dx; r = l+2*dx;
            t = 0.5f+p.canvasOffY-dy; b = t+2*dy;
        }
        output(l, t); output(r, b);
        const float x1 = x0+ax+bx, y1 = y0+ay+by;
        left = std::max({0.f, std::min(l,r), std::min(x0,x1)});
        top = std::max({0.f, std::min(t,b), std::min(y0,y1)});
        right = std::min({1.f, std::max(l,r), std::max(x0,x1)});
        bottom = std::min({1.f, std::max(t,b), std::max(y0,y1)});
    }
    bool operator()(float u, float v, float& x, float& y) const {
        const float det = ax*by-ay*bx;
        if (!(left < right && top < bottom && u >= left && u <= right && v >= top &&
              v <= bottom && std::fabs(det) > 1e-8f)) return false;
        x = std::clamp(((u-x0)*by-(v-y0)*bx)/det, 0.f, 1.f);
        y = std::clamp(((v-y0)*ax-(u-x0)*ay)/det, 0.f, 1.f);
        return true;
    }
    Result Pick(const Frame& frame, bool automatic, float u, float v) const {
        if (automatic) return AutoSample(frame, left, top, right, bottom, *this);
        float x, y;
        return (*this)(u, v, x, y) ? SamplePatch(frame, x, y) : Result{};
    }
};
}  // namespace chroma
