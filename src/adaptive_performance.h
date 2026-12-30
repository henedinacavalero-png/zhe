#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "auto_fluent_guard.h"
#include "face/person_segmenter.h"
#include "face/face_tracker.h"
#include "frame.h"

// Select the idle transport size, not the preview texture size. The current
// launch request is a ceiling; a connected receiver keeps its negotiated canvas.
inline void IdleOutputSize(int reqW, int reqH, int srcW, int srcH, bool crop43, bool portrait,
                           int& width, int& height) {
    reqW = std::clamp(reqW > 0 ? reqW : 1920, 4, 16384);
    reqH = std::clamp(reqH > 0 ? reqH : 1080, 4, 16384);
    if (srcW < 4 || srcH < 4) { srcW = reqW; srcH = reqH; }
    if (crop43) {
        srcW = int(std::min<int64_t>(srcW, (int64_t(srcH)*4/3) & ~3LL));
        reqW = std::min(reqW, (reqH*4/3) & ~3);
    }
    const double scale = std::min({1.0, double(reqW)/srcW, double(reqH)/srcH});
    width = std::max(4, int(std::lround(srcW*scale)) & ~3);
    height = std::max(4, int(std::lround(srcH*scale)) & ~3);
    if (portrait) std::swap(width,height);
}

// Raw arrival cadence is independent of rendering and sender repeats. No
// timestamps or counters survive a source change. Never infer a disconnect
// from low fps, or a frozen camera from an unmoving scene.
struct CaptureHealth {
    enum class State { Normal, Slow, Silent };
    struct Report {
        State state = State::Normal;
        double fps = 0, gapMs = 0, ageMs = 0;
        int superseded = 0;
    };
    void Reset(double now) {
        *this = {};
        start_ = last_ = now;
    }
    void Arrive(double now, bool replaced) {
        gap_ = std::max(gap_, now - last_);
        last_ = now;
        ++count_;
        replaced_ += replaced;
    }
    bool Sample(double now, int target, Report& out) {
        const double dt = now - start_;
        if (dt < 1000) return false;
        const double fps = count_ * 1000.0 / dt;
        const double age = std::max(0.0, now - last_);
        out = {state_, fps, std::max(gap_, age), age, replaced_};
        start_ = now;
        count_ = replaced_ = 0;
        gap_ = 0;
        if (dt > 1800 || target <= 0) {
            low_ = good_ = 0;
            return false;
        }
        low_ = fps < target*.70 ? std::min(5,low_+1) : 0;
        good_ = fps >= target*.85 ? std::min(3,good_+1) : 0;
        if (age >= 3500) state_ = State::Silent;
        else if (good_ >= 3) state_ = State::Normal;
        else if (low_ >= 5 || (fps > 0 && state_ == State::Silent)) state_ = State::Slow;
        return state_ != out.state;
    }
    State Current() const { return state_; }
private:
    State state_ = State::Normal;
    double start_ = 0, last_ = 0, gap_ = 0;
    int count_ = 0, replaced_ = 0, low_ = 0, good_ = 0;
};

// One observation per reporting interval. Never persist the choices made here.
struct PerformanceWindow {
    double seconds = 0, input = 0, processed = 0, fresh = 0;
    double chainMs = 0, chainP95 = 0, convertMs = 0, inferenceMs = 0;
    int target = 30, masks = 0, busy = 0, missing = 0, failures = 0;
    int compositeFailures = 0, backgroundOnly = 0, longFrames = 0;
    bool compatibility = false, outputStalled = false;
    bool pushing = false, reducible = false;
};

class AdaptivePerformance {
public:
    void Reset() {
        // A manual return to standard mode applies to the entire session.
        const auto guard = guard_;
        *this = {};
        guard_ = guard;
        guard_.Reset();
    }
    void ResetWindow() {
        guard_.Reset();
        slow_ = healthy_ = renderSlow_ = renderHealthy_ = 0;
        stalled_ = 0;
    }
    void DeclineFluent() { guard_.Decline(); fluent_ = false; }
    bool Fluent() const { return fluent_; }
    bool ReducePreview() const { return reducePreview_; }
    bool Emergency() const { return emergency_; }
    const char* Reason() const { return reason_; }
    MatteEngine Engine() const { return current_; }

    // Quality preference is a ceiling. Manual HD keeps HD through ordinary
    // lateness; a failed or persistently unusable model can still fall back.
    void Configure(bool ai, int preference, bool rvm, bool manualFluent, bool dml50 = false) {
        if (ai == ai_ && preference == preference_ && rvm == rvm_ && dml50 == dml50_ &&
            manualFluent == manual_) return;
        ai_ = ai;
        preference_ = preference;
        rvm_ = rvm;
        dml50_ = dml50;
        manual_ = manualFluent;
        // Fluent controls retouch and screen protection; it must not pin Auto
        // to Fast forever on a machine with ample headroom.
        const bool hasHeavy = dml50_ || rvm_;
        const bool fast = !ai || !hasHeavy || preference == 3;
        if (fast) {
            ceiling_ = MatteEngine::FastMediaPipe;
            current_ = MatteEngine::FastMediaPipe;
        } else if (dml50_) {
            ceiling_ = (preference == 2) ? MatteEngine::Rvm50DmlBal : MatteEngine::Rvm50DmlHd;
            // On DirectML GPU, ds=0.50 (224x126 encoder) costs only ~0.5-1ms more
            // than ds=0.40 (179x100) while preserving +17% more light-gray shoulder
            // coverage on close-ups. Start Auto directly at Rvm50DmlHd and step down
            // to Rvm50DmlBal only if a weak GPU actually exceeds 35ms.
            current_ = ceiling_;
        } else {
            ceiling_ = (preference == 2) ? MatteEngine::RvmBalanced : MatteEngine::RvmHairHd;
            // On CPU-only machines start Auto at RvmHairHd (448x252, ~16ms) rather
            // than RvmBalanced (320x180) which loses light-gray shoulders.
            current_ = (preference == 0) ? MatteEngine::RvmHairHd : ceiling_;
        }
        cooldown_ = 0;
        retrySeconds_ = 25;
        ResetWindow();
    }

    // A worker slower than the entire reuse budget will alternate between
    // foreground and background. Intervene before the next one-second report.
    void CheckDeadline(MatteEngine active, double inferenceMs, double periodMs,
                       bool expired, int failures) {
        if (!ai_ || active != current_ || active == MatteEngine::FastMediaPipe) return;
        if (failures >= 3 || (inferenceMs > periodMs &&
            (inferenceMs >= 180 || (expired && inferenceMs >= 120)))) {
            reason_ = failures >= 3 ? "model-error" : "matte-deadline";
            StepDown(true);
        }
    }

    void Observe(const PerformanceWindow& w) {
        if (w.seconds < 0.9 || w.seconds > 1.6 || w.input <= 0 || w.target <= 0) {
            ResetWindow();
            reason_ = "interrupted";
            return;
        }
        const double supply = std::min(w.input, double(w.target));
        const double budget = 1000.0 / supply;
        // One isolated frame past two periods is ordinary USB/OS jitter; only a
        // repeated pattern should disturb preview pacing or the recovery streak.
        const bool jitter = w.chainP95 > 1.5*budget || w.longFrames >= 2;
        const bool render = w.processed < .90*supply && (w.chainMs > .85*budget || jitter);
        const bool output = w.pushing && (w.outputStalled ||
                            (w.fresh < .90*w.processed && w.convertMs > .50*budget));
        const bool missing = w.masks > 0 && w.missing > .15*w.masks;
        const bool behind = w.masks > 0 && w.busy > .20*w.masks;
        const bool failed = ai_ && w.failures >= 3;
        const bool matte = ai_ && (failed || missing || behind || w.inferenceMs > 1.05*budget);
        reason_ = w.compositeFailures ? "composite" : failed ? "model-error" :
                  w.backgroundOnly ? "no-matte" : matte ? "matte" : render ? "render" :
                  output ? "output" : jitter ? "long-frame" : w.input < .80*w.target ? "source" :
                  w.compatibility ? "compatible" : "ok";
        if (w.compositeFailures && !failed) {
            // The mask is available. Changing the inference tier cannot fix GL.
            ResetWindow();
            return;
        }

        // When capture and processing stall together the measured supply can
        // hide overload. Require long processing times too, not just a slow camera.
        const bool stall = w.processed < .70*w.target && w.chainMs > 1500.0/w.target &&
                           w.chainP95 > 2000.0/w.target;
        stalled_ = stall ? std::min(2, stalled_+1) : 0;
        if (stalled_ >= 2) emergency_ = reducePreview_ = true;
        if (emergency_ && stall) reason_ = "stall";
        // Cut preview work first. Keep the sender and manual controls independent.
        renderSlow_ = render || output || jitter ? renderSlow_+1 : 0;
        if (renderSlow_ >= 3) reducePreview_ = true;
        const bool spare = !stall && !render && !output && !jitter && w.processed >= .95*supply &&
                           w.chainMs < .72*budget && w.chainP95 < budget;
        renderHealthy_ = spare ? renderHealthy_+1 : 0;
        if (renderHealthy_ >= 3) emergency_ = false;
        if (renderHealthy_ >= 20) {
            if (fluent_) { fluent_ = false; guard_.Reset(); }
            else reducePreview_ = false;
            renderHealthy_ = 0;
        }
        if (!manual_ && !fluent_ && guard_.Observe(w.pushing, w.reducible, w.seconds,
                w.target, w.input, w.processed, w.fresh, w.chainMs)) fluent_ = true;

        if (!ai_) return;
        if (cooldown_ > 0) --cooldown_;
        const bool automatic = preference_ == 0;
        const bool severe = missing || w.inferenceMs >= 145.0 ||
                            (render && behind && w.processed < .80*supply);
        const bool pressure = automatic ? (matte || (stall && emergency_)) : severe;
        slow_ = pressure ? slow_+1 : 0;
        // Empty windows, under-supplied cameras and startup spikes cannot trigger promotion.
        // Rvm50DmlBal -> Rvm50DmlHd only adds ~2ms (27ms -> 29ms on 780M), so allow
        // promotion when headroom is below 78% of budget (< 26.0ms for 30fps).
        double promoRatio = automatic ? .52 : .85;
        if (current_ == MatteEngine::Rvm50DmlBal) {
            promoRatio = automatic ? .78 : .88;
        } else if (current_ == MatteEngine::RvmHairHd && dml50_) {
            promoRatio = automatic ? .60 : .85;
        }
        const bool canTry = spare && !matte && w.input >= .85*w.target && w.inferenceMs > 0 &&
                            w.inferenceMs < promoRatio*budget && w.masks > 0;
        healthy_ = canTry ? healthy_+1 : 0;
        if (current_ != MatteEngine::FastMediaPipe && (failed || slow_ >= (automatic ? 3 : 5))) {
            StepDown(failed);
        } else if (current_ != ceiling_ && cooldown_ == 0 && healthy_ >= 25) {
            current_ = NextHigher(current_);
            slow_ = healthy_ = 0;
        }
    }

private:
    MatteEngine NextHigher(MatteEngine e) const {
        switch (e) {
            case MatteEngine::FastMediaPipe:
                return rvm_ ? MatteEngine::RvmBalanced
                            : (dml50_ ? MatteEngine::Rvm50DmlBal : MatteEngine::FastMediaPipe);
            case MatteEngine::RvmBalanced:
                return MatteEngine::RvmHairHd;
            case MatteEngine::RvmHairHd:
                return dml50_ ? MatteEngine::Rvm50DmlBal : MatteEngine::RvmHairHd;
            case MatteEngine::Rvm50DmlBal:
                return MatteEngine::Rvm50DmlHd;
            case MatteEngine::Rvm50DmlHd:
                return MatteEngine::Rvm50DmlHd;
        }
        return ceiling_;
    }

    void StepDown(bool emergency) {
        if (emergency) {
            current_ = MatteEngine::FastMediaPipe;
        } else {
            switch (current_) {
                case MatteEngine::Rvm50DmlHd:
                    current_ = MatteEngine::Rvm50DmlBal;
                    break;
                case MatteEngine::Rvm50DmlBal:
                    current_ = rvm_ ? MatteEngine::RvmHairHd : MatteEngine::FastMediaPipe;
                    break;
                case MatteEngine::RvmHairHd:
                    current_ = MatteEngine::RvmBalanced;
                    break;
                case MatteEngine::RvmBalanced:
                case MatteEngine::FastMediaPipe:
                    current_ = MatteEngine::FastMediaPipe;
                    break;
            }
        }
        cooldown_ = retrySeconds_;
        retrySeconds_ = std::min(300, 2*retrySeconds_);
        slow_ = healthy_ = 0;
    }
    AutoFluentGuard guard_;
    bool ai_ = false, manual_ = false, rvm_ = false, dml50_ = false;
    bool fluent_ = false, reducePreview_ = false;
    int preference_ = -1, slow_ = 0, healthy_ = 0, cooldown_ = 0, retrySeconds_ = 25;
    bool emergency_ = false;
    int renderSlow_ = 0, renderHealthy_ = 0, stalled_ = 0;
    MatteEngine current_ = MatteEngine::FastMediaPipe, ceiling_ = MatteEngine::FastMediaPipe;
    const char* reason_ = "warmup";
};

// An inference may span several video frames. Bound reuse by both source lag
// and wall age; do not keep a stale silhouette across a cut in an OBS feed.
class MatteContinuity {
public:
    enum class State { Exact, Reused, Missing, Expired, Rejected };
    void Reset() { *this = {}; }

    // Keep one unwarped snapshot only at a live AI tier change. Never retimestamp,
    // chain across switches, or use it after a failure or the first new result.
    void BeginSwitch(const PortraitMask& raw, MatteEngine from, MatteEngine to) {
        bridge_ = {};
        if (from != to && raw.valid && raw.rawSpace && raw.engine == from && raw.seq >= minimumSeq_) {
            bridge_ = raw;
            bridgeTarget_ = to;
        }
    }

    bool Bridge(PortraitMask& raw, uint64_t seq, double sourceMs, double now,
                MatteEngine target, bool protect, int failures) {
        if (!bridge_.valid) return false;
        if (raw.valid || protect || failures || target != bridgeTarget_ ||
            Check(bridge_, seq, sourceMs, now, bridge_.engine, 0, 0, true) != State::Reused) {
            bridge_ = {};
            return false;
        }
        raw = bridge_;
        return true;
    }

    bool Cut(const Frame& frame, uint64_t seq) {
        int changed = 0;
        for (int y = 0; y < 9; ++y) {
            const auto* row = frame.data.data() + size_t((2*y+1)*frame.height/18)*frame.stride;
            for (int x = 0; x < 16; ++x) {
                const auto* p = row + size_t((2*x+1)*frame.width/32)*4;
                auto& prev = samples_[16*y+x];
                const int luma = (p[0]+2*p[1]+p[2])/4;
                changed += std::abs(luma-prev) > 45;
                prev = uint8_t(luma);
            }
        }
        const bool cut = primed_ && changed > 80;
        primed_ = true;
        if (cut) {
            minimumSeq_ = seq;
            bridge_ = {};
            anchors_ = {};
        }
        return cut;
    }

    // Only move the head region of a late mask. Use the original inference
    // anchor every time, never accumulate offsets or drag the shoulders along.
    bool FollowHead(PortraitMask& m, const FaceLandmarks& lm, uint64_t seq) {
        if (!lm.valid || lm.held || lm.seq != seq || lm.weight < .65f ||
            lm.boxW <= .04f || lm.boxH <= .04f) return false;
        const Anchor head{seq, lm.boxX+lm.boxW*.5f, lm.boxY+lm.boxH*.5f, lm.boxW, lm.boxH};
        anchors_[seq % anchors_.size()] = head;
        if (!m.valid || !m.rawSpace || !m.seq || m.seq >= seq || m.width < 2 || m.height < 2 ||
            m.rgba.size() != size_t(m.width)*m.height*4) return false;
        const auto& old = anchors_[m.seq % anchors_.size()];
        if (old.seq != m.seq || std::fabs(head.w-old.w) > old.w*.25f ||
            std::fabs(head.h-old.h) > old.h*.25f) return false;
        const float dx = (head.x-old.x)*m.fitW*m.width;
        const float dy = (head.y-old.y)*m.fitH*m.height;
        if ((std::fabs(dx)<.25f && std::fabs(dy)<.25f) || std::abs(dx) > old.w*m.fitW*m.width*.65f ||
            std::abs(dy) > old.h*m.fitH*m.height*.55f) return false;
        const float cx = (m.fitX0+head.x*m.fitW)*m.width;
        const float cy = (m.fitY0+head.y*m.fitH)*m.height;
        const float w = head.w*m.fitW*m.width, h = head.h*m.fitH*m.height;
        if (w < 4 || h < 4) return false;
        // Feather the displacement to zero beyond the head and below the chin.
        // Copy in reverse motion order to avoid another full-size scratch mask.
        const int x0 = std::max(0, int(cx-1.6f*w)), x1 = std::min(m.width, int(cx+1.6f*w)+1);
        const int y0 = std::max(0, int(cy-1.8f*h)), y1 = std::min(m.height, int(cy+h)+1);
        for (int j=y0; j<y1; ++j) {
            const int y = dy > 0 ? y1-1-(j-y0) : j;
            const float v = (y+.5f-cy)/h;
            const float vertical = std::clamp(std::min((v+1.8f)*1.6f, (1-v)*1.8f),0.f,1.f);
            for (int i=x0; i<x1; ++i) {
                const int x = dx > 0 ? x1-1-(i-x0) : i;
                const float k = vertical*std::clamp((1.6f-std::fabs(x+.5f-cx)/w)*1.5f,0.f,1.f);
                // Sub-texel interpolation: integer steps would jump ~4px at 1080p HD.
                const float sx = x-k*dx, sy = y-k*dy;
                auto* dst = m.rgba.data()+(size_t(y)*m.width+x)*4;
                uint8_t a = 0;
                if (sx>=0 && sx<=m.width-1 && sy>=0 && sy<=m.height-1) {
                    const int ix = int(sx), iy = int(sy);
                    const auto* top = m.rgba.data()+(size_t(iy)*m.width+ix)*4;
                    const auto* bottom = iy+1<m.height ? top+m.width*4 : top;
                    const int right = ix+1<m.width ? 4 : 0;
                    const float u = sx-ix, v = sy-iy;
                    const float l = top[0]+u*(top[right]-top[0]);
                    const float r = bottom[0]+u*(bottom[right]-bottom[0]);
                    a = uint8_t(l+v*(r-l)+.5f);
                }
                dst[0]=dst[1]=dst[2]=a;
            }
        }
        return true;
    }

    State Check(const PortraitMask& mask, uint64_t seq, double sourceMs, double now,
                MatteEngine engine, double inferenceMs, double periodMs, bool protect) const {
        if (!mask.valid) return State::Missing;
        if (mask.seq > seq || mask.seq < minimumSeq_ || mask.engine != engine ||
            !std::isfinite(mask.sourceMs) || mask.sourceMs > sourceMs || mask.sourceMs > now)
            return State::Rejected;
        const double limit = protect ? 120.0 : std::clamp(2*inferenceMs + 1.5*periodMs, 120.0, 250.0);
        if (sourceMs-mask.sourceMs > limit || now-mask.sourceMs >= (protect ? 120.0 : 450.0))
            return State::Expired;
        return mask.seq == seq ? State::Exact : State::Reused;
    }
private:
    struct Anchor { uint64_t seq; float x, y, w, h; };
    std::array<Anchor, 32> anchors_{};
    std::array<uint8_t, 16*9> samples_{};
    PortraitMask bridge_;
    MatteEngine bridgeTarget_ = MatteEngine::FastMediaPipe;
    uint64_t minimumSeq_ = 0;
    bool primed_ = false;
};
