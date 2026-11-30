// ------------------------------------------------------------------
// native_props.cc
// ------------------------------------------------------------------
#include "capture/native_props.h"

std::atomic<bool>& NativePropsRequested() {
    static std::atomic<bool> flag{false};
    return flag;
}
