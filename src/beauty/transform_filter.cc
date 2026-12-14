// ------------------------------------------------------------------
// transform_filter.cc
// ------------------------------------------------------------------
#include "beauty/transform_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <cmath>

namespace {

// Single-pass GLSL 1.20 (no `precision` declaration!).
const char* kTransformFragmentShader = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;

    uniform float aspect;
    uniform float zoom;
    uniform float panX;
    uniform float panY;
    uniform float mirror;
    uniform float flipV;
    uniform int rotation;
    uniform float crop43;
    uniform float cropL;
    uniform float cropR;
    uniform float cropT;
    uniform float cropB;
    uniform float canvasScale;
    uniform float canvasOffX;
    uniform float canvasOffY;
    uniform float swapRB;

    vec4 sampleIn(vec2 coord) {
        vec4 s = texture2D(inputImageTexture, coord);
        return (swapRB > 0.5) ? s.bgra : s;
    }

    void main() {
        vec2 outUv = textureCoordinate;

        // ---- free crop + canvas placement (v5.5) --------------------------
        // The cropped picture is drawn as a rectangle (dstSize) centred at
        // (0.5+canvasOffX, 0.5+canvasOffY); everything outside is pure black.
        // Output dimensions equal source dimensions, so scaling both axes by
        // the same normalised amount never stretches the image.
        float srcW = 1.0 - cropL - cropR;
        float srcH = 1.0 - cropT - cropB;
        vec2 dstSize = vec2(srcW, srcH) * canvasScale;
        vec2 dstMin = vec2(0.5 + canvasOffX, 0.5 + canvasOffY) - dstSize * 0.5;

        bool frameIdentity = (cropL + cropR + cropT + cropB) < 0.0005 &&
                             abs(canvasScale - 1.0) < 0.001 &&
                             abs(canvasOffX) < 0.0005 && abs(canvasOffY) < 0.0005;

        vec2 uv = outUv;
        if (!frameIdentity) {
            if (outUv.x < dstMin.x || outUv.x > dstMin.x + dstSize.x ||
                outUv.y < dstMin.y || outUv.y > dstMin.y + dstSize.y) {
                gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
                return;
            }
            // Canvas -> cropped source region.
            uv = vec2(cropL, cropT) +
                 (outUv - dstMin) / dstSize * vec2(srcW, srcH);
        }

        // Note: 4:3 classroom framing is now performed as a true lossless
        // resolution crop (e.g. 1920x1080 -> 1440x1080) in BeautyEngine::Process
        // so downstream apps receive clean 4:3 frames with zero black bars.
        // Keep the `crop43` uniform reference intact for GLSL compatibility.
        if (crop43 < -999.0) {
            gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }

        // Fast exact identity passthrough when no transform is active.
        if (frameIdentity && zoom <= 1.001 && mirror < 0.5 && flipV < 0.5 && rotation == 0) {
            gl_FragColor = sampleIn(uv);
            return;
        }

        // 1. Zoom & pan (inverse map: output -> source). Clamped inside [0,1]
        //    so zooming/panning never exposes black borders.
        float z = max(zoom, 1.0);
        if (z > 1.001) {
            float invZ = 1.0 / z;
            float maxShift = 0.5 * (1.0 - invZ);
            vec2 centre = vec2(0.5 + panX * maxShift, 0.5 + panY * maxShift);
            uv = (uv - vec2(0.5)) * invZ + centre;
        }

        // 2. Mirror & vertical flip.
        if (mirror > 0.5) uv.x = 1.0 - uv.x;
        if (flipV > 0.5) uv.y = 1.0 - uv.y;

        // 3. Discrete 90 / 180 / 270 degree rotation (aspect-correct for 90/270).
        if (rotation == 2) {
            uv = vec2(1.0 - uv.x, 1.0 - uv.y);
        } else if (rotation == 1 || rotation == 3) {
            vec2 d = uv - vec2(0.5);
            // Convert to square space, rotate, convert back.
            d.x *= aspect;
            vec2 r = (rotation == 1) ? vec2(d.y, -d.x) : vec2(-d.y, d.x);
            // Fit rotated frame cleanly inside output height.
            r *= aspect;
            r.x /= aspect;
            uv = r + vec2(0.5);
            if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
                gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
                return;
            }
        }

        gl_FragColor = sampleIn(clamp(uv, vec2(0.0), vec2(1.0)));
    }
)";

bool Diff(float a, float b) {
    return std::fabs(a - b) > 0.001f;
}

}  // namespace

bool TransformFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kTransformFragmentShader);
        if (filter_) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) filter_.reset();
    return ok;
}

void TransformFilter::Shutdown() {
    if (!filter_) return;
    auto f = filter_;
    filter_.reset();
    uploaded_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { f.reset(); });
}

void TransformFilter::SetImageSize(int width, int height) {
    if (!filter_ || width <= 0 || height <= 0) return;
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    const float aspect = (float)width_ / (float)height_;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (p) p->SetUniformValue("aspect", aspect);
    });
}

void TransformFilter::SetParams(const TransformParams& p) {
    if (!filter_) return;
    const bool changed = !uploaded_ || Diff(p.zoom, params_.zoom) || Diff(p.panX, params_.panX) ||
                         Diff(p.panY, params_.panY) || p.mirror != params_.mirror ||
                         p.flipV != params_.flipV || p.rotation != params_.rotation ||
                         p.crop43 != params_.crop43 || p.swapRB != params_.swapRB ||
                         Diff(p.cropL, params_.cropL) || Diff(p.cropR, params_.cropR) ||
                         Diff(p.cropT, params_.cropT) || Diff(p.cropB, params_.cropB) ||
                         Diff(p.canvasScale, params_.canvasScale) ||
                         Diff(p.canvasOffX, params_.canvasOffX) ||
                         Diff(p.canvasOffY, params_.canvasOffY);
    if (!changed) return;

    params_ = p;
    uploaded_ = true;

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("zoom", params_.zoom < 1.0f ? 1.0f : params_.zoom);
        prog->SetUniformValue("panX", params_.panX);
        prog->SetUniformValue("panY", params_.panY);
        prog->SetUniformValue("mirror", params_.mirror ? 1.0f : 0.0f);
        prog->SetUniformValue("flipV", params_.flipV ? 1.0f : 0.0f);
        prog->SetUniformValue("rotation", params_.rotation & 3);
        prog->SetUniformValue("crop43", params_.crop43 ? 1.0f : 0.0f);
        prog->SetUniformValue("cropL", params_.cropL);
        prog->SetUniformValue("cropR", params_.cropR);
        prog->SetUniformValue("cropT", params_.cropT);
        prog->SetUniformValue("cropB", params_.cropB);
        prog->SetUniformValue("canvasScale", params_.canvasScale);
        prog->SetUniformValue("canvasOffX", params_.canvasOffX);
        prog->SetUniformValue("canvasOffY", params_.canvasOffY);
        prog->SetUniformValue("swapRB", params_.swapRB ? 1.0f : 0.0f);
    });
}

void TransformFilter::MapPointForward(const TransformParams& p, float aspect, float& x, float& y) {
    // Inverse of the fragment shader's output->source mapping (source -> output).
    float sx = x, sy = y;
    const int rot = p.rotation & 3;
    if (rot == 2) {
        sx = 1.0f - sx;
        sy = 1.0f - sy;
    } else if (rot == 1 || rot == 3) {
        float dx = sx - 0.5f;
        float dy = sy - 0.5f;
        // Undo: r = rot(d_sq) * aspect -> d_sq = invRot(r / aspect)
        float rx = dx;
        float ry = dy / (aspect > 0.01f ? aspect : 1.0f);
        float ox = (rot == 1) ? -ry : ry;
        float oy = (rot == 1) ? rx : -rx;
        sx = ox / (aspect > 0.01f ? aspect : 1.0f) + 0.5f;
        sy = oy + 0.5f;
    }
    if (p.flipV) sy = 1.0f - sy;
    if (p.mirror) sx = 1.0f - sx;
    const float z = p.zoom < 1.0f ? 1.0f : p.zoom;
    if (z > 1.001f) {
        const float invZ = 1.0f / z;
        const float maxShift = 0.5f * (1.0f - invZ);
        const float cx = 0.5f + p.panX * maxShift;
        const float cy = 0.5f + p.panY * maxShift;
        sx = (sx - cx) * z + 0.5f;
        sy = (sy - cy) * z + 0.5f;
    }

    // Free crop + canvas placement: map the pre-crop output point into the
    // cropped destination rectangle, so landmarks (and therefore the sculpt /
    // FaceGate / makeup / sticker passes) stay pixel-aligned after any crop,
    // scale-down or drag to a corner.
    if (!p.FrameIdentity()) {
        const float srcW = 1.0f - p.cropL - p.cropR;
        const float srcH = 1.0f - p.cropT - p.cropB;
        const float s = p.canvasScale;
        if (srcW > 0.0001f && srcH > 0.0001f) {
            const float u = (sx - p.cropL) / srcW;  // 0..1 inside the crop
            const float v = (sy - p.cropT) / srcH;
            const float dw = srcW * s;
            const float dh = srcH * s;
            sx = (0.5f + p.canvasOffX) - 0.5f * dw + u * dw;
            sy = (0.5f + p.canvasOffY) - 0.5f * dh + v * dh;
        }
    }

    x = sx;
    y = sy;
}
