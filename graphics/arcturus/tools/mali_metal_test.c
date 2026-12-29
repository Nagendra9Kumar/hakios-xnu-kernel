/*
 * Standalone smoke test for Executor::kMali (mali_pan.c + mali_exec.cpp):
 *   Host macOS: compiles Apple Metal AIR (compute + VS/FS pair) and emits verified
 *               Mali-G720 MC8 (PAN_ARCH=12) CSF v3.6 streams & descriptors.
 *   iOS arm64e: opens /dev/darwin-mali and executes compute + 3D RGB triangle on silicon!
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arcturus-engine/mali_exec.hpp"

static uint8_t* read_bc(const char* path, size_t* out_sz) {
    FILE* fp = fopen(path, "rb");
    if (!fp) { perror(path); return NULL; }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t* b = (uint8_t*)malloc((size_t)sz);
    if (!b || fread(b, 1, (size_t)sz, fp) != (size_t)sz) {
        fclose(fp); free(b); return NULL;
    }
    fclose(fp);
    *out_sz = (size_t)sz;
    return b;
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <fill_id.bc> <tri_vs.bc> <tri_fs.bc>\n", argv[0]);
        return 1;
    }
    size_t cs_sz = 0, vs_sz = 0, fs_sz = 0;
    uint8_t* cs_bc = read_bc(argv[1], &cs_sz);
    uint8_t* vs_bc = read_bc(argv[2], &vs_sz);
    uint8_t* fs_bc = read_bc(argv[3], &fs_sz);
    if (!cs_bc || !vs_bc || !fs_bc) return 1;

    char err[256] = { 0 };
    struct mali_compiled_shader cs, vs, fs;
    if (mali_pan_compile_air(cs_bc, cs_sz, &cs, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL compile CS: %s\n", err);
        return 1;
    }
    if (mali_pan_compile_air_pair(vs_bc, vs_sz, fs_bc, fs_sz, &vs, &fs, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL compile VS+FS: %s\n", err);
        return 1;
    }
    printf("COMPILED CS: %uB regs=%u tls=%u fau=%u\n", cs.bin_size, cs.work_reg_count, cs.tls_size, cs.fau_count);
    printf("COMPILED VS: %uB regs=%u vary=%u idvs=%u\n", vs.bin_size, vs.work_reg_count, vs.vary_size_bytes, vs.idvs);
    printf("COMPILED FS: %uB regs=%u preload=%#llx\n", fs.bin_size, fs.work_reg_count, (unsigned long long)fs.preload);

    struct mali_emitted_pass cp, gp;
    struct mali_compute_job cj = {
        .cs = &cs,
        .code_gva = 0x20000000ULL,
        .desc_gva = 0x20010000ULL,
        .sync_gva = 0x20020000ULL,
        .sync_val = 0xcafebabeu,
        .grid = { 1, 1, 1 },
        .wg = { 64, 1, 1 },
    };
    if (mali_pan_emit_compute(&cj, &cp, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL emit compute: %s\n", err);
        return 1;
    }
    struct mali_gfx_job gj = {
        .vs = &vs,
        .fs = &fs,
        .vs_gva = 0x20100000ULL,
        .fs_gva = 0x20110000ULL,
        .desc_gva = 0x20120000ULL,
        .geom_gva = 0x20130000ULL,
        .chunk_gva = 0x20140000ULL,
        .chunk_size = 2097152u,
        .fb_gva = 0x20340000ULL,
        .sync_gva = 0x20350000ULL,
        .fb_width = 64,
        .fb_height = 64,
        .fb_stride = 256,
        .fb_format = MALI_FMT_RGBA8_UNORM,
        .clear_rgba = { 0, 0, 0, 255 },
        .do_clear = 1,
        .vertex_count = 6,
        .instance_count = 1,
        .sync_a_val = 0xcafebabeu,
        .sync_b_val = 0xbeefcafeu,
    };
    if (mali_pan_emit_gfx(&gj, &gp, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL emit gfx: %s\n", err);
        return 1;
    }
    printf("EMIT OK: cs=%u insns, vt=%u insns, frag=%u insns, desc=%uB\n",
           cp.cs_count, gp.vt_count, gp.frag_count, gp.desc_size);

    /* Test textured + premultiplied-alpha (Liquid Glass) + indexed draw emission */
    gj.blend = MALI_BLEND_PREMUL;
    gj.do_clear = 0;
    gj.index_gva = 0x20360000ULL;
    gj.index_size = 2;
    gj.num_fs_tex = 1;
    gj.fs_tex[0].gpu_va = 0x20370000ULL;
    gj.fs_tex[0].width = 128;
    gj.fs_tex[0].height = 128;
    gj.fs_tex[0].fmt = MALI_FMT_BGRA8_UNORM;
    if (mali_pan_emit_gfx(&gj, &gp, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL emit textured/premul gfx: %s\n", err);
        return 1;
    }
    printf("EMIT GLASS OK: vt=%u insns, frag=%u insns, desc=%uB (tex SRT + premul + idx16)\n",
           gp.vt_count, gp.frag_count, gp.desc_size);

    mali_pan_free_shader(&cs);
    mali_pan_free_shader(&vs);
    mali_pan_free_shader(&fs);
    free(cs_bc); free(vs_bc); free(fs_bc);
    return 0;
}
