// ------------------------------------------------------------------
// ort_shared_env.cc
// ------------------------------------------------------------------
#include "face/ort_shared_env.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>

#include <algorithm>
#include <mutex>
#include <thread>

#include "log.h"

OrtSharedState::~OrtSharedState() {
    env.reset();
    _heapmin();
}

namespace ort_shared {

namespace {
std::mutex g_envMu;
std::weak_ptr<OrtSharedState> g_envWeak;
}  // namespace

std::shared_ptr<OrtSharedState> Acquire(std::string& err) {
    std::lock_guard<std::mutex> lk(g_envMu);
    if (auto existing = g_envWeak.lock()) {
        return existing;
    }

    if (!LoadLibraryA("onnxruntime.dll")) {
        err = "onnxruntime.dll not found next to the executable";
        return nullptr;
    }

    auto state = std::make_shared<OrtSharedState>();
    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    // Cap shared global intra-op threads to keep thread count and stack memory low
    // while giving RVM + FaceMesh plenty of parallelism without starving GL/UI.
    state->globalThreads = (hw >= 12) ? 4 : ((hw >= 8) ? 3 : 2);

    try {
        Ort::ThreadingOptions tp;
        tp.SetGlobalIntraOpNumThreads(state->globalThreads);
        tp.SetGlobalInterOpNumThreads(1);
        tp.SetGlobalSpinControl(0);
        state->env = std::make_unique<Ort::Env>(tp, ORT_LOGGING_LEVEL_WARNING, "beauty_vcam");
        state->hasGlobalPool = true;
    } catch (const std::exception&) {
        try {
            state->env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "beauty_vcam");
            state->hasGlobalPool = false;
        } catch (const std::exception& e) {
            err = std::string("ort env: ") + e.what();
            return nullptr;
        }
    }

    try {
        // Register ONE shared CPU arena with arena_extend_strategy = 1 (kSameAsRequested)
        // instead of ORT's default kNextPowerOfTwo (which rounds 17MB -> 32MB, 33MB -> 64MB).
        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::ArenaCfg arenaCfg(0 /* max_mem: auto */, 1 /* kSameAsRequested */,
                               256 * 1024 /* initial_chunk */, 256 * 1024 /* max_dead_bytes */);
        state->env->CreateAndRegisterAllocator(mem, arenaCfg);
        state->hasSharedArena = true;
    } catch (const std::exception& e) {
        Logf("[ORT] shared arena registration skipped: %s", e.what());
        state->hasSharedArena = false;
    }

    Logf("[ORT] shared env ready (global_threads=%d pool=%d shared_arena=%d)",
         state->globalThreads, state->hasGlobalPool ? 1 : 0, state->hasSharedArena ? 1 : 0);

    g_envWeak = state;
    return state;
}

void ConfigureSessionOptions(const OrtSharedState& state, Ort::SessionOptions& opts,
                             bool useSharedArena, int fallbackIntraThreads, bool useGlobalPool,
                             bool allowPrepacking) {
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    opts.AddConfigEntry("session.intra_op.allow_spinning", "0");
    opts.AddConfigEntry("session.inter_op.allow_spinning", "0");
    // Avoid keeping a second prepacked copy of Conv/MatMul weights in RAM unless
    // explicitly opted in for small INT8 models where prepacking cuts latency ~35%.
    if (!allowPrepacking) {
        opts.AddConfigEntry("session.disable_prepacking", "1");
    }

    if (useGlobalPool && state.hasGlobalPool) {
        opts.DisablePerSessionThreads();
    } else {
        opts.SetIntraOpNumThreads(std::max(1, fallbackIntraThreads));
        opts.SetInterOpNumThreads(1);
    }

    if (useSharedArena && state.hasSharedArena) {
        opts.EnableCpuMemArena();
        opts.AddConfigEntry("session.use_env_allocators", "1");
    } else if (useSharedArena) {
        opts.EnableCpuMemArena();
    } else {
        opts.DisableCpuMemArena();
        opts.DisableMemPattern();
    }
}

Ort::RunOptions MakeShrinkRunOptions() {
    Ort::RunOptions ro;
    ro.AddConfigEntry("memory.enable_memory_arena_shrinkage", "cpu:0");
    return ro;
}

void TrimHeap() {
    _heapmin();
}

void TrimWorkingSet() {
    _heapmin();
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

}  // namespace ort_shared
