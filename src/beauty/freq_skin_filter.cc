#include "beauty/freq_skin_filter.h"

#include <gpupixel/gpupixel.h>
#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"
#include <algorithm>

namespace {
const char* kPass = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    void main() { gl_FragColor = texture2D(inputImageTexture, textureCoordinate); }
)";

// Geometry and model correction are a single small texture, independently of
// the video resolution. Camera pixels never make a round trip through the net.
const char* kSkin = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;
    uniform vec4 faceRect;
    uniform vec4 skinControls;   // smoothing, texture, white, ruddy
    uniform vec4 frame;          // dx, dy, face-relative radius, fill
    uniform vec4 skinSample;     // median luma, G-B, R-G, track confidence

    float luma(vec3 rgb) { return dot(rgb, vec3(0.299, 0.587, 0.114)); }
    float band(float v, float lo, float hi) { return 1.0 - smoothstep(lo, hi, v); }
    void tap(vec2 off, vec3 c, float range, inout vec3 acc, inout float mass) {
        vec3 n = texture2D(inputImageTexture, textureCoordinate + off).rgb;
        vec3 diff = n - c;
        float w = exp(-dot(diff,diff) * range);
        acc += n*w;
        mass += w;
    }
    // Two rings, so wide radii do not leave ghost copies of single pores.
    vec3 surround(vec2 r, vec3 c, float range) {
        vec3 sum = c * 0.65;
        float mass = 0.65;
        tap(vec2( r.x,0.0),c,range,sum,mass);
        tap(vec2(-r.x,0.0),c,range,sum,mass);
        tap(vec2(0.0, r.y),c,range,sum,mass);
        tap(vec2(0.0,-r.y),c,range,sum,mass);
        tap(vec2( r.x, r.y)*0.71,c,range,sum,mass);
        tap(vec2(-r.x, r.y)*0.71,c,range,sum,mass);
        tap(vec2( r.x,-r.y)*0.71,c,range,sum,mass);
        tap(vec2(-r.x,-r.y)*0.71,c,range,sum,mass);
        tap(vec2( r.x, r.y*0.38)*0.5,c,range,sum,mass);
        tap(vec2(-r.x, r.y*0.38)*0.5,c,range,sum,mass);
        tap(vec2( r.x,-r.y*0.38)*0.5,c,range,sum,mass);
        tap(vec2(-r.x,-r.y*0.38)*0.5,c,range,sum,mass);
        tap(vec2( r.x*0.38, r.y)*0.5,c,range,sum,mass);
        tap(vec2(-r.x*0.38, r.y)*0.5,c,range,sum,mass);
        tap(vec2( r.x*0.38,-r.y)*0.5,c,range,sum,mass);
        tap(vec2(-r.x*0.38,-r.y)*0.5,c,range,sum,mass);
        return sum / mass;
    }
    void main() {
        vec4 original = texture2D(inputImageTexture, textureCoordinate);
        if (skinSample.w < 0.001) { gl_FragColor = original; return; }
        vec2 uv = (textureCoordinate1-faceRect.xy) / faceRect.zw;
        // Tone and light reach the neck and ears; smoothing stays on the mesh.
        float reach = band(length((uv-vec2(0.5,0.62))*vec2(0.95,0.70)),0.80,1.55);
        if (reach < 0.001) { gl_FragColor = original; return; }
        float inside = step(0.0,min(uv.x,uv.y)) * step(max(uv.x,uv.y),1.0);
        vec4 detailMap = texture2D(inputImageTexture1, clamp(uv,0.0,1.0));
        vec3 c = original.rgb;
        float y = luma(c);
        // Use measured cheek chroma rather than assuming a single skin colour.
        vec2 cd = vec2(c.r-c.g,c.g-c.b) - skinSample.zy;
        // Whitening, face light and smoothing use the wide skin gate: face,
        // ears, neck and shadowed skin all count.
        float meshSkin = smoothstep(0.03,0.16,y) * band(y,0.92,1.0) *
                         band(dot(cd,cd),0.018,0.085) * skinSample.w;
        float body = meshSkin * reach;
        float mask = smoothstep(0.03,0.90,detailMap.a) * inside * meshSkin;
        // Ruddy also needs warm hue near the cheeks' brightness. Hair shares the
        // hue of skin but is much darker, and would otherwise turn red.
        float warmHue = smoothstep(0.0,0.03,c.r-c.g) * smoothstep(-0.03,0.0,c.g-c.b);
        float rosyGate = warmHue * smoothstep(skinSample.x-0.30,skinSample.x-0.17,y);
        float lowLight = band(skinSample.x,0.22,0.53);
        float amount = skinControls.x;
        float textureKeep = skinControls.y;
        float white = skinControls.z;
        if (amount > 0.001 && mask > 0.001) {
            vec2 px = frame.xy * frame.z;
            vec3 mid = surround(px * 6.0, c, 9.0);
            vec3 broad = surround(px * 15.0, c, 6.0);
            float tMid = luma(mid);
            float tBroad = luma(broad);
            float edge = smoothstep(0.10,0.24,abs(y-tBroad));
            // Pores are small and low in contrast; blemishes are larger. Clip the
            // returned detail so 质感保留 restores grain, not spots.
            float pore = clamp(y-tMid,-0.060,0.060);
            // 0 = fully smoothed grain, 10 = most of the camera's own grain.
            // Progressive, so the default (6) still reads as smoothed. Broad
            // tone stays evened either way. Low light gives back less, as its
            // grain is mostly sensor noise.
            float keep = 0.85*textureKeep*sqrt(textureKeep) * mix(1.0,0.55,lowLight) * (1.0-0.4*amount);
            // Fill small shadows toward, never past, the surrounding tone, or
            // freckles turn into light dots.
            float delta = clamp(tBroad - tMid,-0.09,0.11);
            float fill = min(1.0, 0.25+0.35*amount + (delta>0.0 ? 0.40 : 0.20));
            float filteredY = tMid + delta*fill + pore*keep;
            vec3 hue = mix(mid-vec3(tMid),broad-vec3(tBroad),0.5);
            // Pull only local red blotches toward the measured skin hue.
            float redExcess = clamp(hue.r-hue.g - skinSample.z - 0.03, 0.0, 0.05);
            hue -= vec3(0.48,-0.19,-0.26)*redExcess;
            vec3 soft = mix(c, vec3(filteredY)+hue, min(1.0,amount*1.7)*(1.0-0.85*edge));
            // ModelScope blend-layer composition. A zero residual (128/255) is
            // exactly neutral while inference is warming up.
            vec3 residual = detailMap.rgb - vec3(128.0/255.0);
            vec3 ai = clamp(2.0*residual*soft*(1.0-soft),vec3(-0.08),vec3(0.07))*amount*1.25;
            // The 160px model sees small blemishes as blobs; never lift a pixel
            // above the surrounding skin, or spots invert into light dots.
            float room = max(0.0, tBroad + 0.012 - luma(soft));
            float lift = luma(ai);
            if (lift > room) ai -= vec3(lift - room);
            soft += ai;
            c = mix(c, soft, mask);
        }
        float light = luma(c);
        float middle = 4.0*light*(1.0-light);
        float shoulder = band(light,0.72,0.99);
        float lift = white * mix(0.11,0.26,band(skinSample.x,0.28,0.77));
        float radial = band(length((uv-vec2(0.5,0.47))*vec2(1.08,0.9)),0.10,0.75);
        lift += frame.w * (0.10 + 0.14*radial) * (1.0 + 0.35*lowLight);
        float lit = light + lift*middle*shoulder;
        vec3 tint = c-vec3(light);
        // Control strong warm casts while preserving the person's skin undertone.
        float warm = clamp(skinSample.y-0.045,0.0,0.15)*white*middle;
        tint += warm*vec3(-0.052,-0.073,0.51);
        vec3 toned = vec3(lit) + tint*(1.0-0.16*white);
        float cheek = smoothstep(0.05,0.24,abs(uv.x-0.5)) * band(abs(uv.y-0.58),0.08,0.32) * inside;
        // Same reach as whitening (face, ears, neck), slightly warmer on the cheeks.
        float rosy = skinControls.w * middle * (0.75+0.25*cheek) * band(toned.r-toned.g,0.20,0.40) * rosyGate;
        toned += vec3(0.080,-0.016,-0.002)*rosy;
        gl_FragColor = vec4(clamp(mix(c,toned,body),0.0,1.0),original.a);
    }
)";
}  // namespace

bool FreqSkinFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kPass);
        if (filter_ && filter_->InitWithFragmentShaderString(kSkin, 2)) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    const uint8_t zero[] = {128,128,128,0};
    if (ok) neutral_ = gpupixel::SourceImage::CreateFromBuffer(1,1,4,zero);
    if (!ok || !neutral_) { Shutdown(); return false; }
    return true;
}

void FreqSkinFilter::Shutdown() {
    if (!filter_ && !map_ && !neutral_) return;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        map_.reset(); neutral_.reset(); filter_.reset();
    });
}

void FreqSkinFilter::Update(int w, int h, const FreqSkinParams& p, const PortraitMap* m) {
    if (!filter_) return;
    map_.reset();
    if (m && m->confidence>0 && m->w>0 && m->h>0 && !m->rgba.empty()) {
        map_ = gpupixel::SourceImage::CreateFromBuffer(m->kSize,m->kSize,4,m->rgba.data());
    }
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        auto* prog = filter_->GetGlProgram();
        if (!prog) return;
        if (!map_) {
            prog->SetUniformValue("faceRect",0.f,0.f,1.f,1.f);
            prog->SetUniformValue("skinSample",0.f,0.f,0.f,0.f);
            return;
        }
        const float scale = std::clamp(w*m->w/290.0f,0.60f,2.6f);
        prog->SetUniformValue("frame",1.0f/w,1.0f/h,scale,p.fill);
        prog->SetUniformValue("faceRect",m->x,m->y,m->w,m->h);
        prog->SetUniformValue("skinSample",m->light,m->yellow,m->redness,m->confidence);
        prog->SetUniformValue("skinControls",p.smooth,p.textureKeep,p.white,p.ruddy);
    });
}

void FreqSkinFilter::RenderMapInput() {
    if (filter_) filter_->SetInputFramebuffer((map_ ? map_ : neutral_)->GetFramebuffer(),
                                               gpupixel::NoRotation, 1);
}
