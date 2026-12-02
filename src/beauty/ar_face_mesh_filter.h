// ------------------------------------------------------------------
// ar_face_mesh_filter.h - True OpenGL 468-Vertex 3D AR Face Mesh UV Renderer
//
// Uses Google MediaPipe's official canonical 468-landmark face topology
// (852 triangles with open eye & inner-mouth apertures) to rasterize ANY
// standard transparent MediaPipe / Spark AR / Effect House UV makeup PNG
// directly onto the live face on the GPU, then composites it with a
// skin-aware cosmetic shader (Multiply/SoftLight/Screen hybrid).
//
// Zero CPU readback, zero subclassing of gpupixel::Filter, full UTF-8 path
// support via WIC, and open ar_effects\ folder hot-import support.
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "beauty/transform_filter.h"
#include "face/face_tracker.h"

namespace gpupixel {
class Filter;
class GPUPixelFramebuffer;
class GPUPixelGLProgram;
class SourceImage;
}  // namespace gpupixel

struct ArEffectEntry {
    std::string name;      // display name (leading "01_" stripped, UTF-8)
    std::string sortKey;   // original filename stem for deterministic ordering
    std::string fullPath;  // absolute UTF-8 path to transparent UV PNG
};

// Scans <dir> for *.png / *.jpg / *.jpeg (sorted, UTF-8).
std::vector<ArEffectEntry> ScanArEffectsDir(const std::string& dirUtf8);

class ArFaceMeshFilter {
public:
    ArFaceMeshFilter() = default;
    ~ArFaceMeshFilter() { Shutdown(); }

    bool Init(const std::string& name = "ArFaceMeshFilter");
    void Shutdown();

    bool Ready() const { return compositeFilter_ != nullptr; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return compositeFilter_; }

    void SetImageSize(int width, int height);

    // Loads & caches a transparent MediaPipe-468 UV PNG texture (UTF-8 path).
    // Empty path clears the active AR effect.
    bool SetEffectFile(const std::string& utf8Path);
    bool HasLoadedEffect() const { return uvLoaded_; }
    const std::string& LoadedPath() const { return loadedPath_; }

    // Rasterizes the 468-vertex 852-triangle UV mesh into meshFb_ on the GPU
    // and binds it to slot 1 of compositeFilter_ before upstream renders.
    void RenderMeshInput(const FaceLandmarks& lm, const TransformParams& xf, bool enabled);

private:
    bool LoadGlFunctions();
    bool EnsureMeshFramebuffer(int w, int h);

    std::shared_ptr<gpupixel::Filter> compositeFilter_;
    gpupixel::GPUPixelGLProgram* meshProgram_ = nullptr;
    uint32_t posAttr_ = 0;
    uint32_t uvAttr_ = 0;

    std::shared_ptr<gpupixel::GPUPixelFramebuffer> meshFb_;
    std::shared_ptr<gpupixel::GPUPixelFramebuffer> dummyFb_;
    std::shared_ptr<gpupixel::SourceImage> uvImage_;

    int width_ = 1920;
    int height_ = 1080;
    int meshFbW_ = 0;
    int meshFbH_ = 0;
    std::string loadedPath_;
    bool uvLoaded_ = false;
    bool glLoaded_ = false;

    std::vector<float> ndcVerts_;
};
