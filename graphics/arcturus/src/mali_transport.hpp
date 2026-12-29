// Mali-G720 MC8 (MT6899, /dev/darwin-mali) Transport for arcturus-engine.
//
// SPDX-License-Identifier: MIT
//
// Holds a live /dev/darwin-mali file descriptor, reusable GPU scratch buffers
// (code/desc/geom/chunk/sync/upload), a zero-copy MiniIOSurface import cache,
// and an AIR -> Valhall/5th-Gen shader cache. Unsupported shaders/passes fall
// back cleanly to the wrapped cpu::openProcessor() Transport while keeping
// chipId() reporting Mali-G720 (0xc8700010) and counting hardware hits vs fallbacks.
#pragma once

#include <memory>
#include <string>

#include "arcturus-engine/gpu.hpp"

#ifdef ARCTURUS_ENGINE_MALI
#include "arcturus-engine/mali_exec.hpp"
#endif

namespace arcturus::engine::mali {

struct Stats {
    uint64_t computeHits = 0;
    uint64_t gfxHits = 0;
    uint64_t fallbacks = 0;
    uint64_t errors = 0;
    uint64_t totalUs = 0;
    uint64_t cachedShaders = 0;
    uint64_t cachedSurfaces = 0;
};

#ifdef ARCTURUS_ENGINE_MALI

struct BufInput {
    const void* data = nullptr;
    uint64_t size = 0;
};

struct TexInput {
    uint32_t surfaceId = 0;
    const void* cpuData = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    enum mali_pixel_fmt fmt = MALI_FMT_BGRA8_UNORM;
    bool nearest = false;
    bool repeat = false;
};

struct GfxInputs {
    BufInput vsBufs[MALI_MAX_BUF_SLOTS]{};
    BufInput fsBufs[MALI_MAX_BUF_SLOTS]{};
    const void* indexData = nullptr;
    uint64_t indexBytes = 0;
    uint32_t indexElemSize = 0;  // 0 = non-indexed, 2 = uint16, 4 = uint32
    TexInput fsTex[MALI_MAX_TEX_SLOTS]{};
    uint32_t numFsTex = 0;
    const struct mali_vertex_desc* vertexDesc = nullptr;
};

struct ComputeInputs {
    BufInput bufs[MALI_MAX_BUF_SLOTS]{};
    bool writeBack[MALI_MAX_BUF_SLOTS]{};
    void* outPtrs[MALI_MAX_BUF_SLOTS]{};
};

// Open /dev/darwin-mali and return a Transport backed by real Mali-G720 hardware
// with transparent CPU fallback for features not yet emitted by mali_pan.c.
std::unique_ptr<Transport> openTransport(std::string* why);

// Query live hardware counters from a Transport opened with openTransport().
bool queryStats(const Transport& t, Stats* out);
void recordFallback(Transport& t);

// Execute a compute job on Mali-G720 hardware (returns 0 on success, <0 on fallback/error).
// Uploads CPU buffers from `inputs` into the reusable AS1 upload pool and copies back writable outputs.
int runComputeJob(Transport& t, const void* csBc, size_t csSize,
                  struct mali_compute_job* job,
                  const ComputeInputs* inputs,
                  uint32_t* outUs, std::string* why);

// Execute a VS+FS graphics job on Mali-G720 hardware (returns 0 on success, <0 on fallback/error).
// Imports targetSurfaceId zero-copy into job->fb_gva, uploads bound VS/FS/index buffers and CPU textures
// (or imports IOSurface textures zero-copy), executes Pass A + Pass B, and syncs the target surface.
int runGfxJob(Transport& t, const void* vsBc, size_t vsSize,
              const void* fsBc, size_t fsSize,
              uint32_t targetSurfaceId,
              struct mali_gfx_job* job,
              const GfxInputs* inputs,
              uint32_t* outUsA, uint32_t* outUsB, std::string* why);

#endif  // ARCTURUS_ENGINE_MALI

}  // namespace arcturus::engine::mali
