// Included inside RunChromaRegression. Replay the same sequence separately
// for each backdrop: pair() would render the second pass with a duplicate
// timestamp, so its history would differ and the inferred alpha would be wrong.
const auto temporalScreen = [&](BeautyParams p, Rgb key, bool isBlue) {
    constexpr int width = 96, height = 64, stillFrames = 12, frames = stillFrames + 2;
    const Rgb fabric = isBlue ? Rgb{114,118,131} : Rgb{101,117,113};
    const Rgb strand = isBlue ? Rgb{90,110,136} : Rgb{70,130,120};
    p.mirror = isBlue;  // exercise the raw-history inverse transform, too
    Frame f;
    f.Allocate(width, height, PixelFormat::BGRA);
    const auto draw = [&](int t) {
        f.captureTickMs = 2000 + 33*t + (t == frames-1 ? 100 : 0);
        for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
            // Top: a noisy 1px boundary. Bottom: same strand on constant
            // tinted fabric; its opaque neighbour should not pulse in colour.
            const int dx = x % 12 - (t < stillFrames ? 6 : 2);
            Rgb c = dx < 0 || y >= height/2 ? fabric : key;
            if (dx == 0) {
                c = strand;
                const uint32_t seed = (x*73856093u ^ y*19349663u ^ t*83492791u)*2654435761u;
                if (isBlue) c.b = uint8_t(c.b + int((seed >> 16) % 5) - 2);
                else c.g = uint8_t(c.g + int((seed >> 16) % 3) - 1);
            }
            paint(f, x, y, c);
        }
    };
    const auto pixel = [&](int x, int y) {
        return (size_t(y)*width + (p.mirror ? width-1-x : x))*4;
    };
    double flicker[2]{}, tint[2]{}, mean[2]{};
    Pixels reference[2][2];
    float residue = 0, minFabric = 1;
    int jump = 0, gap = 0;
    for (int live = 0; live < 2; ++live) {
        Pixels output[2][frames];
        for (int bg = 0; bg < 2; ++bg) {
            engine.ResetChromaHistory();
            p.chromaSolidIndex = bg ? 1 : 4;
            for (int t = 0; t < frames; ++t) {
                draw(t);
                if (!live) engine.ResetChromaHistory();
                auto& dst = output[bg][t];
                if (!render(f, p, dst) || engine.Health().route == BeautyEngine::Route::Cpu) {
                    printf("[chroma] temporal GPU render unavailable at frame %d\n", t);
                    return false;
                }
                if (t < stillFrames) continue;
                // First displaced frame and first frame after a long gap
                // must both match a fresh render, even on the new soft edge.
                auto& ref = reference[bg][t-stillFrames];
                if (!live) ref = dst;
                else {
                    int& maxDiff = t == stillFrames ? jump : gap;
                    for (size_t i = 0; i < dst.size(); ++i)
                        maxDiff = (std::max)(maxDiff, std::abs(int(dst[i])-ref[i]));
                }
            }
        }
        int count = 0;
        for (int y = 4; y < 28; ++y) for (int x = 6; x < width; x += 12) {
            const size_t edge = pixel(x,y), collar = pixel(x-1,y+height/2);
            const auto matte = [&](int t) { return compositeAlpha(output[0][t],output[1][t],edge); };
            const auto cast = [&](int t) {
                const auto& rgb = output[0][t];
                return rgb[collar+(isBlue ? 2 : 1)] - rgb[collar];
            };
            for (int t = 1; t < stillFrames; ++t) {
                flicker[live] += std::fabs(matte(t)-matte(t-1));
                tint[live] += std::abs(cast(t)-cast(t-1));
                mean[live] += matte(t);
                minFabric = (std::min)(minFabric, compositeAlpha(output[0][t],output[1][t],collar));
                ++count;
            }
            residue = (std::max)(residue,matte(stillFrames));
        }
        flicker[live] /= count;
        tint[live] /= count;
        mean[live] /= count;
    }
    engine.ResetChromaHistory();
    const bool pass = flicker[0] > 0.02 && flicker[1] < 0.75*flicker[0] &&
                      mean[1] > 0.3 && mean[1] < 0.8 && std::fabs(mean[1]-mean[0]) < 0.02 &&
                      tint[1] < 1.2 && tint[1] <= tint[0]+0.1 && minFabric > 0.94f &&
                      residue < 0.01f && jump <= 1 && gap <= 1;
    printf("[chroma] %s temporal GPU reset->live alpha MAD %.4f->%.4f mean %.4f->%.4f "
           "tint MAD %.2f->%.2f fabric min=%.4f vacated max=%.4f jump/gap delta=%d/%d %s\n",
           isBlue ? "blue" : "green", flicker[0], flicker[1], mean[0], mean[1],
           tint[0], tint[1], minFabric, residue, jump, gap, pass ? "OK" : "FAIL");
    return pass;
};
