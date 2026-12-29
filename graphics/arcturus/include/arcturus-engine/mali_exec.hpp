// Native Mali-G720 MC8 (MT6899, PAN_ARCH=12, CSF v3.6) backend interface for arcturus-engine.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MALI_G720_GPU_ID       0xc8700010u
#define MALI_G720_GPU_VARIANT  4u
#define MALI_MAX_BUF_SLOTS     32u
#define MALI_MAX_TEX_SLOTS     8u
#define MALI_MAX_VERTEX_ATTRIBS 31u
#define MALI_MAX_VERTEX_BUFFERS 31u

struct mali_vertex_attr {
    uint32_t format;        // Metal MTLVertexFormat (0 = invalid/unset)
    uint32_t offset;        // byte offset within vertex
    uint32_t buffer_index;  // Metal [[buffer(n)]] index
};

struct mali_vertex_layout {
    uint32_t stride;        // bytes per vertex/instance
    uint32_t step;          // 0 = constant, 1 = per-vertex, 2 = per-instance
    uint32_t step_rate;     // divisor for per-instance (0/1 = 1)
};

struct mali_vertex_desc {
    struct mali_vertex_attr attrs[MALI_MAX_VERTEX_ATTRIBS];
    struct mali_vertex_layout layouts[MALI_MAX_VERTEX_BUFFERS];
};

enum mali_stage_kind {
    MALI_STAGE_VERTEX   = 0,
    MALI_STAGE_FRAGMENT = 1,
    MALI_STAGE_COMPUTE  = 2,
};

enum mali_pixel_fmt {
    MALI_FMT_RGBA8_UNORM = 0,
    MALI_FMT_BGRA8_UNORM = 1,
    MALI_FMT_R8_UNORM    = 2,
    MALI_FMT_RGBA16_FLOAT = 3,
};

enum mali_blend_kind {
    MALI_BLEND_OPAQUE = 0,
    MALI_BLEND_ALPHA  = 1,  // src * src.a + dst * (1 - src.a)
    MALI_BLEND_PREMUL = 2,  // src + dst * (1 - src.a)  [CoreAnimation / Liquid Glass]
    MALI_BLEND_ADD    = 3,  // src + dst
};

struct mali_tex_desc {
    uint64_t gpu_va;        // 0 = unbound
    uint32_t width;
    uint32_t height;
    uint32_t stride;        // bytes per row (0 -> tightly packed)
    enum mali_pixel_fmt fmt;
    uint32_t nearest;       // 0 = linear, 1 = nearest
    uint32_t repeat;        // 0 = clamp-to-edge, 1 = repeat
};

struct mali_compiled_shader {
    enum mali_stage_kind stage;
    uint8_t* bin;
    uint32_t bin_size;
    uint32_t work_reg_count;
    uint32_t tls_size;
    uint32_t wls_size;
    uint32_t fau_count;
    uint64_t preload;
    uint32_t wg_size[3];
    uint32_t ssbo_fau_off[MALI_MAX_BUF_SLOTS];  // 0xffffffff if unused
    uint32_t ubo_fau_off[MALI_MAX_BUF_SLOTS];   // 0xffffffff if unused
    uint32_t next_fau_off;
    uint32_t idvs;
    uint32_t secondary_enable;
    uint32_t vary_size_bytes;
};

struct mali_bo_ref {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    uint32_t pixel_format;
};

struct mali_compute_job {
    const struct mali_compiled_shader* cs;
    uint64_t code_gva;
    uint64_t desc_gva;   // >= 16 KB (SPD +0x0000, FAU +0x1000, TSD +0x2000)
    uint64_t sync_gva;
    uint32_t sync_val;
    uint32_t grid[3];
    uint32_t wg[3];
    uint64_t ssbo_gva[MALI_MAX_BUF_SLOTS];
    uint64_t ubo_gva[MALI_MAX_BUF_SLOTS];
    struct mali_tex_desc tex[MALI_MAX_TEX_SLOTS];
    uint32_t num_tex;
};

struct mali_gfx_job {
    const struct mali_compiled_shader* vs;
    const struct mali_compiled_shader* fs;
    uint64_t vs_gva;
    uint64_t fs_gva;
    uint64_t desc_gva;   // >= 16 KB
    uint64_t geom_gva;   // >= 64 KB
    uint64_t chunk_gva;  // >= 2 MiB
    uint32_t chunk_size;
    uint64_t fb_gva;
    uint64_t sync_gva;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_stride;
    enum mali_pixel_fmt fb_format;
    enum mali_blend_kind blend;
    uint32_t clear_rgba[4];  // 0..255
    uint32_t do_clear;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint64_t index_gva;      // 0 = non-indexed
    uint32_t index_size;     // 2 (uint16) or 4 (uint32)
    uint32_t first_vertex;
    uint32_t sync_a_val;
    uint32_t sync_b_val;
    const float* vs_fau;     // optional extra FAU floats at +8 words (viewport is [0..7])
    uint32_t vs_fau_floats;
    const float* fs_fau;
    uint32_t fs_fau_floats;
    uint64_t vs_ssbo_gva[MALI_MAX_BUF_SLOTS];
    uint64_t vs_ubo_gva[MALI_MAX_BUF_SLOTS];
    uint64_t fs_ssbo_gva[MALI_MAX_BUF_SLOTS];
    uint64_t fs_ubo_gva[MALI_MAX_BUF_SLOTS];
    struct mali_tex_desc fs_tex[MALI_MAX_TEX_SLOTS];
    uint32_t num_fs_tex;
};

struct mali_emitted_pass {
    uint8_t  desc[0x4000];
    uint32_t desc_size;
    uint64_t vt_cmds[128];
    uint32_t vt_count;
    uint64_t frag_cmds[64];
    uint32_t frag_count;
    uint64_t cs_cmds[64];
    uint32_t cs_count;
};

// Pure C11 Mesa 26.2.5 PAN_ARCH=12 compiler + CSF v3.6 emitter (src/mali_pan.c)
int  mali_pan_compile_air(const void* bc, size_t bc_size,
                          struct mali_compiled_shader* out,
                          char* err, size_t err_cap);
int  mali_pan_compile_air_pair(const void* vs_bc, size_t vs_sz,
                               const void* fs_bc, size_t fs_sz,
                               const struct mali_vertex_desc* vdesc,
                               struct mali_compiled_shader* out_vs,
                               struct mali_compiled_shader* out_fs,
                               char* err, size_t err_cap);
void mali_pan_free_shader(struct mali_compiled_shader* s);
int  mali_pan_emit_compute(const struct mali_compute_job* job,
                           struct mali_emitted_pass* out,
                           char* err, size_t err_cap);
int  mali_pan_emit_gfx(const struct mali_gfx_job* job,
                       struct mali_emitted_pass* out,
                       char* err, size_t err_cap);

// Runtime /dev/darwin-mali executor (src/mali_exec.cpp)
struct mali_device;
struct mali_device* mali_dev_open_hw(char* err, size_t err_cap);
void mali_dev_close_hw(struct mali_device* d);
int  mali_dev_bo_alloc(struct mali_device* d, uint64_t size, uint32_t flags, struct mali_bo_ref* out);
void mali_dev_bo_free(struct mali_device* d, struct mali_bo_ref* bo);
int  mali_dev_bo_write(struct mali_device* d, const struct mali_bo_ref* bo, uint64_t off, const void* src, uint32_t size);
int  mali_dev_bo_read(struct mali_device* d, const struct mali_bo_ref* bo, uint64_t off, void* dst, uint32_t size);
int  mali_dev_import_surface(struct mali_device* d, uint32_t sid, int rw, struct mali_bo_ref* out);
int  mali_dev_bo_sync(struct mali_device* d, const struct mali_bo_ref* bo, uint64_t off, uint64_t size);
int  mali_dev_reset_csg(struct mali_device* d, uint32_t* out_ep_cur, uint32_t* out_state);
int  mali_dev_query_status(struct mali_device* d, uint32_t* out_ep_cur, uint32_t* out_ep_req, uint32_t* out_state);
int  mali_dev_run_compute(struct mali_device* d, const struct mali_emitted_pass* pass,
                          const struct mali_bo_ref* sync_bo, uint32_t sync_val, uint32_t timeout_ms,
                          uint32_t* out_us, char* err, size_t err_cap);
int  mali_dev_run_gfx(struct mali_device* d, const struct mali_emitted_pass* pass,
                      const struct mali_bo_ref* sync_bo, uint32_t sync_a, uint32_t sync_b,
                      uint32_t timeout_ms, uint32_t* out_us_a, uint32_t* out_us_b,
                      char* err, size_t err_cap);

#ifdef __cplusplus
}
#endif
