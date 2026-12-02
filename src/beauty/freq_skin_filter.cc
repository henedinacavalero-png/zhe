// ------------------------------------------------------------------
// freq_skin_filter.cc
// ------------------------------------------------------------------
#include "beauty/freq_skin_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <cmath>

namespace {

// Single-pass GLSL 1.20 Frequency Separation Skin Retouching shader.
// STRICT Windows GLSL 1.20: NO `precision` declaration, NO identifier `active`.
const char* kFreqSkinFragmentShader = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;

    uniform float texelX;
    uniform float texelY;
    uniform float radiusScale;
    uniform float smoothAmt;
    uniform float textureKeep;
    uniform float whiteAmt;

    float lumaOf(vec3 c) {
        return dot(c, vec3(0.299, 0.587, 0.114));
    }

    // Smooth YCbCr skin probability with luma guard (protects dark glasses rims,
    // eyebrows, pupils, and blown-out whiteboard backgrounds).
    float skinProb(vec3 c) {
        float y  = lumaOf(c);
        float cb = 0.5 - 0.168736 * c.r - 0.331264 * c.g + 0.500000 * c.b;
        float cr = 0.5 + 0.500000 * c.r - 0.418688 * c.g - 0.081312 * c.b;
        float sCb = smoothstep(0.27, 0.35, cb) * (1.0 - smoothstep(0.49, 0.55, cb));
        float sCr = smoothstep(0.50, 0.54, cr) * (1.0 - smoothstep(0.69, 0.76, cr));
        float sY  = smoothstep(0.14, 0.27, y) * (1.0 - smoothstep(0.92, 0.99, y));
        return clamp(sCb * sCr * sY, 0.0, 1.0);
    }

    void main() {
        vec4 src = texture2D(inputImageTexture, textureCoordinate);
        if (smoothAmt <= 0.001 && whiteAmt <= 0.001) {
            gl_FragColor = src;
            return;
        }

        vec3 c = src.rgb;
        vec2 tpx = vec2(texelX, texelY);

        if (smoothAmt > 0.001) {
            float skin = skinProb(c);
            // Full strength on skin + gentle edge-preserving denoising floor on
            // low-contrast surfaces (keeps non-skin edges/text 100% untouched).
            float effMask = clamp(mix(0.32, 1.0, skin) * smoothAmt, 0.0, 1.0);

            // Band 1: Tight 5-tap micro-pass M (separates ultra-fine pores & hair).
            vec2 r1 = tpx * (1.25 * radiusScale);
            vec3 mSum = c * 1.6;
            float mW = 1.6;
            vec3 sA = texture2D(inputImageTexture, textureCoordinate + vec2( r1.x,  0.0)).rgb;
            vec3 sB = texture2D(inputImageTexture, textureCoordinate + vec2(-r1.x,  0.0)).rgb;
            vec3 sC = texture2D(inputImageTexture, textureCoordinate + vec2( 0.0,  r1.y)).rgb;
            vec3 sD = texture2D(inputImageTexture, textureCoordinate + vec2( 0.0, -r1.y)).rgb;
            float wA = exp(-dot(sA - c, sA - c) * 14.0);
            float wB = exp(-dot(sB - c, sB - c) * 14.0);
            float wC = exp(-dot(sC - c, sC - c) * 14.0);
            float wD = exp(-dot(sD - c, sD - c) * 14.0);
            mSum += sA * wA + sB * wB + sC * wC + sD * wD;
            mW   += wA + wB + wC + wD;
            vec3 midBand = mSum / mW;
            vec3 highFreq = c - midBand;

            // Band 2: Wide 12-tap bilateral low-pass L (2 concentric rings).
            // Smooths skin blotches/blemishes cleanly while hard edges (glasses,
            // eyelashes, whiteboard text) drop rapidly via Gaussian range weight.
            float invVar = 12.0;
            vec3 lowSum = c * 1.1;
            float lowW = 1.1;

            vec2 ring1 = tpx * (2.6 * radiusScale);
            vec2 ring2 = tpx * (5.2 * radiusScale);

            vec2 o0 = vec2( 1.0,  0.0) * ring1;
            vec2 o1 = vec2(-1.0,  0.0) * ring1;
            vec2 o2 = vec2( 0.0,  1.0) * ring1;
            vec2 o3 = vec2( 0.0, -1.0) * ring1;
            vec2 o4 = vec2( 0.707,  0.707) * ring2;
            vec2 o5 = vec2(-0.707,  0.707) * ring2;
            vec2 o6 = vec2( 0.707, -0.707) * ring2;
            vec2 o7 = vec2(-0.707, -0.707) * ring2;
            vec2 o8 = vec2( 1.0,  0.0) * ring2;
            vec2 o9 = vec2(-1.0,  0.0) * ring2;
            vec2 o10 = vec2( 0.0,  1.0) * ring2;
            vec2 o11 = vec2( 0.0, -1.0) * ring2;

            vec3 p0 = texture2D(inputImageTexture, textureCoordinate + o0).rgb;
            vec3 p1 = texture2D(inputImageTexture, textureCoordinate + o1).rgb;
            vec3 p2 = texture2D(inputImageTexture, textureCoordinate + o2).rgb;
            vec3 p3 = texture2D(inputImageTexture, textureCoordinate + o3).rgb;
            vec3 p4 = texture2D(inputImageTexture, textureCoordinate + o4).rgb;
            vec3 p5 = texture2D(inputImageTexture, textureCoordinate + o5).rgb;
            vec3 p6 = texture2D(inputImageTexture, textureCoordinate + o6).rgb;
            vec3 p7 = texture2D(inputImageTexture, textureCoordinate + o7).rgb;
            vec3 p8 = texture2D(inputImageTexture, textureCoordinate + o8).rgb;
            vec3 p9 = texture2D(inputImageTexture, textureCoordinate + o9).rgb;
            vec3 p10 = texture2D(inputImageTexture, textureCoordinate + o10).rgb;
            vec3 p11 = texture2D(inputImageTexture, textureCoordinate + o11).rgb;

            float k0  = exp(-dot(p0  - c, p0  - c) * invVar) * 0.95;
            float k1  = exp(-dot(p1  - c, p1  - c) * invVar) * 0.95;
            float k2  = exp(-dot(p2  - c, p2  - c) * invVar) * 0.95;
            float k3  = exp(-dot(p3  - c, p3  - c) * invVar) * 0.95;
            float k4  = exp(-dot(p4  - c, p4  - c) * invVar) * 0.68;
            float k5  = exp(-dot(p5  - c, p5  - c) * invVar) * 0.68;
            float k6  = exp(-dot(p6  - c, p6  - c) * invVar) * 0.68;
            float k7  = exp(-dot(p7  - c, p7  - c) * invVar) * 0.68;
            float k8  = exp(-dot(p8  - c, p8  - c) * invVar) * 0.62;
            float k9  = exp(-dot(p9  - c, p9  - c) * invVar) * 0.62;
            float k10 = exp(-dot(p10 - c, p10 - c) * invVar) * 0.62;
            float k11 = exp(-dot(p11 - c, p11 - c) * invVar) * 0.62;

            lowSum += p0*k0 + p1*k1 + p2*k2 + p3*k3 + p4*k4 + p5*k5 +
                      p6*k6 + p7*k7 + p8*k8 + p9*k9 + p10*k10 + p11*k11;
            lowW   += k0+k1+k2+k3+k4+k5+k6+k7+k8+k9+k10+k11;
            vec3 lowBand = lowSum / lowW;

            // Edge confidence: strong edges (eyelashes, glasses, whiteboard text)
            // blend smoothly back to exact original pixel -> zero halo / zero overshoot.
            float edgeMag = length(c - lowBand);
            float edgeProtect = smoothstep(0.16, 0.34, edgeMag);
            float smoothWeight = effMask * (1.0 - edgeProtect);

            // Recompose: smooth low-frequency skin + controlled natural micro-pores.
            float skinKeep = mix(0.0, 0.65, textureKeep);
            vec3 pores = clamp(highFreq, vec3(-0.035), vec3(0.035));
            vec3 recomposed = lowBand + pores * skinKeep;

            c = mix(c, clamp(recomposed, 0.0, 1.0), smoothWeight);
        }

        // Porcelain whitening: gentle midtone lift + subtle cool anti-yellow tone,
        // highlight-safe so whiteboards never blow out.
        if (whiteAmt > 0.001) {
            float y = lumaOf(c);
            float hiGuard = 1.0 - smoothstep(0.76, 0.98, y);
            // Smooth log-like lift matching natural porcelain brightening.
            float lift = whiteAmt * 0.24 * (1.0 - y * 0.65) * hiGuard;
            vec3 lifted = c + vec3(lift * 0.82, lift * 1.02, lift * 1.18);
            // Slight cool translucency in midtones (reduces dull yellow indoor tint).
            float skinW = mix(0.45, 1.0, skinProb(c));
            c = clamp(mix(c, lifted, skinW), 0.0, 1.0);
        }

        gl_FragColor = vec4(c, src.a);
    }
)";

bool Diff(float a, float b) {
    return std::fabs(a - b) > 0.001f;
}

}  // namespace

bool FreqSkinFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kFreqSkinFragmentShader);
        if (filter_) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) filter_.reset();
    return ok;
}

void FreqSkinFilter::Shutdown() {
    if (!filter_) return;
    auto f = filter_;
    filter_.reset();
    uploaded_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { f.reset(); });
}

void FreqSkinFilter::SetImageSize(int width, int height) {
    if (!filter_ || width <= 0 || height <= 0) return;
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    const float tx = 1.0f / (float)width_;
    const float ty = 1.0f / (float)height_;
    // Normalize blur radius to 1080p so 640x480 / 720p / 1080p look consistent.
    const float rScale = (float)height_ / 720.0f;
    const float clampedScale = rScale < 0.75f ? 0.75f : (rScale > 1.8f ? 1.8f : rScale);
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (!p) return;
        p->SetUniformValue("texelX", tx);
        p->SetUniformValue("texelY", ty);
        p->SetUniformValue("radiusScale", clampedScale);
    });
}

void FreqSkinFilter::SetParams(const FreqSkinParams& p) {
    if (!filter_) return;
    const bool changed = !uploaded_ || Diff(p.smooth, params_.smooth) ||
                         Diff(p.textureKeep, params_.textureKeep) || Diff(p.white, params_.white);
    if (!changed) return;
    params_ = p;
    uploaded_ = true;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("smoothAmt", params_.smooth);
        prog->SetUniformValue("textureKeep", params_.textureKeep);
        prog->SetUniformValue("whiteAmt", params_.white);
    });
}
