#include "beauty/freq_skin_filter.h"
#include "beauty/gl_fast_ops.h"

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
    uniform vec4 anchors;        // mouth and chin in face-local coordinates
    uniform vec4 lipAxes;        // inverse lip axes in the same frame

    float luma(vec3 rgb) { return dot(rgb, vec3(0.299, 0.587, 0.114)); }
    float band(float v, float lo, float hi) { return 1.0 - smoothstep(lo, hi, v); }
    // Compact bilateral kernel: a strong luma OR chroma edge gets zero weight,
    // even for samples at the far side of the smoothing footprint.
    void tap(vec2 off, vec3 guide, inout vec4 acc) {
        vec3 n = texture2D(inputImageTexture, textureCoordinate + off).rgb;
        vec3 d = n - guide;
        float dy = luma(d);
        vec2 dc = d.rg - d.gb;
        float w = max(0.0, 1.0 - 23.0*dy*dy - 42.0*dot(dc,dc));
        acc += vec4(n,1.0) * (w*w*w);
    }
    void ring(vec2 r, vec3 guide, inout vec4 acc) {
        tap(vec2( r.x,0.0),guide,acc);
        tap(vec2(-r.x,0.0),guide,acc);
        tap(vec2(0.0, r.y),guide,acc);
        tap(vec2(0.0,-r.y),guide,acc);
        tap(vec2( r.x, r.y)*0.71,guide,acc);
        tap(vec2(-r.x, r.y)*0.71,guide,acc);
        tap(vec2( r.x,-r.y)*0.71,guide,acc);
        tap(vec2(-r.x,-r.y)*0.71,guide,acc);
    }
    void surround(vec2 px, vec3 guide, out vec3 mid, out vec3 broad) {
        vec4 acc = vec4(guide,1.0)*1.5;
        ring(px*4.0,guide,acc);
        mid = acc.rgb / acc.a;
        // Guide the wider rings with denoised skin, not the dark centre of a
        // pore. Stagger their angles and anchor sparse support to the near ring.
        acc = vec4(mid,1.0)*2.5;
        tap(px*vec2( 8.5, 3.5),mid,acc);
        tap(px*vec2(-8.5, 3.5),mid,acc);
        tap(px*vec2( 8.5,-3.5),mid,acc);
        tap(px*vec2(-8.5,-3.5),mid,acc);
        tap(px*vec2( 3.5, 8.5),mid,acc);
        tap(px*vec2(-3.5, 8.5),mid,acc);
        tap(px*vec2( 3.5,-8.5),mid,acc);
        tap(px*vec2(-3.5,-8.5),mid,acc);
        ring(px*19.0,mid,acc);
        broad = acc.rgb / acc.a;
    }
    void main() {
        vec4 original = texture2D(inputImageTexture, textureCoordinate);
        if (skinSample.w < 0.001) { gl_FragColor = original; return; }
        vec2 uv = (textureCoordinate1-faceRect.xy) / faceRect.zw;
        float side = abs(uv.x-0.5);
        bool toneOn = skinControls.z + skinControls.w + frame.w > 0.001;
        bool inside = side <= 0.5 && uv.y >= 0.0 && uv.y <= 1.0;
        // A soft key light on the head, spilling onto the neck and shoulders.
        // Flat over the face, then a slow falloff: no mask edge to read.
        vec2 hd = (uv-vec2(0.5,0.46))*vec2(1.0/0.60,1.0/0.68);
        vec2 sd = (uv-vec2(0.5,1.55))*vec2(1.0/1.10,1.0/0.62);
        float dh = max(0.0,length(hd)-0.62), ds = max(0.0,length(sd)-0.42);
        float field = max(exp(-3.2*dh*dh),0.85*exp(-3.4*ds*ds)*smoothstep(0.78,1.18,uv.y));
        if (!inside && (!toneOn || field < 0.004)) {
            gl_FragColor = original; return;
        }
        vec4 detailMap = texture2D(inputImageTexture1, clamp(uv,0.0,1.0));
        float mesh = inside ? detailMap.a : 0.0;
        if (!toneOn && mesh < 0.025) { gl_FragColor = original; return; }

        vec3 c = original.rgb;
        float y = luma(c);
        vec2 chroma = vec2(c.r-c.g,c.g-c.b);
        // Compare to the pre-effect cheek statistics, allowing for a dimmer jaw.
        // Chroma distance alone would also admit a grey wall on a pale face.
        float relativeY = y / max(0.12,skinSample.x);
        vec2 cd = chroma - skinSample.zy * clamp(relativeY,0.55,1.15);
        float distance2 = dot(cd,cd);
        float visible = smoothstep(0.035,0.15,y) * band(y,0.89,0.995) * skinSample.w;
        // Trust the tracked mesh for smoothing, including skin under green spill.
        float meshSkin = band(distance2,0.014,0.060) * visible *
                         smoothstep(0.001,0.019,max(abs(chroma.x),abs(chroma.y)));
        vec2 mouth = uv-anchors.xy;
        vec2 lipUV = vec2(dot(mouth,lipAxes.xy),dot(mouth,lipAxes.zw));
        float lipDistance = dot(lipUV,lipUV);
        float lips = band(lipDistance,0.48,1.30);
        float mask = smoothstep(0.08,0.72,mesh) * meshSkin * (1.0-lips);
        float lowLight = band(skinSample.x,0.22,0.53);
        float amount = skinControls.x;
        float textureKeep = skinControls.y;
        if (amount > 0.001 && mask > 0.001) {
            vec2 px = frame.xy * frame.z;
            // Opposite pairs find steps; centre vs cross also catches a thin
            // wire/hair with equally bright skin on both sides. Keep this test
            // at sensor scale even when the wide footprint grows with the face.
            vec2 r = frame.xy * clamp(1.5*frame.z,1.25,2.0);
            vec3 a = texture2D(inputImageTexture,textureCoordinate+vec2(r.x,0.0)).rgb;
            vec3 b = texture2D(inputImageTexture,textureCoordinate-vec2(r.x,0.0)).rgb;
            vec3 d = texture2D(inputImageTexture,textureCoordinate+vec2(0.0,r.y)).rgb;
            vec3 e = texture2D(inputImageTexture,textureCoordinate-vec2(0.0,r.y)).rgb;
            vec3 fx = c - 0.5*(a+b), fy = c - 0.5*(d+e);
            vec3 fine = 0.5*(fx+fy);
            float step2 = max(dot(a-b,a-b),dot(d-e,d-e));
            float line2 = max(dot(fx,fx),dot(fy,fy));
            float edgeGate = band(max(step2,line2),0.009,0.036);
            vec3 mid, broad;
            surround(px,c-0.72*edgeGate*fine,mid,broad);
            float tMid = luma(mid);
            float tBroad = luma(broad);
            // Also protect the core of a soft, several-pixel-wide frame where
            // the immediate neighbours can all be the same shade of metal.
            edgeGate *= band(max(abs(y-tMid),abs(y-tBroad)),0.052,0.10);

            // Stronger on dark mottling than on the highlights shaping the nose
            // and cheeks. Texture adds back only sensor-scale luminance.
            float delta = clamp(tBroad-tMid,-0.045,0.075);
            float evenness = 0.36 + 0.26*amount + 0.32*smoothstep(-0.012,0.015,delta);
            float grain = luma(fine);
            grain *= band(abs(grain),0.045,0.085);
            float keep = textureKeep*textureKeep*(0.24+0.47*textureKeep) * mix(1.0,0.55,lowLight);
            float filteredY = tMid + delta*evenness + grain*keep;
            vec3 hue = mix(mid-vec3(tMid),broad-vec3(tBroad),0.56+0.32*amount);

            // Compare undertones at equal exposure. Only a dim lower-face patch
            // gets shadow relief, strongest for weak red / excess blue stubble.
            float lower = smoothstep(0.53,0.68,uv.y)*band(uv.y,0.88,0.98)*band(side,0.17,0.36);
            float shade = lower * smoothstep(0.012,0.090,skinSample.x-tBroad);
            vec2 ref = skinSample.zy * clamp(tBroad/max(0.12,skinSample.x),0.55,1.15);
            vec2 bias = ref - (hue.rg-hue.gb);
            float cool = smoothstep(0.006,0.048,max(bias.x,bias.y));
            float relief = shade * (0.010 + 0.023*cool + clamp(delta,0.0,0.012));
            vec2 adjust = clamp(bias,vec2(-0.060),vec2(0.060)) * (0.28+0.40*shade);
            vec3 correction = vec3(adjust.x,0.0,-adjust.y);
            hue += correction-vec3(luma(correction));
            float blend = amount * (1.0 + 1.6*(1.0-amount)*(1.0-0.60*amount));
            vec3 soft = mix(c,vec3(filteredY+relief)+hue,blend);

            // Gate the optional model with the same edge test as the GPU path.
            // Limit darkening and prevent small spots inverting to light dots.
            vec3 residual = detailMap.rgb - vec3(128.0/255.0);
            vec3 ai = clamp(2.0*residual*soft*(1.0-soft),vec3(-0.08),vec3(0.07))*amount*1.25;
            float room = max(0.0,tBroad + relief + 0.012 - luma(soft));
            float lift = luma(ai);
            ai += vec3(clamp(lift,-0.014*amount,room)-lift);
            c = mix(c,soft+ai,mask*edgeGate);
        }
        if (!toneOn) { gl_FragColor = vec4(c,original.a); return; }

        if (field < 0.004) { gl_FragColor = vec4(c,original.a); return; }
        // Gate by a low-frequency guide; per-pixel chroma tests turn codec
        // blocks on lenses and hair edges into patches.
        vec2 stepUV = frame.xy * (frame.z*3.2);
        vec3 guide = (c*2.0 + texture2D(inputImageTexture,textureCoordinate+stepUV).rgb +
                      texture2D(inputImageTexture,textureCoordinate-stepUV).rgb +
                      texture2D(inputImageTexture,textureCoordinate+vec2(stepUV.x,-stepUV.y)).rgb +
                      texture2D(inputImageTexture,textureCoordinate+vec2(-stepUV.x,stepUV.y)).rgb)/6.0;
        vec2 guideChroma = guide.rg-guide.gb;
        // A saturated green / blue backdrop is not part of the lit subject.
        float key = max(guide.g-max(guide.r,guide.b),guide.b-max(guide.r,guide.g));
        // Real light falls on everything on the head: inside the face outline
        // brows, eyes, lenses and lips are lit like skin. Outside it, any
        // coloured surface (skin under green spill too) keeps the light while
        // hair and dark clothes take most of it. A neutral wall stays as is.
        // The skin map is empty on brows, eyes and lips; use the face oval.
        float oval = length(vec2(side*2.05,(uv.y-0.50)*(uv.y < 0.50 ? 1.70 : 2.0)));
        float faceIn = inside ? band(oval,0.84,0.98)*smoothstep(-0.04,0.06,uv.y)*
                                max(smoothstep(0.02,0.30,mesh),band(oval,0.78,0.92)) : 0.0;
        float hued = smoothstep(0.012,0.040,max(abs(guideChroma.x),abs(guideChroma.y))) *
                     smoothstep(0.003,0.016,max(abs(chroma.x),abs(chroma.y)));
        float skinHue = smoothstep(-0.075,-0.015,guideChroma.x) *
                        smoothstep(-0.025,0.020,guide.r-guide.b);
        float dark = 0.85*band(luma(guide),0.26,0.42);
        float spill = field*max(max(hued,faceIn),dark);
        float lit = spill * band(key,0.10,0.17) * skinSample.w;
        // The two light falloffs meet below the jaw. Bridge the dip for
        // whitening only; leave the independent fill and ruddy controls alone.
        float white = skinControls.z;
        float bridge = 0.0;
        float whiteLight = lit;
        if (white > 0.001 && uv.y > anchors.w-0.30) {
            float below = uv.y-anchors.w;
            float centre = mix(anchors.z,0.5,smoothstep(-0.05,0.39,below));
            float width = 0.35+0.055*smoothstep(0.04,0.38,below);
            float zone = smoothstep(-0.30,-0.078,below)*band(below,0.46,0.77)*
                         band(abs(uv.x-centre),width,width+0.16);
            // Under the chin, green spill can cancel R-G even when G-B
            // is strongly positive. Use the local average for the skin hue.
            float warm = max(max(guide.r-guide.b,guideChroma.x),0.72*guideChroma.y);
            float neutral = smoothstep(0.001,0.012,max(abs(chroma.x),abs(chroma.y)));
            float skin = smoothstep(0.0,0.030,warm)*smoothstep(-0.10,-0.035,guideChroma.x)*
                         band(distance2,0.025,0.075)*smoothstep(0.095,0.255,luma(guide));
            // A blurred sample can straddle a dark collar. Check the actual
            // pixel against the face exposure, with more room under the jaw.
            float collar = smoothstep(0.015,0.18,below);
            float edge = smoothstep(0.19+0.22*collar,0.42+0.16*collar,relativeY);
            bridge = zone*skin*neutral*edge*band(key,0.045,0.14)*(1.0-lips);
            whiteLight = mix(lit,skinSample.w,bridge);
        }
        if (whiteLight < 0.002) { gl_FragColor = vec4(c,original.a); return; }

        // Exposure like added light: a per-channel screen curve opens shadows
        // and midtones, rolls into highlights without clipping and keeps hue.
        // The lift is interpolated linearly so 50 is half of 100.
        float light = clamp(luma(c),0.0,1.0);
        float middle = 4.0*light*(1.0-light);
        float core = exp(-4.0*dot(hd,hd));
        float fill = 0.85*frame.w*core*(1.0+0.32*lowLight) + 0.22*skinControls.w;
        float amountY = min(white+fill,1.25);
        vec3 opened = vec3(1.0)-pow(max(vec3(1.0)-c,vec3(0.0)),vec3(1.40));
        vec3 toned = c + (opened-c)*amountY;
        // Clear excess yellow, no blue-grey: only the part of G-B above a
        // natural warm skin, and never more than a few levels.
        float yellow = clamp(guideChroma.y-0.005,0.0,0.090);
        toned.b += 0.85*white*yellow*middle*skinHue;
        // Ruddy: a warm peach flush at constant luma, less on already red skin.
        float rosy = skinControls.w * skinHue * band(chroma.x,0.19,0.34) * band(c.r,0.82,1.0) *
                     smoothstep(0.0,0.6,field*field);
        vec3 peach = vec3(0.056,-0.019,-0.020+0.32*yellow);
        toned += (peach-vec3(luma(peach))) * rosy * middle;
        vec3 result = mix(c,toned,lit*(1.0-0.10*lips));
        if (bridge > 0.001) {
            // Reuse the cheek curve and only add the missing part. A small
            // shadow lift keeps the jaw contour, instead of flattening it.
            vec3 delta = opened-c;
            delta.b += 0.85*yellow*middle*skinHue;
            float shade = smoothstep(0.02,0.24,skinSample.x-luma(guide));
            float red = clamp(0.76*skinSample.z-guideChroma.x,0.0,0.095);
            vec3 balance = vec3(0.51*red,0.0,0.065*yellow);
            vec3 adjust = balance-vec3(luma(balance))+vec3(shade*(0.021+0.026*band(luma(guide),0.32,0.48)));
            float extra = amountY-min(fill,1.25);
            result += (whiteLight-lit)*extra*delta + white*bridge*skinSample.w*middle*adjust;
        }
        gl_FragColor = vec4(clamp(result,0.0,1.0),original.a);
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
    mapActive_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        map_.reset(); neutral_.reset(); filter_.reset();
    });
}

void FreqSkinFilter::Update(int w, int h, const FreqSkinParams& p, const PortraitMap* m) {
    if (!filter_) return;
    const bool validMap = (m && m->confidence > 0 && m->w > 0 && m->h > 0 && !m->rgba.empty());
    if (!validMap) {
        if (!mapActive_) return;
        mapActive_ = false;
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
            auto* prog = filter_->GetGlProgram();
            if (!prog) return;
            prog->SetUniformValue("faceRect",0.f,0.f,1.f,1.f);
            prog->SetUniformValue("skinSample",0.f,0.f,0.f,0.f);
        });
        return;
    }

    // Reuse persistent kSize x kSize SourceImage via glTexSubImage2D inside the
    // same SyncRunWithContext as the uniforms (zero per-frame texture alloc & 1 hop).
    bool needCreate = (!map_ || !glfast::Ready());
    if (needCreate) {
        map_ = gpupixel::SourceImage::CreateFromBuffer(m->kSize, m->kSize, 4, m->rgba.data());
    }
    mapActive_ = (map_ != nullptr);
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (!needCreate && map_) {
            auto fb = map_->GetFramebuffer();
            if (!fb || !glfast::UploadRgbaSubImage(fb->GetTexture(), m->kSize, m->kSize, m->rgba.data())) {
                mapActive_ = false;
            }
        }
        auto* prog = filter_->GetGlProgram();
        if (!prog) return;
        if (!mapActive_) {
            prog->SetUniformValue("faceRect",0.f,0.f,1.f,1.f);
            prog->SetUniformValue("skinSample",0.f,0.f,0.f,0.f);
            return;
        }
        const float scale = std::clamp(w*m->w/290.0f,0.60f,2.6f);
        prog->SetUniformValue("frame",1.0f/w,1.0f/h,scale,p.fill);
        prog->SetUniformValue("faceRect",m->x,m->y,m->w,m->h);
        prog->SetUniformValue("skinSample",m->light,m->yellow,m->redness,m->confidence);
        prog->SetUniformValue("anchors",m->lipX,m->lipY,m->jawX,m->jawY);
        prog->SetUniformValue("lipAxes",m->lipUx,m->lipUy,m->lipVx,m->lipVy);
        prog->SetUniformValue("skinControls",p.smooth,p.textureKeep,p.white,p.ruddy);
    });
}

void FreqSkinFilter::RenderMapInput() {
    if (filter_) filter_->SetInputFramebuffer(((mapActive_ && map_) ? map_ : neutral_)->GetFramebuffer(),
                                               gpupixel::NoRotation, 1);
}
