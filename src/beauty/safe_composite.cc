#include "beauty/safe_composite.h"

#include "beauty/beauty_engine.h"
#include "beauty/chroma_key_filter.h"
#include "beauty/chroma_preview.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace {
// Packed little-endian RGBA on Windows. memcpy also handles padded, unaligned rows.
uint32_t Load(const uint8_t* p) {
    uint32_t value;
    std::memcpy(&value, p, 4);
    return value;
}

uint32_t Over(uint32_t fg, uint32_t bg, unsigned a) {
    if (a == 255) return fg | 0xff000000u;
    const unsigned b = 255 - a;
    auto mix = [&](unsigned shift) {
        return ((((fg >> shift) & 255) * a + ((bg >> shift) & 255) * b + 127) / 255) << shift;
    };
    return mix(0) | mix(8) | mix(16) | 0xff000000u;
}

bool ValidLayout(const Frame& in, const PortraitMask& mask) {
    if (!in.Valid() || in.width > 16384 || in.height > 16384 ||
        (in.format != PixelFormat::BGRA && in.format != PixelFormat::RGBA) ||
        in.stride <= 0 || in.width > in.stride / 4 ||
        in.height > (std::numeric_limits<int>::max)() / in.stride ||
        in.data.size() < size_t(in.stride) * in.height) return false;
    if (!mask.valid || mask.rawSpace || mask.width < 2 || mask.height < 2 ||
        mask.width > 4096 || mask.height > 4096 ||
        mask.rgba.size() != size_t(mask.width) * mask.height * 4) return false;
    // Native HD and the warped canvas both preserve aspect (rounded to a row).
    return std::abs(double(mask.width) * in.height / in.width - mask.height) <= 0.5;
}

bool PrepareMatte(const PortraitMask& mask, const BeautyParams& p, std::vector<uint8_t>& matte) {
    // An empty room is allowed here (and in ValidMatte). Only a foreground-only
    // matte is rejected, because it would expose the real camera background.
    if (!mask.valid || mask.rawSpace || mask.width < 2 || mask.height < 2 ||
        mask.width > 4096 || mask.height > 4096 ||
        mask.rgba.size() != size_t(mask.width) * mask.height * 4) return false;
    if (!std::isfinite(p.chromaSimilarity) || !std::isfinite(p.chromaSmoothness) ||
        !std::isfinite(p.chromaSpill)) return false;
    for (size_t i = 0; i < mask.rgba.size() / 4; ++i) {
        const auto* px = mask.rgba.data() + 4 * i;
        if (px[0] != px[1] || px[0] != px[2] ||
            (px[3] != 255 && (px[0] != 0 || px[3] != 0))) return false;
    }
    auto slider = [](float v) { return std::clamp(v, 0.f, 10.f) * 0.1f; };
    // Use the shader's threshold and feather with a stricter confidence floor:
    // wide feather / low threshold must never open up background noise.
    const float threshold = .18f + .56f * slider(p.chromaSimilarity) + .055f * slider(p.chromaSpill);
    const float half = .06f + .16f * slider(p.chromaSmoothness);
    const float lo = std::max(.45f, threshold - half);
    const float hi = std::min(1.f, std::max(lo + .12f, threshold + half));
    uint8_t alpha[256];
    for (int i = 0; i < 256; ++i) {
        const float t = std::clamp((i / 255.f - lo) / (hi - lo), 0.f, 1.f);
        alpha[i] = uint8_t(t * t * (3 - 2 * t) * 255 + .5f);
    }
    matte.resize(mask.rgba.size() / 4);
    for (size_t i = 0; i < matte.size(); ++i)
        matte[i] = alpha[mask.rgba[4 * i]];
    return true;
}
}  // namespace

bool SafeComposite::ValidMatte(const PortraitMask& mask, const BeautyParams& p) {
    if (!mask.valid || mask.rawSpace || mask.width < 2 || mask.height < 2 ||
        mask.width > 4096 || mask.height > 4096 ||
        mask.rgba.size() != size_t(mask.width) * mask.height * 4) return false;
    if (!std::isfinite(p.chromaSimilarity) || !std::isfinite(p.chromaSmoothness) ||
        !std::isfinite(p.chromaSpill)) return false;
    bool background = false;
    for (size_t i = 0; i < mask.rgba.size() / 4; ++i) {
        const auto* px = mask.rgba.data() + 4 * i;
        // WarpPortraitMaskToCanvas leaves transparent black outside its footprint.
        if (px[0] != px[1] || px[0] != px[2] ||
            (px[3] != 255 && (px[0] != 0 || px[3] != 0))) return false;
        background |= px[3] == 255 && px[0] <= 114;
    }
    // A fully opaque foreground mask is a legitimate full-frame subject (the
    // historical contract); only malformed/inconsistent pixels are rejected.
    (void)background;
    return true;
}

void SafeComposite::Reset() {
    *this = SafeComposite{};
}

void SafeComposite::PrepareBackdrop(const std::string& path, int w, int h, uint32_t solid) {
    if (path_ == path && bgWidth_ == w && bgHeight_ == h && bgSolid_ == solid) return;
    // Invalidate the old image before decoding. Cache failures too: don't open
    // a missing/corrupt file at camera frame rate. Reset permits a fresh retry.
    backdrop_.clear();
    path_ = path;
    bgWidth_ = w;
    bgHeight_ = h;
    bgSolid_ = solid;
    std::vector<uint8_t> image;
    int iw = 0, ih = 0;
    if (!DecodeBackdrop(path, image, iw, ih) || iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096 ||
        image.size() != size_t(iw) * ih * 4) return;

    const double scale = std::min(double(iw) / w, double(ih) / h);
    auto cover = [scale](int i, int dst, int src) {
        return std::clamp(int((i + .5 - dst * .5) * scale + src * .5), 0, src - 1);
    };
    backdrop_.resize(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const auto* row = image.data() + size_t(cover(y, h, ih)) * iw * 4;
        auto* dst = backdrop_.data() + size_t(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            const auto* src = row + 4 * cover(x, w, iw);
            const auto value = Over(Load(src), solid, src[3]);
            std::memcpy(dst + 4 * x, &value, 4);
        }
    }
}

bool SafeComposite::Render(const Frame& in, const BeautyParams& params, const PortraitMask& mask,
                           std::vector<uint8_t>& out) try {
    if (&out == &in.data || &out == &mask.rgba) return false;
    if (!ValidLayout(in, mask) || !PrepareMatte(mask, params, matte_)) {
        out.clear();
        return false;
    }
    const int w = in.width, h = in.height;
    const auto xf = BeautyEngine::Framing(params);
    for (float v : {xf.zoom, xf.panX, xf.panY, xf.cropL, xf.cropR, xf.cropT, xf.cropB,
                    xf.canvasScale, xf.canvasOffX, xf.canvasOffY}) {
        if (!std::isfinite(v)) {
            out.clear();
            return false;
        }
    }
    const chroma::Preview view(xf, w, h, 0, w, false);
    const float cx = (view.left + view.right) * .5f, cy = (view.top + view.bottom) * .5f;
    const bool simple = xf.FrameIdentity() && xf.zoom <= 1.001f && !xf.flipV && !xf.rotation;
    const bool turn = (xf.rotation & 1) != 0;
    // Quarter turns swap axes but never shear. Invert two 1D spans rather than
    // doing floating-point projection per pixel. A clipped span has offset -1.
    auto axis = [&](std::vector<Tap>& taps, bool horizontal, int count, int grid) {
        taps.resize(count);
        const bool sourceX = horizontal != turn;
        for (int i = 0; i < count; ++i) {
            Tap& t = taps[i];
            if (simple) {
                t.offset = horizontal ? (xf.mirror ? w - 1 - i : i) * 4 : i * in.stride;
            } else {
                float sx, sy;
                const float uv = (i + .5f) / count;
                if (!view(horizontal ? uv : cx, horizontal ? cy : uv, sx, sy) ||
                    !(sx >= 0 && sx < 1 && sy >= 0 && sy < 1)) {
                    t.offset = -1;
                } else {
                    t.offset = sourceX ? std::min(w - 1, int(sx * w)) * 4
                                       : std::min(h - 1, int(sy * h)) * in.stride;
                }
            }
            // The matte is ALREADY on the canvas, including mirror. Compute
            // its exact owning texel and a second tap towards the pixel centre.
            const int64_t q = (2LL * i + 1) * grid;
            const int nearest = int(q / (2LL * count));
            const int64_t delta = q - (2LL * nearest + 1) * count;
            const int step = horizontal ? 1 : mask.width;
            t.nearest = nearest * step;
            t.other = std::clamp(nearest + (delta < 0 ? -1 : 1), 0, grid - 1) * step;
            t.weight = int(std::abs(delta) * 128 / count);
        }
    };
    axis(columns_, true, w, mask.width);
    axis(rows_, false, h, mask.height);

    const auto& bg = GetSolidBgPreset(params.chromaSolidIndex);
    const uint8_t rgb[] = {uint8_t(bg.r * 255 + .5f), uint8_t(bg.g * 255 + .5f),
                           uint8_t(bg.b * 255 + .5f), 255};
    const auto solid = Load(rgb);
    if (params.chromaBgMode == 1 && !params.chromaBgPath.empty()) {
        PrepareBackdrop(params.chromaBgPath, w, h, solid);
    } else {
        path_.clear();
        backdrop_.clear();  // blur deliberately uses a solid, never the camera
    }
    const bool bgra = in.format == PixelFormat::BGRA;
    out.resize(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const auto& r = rows_[y];
        auto* dst = out.data() + size_t(y) * w * 4;
        const auto* image = backdrop_.empty() ? nullptr : backdrop_.data() + size_t(y) * w * 4;
        const auto* m0 = matte_.data() + r.nearest;
        const auto* m1 = matte_.data() + r.other;
        for (int x = 0; x < w; ++x) {
            const auto& c = columns_[x];
            uint32_t value = image ? Load(image + 4 * x) : solid;
            const int center = m0[c.nearest];
            if (center && c.offset >= 0 && r.offset >= 0) {
                // Bilinear feather can only REDUCE the owning texel's alpha.
                // A hole can never borrow alpha or RGB from an adjacent texel.
                const int top = center * 256 + (m0[c.other] - center) * c.weight;
                const int bottom = m1[c.nearest] * 256 + (m1[c.other] - m1[c.nearest]) * c.weight;
                const int a = std::min(center, (top * 256 + (bottom - top) * r.weight + 32768) >> 16);
                uint32_t fg = Load(in.data.data() + (c.offset + r.offset));
                if (bgra) fg = ((fg & 255) << 16) | (fg & 0xff00) | ((fg >> 16) & 255);
                value = Over(fg, value, a);
            }
            std::memcpy(dst + 4 * x, &value, 4);
        }
    }
    return true;
} catch (...) {
    out.clear();
    Reset();
    return false;
}
