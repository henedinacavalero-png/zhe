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
    uniform float portrait916;
    uniform float swapRB;

    vec4 sampleIn(vec2 coord) {
        vec4 s = texture2D(inputImageTexture, coord);
        return (swapRB > 0.5) ? s.bgra : s;
    }

    void main() {
        vec2 outUv = textureCoordinate;

        // 9:16 vertical portrait framing inside 16:9 canvas (width = 81/256 ≈ 0.3164).
        if (portrait916 > 0.5) {
            if (outUv.x < 0.3418 || outUv.x > 0.6582) {
                gl_FragColor = vec4(0.067, 0.075, 0.094, 1.0);
                return;
            }
        } else if (crop43 > 0.5) {
            // 4:3 broadcast framing inside 16:9 canvas (0.75 width centred).
            if (outUv.x < 0.125 || outUv.x > 0.875) {
                gl_FragColor = vec4(0.067, 0.075, 0.094, 1.0);
                return;
            }
        }

        // Fast exact identity passthrough when no transform is active.
        if (zoom <= 1.001 && mirror < 0.5 && flipV < 0.5 && rotation == 0) {
            gl_FragColor = sampleIn(outUv);
            return;
        }

        vec2 uv = outUv;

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
                gl_FragColor = vec4(0.067, 0.075, 0.094, 1.0);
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
                         p.crop43 != params_.crop43 || p.portrait916 != params_.portrait916 ||
                         p.swapRB != params_.swapRB;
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
        prog->SetUniformValue("portrait916", params_.portrait916 ? 1.0f : 0.0f);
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
    x = sx;
    y = sy;
}
