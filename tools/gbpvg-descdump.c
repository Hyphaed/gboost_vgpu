/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * Decode every descriptor file in a directory (as written by the device when
 * GBPVG_DESC_DUMP is set, or kept under tests/data-local/descs) and report failures.
 * Usage: gbpvg-descdump <dir> [-v]. Exit status 1 if any descriptor fails.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include "../protocol/gb_pvg_res.h"

static int g_fail, g_ok, g_verbose;

static void check(const char *name, bool ok)
{
    if (ok) {
        g_ok++;
    } else {
        g_fail++;
        printf("FAIL decode: %s\n", name);
    }
}

static void one(const char *path, const char *name)
{
    FILE *f = fopen(path, "rb");
    uint8_t buf[8192];
    size_t n;
    unsigned ty = 0;

    if (!f) {
        return;
    }
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (sscanf(name, "desc_ty%u_", &ty) != 1) {
        return;
    }
    switch (ty) {
    case GBPVG_OBJ_BUFFER: {
        struct gbpvg_res_buffer b;
        bool ok = gbpvg_res_decode_buffer(buf, (uint32_t)n, &b);
        check(name, ok && b.size > 0);
        if (g_verbose && ok) printf("%s buffer size=%llu gva=%#llx\n", name, (unsigned long long)b.size, (unsigned long long)b.gva);
        break;
    }
    case GBPVG_OBJ_TEXTURE:
    case GBPVG_OBJ_TEXTURE_GENMIPS: {
        struct gbpvg_res_texture t;
        bool ok = gbpvg_res_decode_texture(buf, (uint32_t)n, &t);
        ok = ok && t.level[0].w > 0 && t.level[0].h > 0 && t.pixel_format != 0 &&
             t.level[0].row_stride >= (uint64_t)t.level[0].w * t.bytes_per_element &&
             (uint64_t)t.levels * 0 + n == GBPVG_TEX_BASE_LEN + (t.levels - 1) * GBPVG_TEX_LEVEL_LEN;
        check(name, ok);
        if (g_verbose) printf("%s tex %ux%ux%u mips=%u fmt=%#x bpe=%u stride=%llu samples=%u\n", name,
                              t.level[0].w, t.level[0].h, t.level[0].d, t.levels, t.pixel_format,
                              t.bytes_per_element, (unsigned long long)t.level[0].row_stride, t.samples);
        break;
    }
    case GBPVG_OBJ_REF_TEXTURE: {
        struct gbpvg_res_reftex r;
        bool ok = gbpvg_res_decode_reftex(buf, (uint32_t)n, &r) && r.w > 0 && r.h > 0 && r.pixel_format != 0;
        check(name, ok);
        if (g_verbose) printf("%s reftex surface=%u fmt=%#x %ux%u tag=%#x\n", name, r.surface_id, r.pixel_format, r.w, r.h, r.tag);
        break;
    }
    case GBPVG_OBJ_SERIALIZER: {
        uint32_t kind = n >= 4 ? gbpvg_res_u32(buf) : 0;

        if (kind == GBPVG_SER_SAMPLER) {
            struct gbpvg_res_sampler s;
            bool ok = gbpvg_res_decode_sampler(buf, (uint32_t)n, &s);
            check(name, ok);
            if (g_verbose) printf("%s sampler state=%#x min=%u mag=%u s=%u t=%u lod=[%g,%g]\n", name, s.state, s.min_filter, s.mag_filter, s.addr_s, s.addr_t, s.lod_min, s.lod_max);
        } else if (kind == GBPVG_SER_DEPTH_STENCIL) {
            struct gbpvg_res_depth_stencil ds;
            bool ok = gbpvg_res_decode_depth_stencil(buf, (uint32_t)n, &ds);
            check(name, ok);
            if (g_verbose) printf("%s depth_stencil cmp=%u write=%d\n", name, ds.depth_compare, ds.depth_write);
        } else if (kind == GBPVG_SER_RENDER_PIPELINE) {
            struct gbpvg_res_pipeline p;
            bool ok = gbpvg_res_decode_render_pipeline(buf, (uint32_t)n, &p);
            ok = ok && p.vertex_fn != 0 && p.n_colors >= 1;
            check(name, ok);
            if (g_verbose && ok) {
                uint32_t i;
                printf("%s pipeline id=%u vfn=%u ffn=%u samples=%u depth=%u topo=%u attrs=%u colors=%u\n", name, p.object_id, p.vertex_fn, p.fragment_fn, p.sample_count, p.depth_format, p.topology, p.n_attrs, p.n_colors);
                for (i = 0; i < p.n_attrs; i++) printf("    attr loc=%u fmt=%u off=%u buf=%u stride=%u\n", p.attr[i].location, p.attr[i].format, p.attr[i].offset, p.attr[i].buffer_index, p.attr[i].stride);
                for (i = 0; i < p.n_colors; i++) printf("    color slot=%u fmt=%#x blend=%d src=%u/%u dst=%u/%u mask=%#x\n", p.color[i].slot, p.color[i].pixel_format, p.color[i].blend, p.color[i].src_rgb, p.color[i].src_alpha, p.color[i].dst_rgb, p.color[i].dst_alpha, p.color[i].write_mask);
            }
        } else {
            printf("note: serializer kind %#x not decoded (%s)\n", kind, name);
        }
        break;
    }
    case GBPVG_OBJ_FUNCTION: {
        struct gbpvg_res_function fn;
        bool ok = gbpvg_res_decode_function(buf, (uint32_t)n, &fn) && fn.blob_size > 0;
        check(name, ok);
        break;
    }
    default:
        break;
    }
}

int main(int argc, char **argv)
{
    DIR *d;
    struct dirent *e;
    char path[1024];

    if (argc < 2) {
        fprintf(stderr, "usage: %s <dir> [-v]\n", argv[0]);
        return 2;
    }
    g_verbose = argc > 2 && !strcmp(argv[2], "-v");
    d = opendir(argv[1]);
    if (!d) {
        perror(argv[1]);
        return 2;
    }
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "desc_ty", 7) == 0) {
            snprintf(path, sizeof(path), "%s/%s", argv[1], e->d_name);
            one(path, e->d_name);
        }
    }
    closedir(d);
    printf("gbpvg-descdump: %d decoded ok, %d failed\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}
