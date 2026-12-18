#pragma once

#include <algorithm>
#include <cmath>

#include "frame.h"

// Sampling runs only on an explicit pick, on the unprocessed camera frame.
// The caller owns preview geometry and commits a result only on Status::Ok.
namespace chroma {

enum class Status { NoFrame, NoScreen, Conflict, Ok };
struct Result {
    Status status = Status::NoFrame;
    float r = 0, g = 0, b = 0;
    bool blue = false;
    float suggestedSimilarity = 0;  // 0: leave slider alone; otherwise 0..10
};

namespace detail {
inline float Median(float* values, int count) {
    std::sort(values, values + count);
    return (values[(count - 1) / 2] + values[count / 2]) * 0.5f;
}

inline bool ScreenColor(const Result& c) {
    const float peak = (std::max)(c.g, c.b);
    const float other = (std::min)(c.g, c.b);
    const float dom = peak - (std::max)(c.r, other);
    const float range = peak - (std::min)(c.r, other);
    // Reject near-neutral surfaces, dark sensor noise and yellow/purple picks.
    const float minRange = c.b > c.g ? 0.14f : 0.10f;  // navy is a poor blue key
    return peak >= 0.16f && dom > 0.06f && dom >= 0.09f * peak &&
           range >= (std::max)(minRange, peak * 0.20f) && c.r - other <= 0.65f * range;
}

// Compare hue independently of lighting. Inside one dominant channel sector,
// (other - red) / range is a signed hue offset in units of 60 degrees.
inline float HueOffset(const Result& c) {
    const float other = (std::min)(c.g, c.b);
    const float range = (std::max)(c.g, c.b) - (std::min)(c.r, other);
    return (other - c.r) / (std::max)(range, 0.001f);
}

inline bool SameScreen(const Result& a, const Result& b) {
    return a.blue == b.blue && std::fabs(HueOffset(a) - HueOffset(b)) <= 0.32f;
}
}  // namespace detail

// x/y are normalized RAW image coordinates, not preview or canvas coordinates.
inline Result SamplePatch(const Frame& f, float x, float y) {
    if (!f.Valid() || f.stride <= 0 || f.width > f.stride / 4 ||
        f.data.size() / size_t(f.stride) < size_t(f.height) ||
        !(x >= 0 && x <= 1 && y >= 0 && y <= 1)) return {};
    const int cx = (std::min)(int(double(x) * f.width), f.width - 1);
    const int cy = (std::min)(int(double(y) * f.height), f.height - 1);
    const int red = f.format == PixelFormat::BGRA ? 2 : 0;
    float r[49], g[49], b[49];
    int count = 0;
    for (int py = (std::max)(0, cy - 3); py <= (std::min)(cy + 3, f.height - 1); ++py) {
        const auto* row = f.data.data() + size_t(py) * f.stride;
        for (int px = (std::max)(0, cx - 3); px <= (std::min)(cx + 3, f.width - 1); ++px) {
            const auto* q = row + size_t(px) * 4;
            r[count] = q[red] / 255.0f;
            g[count] = q[1] / 255.0f;
            b[count] = q[2 - red] / 255.0f;
            ++count;
        }
    }
    Result c;
    c.r = detail::Median(r, count);
    c.g = detail::Median(g, count);
    c.b = detail::Median(b, count);
    c.blue = c.b > c.g;
    c.status = detail::ScreenColor(c) ? Status::Ok : Status::NoScreen;
    return c;
}

// Bounds describe the *visible picture* in normalized preview coordinates.
// map(u,v,x,y) returns false in padding; manual picks use the very same map.
template <typename PreviewToRaw>
Result AutoSample(const Frame& f, float left, float top, float right, float bottom,
                  PreviewToRaw map) {
    if (!(left >= 0 && left < right && right <= 1 && top >= 0 && top < bottom && bottom <= 1))
        return {};
    constexpr float points[][2] = {{0.06f, 0.12f}, {0.22f, 0.08f}, {0.78f, 0.08f}, {0.94f, 0.12f},
                                   {0.05f, 0.45f}, {0.95f, 0.45f}, {0.06f, 0.78f}, {0.94f, 0.78f}};
    Result samples[8];
    float xs[8], ys[8];
    int valid = 0, count = 0;
    for (const auto& p : points) {
        float x = 0, y = 0;
        if (!map(left + p[0] * (right - left), top + p[1] * (bottom - top), x, y)) continue;
        const Result c = SamplePatch(f, x, y);
        if (c.status == Status::NoFrame) continue;
        ++valid;
        if (c.status != Status::Ok) continue;
        // A narrow sliver of visible image must not count the same patch twice.
        bool duplicate = false;
        for (int i = 0; i < count; ++i) {
            if (std::fabs(xs[i] - x) * f.width < 7 && std::fabs(ys[i] - y) * f.height < 7)
                duplicate = true;
        }
        if (duplicate) continue;
        xs[count] = x;
        ys[count] = y;
        samples[count++] = c;
    }
    if (valid < 3) return {};
    if (!count) return {Status::NoScreen};

    // Choose a consensus by hue, never by the single most saturated patch.
    int best = 0, votes = 0;
    for (int i = 0; i < count; ++i) {
        int n = 0;
        for (int j = 0; j < count; ++j) n += detail::SameScreen(samples[i], samples[j]);
        if (n > votes) { votes = n; best = i; }
    }
    if (votes * 3 < count * 2) return {Status::Conflict};
    if (votes < 3) return {Status::NoScreen};

    float r[8], g[8], b[8], yMin = 1, yMax = 0;
    int n = 0;
    for (int i = 0; i < count; ++i) {
        const Result& c = samples[i];
        if (!detail::SameScreen(c, samples[best])) continue;
        r[n] = c.r; g[n] = c.g; b[n] = c.b;
        ++n;
        const float luma = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
        yMin = (std::min)(yMin, luma);
        yMax = (std::max)(yMax, luma);
    }
    Result out;
    out.r = detail::Median(r, n);
    out.g = detail::Median(g, n);
    out.b = detail::Median(b, n);
    out.blue = out.b > out.g;
    if (!detail::ScreenColor(out) || !detail::SameScreen(out, samples[best]))
        return {Status::Conflict};
    out.status = Status::Ok;
    const float span = (yMax - yMin) / (std::max)(0.10f, yMax);
    if (span > 0.35f) out.suggestedSimilarity = (std::min)(5.0f, 4.2f + 1.6f * (span - 0.35f));
    return out;
}
}  // namespace chroma
