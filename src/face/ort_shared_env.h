// ------------------------------------------------------------------
// ort_shared_env.h - Process-wide shared ONNX Runtime Environment,
// global thread pool, and kSameAsRequested CPU memory arena.
//
// Reference-counted via std::shared_ptr so:
//   1. All models share ONE Ort::Env. Real-time vision sessions share its
//      non-spinning pool and can share its kSameAsRequested CPU arena.
//      Background retouch uses a separate bounded pool to avoid blocking them.
//   2. When the last AI module shuts down (including at probe/app exit),
//      Ort::Env and its arena/threads are destroyed deterministically before
//      main() returns (no Windows DLL-unload deadlock).
//   3. Delay-loaded onnxruntime.dll is never touched until Acquire() runs.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>

#include "onnxruntime_cxx_api.h"

struct OrtSharedState {
    std::unique_ptr<Ort::Env> env;
    bool hasSharedArena = false;
    bool hasGlobalPool = false;
    int globalThreads = 2;

    ~OrtSharedState();
};

namespace ort_shared {

// Acquires (or lazily creates) the shared ONNX Runtime environment.
// Returns nullptr and populates err if onnxruntime.dll is missing or init fails.
std::shared_ptr<OrtSharedState> Acquire(std::string& err);

// Configures SessionOptions for low memory footprint and zero CPU spinning.
//   - useSharedArena = true:  hot 30Hz models (FaceMesh, SelfieSeg, RVM) share
//                             the env's kSameAsRequested CPU arena.
//   - useSharedArena = false: infrequent/heavy models (YuNet 1Hz, SkinRetouch 5Hz)
//                             disable the CPU arena and mem pattern so peak
//                             activation buffers return to the OS immediately.
void ConfigureSessionOptions(const OrtSharedState& state, Ort::SessionOptions& opts,
                             bool useSharedArena, int fallbackIntraThreads = 2,
                             bool useGlobalPool = true, bool allowPrepacking = false);

// Builds RunOptions requesting ORT to shrink the CPU memory arena after Run().
Ort::RunOptions MakeShrinkRunOptions();

// Returns unused CRT heap segments back to Windows after unloading heavy models.
void TrimHeap();

// Trims CRT heap and flushes cold one-time init/shader-compiler pages from the
// working set (call only right after heavy model load/unload, never per-frame).
void TrimWorkingSet();

}  // namespace ort_shared
