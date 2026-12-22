#pragma once

#include <memory>
#include <string>
#include "beauty/portrait_detail.h"

namespace gpupixel {
class Filter;
class SourceImage;
}

struct FreqSkinParams {
    float smooth = 0.0f;
    float textureKeep = 0.6f;
    float white = 0.0f;
    float ruddy = 0.0f;
    float fill = 0.0f;
};

class FreqSkinFilter {
public:
    ~FreqSkinFilter() { Shutdown(); }
    bool Init(const std::string& name = "FreqSkinFilter");
    void Shutdown();
    bool Ready() const { return filter_ != nullptr; }
    bool IsActive() const { return mapActive_; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    void Update(int width, int height, const FreqSkinParams& params, const PortraitMap* map);
    void RenderMapInput();
private:
    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> neutral_, map_;
    bool mapActive_ = false;
};
