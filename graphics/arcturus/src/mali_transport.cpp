// Mali-G720 MC8 (MT6899, /dev/darwin-mali) Transport implementation.
//
// SPDX-License-Identifier: MIT
#ifdef ARCTURUS_ENGINE_MALI

#include "mali_transport.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "arcturus-engine/cpu.hpp"
#include "arcturus-engine/target.hpp"
#include "uapi/board/mali.h"

namespace arcturus::engine::mali {

namespace {

constexpr uint64_t kCodePoolSize   = 256u * 1024u;
constexpr uint64_t kDescPoolSize   = 0x4000u;              // 16 KB (mali_emitted_pass::desc)
constexpr uint64_t kGeomPoolSize   = 64u * 1024u;
constexpr uint64_t kChunkPoolSize  = 2u * 1024u * 1024u;
constexpr uint64_t kSyncPoolSize   = 4096u;
constexpr uint64_t kUploadPoolSize = 4u * 1024u * 1024u;   // 4 MiB per-draw AS1 staging pool
constexpr uint32_t kRingSlots      = 4u;                   // max desc/geom/chunk/sync slots (ARCTURUS_MALI_RING_SLOTS overrides 1..4)
constexpr uint32_t kDefaultTimeoutMs = 250u;
constexpr uint32_t kMaxRecoveries  = 2u;                   // bounded reset_csg() attempts before wedging
constexpr uint32_t kMaxConsecutiveTimeouts = 4u;           // consecutive timeouts before disabling HW ring
constexpr uint32_t kMaxCachedSurfaces = 128u;              // keep well under kernel MALI_MAX_BOS (2048)
constexpr uint32_t kZeroChunkSize  = 64u * 1024u;          // static scratch block for full BO scrubbing

const uint8_t* zeroBlock64k() {
    static const uint8_t kZeros[kZeroChunkSize]{};
    return kZeros;
}

uint32_t readRingSlotCount() {
    const char* env = std::getenv("ARCTURUS_MALI_RING_SLOTS");
    if (env == nullptr || env[0] == '\0') return kRingSlots;
    char* end = nullptr;
    const long v = std::strtol(env, &end, 10);
    if (end == env || v < 1) return kRingSlots;
    return v > long(kRingSlots) ? kRingSlots : uint32_t(v);
}

struct CachedSurface {
    mali_bo_ref ref{};
    bool writable = false;
    uint64_t lastUse = 0;
};

uint64_t fnv1a(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

struct ShaderPair {
    mali_compiled_shader vs{};
    mali_compiled_shader fs{};
};

class MaliTransport final : public Transport {
public:
    MaliTransport(mali_device* dev, std::unique_ptr<Transport> cpu)
        : dev_(dev), cpu_(std::move(cpu)) {}

    ~MaliTransport() override {
        std::lock_guard<std::mutex> g(hwLock_);
        for (auto& kv : csCache_) mali_pan_free_shader(&kv.second);
        csCache_.clear();
        for (auto& kv : gfxCache_) {
            mali_pan_free_shader(&kv.second.vs);
            mali_pan_free_shader(&kv.second.fs);
        }
        gfxCache_.clear();
        for (auto& kv : surfCache_) mali_dev_bo_free(dev_, &kv.second.ref);
        surfCache_.clear();
        freeScratch();
        if (dev_ != nullptr) {
            mali_dev_close_hw(dev_);
            dev_ = nullptr;
        }
    }

    int call(uint32_t request, void* data, size_t size) override {
        if (request == kGetParam && size == sizeof(MsmParam)) {
            auto* p = static_cast<MsmParam*>(data);
            if (p->param == kParamGpuId || p->param == kParamChipId) {
                p->value = kMaliG720Id;
                return 0;
            }
        }
        return cpu_->call(request, data, size);
    }

    void* map(uint32_t handle, uint64_t size) override { return cpu_->map(handle, size); }
    void unmap(uint32_t handle, void* address) override { cpu_->unmap(handle, address); }
    int64_t nowNs() override { return cpu_->nowNs(); }

    bool isMali() const override { return true; }
    bool isProcessor() const override { return true; }

    int runJob(std::function<void()> job, const std::vector<std::pair<uint32_t, bool>>& uses, uint32_t* fence) override {
        return cpu_->runJob(std::move(job), uses, fence);
    }

    void catchUp() override { cpu_->catchUp(); }

    void noteFallback() { fallbacks_.fetch_add(1, std::memory_order_relaxed); }

    Stats stats() const {
        Stats s;
        s.computeHits = computeHits_.load(std::memory_order_relaxed);
        s.gfxHits = gfxHits_.load(std::memory_order_relaxed);
        s.fallbacks = fallbacks_.load(std::memory_order_relaxed);
        s.errors = errors_.load(std::memory_order_relaxed);
        s.totalUs = totalUs_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(hwLock_);
        s.cachedShaders = csCache_.size() + gfxCache_.size();
        s.cachedSurfaces = surfCache_.size();
        return s;
    }

    int runCompute(const void* csBc, size_t csSize, mali_compute_job* job,
                   const ComputeInputs* inputs, uint32_t* outUs, std::string* why) {
        if (csBc == nullptr || csSize == 0 || job == nullptr) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "invalid compute job";
            return -EINVAL;
        }
        if (hwWedged_.load(std::memory_order_relaxed)) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "mali ring disabled after repeated timeouts";
            return -EIO;
        }
        std::lock_guard<std::mutex> g(hwLock_);
        if (hwWedged_.load(std::memory_order_relaxed)) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "mali ring disabled after repeated timeouts";
            return -EIO;
        }
        if (!ensureScratch(why)) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            return -ENOMEM;
        }
        if (const int readyRc = checkReadyLocked(why); readyRc != 0) {
            return readyRc;
        }
        uploadCursor_ = 0;

        uint64_t uploadedOff[MALI_MAX_BUF_SLOTS]{};
        bool uploaded[MALI_MAX_BUF_SLOTS]{};
        if (inputs != nullptr) {
            for (uint32_t i = 0; i < MALI_MAX_BUF_SLOTS; i++) {
                if (inputs->bufs[i].data == nullptr || inputs->bufs[i].size == 0) continue;
                uint64_t off = 0, gva = 0;
                if (!uploadLocked(inputs->bufs[i].data, inputs->bufs[i].size, 256u, &off, &gva, why)) {
                    fallbacks_.fetch_add(1, std::memory_order_relaxed);
                    return -E2BIG;
                }
                uploaded[i] = true;
                uploadedOff[i] = off;
                job->ssbo_gva[i] = gva;
                job->ubo_gva[i] = gva;
            }
        }

        const uint64_t key = fnv1a(csBc, csSize);
        auto it = csCache_.find(key);
        if (it == csCache_.end()) {
            mali_compiled_shader cs{};
            char err[256] = {};
            if (mali_pan_compile_air(csBc, csSize, &cs, err, sizeof(err)) != 0) {
                fallbacks_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = err[0] ? err : "mali compute compile failed";
                return -ENOTSUP;
            }
            it = csCache_.emplace(key, cs).first;
        }
        const mali_compiled_shader& cs = it->second;
        const uint32_t slot = nextSlot();
        mali_bo_ref& codeBo = codeBo_[slot];
        mali_bo_ref& descBo = descBo_[slot];
        mali_bo_ref& syncBo = syncBo_[slot];
        if (cs.bin_size > codeBo.size) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "compute shader exceeds code pool";
            return -E2BIG;
        }
        if (mali_dev_bo_write(dev_, &codeBo, 0, cs.bin, cs.bin_size) != 0) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "BO_WRITE compute code failed";
            return -EIO;
        }
        job->cs = &cs;
        job->code_gva = codeBo.gpu_va;
        job->desc_gva = descBo.gpu_va;
        job->sync_gva = syncBo.gpu_va;
        if (job->sync_val == 0) job->sync_val = nextSync();

        mali_emitted_pass pass{};
        char err[256] = {};
        if (mali_pan_emit_compute(job, &pass, err, sizeof(err)) != 0) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = err[0] ? err : "mali_pan_emit_compute failed";
            return -ENOTSUP;
        }
        if (mali_dev_bo_write(dev_, &descBo, 0, pass.desc, pass.desc_size) != 0) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "BO_WRITE compute desc failed";
            return -EIO;
        }
        uint32_t us = 0;
        const int rc = mali_dev_run_compute(dev_, &pass, &syncBo, job->sync_val, kDefaultTimeoutMs, &us, err, sizeof(err));
        if (outUs) *outUs = us;
        if (rc != 0) {
            if (rc == -EAGAIN) {
                fallbacks_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = err[0] ? err : "CSG0 not ready";
                return rc;
            }
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (rc == -ETIMEDOUT) {
                handleTimeoutLocked("CS", slot, us, 0, err);
            }
            if (why) *why = err[0] ? err : "mali_dev_run_compute failed";
            return rc;
        }
        consecutiveTimeouts_ = 0;
        recoveryAttempts_ = 0;
        if (inputs != nullptr) {
            for (uint32_t i = 0; i < MALI_MAX_BUF_SLOTS; i++) {
                if (uploaded[i] && inputs->writeBack[i] && inputs->outPtrs[i] != nullptr) {
                    if (mali_dev_bo_read(dev_, &uploadBo_, uploadedOff[i], inputs->outPtrs[i], uint32_t(inputs->bufs[i].size)) != 0) {
                        errors_.fetch_add(1, std::memory_order_relaxed);
                        if (why) *why = "BO_READ compute output failed";
                        return -EIO;
                    }
                }
            }
        }
        computeHits_.fetch_add(1, std::memory_order_relaxed);
        totalUs_.fetch_add(us, std::memory_order_relaxed);
        const uint64_t hits = computeHits_.load(std::memory_order_relaxed);
        if (hits == 1 || (hits % 60) == 0) {
            std::fprintf(stderr, "ArcturusEngine[mali]: CS hit #%llu (%u us, fb=%llu err=%llu)\n",
                         (unsigned long long)hits, us,
                         (unsigned long long)fallbacks_.load(std::memory_order_relaxed),
                         (unsigned long long)errors_.load(std::memory_order_relaxed));
        }
        return 0;
    }

    int runGfx(const void* vsBc, size_t vsSize, const void* fsBc, size_t fsSize,
               uint32_t targetSurfaceId, mali_gfx_job* job,
               const GfxInputs* inputs, uint32_t* outUsA, uint32_t* outUsB, std::string* why) {
        if (vsBc == nullptr || vsSize == 0 || fsBc == nullptr || fsSize == 0 || job == nullptr) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "invalid gfx job";
            return -EINVAL;
        }
        if (hwWedged_.load(std::memory_order_relaxed)) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "mali ring disabled after repeated timeouts";
            return -EIO;
        }
        std::lock_guard<std::mutex> g(hwLock_);
        if (hwWedged_.load(std::memory_order_relaxed)) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "mali ring disabled after repeated timeouts";
            return -EIO;
        }
        if (!ensureScratch(why)) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            return -ENOMEM;
        }
        if (const int readyRc = checkReadyLocked(why); readyRc != 0) {
            return readyRc;
        }
        uploadCursor_ = 0;

        bool hasTargetBo = false;
        mali_bo_ref targetRef{};
        if (targetSurfaceId != 0) {
            bool fresh = false;
            if (!importSurfaceLocked(targetSurfaceId, true, 0u, &targetRef, &fresh, why)) {
                fallbacks_.fetch_add(1, std::memory_order_relaxed);
                return -ENOENT;
            }
            if ((job->fb_width != 0 && targetRef.width != 0 && job->fb_width != targetRef.width) ||
                (job->fb_height != 0 && targetRef.height != 0 && job->fb_height != targetRef.height) ||
                (job->fb_stride != 0 && targetRef.bytes_per_row != 0 && job->fb_stride != targetRef.bytes_per_row)) {
                static std::atomic<uint32_t> dimWarnLogs{0};
                if (dimWarnLogs.fetch_add(1, std::memory_order_relaxed) < 4) {
                    std::fprintf(stderr,
                                 "ArcturusEngine[mali]: target sid=%u dim mismatch job=%ux%u str=%u vs surf=%ux%u str=%u\n",
                                 targetSurfaceId, job->fb_width, job->fb_height, job->fb_stride,
                                 targetRef.width, targetRef.height, targetRef.bytes_per_row);
                }
            }
            // Flush/invalidate cached target surface even when do_clear=1 so dirty CPU cache lines
            // cannot later evict over freshly rendered GPU pixels. Fresh imports were already flushed
            // inside DARWIN_MALI_IOC_BO_IMPORT_SURF.
            if (!fresh && mali_dev_bo_sync(dev_, &targetRef, 0, targetRef.size) != 0) {
                errors_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = "BO_SYNC target (pre) failed";
                return -EIO;
            }
            hasTargetBo = true;
            job->fb_gva = targetRef.gpu_va;
            if (job->fb_width == 0) job->fb_width = targetRef.width;
            if (job->fb_height == 0) job->fb_height = targetRef.height;
            if (job->fb_stride == 0) job->fb_stride = targetRef.bytes_per_row;
        }

        if (inputs != nullptr) {
            for (uint32_t i = 0; i < MALI_MAX_BUF_SLOTS; i++) {
                if (inputs->vsBufs[i].data != nullptr && inputs->vsBufs[i].size != 0) {
                    uint64_t off = 0, gva = 0;
                    if (!uploadLocked(inputs->vsBufs[i].data, inputs->vsBufs[i].size, 256u, &off, &gva, why)) {
                        fallbacks_.fetch_add(1, std::memory_order_relaxed);
                        return -E2BIG;
                    }
                    job->vs_ssbo_gva[i] = gva;
                    job->vs_ubo_gva[i] = gva;
                }
                if (inputs->fsBufs[i].data != nullptr && inputs->fsBufs[i].size != 0) {
                    uint64_t off = 0, gva = 0;
                    if (!uploadLocked(inputs->fsBufs[i].data, inputs->fsBufs[i].size, 256u, &off, &gva, why)) {
                        fallbacks_.fetch_add(1, std::memory_order_relaxed);
                        return -E2BIG;
                    }
                    job->fs_ssbo_gva[i] = gva;
                    job->fs_ubo_gva[i] = gva;
                }
            }
            if (inputs->indexData != nullptr && inputs->indexBytes != 0 &&
                (inputs->indexElemSize == 2u || inputs->indexElemSize == 4u)) {
                uint64_t off = 0, gva = 0;
                if (!uploadLocked(inputs->indexData, inputs->indexBytes, 64u, &off, &gva, why)) {
                    fallbacks_.fetch_add(1, std::memory_order_relaxed);
                    return -E2BIG;
                }
                job->index_gva = gva;
                job->index_size = inputs->indexElemSize;
            }
            const uint32_t ntex = inputs->numFsTex < MALI_MAX_TEX_SLOTS ? inputs->numFsTex : MALI_MAX_TEX_SLOTS;
            job->num_fs_tex = ntex;
            for (uint32_t i = 0; i < ntex; i++) {
                const TexInput& ti = inputs->fsTex[i];
                mali_tex_desc& td = job->fs_tex[i];
                td = {};
                td.width = ti.width;
                td.height = ti.height;
                td.stride = ti.stride;
                td.fmt = ti.fmt;
                td.nearest = ti.nearest ? 1u : 0u;
                td.repeat = ti.repeat ? 1u : 0u;
                if (ti.surfaceId != 0) {
                    mali_bo_ref texRef{};
                    bool fresh = false;
                    if (!importSurfaceLocked(ti.surfaceId, false, targetSurfaceId, &texRef, &fresh, why)) {
                        fallbacks_.fetch_add(1, std::memory_order_relaxed);
                        return -ENOENT;
                    }
                    if (!fresh && mali_dev_bo_sync(dev_, &texRef, 0, texRef.size) != 0) {
                        errors_.fetch_add(1, std::memory_order_relaxed);
                        if (why) *why = "BO_SYNC texture failed";
                        return -EIO;
                    }
                    td.gpu_va = texRef.gpu_va;
                    if (td.width == 0) td.width = texRef.width;
                    if (td.height == 0) td.height = texRef.height;
                    if (td.stride == 0) td.stride = texRef.bytes_per_row;
                } else if (ti.cpuData != nullptr && ti.width != 0 && ti.height != 0 && ti.stride != 0) {
                    const uint64_t bytes = uint64_t(ti.stride) * uint64_t(ti.height);
                    uint64_t off = 0, gva = 0;
                    if (!uploadLocked(ti.cpuData, bytes, 256u, &off, &gva, why)) {
                        fallbacks_.fetch_add(1, std::memory_order_relaxed);
                        return -E2BIG;
                    }
                    td.gpu_va = gva;
                }
            }
        }

        const mali_vertex_desc* vdesc = (inputs != nullptr) ? inputs->vertexDesc : nullptr;
        uint64_t key = fnv1a(fsBc, fsSize, fnv1a(vsBc, vsSize) ^ 0x9e3779b97f4a7c15ULL);
        if (vdesc != nullptr) {
            key = fnv1a(vdesc, sizeof(*vdesc), key ^ 0x517cc1b727220a95ULL);
        }
        auto it = gfxCache_.find(key);
        if (it == gfxCache_.end()) {
            ShaderPair sp{};
            char err[256] = {};
            if (mali_pan_compile_air_pair(vsBc, vsSize, fsBc, fsSize, vdesc, &sp.vs, &sp.fs, err, sizeof(err)) != 0) {
                fallbacks_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = err[0] ? err : "mali VS+FS compile failed";
                return -ENOTSUP;
            }
            it = gfxCache_.emplace(key, sp).first;
        }
        const uint32_t slot = nextSlot();
        mali_bo_ref& codeBo = codeBo_[slot];
        mali_bo_ref& descBo = descBo_[slot];
        mali_bo_ref& geomBo = geomBo_[slot];
        mali_bo_ref& chunkBo = chunkBo_[slot];
        mali_bo_ref& syncBo = syncBo_[slot];
        const ShaderPair& sp = it->second;
        const uint64_t fsOff = alignUp(sp.vs.bin_size, 256u);
        if (fsOff + sp.fs.bin_size > codeBo.size) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "VS+FS pair exceeds code pool";
            return -E2BIG;
        }
        if (mali_dev_bo_write(dev_, &codeBo, 0, sp.vs.bin, sp.vs.bin_size) != 0 ||
            mali_dev_bo_write(dev_, &codeBo, fsOff, sp.fs.bin, sp.fs.bin_size) != 0) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "BO_WRITE gfx code failed";
            return -EIO;
        }
        job->vs = &sp.vs;
        job->fs = &sp.fs;
        job->vs_gva = codeBo.gpu_va;
        job->fs_gva = codeBo.gpu_va + fsOff;
        job->desc_gva = descBo.gpu_va;
        job->geom_gva = geomBo.gpu_va;
        job->chunk_gva = chunkBo.gpu_va;
        job->chunk_size = uint32_t(chunkBo.size);
        job->sync_gva = syncBo.gpu_va;
        if (job->sync_a_val == 0) job->sync_a_val = nextSync();
        if (job->sync_b_val == 0) job->sync_b_val = nextSync();

        mali_emitted_pass pass{};
        char err[256] = {};
        if (mali_pan_emit_gfx(job, &pass, err, sizeof(err)) != 0) {
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = err[0] ? err : "mali_pan_emit_gfx failed";
            return -ENOTSUP;
        }
        if (mali_dev_bo_write(dev_, &descBo, 0, pass.desc, pass.desc_size) != 0) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "BO_WRITE gfx desc failed";
            return -EIO;
        }
        if (slotDirty_[slot]) {
            if (zeroBoLocked(geomBo, geomBo.size) != 0 ||
                zeroBoLocked(chunkBo, chunkBo.size) != 0) {
                errors_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = "BO_WRITE zero geom/chunk pool failed";
                return -EIO;
            }
        }
        slotDirty_[slot] = true;

        static std::atomic<uint32_t> dbgLogs{0};
        const uint32_t dnum = dbgLogs.fetch_add(1, std::memory_order_relaxed);
        if (dnum < 3) {
            std::fprintf(stderr,
                "ArcturusEngine[mali]: GFX #%u slot=%u/%u %ux%u str=%u clr=%u bl=%u v=%u idx=%u tex=%u "
                "vs(r=%u,tls=%u,fau=%u,vry=%u,sec=%u,sz=%u) fs(r=%u,tls=%u,fau=%u,sz=%u) vt=%u fr=%u\n",
                dnum, slot, activeSlots_, job->fb_width, job->fb_height, job->fb_stride,
                job->do_clear, unsigned(job->blend), job->vertex_count, job->index_size, job->num_fs_tex,
                sp.vs.work_reg_count, sp.vs.tls_size, sp.vs.fau_count, sp.vs.vary_size_bytes, sp.vs.secondary_enable, sp.vs.bin_size,
                sp.fs.work_reg_count, sp.fs.tls_size, sp.fs.fau_count, sp.fs.bin_size,
                pass.vt_count, pass.frag_count);
            std::fprintf(stderr,
                "ArcturusEngine[mali]: #%u vas desc=%#llx hctx=%#llx geom=%#llx chunk=%#llx/%#x "
                "sync=%#llx(%#x/%#x) fb=%#llx\n",
                dnum,
                (unsigned long long)job->desc_gva,
                (unsigned long long)(job->desc_gva + 0x1040u),
                (unsigned long long)job->geom_gva,
                (unsigned long long)job->chunk_gva,
                job->chunk_size,
                (unsigned long long)job->sync_gva,
                job->sync_a_val,
                job->sync_b_val,
                (unsigned long long)job->fb_gva);
            std::fprintf(stderr, "ArcturusEngine[mali]: #%u frag[0..13]:", dnum);
            for (uint32_t k = 0; k < pass.frag_count && k < 14; k++) {
                std::fprintf(stderr, " %016llx", (unsigned long long)pass.frag_cmds[k]);
            }
            std::fprintf(stderr, "\n");
            uint32_t fb_w[4] = {}, tc_w[4] = {}, bl_w[4] = {};
            std::memcpy(fb_w, pass.desc + 0x200u, 16);
            std::memcpy(tc_w, pass.desc + 0x180u, 16);
            std::memcpy(bl_w, pass.desc + 0x080u, 16);
            std::fprintf(stderr, "ArcturusEngine[mali]: #%u desc blend=%08x.%08x.%08x.%08x tctx=%08x.%08x.%08x.%08x fbd=%08x.%08x.%08x.%08x\n",
                         dnum, bl_w[0], bl_w[1], bl_w[2], bl_w[3],
                         tc_w[0], tc_w[1], tc_w[2], tc_w[3],
                         fb_w[0], fb_w[1], fb_w[2], fb_w[3]);
        }
        uint32_t usA = 0, usB = 0;
        const int rc = mali_dev_run_gfx(dev_, &pass, &syncBo, job->sync_a_val, job->sync_b_val,
                                        kDefaultTimeoutMs, &usA, &usB, err, sizeof(err));
        if (outUsA) *outUsA = usA;
        if (outUsB) *outUsB = usB;
        if (rc != 0) {
            if (rc == -EAGAIN) {
                fallbacks_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = err[0] ? err : "CSG0 not ready";
                return rc;
            }
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (dnum < 6 || rc == -ETIMEDOUT) {
                std::fprintf(stderr, "ArcturusEngine[mali]: #%u slot=%u failed after %u+%u us (rc=%d): %s\n",
                             dnum, slot, usA, usB, rc, err[0] ? err : "?");
            }
            if (rc == -ETIMEDOUT) {
                handleTimeoutLocked("GFX", slot, usA, usB, err);
            }
            if (why) *why = err[0] ? err : "mali_dev_run_gfx failed";
            return rc;
        }
        consecutiveTimeouts_ = 0;
        recoveryAttempts_ = 0;
        if (hasTargetBo) {
            if (mali_dev_bo_sync(dev_, &targetRef, 0, targetRef.size) != 0) {
                errors_.fetch_add(1, std::memory_order_relaxed);
                if (why) *why = "BO_SYNC target (post) failed";
                return -EIO;
            }
        }
        gfxHits_.fetch_add(1, std::memory_order_relaxed);
        totalUs_.fetch_add(uint64_t(usA) + uint64_t(usB), std::memory_order_relaxed);
        const uint64_t hits = gfxHits_.load(std::memory_order_relaxed);
        if (hits == 1 || hits <= 5 || (hits % 60) == 0) {
            std::fprintf(stderr, "ArcturusEngine[mali]: GFX hit #%llu (%u+%u us, %ux%u clr=%u v=%u idx=%u tex=%u fb=%llu err=%llu shaders=%zu surfs=%zu)\n",
                         (unsigned long long)hits, usA, usB,
                         job->fb_width, job->fb_height, job->do_clear,
                         job->vertex_count, job->index_size, job->num_fs_tex,
                         (unsigned long long)fallbacks_.load(std::memory_order_relaxed),
                         (unsigned long long)errors_.load(std::memory_order_relaxed),
                         gfxCache_.size(), surfCache_.size());
        }
        return 0;
    }

private:
    int checkReadyLocked(std::string* why) {
        // Never submit work until CSG0 has granted ALL endpoints (compute+frag+tiler = 0x10808)
        // and csg_state != 0 (matching DARWIN_MALI_IOC_SUBMIT); submitting early triggers
        // cs_fatal=0x3049 and poisons the ring buffer.
        uint32_t ep = 0, epReq = 0, st = 0;
        const int qrc = mali_dev_query_status(dev_, &ep, &epReq, &st);
        if (qrc != 0) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "mali_dev_query_status failed";
            return qrc;
        }
        if ((ep & DARWIN_MALI_EP_ALL) != DARWIN_MALI_EP_ALL || st == 0) {
            static std::atomic<uint32_t> epWaitLogs{0};
            if (epWaitLogs.fetch_add(1, std::memory_order_relaxed) < 6) {
                std::fprintf(stderr, "ArcturusEngine[mali]: wait-ep ep=%#x/%#x st=%#x (not submitting yet)\n",
                             ep, epReq, st);
            }
            fallbacks_.fetch_add(1, std::memory_order_relaxed);
            if (why) *why = "waiting for CSG0 ep=0x10808";
            return -EAGAIN;
        }
        return 0;
    }

    void handleTimeoutLocked(const char* kind, uint32_t slot, uint32_t usA, uint32_t usB, const char* err) {
        uint32_t preEp = 0, preReq = 0, preSt = 0;
        (void)mali_dev_query_status(dev_, &preEp, &preReq, &preSt);
        ++consecutiveTimeouts_;
        for (uint32_t i = 0; i < kRingSlots; i++) {
            slotDirty_[i] = true;
        }
        std::fprintf(stderr,
                     "ArcturusEngine[mali]: %s timeout #%u/%u slot=%u (%u+%u us) pre ep=%#x/%#x st=%#x err=%s\n",
                     kind, consecutiveTimeouts_, kMaxConsecutiveTimeouts, slot, usA, usB,
                     preEp, preReq, preSt, (err && err[0]) ? err : "?");
        if (recoveryAttempts_ < kMaxRecoveries) {
            ++recoveryAttempts_;
            uint32_t postEp = 0, postSt = 0;
            const int rrc = mali_dev_reset_csg(dev_, &postEp, &postSt);
            uint32_t qEp = postEp, qReq = 0, qSt = postSt;
            (void)mali_dev_query_status(dev_, &qEp, &qReq, &qSt);
            const bool ready = (rrc == 0) && ((qEp & DARWIN_MALI_EP_ALL) == DARWIN_MALI_EP_ALL) && (qSt != 0);
            std::fprintf(stderr,
                         "ArcturusEngine[mali]: reset_csg recovery #%u/%u rc=%d post ep=%#x/%#x st=%#x ready=%d\n",
                         recoveryAttempts_, kMaxRecoveries, rrc, qEp, qReq, qSt, ready ? 1 : 0);
        }
        if (consecutiveTimeouts_ >= kMaxConsecutiveTimeouts) {
            hwWedged_.store(true, std::memory_order_relaxed);
            std::fprintf(stderr,
                         "ArcturusEngine[mali]: disabling Mali ring after %u consecutive timeouts (%u reset_csg attempts)\n",
                         consecutiveTimeouts_, recoveryAttempts_);
        }
    }

    int zeroBoLocked(const mali_bo_ref& bo, uint64_t bytes) {
        const uint8_t* zeros = zeroBlock64k();
        uint64_t off = 0;
        const uint64_t total = bytes < bo.size ? bytes : bo.size;
        while (off < total) {
            const uint64_t rem = total - off;
            const uint32_t chunk = rem > kZeroChunkSize ? kZeroChunkSize : uint32_t(rem);
            const int rc = mali_dev_bo_write(dev_, &bo, off, zeros, chunk);
            if (rc != 0) return rc;
            off += chunk;
        }
        return 0;
    }

    bool ensureScratch(std::string* why) {
        if (scratchReady_) return true;
        activeSlots_ = readRingSlotCount();
        // Kick CSG0 at most ONCE if endpoints are not yet granted; do NOT loop reset_csg()
        // because each TERMINATE interrupts the MCU's endpoint grant state machine.
        {
            uint32_t ep = 0, epReq = 0, st = 0;
            const int qrc = mali_dev_query_status(dev_, &ep, &epReq, &st);
            std::fprintf(stderr, "ArcturusEngine[mali]: initial qrc=%d ep=%#x/%#x st=%#x ringSlots=%u\n",
                         qrc, ep, epReq, st, activeSlots_);
            if (qrc == 0 && ((ep & DARWIN_MALI_EP_ALL) != DARWIN_MALI_EP_ALL || st == 0)) {
                const int rrc = mali_dev_reset_csg(dev_, &ep, &st);
                std::fprintf(stderr, "ArcturusEngine[mali]: after single reset_csg rc=%d ep=%#x st=%#x\n",
                             rrc, ep, st);
            }
        }
        for (uint32_t i = 0; i < kRingSlots; i++) {
            if (mali_dev_bo_alloc(dev_, kCodePoolSize, DARWIN_MALI_BO_EX, &codeBo_[i]) != 0 ||
                mali_dev_bo_alloc(dev_, kDescPoolSize, DARWIN_MALI_BO_WR, &descBo_[i]) != 0 ||
                mali_dev_bo_alloc(dev_, kGeomPoolSize, DARWIN_MALI_BO_WR, &geomBo_[i]) != 0 ||
                mali_dev_bo_alloc(dev_, kChunkPoolSize, DARWIN_MALI_BO_WR, &chunkBo_[i]) != 0 ||
                mali_dev_bo_alloc(dev_, kSyncPoolSize, DARWIN_MALI_BO_WR, &syncBo_[i]) != 0) {
                freeScratch();
                if (why) *why = "failed to allocate Mali ring-buffer BO pools";
                return false;
            }
            slotDirty_[i] = false;
        }
        if (mali_dev_bo_alloc(dev_, kUploadPoolSize, DARWIN_MALI_BO_WR, &uploadBo_) != 0) {
            freeScratch();
            if (why) *why = "failed to allocate Mali upload pool";
            return false;
        }
        scratchReady_ = true;
        return true;
    }

    void freeScratch() {
        for (uint32_t i = 0; i < kRingSlots; i++) {
            mali_dev_bo_free(dev_, &codeBo_[i]);
            mali_dev_bo_free(dev_, &descBo_[i]);
            mali_dev_bo_free(dev_, &geomBo_[i]);
            mali_dev_bo_free(dev_, &chunkBo_[i]);
            mali_dev_bo_free(dev_, &syncBo_[i]);
            slotDirty_[i] = false;
        }
        mali_dev_bo_free(dev_, &uploadBo_);
        scratchReady_ = false;
    }

    uint32_t nextSlot() {
        const uint32_t count = activeSlots_ > 0u ? activeSlots_ : kRingSlots;
        const uint32_t s = ringIdx_ % count;
        ringIdx_ = (s + 1u) % count;
        return s;
    }

    bool uploadLocked(const void* src, uint64_t size, uint64_t align,
                      uint64_t* outOff, uint64_t* outGva, std::string* why) {
        const uint64_t off = alignUp(uploadCursor_, align);
        if (size > 0xffffffffu || off + size > uploadBo_.size) {
            if (why) *why = "AS1 upload pool exhausted";
            return false;
        }
        if (mali_dev_bo_write(dev_, &uploadBo_, off, src, uint32_t(size)) != 0) {
            if (why) *why = "BO_WRITE upload pool failed";
            return false;
        }
        uploadCursor_ = off + size;
        *outOff = off;
        *outGva = uploadBo_.gpu_va + off;
        return true;
    }

    bool importSurfaceLocked(uint32_t sid, bool rw, uint32_t protectedSid,
                             mali_bo_ref* outRef, bool* outFresh, std::string* why) {
        auto it = surfCache_.find(sid);
        if (it != surfCache_.end()) {
            if (!rw || it->second.writable) {
                it->second.lastUse = ++surfUseSeq_;
                *outRef = it->second.ref;
                if (outFresh) *outFresh = false;
                return true;
            }
            // Upgrade RO texture mapping to RW render-target mapping before GPU writes to it.
            mali_dev_bo_free(dev_, &it->second.ref);
            surfCache_.erase(it);
        }
        while (surfCache_.size() >= kMaxCachedSurfaces) {
            auto victim = surfCache_.end();
            for (auto cand = surfCache_.begin(); cand != surfCache_.end(); ++cand) {
                if (cand->first == sid || cand->first == protectedSid) continue;
                if (victim == surfCache_.end() || cand->second.lastUse < victim->second.lastUse) {
                    victim = cand;
                }
            }
            if (victim == surfCache_.end()) break;
            mali_dev_bo_free(dev_, &victim->second.ref);
            surfCache_.erase(victim);
        }
        mali_bo_ref ref{};
        const int rc = mali_dev_import_surface(dev_, sid, rw ? 1 : 0, &ref);
        if (rc != 0) {
            if (why) *why = "BO_IMPORT_SURF failed for sid " + std::to_string(sid);
            return false;
        }
        CachedSurface entry{ref, rw, ++surfUseSeq_};
        surfCache_.emplace(sid, entry);
        *outRef = ref;
        if (outFresh) *outFresh = true;
        return true;
    }

    uint32_t nextSync() {
        uint32_t v = syncSeq_++;
        return v == 0 ? (syncSeq_++) : v;
    }

    mutable std::mutex hwLock_;
    mali_device* dev_ = nullptr;
    std::unique_ptr<Transport> cpu_;
    bool scratchReady_ = false;
    uint32_t activeSlots_ = kRingSlots;
    uint32_t ringIdx_ = 0;
    bool slotDirty_[kRingSlots]{};
    mali_bo_ref codeBo_[kRingSlots]{};
    mali_bo_ref descBo_[kRingSlots]{};
    mali_bo_ref geomBo_[kRingSlots]{};
    mali_bo_ref chunkBo_[kRingSlots]{};
    mali_bo_ref syncBo_[kRingSlots]{};
    mali_bo_ref uploadBo_{};
    uint64_t uploadCursor_ = 0;
    uint32_t syncSeq_ = 0x1001u;
    uint64_t surfUseSeq_ = 0;
    std::unordered_map<uint64_t, mali_compiled_shader> csCache_;
    std::unordered_map<uint64_t, ShaderPair> gfxCache_;
    std::unordered_map<uint32_t, CachedSurface> surfCache_;
    std::atomic<uint64_t> computeHits_{0};
    std::atomic<uint64_t> gfxHits_{0};
    std::atomic<uint64_t> fallbacks_{0};
    std::atomic<uint64_t> errors_{0};
    std::atomic<uint64_t> totalUs_{0};
    std::atomic<bool> hwWedged_{false};
    uint32_t consecutiveTimeouts_ = 0;
    uint32_t recoveryAttempts_ = 0;
};

}  // namespace

std::unique_ptr<Transport> openTransport(std::string* why) {
    char err[256] = {};
    mali_device* dev = mali_dev_open_hw(err, sizeof(err));
    if (dev == nullptr) {
        if (why) *why = err[0] ? err : "could not open /dev/darwin-mali";
        return nullptr;
    }
    return std::make_unique<MaliTransport>(dev, cpu::openProcessor());
}

bool queryStats(const Transport& t, Stats* out) {
    if (!t.isMali() || out == nullptr) return false;
    *out = static_cast<const MaliTransport&>(t).stats();
    return true;
}

void recordFallback(Transport& t) {
    if (t.isMali()) static_cast<MaliTransport&>(t).noteFallback();
}

int runComputeJob(Transport& t, const void* csBc, size_t csSize, mali_compute_job* job,
                  const ComputeInputs* inputs, uint32_t* outUs, std::string* why) {
    if (!t.isMali()) {
        if (why) *why = "transport is not Mali";
        return -ENODEV;
    }
    return static_cast<MaliTransport&>(t).runCompute(csBc, csSize, job, inputs, outUs, why);
}

int runGfxJob(Transport& t, const void* vsBc, size_t vsSize, const void* fsBc, size_t fsSize,
              uint32_t targetSurfaceId, mali_gfx_job* job,
              const GfxInputs* inputs, uint32_t* outUsA, uint32_t* outUsB, std::string* why) {
    if (!t.isMali()) {
        if (why) *why = "transport is not Mali";
        return -ENODEV;
    }
    return static_cast<MaliTransport&>(t).runGfx(vsBc, vsSize, fsBc, fsSize, targetSurfaceId, job, inputs, outUsA, outUsB, why);
}

}  // namespace arcturus::engine::mali

#endif  // ARCTURUS_ENGINE_MALI
