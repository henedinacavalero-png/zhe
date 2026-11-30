// ------------------------------------------------------------------
// frame_pipeline.h - hook point between capture and beauty processing.
//
// V1 uses the passthrough default. V2 (RobustVideoMatting background
// removal) only needs a new implementation of IFramePreprocessor and a
// registration call in app.cc -- capture, beauty and streaming code stay
// untouched.
// ------------------------------------------------------------------
#pragma once

#include "frame.h"

class IFramePreprocessor {
public:
    virtual ~IFramePreprocessor() = default;

    // Return false to drop the frame. Default: keep it untouched.
    virtual bool Process(Frame& frame) {
        (void)frame;
        return true;
    }

    virtual const char* Name() const { return "passthrough"; }
};