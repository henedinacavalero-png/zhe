// ------------------------------------------------------------------
// chroma_key_filter.cc
// ------------------------------------------------------------------
#include "beauty/chroma_key_filter.h"
#include "beauty/gl_fast_ops.h"
#include "beauty/chroma_preview.h"
#include "face/face_tracker.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"
#include "log.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

const SolidBgPreset& GetSolidBgPreset(int index) {
    static const SolidBgPreset kPresets[kSolidBgCount] = {
        {"演播柔灰", 0.88f, 0.90f, 0.92f},
        {"纯净白板", 0.96f, 0.97f, 0.98f},
        {"演播深蓝", 0.14f, 0.22f, 0.36f},
        {"温暖米白", 0.95f, 0.92f, 0.87f},
        {"暗灰演播", 0.18f, 0.18f, 0.19f},
    };
    if (index < 0 || index >= kSolidBgCount) return kPresets[0];
    return kPresets[index];
}

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

bool HasImageExt(const std::wstring& name) {
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (wchar_t& c : ext) c = (wchar_t)towlower(c);
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp";
}

// Decodes PNG / JPG / BMP via Windows WIC into top-down RGBA8.
bool DecodeImageWicRgba(const std::string& utf8Path, std::vector<uint8_t>& outRgba, int& outW,
                        int& outH) {
    const std::wstring wpath = Utf8ToWide(utf8Path);
    if (wpath.empty()) return false;

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = SUCCEEDED(hrCo);

    bool ok = false;
    {
        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        ComPtr<IWICBitmapDecoder> decoder;
        if (SUCCEEDED(hr)) {
            hr = factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &decoder);
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);

        UINT w = 0, h = 0;
        if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
        if (SUCCEEDED(hr) && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
            // Cap virtual background decode at 1280x720 (aspect-preserved Fant scaler):
            // saves ~15 MB CPU+GPU+GL shadow memory per background image with zero
            // visible loss on studio backdrops.
            ComPtr<IWICBitmapSource> src = frame;
            UINT dstW = w, dstH = h;
            constexpr UINT kMaxBgW = 1280, kMaxBgH = 720;
            if (w > kMaxBgW || h > kMaxBgH) {
                const double s = std::min((double)kMaxBgW / (double)w, (double)kMaxBgH / (double)h);
                dstW = std::max(1u, (UINT)std::lround((double)w * s));
                dstH = std::max(1u, (UINT)std::lround((double)h * s));
                ComPtr<IWICBitmapScaler> scaler;
                if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                    SUCCEEDED(scaler->Initialize(src.Get(), dstW, dstH,
                                                 WICBitmapInterpolationModeFant))) {
                    src = scaler;
                } else {
                    dstW = w;
                    dstH = h;
                }
            }
            ComPtr<IWICFormatConverter> conv;
            hr = factory->CreateFormatConverter(&conv);
            if (SUCCEEDED(hr)) {
                hr = conv->Initialize(src.Get(), GUID_WICPixelFormat32bppRGBA,
                                      WICBitmapDitherTypeNone, nullptr, 0.0,
                                      WICBitmapPaletteTypeCustom);
            }
            if (SUCCEEDED(hr)) {
                const UINT stride = dstW * 4;
                outRgba.resize((size_t)stride * dstH);
                hr = conv->CopyPixels(nullptr, stride, (UINT)outRgba.size(), outRgba.data());
                if (SUCCEEDED(hr)) {
                    outW = (int)dstW;
                    outH = (int)dstH;
                    ok = true;
                }
            }
        }
    }
    if (didInit) CoUninitialize();
    return ok;
}

const char* kPassthroughFrag = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    void main() {
        gl_FragColor = texture2D(inputImageTexture, textureCoordinate);
    }
)";

#include "chroma_edges.inc"

// 4-input GLSL 1.20 Smart Matting shader (NEVER write `precision` or `active`!).
// Slot 0 = inputImageTexture  (live 1080p transformed camera frame)
// Slot 1 = inputImageTexture1 (cached virtual background image)
// Slot 2 = AI matte. Slot 3 = previous camera frame for stationary edges.
const std::string kChromaKeyFragmentShader = std::string(R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    varying vec2 textureCoordinate2;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;
    uniform sampler2D inputImageTexture2;

    uniform float keyOn;        // 1.0 = matting enabled, 0.0 = exact passthrough
    uniform float keyMode;      // 0.0 = AI portrait matting, 1.0 = green/blue chroma key
    uniform float maskReady;    // 1.0 = valid AI matte bound on slot 2
    uniform float protectPerson; // use only the confident interior in chroma mode
    uniform float maskStepX;    // 1.0 / maskWidth (256 for MediaPipe, 512 for RVM HD)
    uniform float maskStepY;    // 1.0 / maskHeight (144 for MediaPipe, 288 for RVM HD)
    uniform float keyR;
    uniform float keyG;
    uniform float keyB;
    uniform float similarity;   // 0..1 slider (AI = threshold, chroma = chroma dist)
    uniform float smoothness;   // 0..1 slider (edge feather)
    uniform float spill;        // 0..1 slider (AI = halo removal, chroma = despill)
    uniform float bgMode;       // 0.0 = solid, 1.0 = image, 2.0 = Bokeh background blur
    uniform float blurRadius;   // 0..1 normalized blur radius (in UV Y units)
    uniform float solidR;
    uniform float solidG;
    uniform float solidB;
    uniform float frameAspect;
    uniform float bgAspect;

    vec2 rgbToCbCr(vec3 c) {
        float cb = -0.1146 * c.r - 0.3854 * c.g + 0.5000 * c.b;
        float cr =  0.5000 * c.r - 0.4542 * c.g - 0.0458 * c.b;
        return vec2(cb, cr);
    }

)") + kScreenEdges + R"(
    vec2 coverUv(vec2 uv, float dstAsp, float srcAsp) {
        vec2 o = uv;
        if (srcAsp > dstAsp) {
            float scale = dstAsp / max(srcAsp, 0.01);
            o.x = (uv.x - 0.5) * scale + 0.5;
        } else {
            float scale = srcAsp / max(dstAsp, 0.01);
            o.y = (uv.y - 0.5) * scale + 0.5;
        }
        return clamp(o, vec2(0.0), vec2(1.0));
    }

    // 12-tap precomputed dual-ring disc Bokeh blur (zero runtime sin/cos) with
    // foreground-rejection weighting so hair/shoulders never bleed into blurred background.
    void bokehTap(vec2 uv, vec2 off, float baseW, float useAiWeight,
                  inout vec3 acc, inout float wSum) {
        vec2 suv = clamp(uv + off, vec2(0.0), vec2(1.0));
        vec3 c = texture2D(inputImageTexture, suv).rgb;
        float w = baseW;
        if (useAiWeight > 0.5) {
            float ma = texture2D(inputImageTexture2, suv).r;
            w *= 0.12 + 0.88 * (1.0 - smoothstep(0.25, 0.70, ma));
        }
        acc += c * w;
        wSum += w;
    }

    vec3 sampleBokehBg(vec2 uv, float radY, float asp, float useAiWeight) {
        vec2 rScale = vec2(radY / max(asp, 0.5), radY);
        vec3 acc = vec3(0.0);
        float wSum = 0.0;

        // Inner ring (4 rotated cardinal taps at 0.48 * r)
        vec2 rIn = rScale * 0.48;
        bokehTap(uv, vec2( 0.9239,  0.3827) * rIn, 1.00, useAiWeight, acc, wSum);
        bokehTap(uv, vec2(-0.3827,  0.9239) * rIn, 1.00, useAiWeight, acc, wSum);
        bokehTap(uv, vec2(-0.9239, -0.3827) * rIn, 1.00, useAiWeight, acc, wSum);
        bokehTap(uv, vec2( 0.3827, -0.9239) * rIn, 1.00, useAiWeight, acc, wSum);

        // Outer ring (8 uniform taps at 1.00 * r)
        bokehTap(uv, vec2( 1.0000,  0.0000) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2( 0.7071,  0.7071) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2( 0.0000,  1.0000) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2(-0.7071,  0.7071) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2(-1.0000,  0.0000) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2(-0.7071, -0.7071) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2( 0.0000, -1.0000) * rScale, 0.85, useAiWeight, acc, wSum);
        bokehTap(uv, vec2( 0.7071, -0.7071) * rScale, 0.85, useAiWeight, acc, wSum);
        return acc / max(wSum, 0.001);
    }

    vec3 backdrop() {
        if (bgMode > 0.5 && bgMode < 1.5) {
            vec2 buv = coverUv(textureCoordinate1, frameAspect, bgAspect);
            return texture2D(inputImageTexture1, buv).rgb;
        }
        return vec3(solidR, solidG, solidB);
    }

    void main() {
        // No live input (not even its alpha or a blurred sample) without a matte.
        if (keyOn > 0.5 && keyMode < 0.5 && maskReady < 0.5) {
            gl_FragColor = vec4(backdrop(), 1.0);
            return;
        }
        vec4 fg = texture2D(inputImageTexture, textureCoordinate);
        if (keyOn < 0.5) {
            gl_FragColor = fg;
            return;
        }

        vec3 cleanFg = fg.rgb;
        float alpha = 1.0;

        // Same one-texel erosion for AI and opt-in chroma protection. Do not
        // sample the dummy texture or run the AI upsampler in GPU mode.
        vec2 muv = textureCoordinate2;
        vec2 mstep = vec2(maskStepX > 0.0001 ? maskStepX : (1.0 / 256.0),
                          maskStepY > 0.0001 ? maskStepY : (1.0 / 144.0));
        float mC = 0.0, mL = 0.0, mR = 0.0, mU = 0.0, mD = 0.0, mMin = 0.0;
        if (maskReady > 0.5 && (keyMode < 0.5 || protectPerson > 0.5)) {
            mC = texture2D(inputImageTexture2, muv).r;
            mL = texture2D(inputImageTexture2, clamp(muv - vec2(mstep.x, 0.0), vec2(0.0), vec2(1.0))).r;
            mR = texture2D(inputImageTexture2, clamp(muv + vec2(mstep.x, 0.0), vec2(0.0), vec2(1.0))).r;
            mU = texture2D(inputImageTexture2, clamp(muv - vec2(0.0, mstep.y), vec2(0.0), vec2(1.0))).r;
            mD = texture2D(inputImageTexture2, clamp(muv + vec2(0.0, mstep.y), vec2(0.0), vec2(1.0))).r;
            mMin = min(mC, min(min(mL, mR), min(mU, mD)));
        }
        if (keyMode < 0.5) {
            // --- Mode 0: AI Portrait Matting (No Green Screen) ---
            float mMax = max(mC, max(max(mL, mR), max(mU, mD)));

            float alphaRef = mC;
            if (mMax < 0.02) {
                alphaRef = 0.0;
            } else if (mMin > 0.98) {
                alphaRef = 1.0;
            } else {
                // Joint Bilateral Upsample guided by full 1080p RGB frame:
                // snaps the 256x144 AI mask onto crisp 1080p hair/collar/glasses edges.
                float wSum = 0.0;
                float aSum = 0.0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        vec2 off = vec2(float(dx), float(dy)) * mstep * 0.90;
                        vec2 suv = clamp(textureCoordinate + off, vec2(0.0), vec2(1.0));
                        vec2 smuv = clamp(muv + off, vec2(0.0), vec2(1.0));
                        vec3 colQ = texture2D(inputImageTexture, suv).rgb;
                        float aQ = texture2D(inputImageTexture2, smuv).r;
                        vec3 dc = colQ - fg.rgb;
                        float r2 = float(dx * dx + dy * dy);
                        float w = exp(-r2 * 0.55 - dot(dc, dc) * 12.0);
                        aSum += aQ * w;
                        wSum += w;
                    }
                }
                // 4 outer cardinal taps widen bilateral support across 144p texel boundaries
                for (int k = 0; k < 4; ++k) {
                    vec2 dir = (k == 0) ? vec2(1.0, 0.0) :
                               (k == 1) ? vec2(-1.0, 0.0) :
                               (k == 2) ? vec2(0.0, 1.0) : vec2(0.0, -1.0);
                    vec2 off = dir * mstep * 1.45;
                    vec2 suv = clamp(textureCoordinate + off, vec2(0.0), vec2(1.0));
                    vec2 smuv = clamp(muv + off, vec2(0.0), vec2(1.0));
                    vec3 colQ = texture2D(inputImageTexture, suv).rgb;
                    float aQ = texture2D(inputImageTexture2, smuv).r;
                    vec3 dc = colQ - fg.rgb;
                    float w = exp(-1.65 - dot(dc, dc) * 12.0);
                    aSum += aQ * w;
                    wSum += w;
                }
                float fivePoint = (mC * 2.0 + mL + mR + mU + mD) / 6.0;
                alphaRef = mix(aSum / max(wSum, 0.0001), fivePoint, 0.22);
            }

            float thr = clamp(0.18 + similarity * 0.56 + spill * 0.055, 0.14, 0.84);
            float fea = 0.12 + smoothness * 0.32;
            float lo = clamp(thr - fea * 0.5, 0.0, 1.0);
            float hi = clamp(thr + fea * 0.5, 0.0, 1.0);
            alpha = smoothstep(lo, hi, alphaRef);

            // White-wall / bright-backdrop edge halo decontamination:
            // pull semi-transparent hair/collar fringe colour from interior foreground
            // along the inward alpha gradient so dark hair has zero white outline.
            if (spill > 0.001 && alpha > 0.01 && alpha < 0.98) {
                vec2 grad = vec2(mR - mL, mD - mU);
                float gLen = length(grad);
                if (gLen > 0.015) {
                    vec2 inUv = clamp(textureCoordinate + (grad / gLen) * (mstep * 1.15),
                                      vec2(0.0), vec2(1.0));
                    vec3 innerCol = texture2D(inputImageTexture, inUv).rgb;
                    float pull = (1.0 - smoothstep(0.10, 0.98, alpha)) * spill * 0.92;
                    cleanFg = mix(cleanFg, innerCol, pull);
                }
            }
        } else {
            // --- Mode 1: green/blue screen, optionally guarded by slot 2 ---
            vec3 rgb = fg.rgb;
            vec3 keyRgb = vec3(keyR, keyG, keyB);
            vec2 pixCC = rgbToCbCr(rgb);
            vec2 keyCC = rgbToCbCr(keyRgb);
            vec3 weights = vec3(0.2126, 0.7152, 0.0722);
            float pixY = dot(rgb, weights);
            float keyY = dot(keyRgb, weights);
            float keySat = length(keyCC);
            float guard = smoothstep(0.78, 0.94, mMin);
            bool green = keyG > max(keyR, keyB) + 0.04;
            bool blue = keyB > max(keyR, keyG) + 0.04;
            if (green || blue) {
                float interior = mMin;
                if (mMin > 0.0) {
                    vec2 diag = mstep*3.5;
                    interior = min(interior,texture2D(inputImageTexture2,muv+diag).r);
                    interior = min(interior,texture2D(inputImageTexture2,muv-diag).r);
                    diag.x = -diag.x;
                    interior = min(interior,texture2D(inputImageTexture2,muv+diag).r);
                    interior = min(interior,texture2D(inputImageTexture2,muv-diag).r);
                }
                alpha = screenMatte(rgb, keyRgb, green, guard, mC, interior, cleanFg);
            } else {
                // Only legacy presets can still select non-screen keys. Keep
                // their original YCbCr/luma distance and slider response.
                float lumaW = 0.85 * (1.0 - smoothstep(0.04, 0.16, keySat));
                float dist = length(vec3(pixCC - keyCC, (pixY - keyY) * lumaW));
                float radius = 0.02 + similarity * 0.34;
                float edge = 0.008 + smoothness * 0.232;
                alpha = max(guard, smoothstep(radius, radius + edge, dist));
                float fringe = 4.0 * alpha * (1.0 - alpha) * (1.0 - guard);
                cleanFg = mix(rgb, vec3(pixY), fringe * spill * 0.72);
            }
        }

        if (alpha >= 0.998) {
            gl_FragColor = vec4(clamp(cleanFg, 0.0, 1.0), fg.a);
            return;
        }

        vec3 bgCol;
        if (bgMode > 1.5) {
            float useAiW = (keyMode < 0.5 && maskReady > 0.5) ? 1.0 : 0.0;
            bgCol = sampleBokehBg(textureCoordinate, blurRadius, frameAspect, useAiW);
        } else {
            bgCol = backdrop();
        }

        vec3 outRgb = mix(bgCol, clamp(cleanFg, 0.0, 1.0), alpha);
        gl_FragColor = vec4(outRgb, fg.a);
    }
)";

bool Diff(float a, float b) {
    return std::fabs(a - b) > 0.001f;
}

bool HasTexture(const std::shared_ptr<gpupixel::Source>& src) {
    auto fb = src ? src->GetFramebuffer() : nullptr;
    return fb && fb->GetTexture() != 0;
}

// A pooled texture can still contain another frame after a failed glTexImage2D.
// Validate creation before publishing it as a mask or a virtual background.
std::shared_ptr<gpupixel::Source> UploadTexture(int w, int h, const uint8_t* rgba, bool compat = false) {
    std::shared_ptr<gpupixel::Source> src;
    const bool direct = glfast::Ready() && !compat;
    if (!direct) {
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([] { glfast::TakeError(); });
        src = gpupixel::SourceImage::CreateFromBuffer(w, h, 4, rgba);
    }
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (direct) {
            ChromaKeyFilter::GlOkOnGlThread();  // discard unrelated prior error
            src = glfast::CreateTextureSourceOnGlThread(w, h, rgba);
        }
        if (!ChromaKeyFilter::GlOkOnGlThread() || !HasTexture(src)) src.reset();
    });
    return src;
}

}  // namespace

bool DecodeBackdrop(const std::string& path, std::vector<uint8_t>& rgba, int& w, int& h) {
    return DecodeImageWicRgba(path, rgba, w, h);
}

static thread_local unsigned lastGlError = 0;

bool ChromaKeyFilter::GlOkOnGlThread() {
    lastGlError = glfast::TakeError();
    return lastGlError == 0;
}

unsigned ChromaKeyFilter::LastGlErrorOnGlThread() { return lastGlError; }

std::vector<BgEntry> ScanBackgroundDir(const std::string& dirUtf8) {
    std::vector<BgEntry> out;
    const std::wstring wdir = Utf8ToWide(dirUtf8);
    if (wdir.empty()) return out;

    WIN32_FIND_DATAW fd = {};
    const std::wstring pattern = wdir + L"\\*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring fn = fd.cFileName;
        if (!HasImageExt(fn)) continue;
        const size_t dot = fn.rfind(L'.');
        const std::wstring stem = (dot != std::wstring::npos) ? fn.substr(0, dot) : fn;
        BgEntry e;
        e.name = WideToUtf8(stem);
        e.fullPath = WideToUtf8(wdir + L"\\" + fn);
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(out.begin(), out.end(),
              [](const BgEntry& a, const BgEntry& b) { return a.name < b.name; });
    return out;
}

bool ChromaKeyFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kPassthroughFrag);
        if (!filter_ || !filter_->InitWithFragmentShaderString(kChromaKeyFragmentShader, 4)) return;
        // Do not accept a wrapper still pointing at the initial passthrough shader.
        auto* prog = filter_->GetGlProgram();
        if (!prog || prog->GetUniformLocation("keyOn") == uint32_t(-1) ||
            prog->GetUniformLocation("keyMode") == uint32_t(-1) ||
            prog->GetUniformLocation("maskReady") == uint32_t(-1)) return;
        filter_->SetFilterClassName(name);
        ok = true;
    });
    if (!ok) {
        filter_.reset();
        return false;
    }

    const uint8_t px[4] = {224, 229, 235, 255};
    dummySource_ = UploadTexture(1, 1, px, compatible_);
    const uint8_t mpx[4] = {0, 0, 0, 255};  // fail closed even if sampled
    dummyMaskSource_ = UploadTexture(1, 1, mpx, compatible_);
    if (!dummySource_ || !dummyMaskSource_) {
        Shutdown();
        return false;
    }
    dummySource_->AddSink(filter_, 1);
    dummyMaskSource_->AddSink(filter_, 2);
    return true;
}

void ChromaKeyFilter::Shutdown() {
    ResetHistory();
    if (!filter_ && !bgSource_ && !dummySource_ && !maskSource_ && !dummyMaskSource_) return;
    auto f = filter_;
    auto bg = bgSource_;
    auto dm = dummySource_;
    auto ms = maskSource_;
    auto dms = dummyMaskSource_;
    filter_.reset();
    bgSource_.reset();
    dummySource_.reset();
    maskSource_.reset();
    dummyMaskSource_.reset();
    width_ = height_ = 0;
    bgLoaded_ = false;
    maskValid_ = false;
    lastMaskRevision_ = lastMaskGeneration_ = 0;
    loadedPath_.clear();
    uploaded_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        bg.reset();
        dm.reset();
        ms.reset();
        dms.reset();
        f.reset();
    });
}

void ChromaKeyFilter::SetImageSize(int width, int height) {
    if (!filter_ || width <= 0 || height <= 0) return;
    if (width == width_ && height == height_) return;
    ResetHistory();
    width_ = width;
    height_ = height;
    const float asp = (float)width_ / (float)height_;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (p) {
            p->SetUniformValue("frameAspect", asp);
            p->SetUniformValue("pixelStep", gpupixel::Vector2(1.f/width, 1.f/height));
        }
    });
}

bool ChromaKeyFilter::UploadBgRgba(const uint8_t* rgba, int w, int h) {
    if (!filter_ || !rgba || w <= 0 || h <= 0) return false;
    auto src = UploadTexture(w, h, rgba, compatible_);
    if (!src) return false;
    src->AddSink(filter_, 1);
    bgSource_ = src;
    bgWidth_ = w;
    bgHeight_ = h;
    const float bgAsp = (float)bgWidth_ / (float)std::max(1, bgHeight_);
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (p) p->SetUniformValue("bgAspect", bgAsp);
    });
    return true;
}

bool ChromaKeyFilter::SetBackgroundFile(const std::string& utf8Path) {
    if (utf8Path == loadedPath_) return bgLoaded_;
    loadedPath_ = utf8Path;
    if (utf8Path.empty()) {
        bgLoaded_ = false;
        bgSource_.reset();
        if (dummySource_ && filter_) dummySource_->AddSink(filter_, 1);
        return false;
    }

    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!DecodeBackdrop(utf8Path, rgba, w, h)) {
        Logf("[CHROMA] failed to decode background '%s'", utf8Path.c_str());
        bgLoaded_ = false;
        bgSource_.reset();
        if (dummySource_ && filter_) dummySource_->AddSink(filter_, 1);
        return false;
    }
    if (!UploadBgRgba(rgba.data(), w, h)) {
        bgLoaded_ = false;
        return false;
    }
    bgLoaded_ = true;
    Logf("[CHROMA] loaded background '%s' (%dx%d)", utf8Path.c_str(), w, h);
    return true;
}

void ChromaKeyFilter::ReleaseBackground() {
    if (!bgSource_ && loadedPath_.empty()) return;
    auto bg = std::move(bgSource_);
    bgLoaded_ = false;
    bgWidth_ = bgHeight_ = 1;
    loadedPath_.clear();
    if (dummySource_ && filter_) dummySource_->AddSink(filter_, 1);
    if (bg) {
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { bg.reset(); });
    }
}

void ChromaKeyFilter::ReleasePortraitMask() {
    if (!maskSource_ && !maskValid_) return;
    auto ms = std::move(maskSource_);
    maskValid_ = false;
    maskWidth_ = maskHeight_ = 0;
    lastMaskRevision_ = lastMaskGeneration_ = 0;
    if (dummyMaskSource_ && filter_) dummyMaskSource_->AddSink(filter_, 2);
    if (ms) {
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { ms.reset(); });
    }
}

bool ChromaKeyFilter::CanUploadMaskInPlace(const PortraitMask& mask) const {
    if (compatible_ || !filter_ || !maskSource_ || !glfast::Ready()) return false;
    const int mw = mask.width;
    const int mh = mask.height;
    const size_t expected = (mw > 0 && mh > 0) ? (size_t)mw * mh * 4 : 0;
    const bool hasPixels = mask.valid && expected && mask.rgba.size() == expected;
    if (!hasPixels) return true;  // clearing mask is pure pointer/flag swap
    return maskWidth_ == mw && maskHeight_ == mh;
}

void ChromaKeyFilter::SetPortraitMaskOnGlThread(const PortraitMask& mask) {
    if (!filter_) return;
    const int mw = mask.width;
    const int mh = mask.height;
    const size_t expected = (mw > 0 && mh > 0) ? (size_t)mw * mh * 4 : 0;
    const uint64_t revision = mask.uploadSeq ? mask.uploadSeq : mask.seq;
    if (mask.valid && expected && mask.rgba.size() == expected && maskValid_ && maskSource_ &&
        maskWidth_ == mw && maskHeight_ == mh &&
        revision == lastMaskRevision_ && mask.generation == lastMaskGeneration_) return;

    const bool hasPixels = mask.valid && expected && mask.rgba.size() == expected;
    if (hasPixels && maskSource_ && maskWidth_ == mw && maskHeight_ == mh && glfast::Ready()) {
        auto fb = maskSource_->GetFramebuffer();
        if (fb && fb->GetTexture() != 0 &&
            glfast::UploadRgbaSubImage(fb->GetTexture(), mw, mh, mask.rgba.data()) && GlOkOnGlThread()) {
            maskValid_ = true;
            lastMaskRevision_ = revision;
            lastMaskGeneration_ = mask.generation;
            return;
        }
    }

    // This batched upload runs AFTER SetParams. Invalidate both the texture
    // revision and the live uniform now, before the same frame can be drawn.
    maskValid_ = false;
    lastMaskRevision_ = lastMaskGeneration_ = 0;
    uploaded_ = false;
    if (auto* prog = filter_->GetGlProgram()) prog->SetUniformValue("maskReady", 0.0f);
}

void ChromaKeyFilter::SetPortraitMask(const PortraitMask& mask) {
    if (!filter_) return;
    const int mw = mask.width;
    const int mh = mask.height;
    const size_t expected = (mw > 0 && mh > 0) ? (size_t)mw * mh * 4 : 0;
    const uint64_t revision = mask.uploadSeq ? mask.uploadSeq : mask.seq;
    if (mask.valid && expected && mask.rgba.size() == expected && maskValid_ && maskSource_ &&
        maskWidth_ == mw && maskHeight_ == mh &&
        revision == lastMaskRevision_ && mask.generation == lastMaskGeneration_) return;

    const bool hasPixels = mask.valid && expected && mask.rgba.size() == expected;
    if (!hasPixels) {
        if (maskValid_) {
            maskValid_ = false;
            lastMaskRevision_ = lastMaskGeneration_ = 0;
            if (dummyMaskSource_) dummyMaskSource_->AddSink(filter_, 2);
        }
        return;
    }

    // Fast path: reuse existing GPU texture of the same dimensions via glTexSubImage2D
    // (eliminates per-frame SourceImage heap alloc, image_bytes_ copy and glTexImage2D churn).
    if (!compatible_ && maskSource_ && maskWidth_ == mw && maskHeight_ == mh && glfast::Ready()) {
        bool subOk = false;
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
            SetPortraitMaskOnGlThread(mask);
            subOk = maskValid_;
        });
        if (subOk) {
            maskSource_->AddSink(filter_, 2);
            return;
        }
    }

    auto src = UploadTexture(mw, mh, mask.rgba.data(), compatible_);
    if (!src) {
        ReleasePortraitMask();
        return;
    }
    src->AddSink(filter_, 2);
    maskSource_ = src;
    maskWidth_ = mw;
    maskHeight_ = mh;
    maskValid_ = true;
    lastMaskRevision_ = revision;
    lastMaskGeneration_ = mask.generation;

    const float sx = 1.0f / (float)mw;
    const float sy = 1.0f / (float)mh;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (prog) {
            prog->SetUniformValue("maskStepX", sx);
            prog->SetUniformValue("maskStepY", sy);
        }
    });
}

bool ChromaKeyFilter::SetParams(const ChromaKeyParams& p) {
    if (!filter_) return false;
    const int effBgMode = (p.bgMode == 2) ? 2 : ((p.bgMode == 1 && bgLoaded_) ? 1 : 0);
    const bool changed = !uploaded_ || p.enabled != params_.enabled ||
                         p.keyMode != params_.keyMode || Diff(p.keyR, params_.keyR) ||
                         Diff(p.keyG, params_.keyG) || Diff(p.keyB, params_.keyB) ||
                         Diff(p.similarity, params_.similarity) ||
                         Diff(p.smoothness, params_.smoothness) || Diff(p.spill, params_.spill) ||
                         Diff(p.bgBlur, params_.bgBlur) || p.bgMode != params_.bgMode ||
                         p.solidIndex != params_.solidIndex || p.protectPerson != params_.protectPerson;
    if (!changed && effBgMode == lastEffBgMode_ && maskValid_ == lastMaskReady_) return true;
    params_ = p;
    uploaded_ = false;
    lastEffBgMode_ = effBgMode;
    lastMaskReady_ = maskValid_;

    const SolidBgPreset& sb = GetSolidBgPreset(params_.solidIndex);
    const float sim = std::max(0.0f, std::min(1.0f, params_.similarity));
    const float sm = std::max(0.0f, std::min(1.0f, params_.smoothness));
    const float sp = std::max(0.0f, std::min(1.0f, params_.spill));
    // Blur radius in normalised Y coordinates: 0.004 (~4px) .. 0.024 (~26px at 1080p)
    const float blurY = 0.004f + std::max(0.0f, std::min(1.0f, params_.bgBlur)) * 0.020f;
    const float fAsp = (float)width_ / (float)std::max(1, height_);
    const float bAsp = (float)bgWidth_ / (float)std::max(1, bgHeight_);

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        GlOkOnGlThread();  // isolate this uniform update from earlier passes
        prog->SetUniformValue("keyOn", params_.enabled ? 1.0f : 0.0f);
        prog->SetUniformValue("protectPerson", params_.protectPerson ? 1.0f : 0.0f);
        prog->SetUniformValue("keyMode", (float)(params_.keyMode == 1 ? 1 : 0));
        prog->SetUniformValue("maskReady", maskValid_ ? 1.0f : 0.0f);
        prog->SetUniformValue("keyR", params_.keyR);
        prog->SetUniformValue("keyG", params_.keyG);
        prog->SetUniformValue("keyB", params_.keyB);
        prog->SetUniformValue("similarity", sim);
        prog->SetUniformValue("smoothness", sm);
        prog->SetUniformValue("spill", sp);
        prog->SetUniformValue("bgMode", (float)effBgMode);
        prog->SetUniformValue("blurRadius", blurY);
        prog->SetUniformValue("solidR", sb.r);
        prog->SetUniformValue("solidG", sb.g);
        prog->SetUniformValue("solidB", sb.b);
        prog->SetUniformValue("frameAspect", fAsp);
        prog->SetUniformValue("bgAspect", bAsp);
        uploaded_ = GlOkOnGlThread();
    });
    return uploaded_;
}

void ChromaKeyFilter::ResetHistory() {
    previous_.reset();
    previousMs_ = 0;
}

void ChromaKeyFilter::PrepareEdgesOnGlThread(const std::shared_ptr<gpupixel::Source>& source,
                                             const TransformParams& framing,
                                             const FaceLandmarks& face, int64_t captureMs,
                                             bool bypass) {
    const bool key = params_.enabled && params_.keyMode == 1;
    const bool history = key && !bypass && previous_ && previous_ != source &&
                         captureMs > previousMs_ && captureMs - previousMs_ <= 80;
    auto prior = history ? previous_ : dummySource_;
    const bool prevWasBgra = previousBgra_;
    if (!bypass) {
        previous_ = key && captureMs > 0 ? source : nullptr;
        previousMs_ = captureMs;
        previousBgra_ = framing.swapRB;
    }
    const float aspect = float(width_)/height_;
    float cx = 0, cy = 0, iw = 0, ih = 0, ax = 1, ay = 0;
    if (key && params_.protectPerson && face.valid && !face.held && face.weight > 0.1f) {
        auto point = [&](int id) {
            float x = face.pts[2*id], y = face.pts[2*id+1];
            TransformFilter::MapPointForward(framing, aspect, x, y);
            return gpupixel::Vector2(x*aspect, y);
        };
        const auto left = point(234), right = point(454), top = point(10), chin = point(152);
        const float w = std::hypot(right.x-left.x, right.y-left.y);
        const float h = std::hypot(chin.x-top.x, chin.y-top.y);
        if (w > 0.01f && h > 0.75f*w && h < 3.f*w) {
            cx = (left.x+right.x+top.x+chin.x)*0.25f/aspect;
            cy = (left.y+right.y+top.y+chin.y)*0.25f;
            ax = (right.x-left.x)/w;
            ay = (right.y-left.y)/w;
            iw = 1.85f/w;
            ih = 1.65f/h;
        }
    }
    const chroma::Preview view(framing, width_, height_, 0, width_, false);
    const float det = view.ax*view.by - view.ay*view.bx;
    filter_->SetInputFramebuffer(prior->GetFramebuffer(), gpupixel::NoRotation, 3);
    auto* prog = filter_->GetGlProgram();
    if (!prog || !key) return;
    prog->SetUniformValue("faceOval", cx, cy, iw, ih);
    prog->SetUniformValue("faceAxis", gpupixel::Vector2(ax,ay));
    if (history && std::fabs(det) > 1e-8f) {
        prog->SetUniformValue("prevX", view.by/det, -view.bx/det,
                              (view.y0*view.bx-view.x0*view.by)/det, 1.f);
        prog->SetUniformValue("prevY", -view.ay/det, view.ax/det,
                              (view.x0*view.ay-view.y0*view.ax)/det, prevWasBgra ? 1.f : 0.f);
    } else {
        prog->SetUniformValue("prevX", 0.f, 0.f, 0.f, 0.f);
    }
}

void ChromaKeyFilter::PrepareEdges(const std::shared_ptr<gpupixel::Source>& source,
                                   const TransformParams& framing, const FaceLandmarks& face,
                                   int64_t captureMs, bool bypass) {
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        PrepareEdgesOnGlThread(source, framing, face, captureMs, bypass);
    });
}

void ChromaKeyFilter::RenderBackgroundInput() {
    if (!filter_) return;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        auto& bgSrc = (bgLoaded_ && bgSource_) ? bgSource_ : dummySource_;
        if (bgSrc) bgSrc->DoRender();
        auto& mSrc = (maskValid_ && maskSource_) ? maskSource_ : dummyMaskSource_;
        if (mSrc) mSrc->DoRender();
    });
}

bool ChromaKeyFilter::BindBackgroundInputOnGlThread() {
    if (!filter_ || !filter_->GetGlProgram()) return false;
    auto& bgSrc = bgLoaded_ ? bgSource_ : dummySource_;
    auto& mSrc = maskValid_ ? maskSource_ : dummyMaskSource_;
    if (!HasTexture(bgSrc) || !HasTexture(mSrc)) return false;
    filter_->SetInputFramebuffer(bgSrc->GetFramebuffer(), gpupixel::NoRotation, 1);
    filter_->SetInputFramebuffer(mSrc->GetFramebuffer(), gpupixel::NoRotation, 2);
    return true;
}
