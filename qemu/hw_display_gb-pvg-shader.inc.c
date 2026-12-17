/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * Shader translation service for the gb-pvg executor. Included from
 * gb-pvg-vk.inc.c.
 *
 * The guest ships Metal libraries (MTLB containers holding LLVM bitcode, "AIR")
 * as function objects. This service turns each one into SPIR-V plus a reflection
 * description by running the external metal2vulkan translator:
 *
 *   - keyed by a hash of the AIR bytes, cached on disk ($GBPVG_CACHE, default
 *     ~/.cache/gbpvg-shaders) so every shader is translated once, ever;
 *   - translated by a small worker pool, never on the VM's critical path: most
 *     shaders take ~0.1 s but one real Tahoe shader takes ~34 s;
 *   - the draw path asks "is it ready?" (optionally waiting a bounded time) and
 *     skips the draw if not, so a slow shader degrades a frame instead of
 *     stalling the guest.
 *
 * Environment: GBPVG_M2V (translator binary), GBPVG_LLVM_DIS, GBPVG_SPIRV_VAL,
 * GBPVG_CACHE, GBPVG_XLATE_THREADS.
 */

#define XSH_MAX_SHADERS   4096u
#define XSH_MAX_BINDINGS  96u
#define XSH_MAX_QUEUE     4096u
#define XSH_MAX_THREADS   8u

enum xsh_state { XSH_PENDING = 0, XSH_READY = 1, XSH_FAILED = 2 };

enum xsh_bkind {
    XB_OTHER = 0,
    XB_BUFFER,
    XB_TEXTURE,
    XB_SAMPLER,
    XB_STATIC_SAMPLER,
    XB_NULL_TEXTURE,        /* SynthesizedNullTexture: a texture slot the shader never really reads */
    XB_DEFAULT_SAMPLER,     /* SynthesizedReadSampler: a sampler the translator invented */
};

typedef struct XshStaticSampler {
    bool valid;
    uint8_t min_f, mag_f, mip_f;        /* 0 nearest, 1 linear (mip: 0 none) */
    uint8_t addr[3];                    /* 0 edge, 1 repeat, 2 mirrored repeat, 3 border, 4 clamp-to-zero */
    uint8_t cmp;                        /* 0 none/never, else 1..6 (less ... notEqual), 7 always */
    uint8_t pixel_coords;
    uint8_t border;                     /* 0 transparent, 1 opaque black, 2 opaque white */
    uint32_t aniso;
    float lod_min, lod_max;
} XshStaticSampler;

typedef struct XshBinding {
    uint32_t kind;          /* enum xsh_bkind */
    uint32_t metal_index;
    uint32_t set, binding, count;
    bool has_descriptor;
    uint8_t tdim;           /* texture bindings: 0 2D, 1 1D, 2 3D, 3 cube, 4 buffer */
    uint8_t tarr;           /* arrayed */
    uint8_t tms;            /* multisampled */
    uint8_t twrite;         /* texture access other than Sampled (storage image) */
    uint8_t bwrite;         /* buffer bindings: the shader may write it (access other than ReadOnly/Unused) */
    uint8_t tcomp;          /* sampled component class declared by the shader: 0 float, 1 uint, 2 sint, 0xff unknown */
    XshStaticSampler ss;
} XshBinding;

typedef struct XvkShader {
    bool used;
    volatile int state;
    uint64_t key;
    uint8_t *air;           /* freed by the worker once translated (kept while an environment failure may be retried) */
    size_t air_len;
    bool infra;             /* failed because the translator could not run (missing, not executable), not because of this shader */
    uint32_t retries;
    int64_t retry_at_ms;    /* earliest time an infra failure is queued again (exponential backoff) */
    uint32_t *spv;
    size_t spv_bytes;
    XshBinding b[XSH_MAX_BINDINGS];
    uint32_t nb;
    bool is_fragment, is_compute;
    char lsize_json[96];    /* reflection local_size as translated (compute) */
    uint32_t lsize[3];
    /* modules rewritten for pixel-coordinate samplers, keyed by the mask of dynamic sampler slots */
    void *varmod[2][4];
    uint32_t varmask[2][4];
    uint8_t nvar[2];
    char err[360];
    bool err_logged;
    /* main-thread only */
    VkShaderModule mod[2];  /* [0] as translated, [1] fragment bindings shifted */
    uint64_t last_use;
} XvkShader;

static struct {
    bool init;
    QemuMutex mu;
    QemuCond cv;
    XvkShader sh[XSH_MAX_SHADERS];
    XvkShader *queue[XSH_MAX_QUEUE];
    uint32_t qhead, qtail;
    QemuThread thr[XSH_MAX_THREADS];
    uint32_t nthr;
    bool stop;
    char m2v[512], cache[512], llvm_dis[256], spirv_val[256], tmp[520];
    uint64_t queued, ready, failed, cache_hits, waits, wait_timeouts, translate_ms, wait_us;
    /* function-object -> shader memo, so a draw never re-reads the blob */
    struct { uint32_t task, ref; uint64_t sig; XvkShader *sh; } memo[1024];
} xsh;

static uint64_t xsh_fnv(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t h = 1469598103934665603ull;

    while (n--) {
        h ^= *b++;
        h *= 1099511628211ull;
    }
    return h ? h : 1;
}

static bool xsh_file_exists(const char *path)
{
    return g_file_test(path, G_FILE_TEST_IS_REGULAR);
}

/* ---- translation (runs on a worker thread; must not call the logger) -------------- */

static bool xsh_parse_reflection(XvkShader *sh, const char *json)
{
    Error *err = NULL;
    QObject *o = qobject_from_json(json, &err);
    QDict *root;
    QList *bl;
    const QListEntry *e;
    const char *stage;

    if (!o) {
        error_free(err);
        snprintf(sh->err, sizeof(sh->err), "reflection json parse failed");
        return false;
    }
    root = qobject_to(QDict, o);
    if (!root) {
        qobject_unref(o);
        snprintf(sh->err, sizeof(sh->err), "reflection root is not an object");
        return false;
    }
    stage = qdict_get_try_str(root, "stage");
    sh->is_fragment = stage && !strcmp(stage, "Fragment");
    sh->is_compute = stage && (!strcmp(stage, "Compute") || !strcmp(stage, "Kernel"));
    sh->lsize_json[0] = 0;
    {
        QObject *lso = qdict_get(root, "local_size");

        if (lso && qobject_type(lso) != QTYPE_QNULL) {
            GString *js = qobject_to_json(lso);

            snprintf(sh->lsize_json, sizeof(sh->lsize_json), "%s", js->str);
            g_string_free(js, true);
            if (qobject_type(lso) == QTYPE_QLIST) {
                const QListEntry *le;
                int li = 0;

                for (le = qlist_first(qobject_to(QList, lso)); le && li < 3; le = qlist_next(le), li++) {
                    QNum *qn = qobject_to(QNum, qlist_entry_obj(le));
                    int64_t v = 0;

                    if (qn && qnum_get_try_int(qn, &v)) {
                        sh->lsize[li] = (uint32_t)v;
                    }
                }
            }
        }
    }
    sh->nb = 0;
    bl = qobject_to(QList, qdict_get(root, "bindings"));
    for (e = bl ? qlist_first(bl) : NULL; e && sh->nb < XSH_MAX_BINDINGS; e = qlist_next(e)) {
        QDict *bd = qobject_to(QDict, qlist_entry_obj(e));
        const char *kind;
        XshBinding *b;
        QObject *dd;

        if (!bd) {
            continue;
        }
        b = &sh->b[sh->nb++];
        memset(b, 0, sizeof(*b));
        b->tcomp = 0xff;
        kind = qdict_get_try_str(bd, "kind");
        b->kind = XB_OTHER;
        if (kind) {
            if (!strcmp(kind, "Buffer")) b->kind = XB_BUFFER;
            else if (!strcmp(kind, "Texture")) b->kind = XB_TEXTURE;
            else if (!strcmp(kind, "StorageImage")) { b->kind = XB_TEXTURE; b->twrite = 1; }
            else if (!strcmp(kind, "Sampler")) b->kind = XB_SAMPLER;
            else if (!strcmp(kind, "StaticSampler")) b->kind = XB_STATIC_SAMPLER;
            else if (!strcmp(kind, "SynthesizedNullTexture")) b->kind = XB_NULL_TEXTURE;
            else if (!strcmp(kind, "SynthesizedReadSampler")) b->kind = XB_DEFAULT_SAMPLER;
        }
        b->metal_index = (uint32_t)qdict_get_try_int(bd, "metal_index", 0);
        {
            const char *bacc = qdict_get_try_str(bd, "access");

            b->bwrite = bacc && strcmp(bacc, "ReadOnly") && strcmp(bacc, "Unused") && strcmp(bacc, "Read") &&
                        strcmp(bacc, "Sampled");
        }
        {
            QObject *tso = qdict_get(bd, "texture_shape");

            if (tso && qobject_type(tso) == QTYPE_QDICT) {
                QDict *td = qobject_to(QDict, tso);
                const char *dm = qdict_get_try_str(td, "dimension");

                b->tdim = !dm ? 0 : !strcmp(dm, "D1") ? 1 : !strcmp(dm, "D3") ? 2 :
                          !strcmp(dm, "Cube") ? 3 : !strcmp(dm, "Buffer") ? 4 : 0;
                {
                    const char *cm = qdict_get_try_str(td, "component");

                    b->tcomp = !cm ? 0xff : !strcmp(cm, "Uint") ? 1 : !strcmp(cm, "Sint") ? 2 :
                               (!strcmp(cm, "Float") || !strcmp(cm, "Half")) ? 0 : 0xff;
                }
                b->tarr = qdict_get_try_bool(td, "arrayed", false);
                b->tms = qdict_get_try_bool(td, "multisampled", false);
                {
                    const char *acc = qdict_get_try_str(td, "access");
                    const char *acc2 = qdict_get_try_str(bd, "access");

                    b->twrite = b->twrite || (acc2 && strcmp(acc2, "Sampled") && strcmp(acc2, "Read")) ||
                                (acc && strcmp(acc, "Sampled") && strcmp(acc, "Read")) ||
                                qdict_get_try_bool(td, "writable", false);
                }
            }
        }
        {
            QObject *so = qdict_get(bd, "static_sampler");

            if (so && qobject_type(so) == QTYPE_QDICT) {
                QDict *sd = qobject_to(QDict, so);
                const char *v;
                XshStaticSampler *ss = &b->ss;

                ss->valid = true;
                v = qdict_get_try_str(sd, "min_filter"); ss->min_f = v && !strcmp(v, "Linear");
                v = qdict_get_try_str(sd, "mag_filter"); ss->mag_f = v && !strcmp(v, "Linear");
                v = qdict_get_try_str(sd, "mip_filter");
                ss->mip_f = v && !strcmp(v, "Linear") ? 2 : (v && !strcmp(v, "Nearest") ? 1 : 0);
                {
                    static const char *const an[3] = { "address_mode_s", "address_mode_t", "address_mode_r" };
                    int a;

                    for (a = 0; a < 3; a++) {
                        v = qdict_get_try_str(sd, an[a]);
                        ss->addr[a] = !v ? 0 : !strcmp(v, "Repeat") ? 1 : !strcmp(v, "MirroredRepeat") ? 2 :
                                      !strcmp(v, "ClampToBorder") ? 3 : !strcmp(v, "ClampToZero") ? 4 : 0;
                    }
                }
                v = qdict_get_try_str(sd, "coordinates"); ss->pixel_coords = v && !strcmp(v, "Pixel");
                v = qdict_get_try_str(sd, "compare_function");
                ss->cmp = !v || !strcmp(v, "None") || !strcmp(v, "Never") ? 0 :
                          !strcmp(v, "Less") ? 1 : !strcmp(v, "Equal") ? 2 : !strcmp(v, "LessEqual") ? 3 :
                          !strcmp(v, "Greater") ? 4 : !strcmp(v, "NotEqual") ? 5 : !strcmp(v, "GreaterEqual") ? 6 : 7;
                v = qdict_get_try_str(sd, "border_color");
                ss->border = !v ? 0 : !strcmp(v, "OpaqueBlack") ? 1 : !strcmp(v, "OpaqueWhite") ? 2 : 0;
                ss->aniso = (uint32_t)qdict_get_try_int(sd, "max_anisotropy", 1);
                {
                    QObject *lo = qdict_get(sd, "lod_min_clamp"), *hi = qdict_get(sd, "lod_max_clamp");
                    QNum *n;

                    ss->lod_min = 0.0f;
                    ss->lod_max = 1000.0f;
                    if (lo && (n = qobject_to(QNum, lo))) { ss->lod_min = (float)qnum_get_double(n); }
                    if (hi && (n = qobject_to(QNum, hi))) { ss->lod_max = (float)qnum_get_double(n); }
                }
            }
        }
        dd = qdict_get(bd, "descriptor");
        if (dd && qobject_type(dd) == QTYPE_QDICT) {
            QDict *d = qobject_to(QDict, dd);

            b->has_descriptor = true;
            b->set = (uint32_t)qdict_get_try_int(d, "set", 0);
            b->binding = (uint32_t)qdict_get_try_int(d, "binding", 0);
            b->count = (uint32_t)qdict_get_try_int(d, "count", 1);
        }
    }
    qobject_unref(o);
    return true;
}

static bool xsh_load_outputs(XvkShader *sh, const char *spv_path, const char *json_path)
{
    gchar *spv = NULL, *json = NULL;
    gsize spv_len = 0, json_len = 0;
    bool ok = false;

    if (!g_file_get_contents(spv_path, &spv, &spv_len, NULL) ||
        !g_file_get_contents(json_path, &json, &json_len, NULL)) {
        snprintf(sh->err, sizeof(sh->err), "cannot read translator output");
        goto out;
    }
    if (spv_len < 20 || (spv_len & 3) || ((uint32_t *)spv)[0] != 0x07230203u) {
        snprintf(sh->err, sizeof(sh->err), "output is not SPIR-V");
        goto out;
    }
    if (!xsh_parse_reflection(sh, json)) {
        goto out;
    }
    {
        size_t ow = 0;
        uint32_t *wide = gbpvg_spv_widen_io16((const uint32_t *)spv, spv_len / 4, &ow);

        if (wide) {                       /* 16-bit Input/Output -> 32-bit (host lacks storageInputOutput16) */
            sh->spv = (uint32_t *)wide;
            sh->spv_bytes = ow * 4;
        } else {
            if (ow == SIZE_MAX) {
                gbpvg_logf(GBC_VK, GBL_WARN, "shader %016" PRIx64 ": 16-bit I/O widening failed, using as is",
                           sh->key);
            }
            sh->spv = g_malloc(spv_len);
            memcpy(sh->spv, spv, spv_len);
            sh->spv_bytes = spv_len;
        }
    }
    ok = true;
out:
    g_free(spv);
    g_free(json);
    return ok;
}

static void xsh_translate(XvkShader *sh)
{
    char base[600], spv_path[640], json_path[640], air_path[640];
    gchar *argv[9], **envp;
    gchar *so = NULL, *se = NULL;
    gint status = 0;
    GError *gerr = NULL;
    int64_t t0 = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    bool ok = false;
    bool infra = false;

    snprintf(base, sizeof(base), "%s/%016" PRIx64, xsh.cache, sh->key);
    snprintf(spv_path, sizeof(spv_path), "%s.spv", base);
    snprintf(json_path, sizeof(json_path), "%s.json", base);
    snprintf(air_path, sizeof(air_path), "%s/%016" PRIx64 ".%u.air", xsh.tmp, sh->key,
             (unsigned)getpid());

    if (xsh_file_exists(spv_path) && xsh_file_exists(json_path) &&
        xsh_load_outputs(sh, spv_path, json_path)) {
        qemu_mutex_lock(&xsh.mu);
        xsh.cache_hits++;
        qemu_mutex_unlock(&xsh.mu);
        ok = true;
        goto done;
    }
    {
        FILE *f = fopen(air_path, "wb");

        if (!f || fwrite(sh->air, 1, sh->air_len, f) != sh->air_len) {
            snprintf(sh->err, sizeof(sh->err), "cannot write AIR to %.300s", air_path);
            if (f) fclose(f);
            goto done;
        }
        fclose(f);
    }
    envp = g_get_environ();
    envp = g_environ_setenv(envp, "METAL2VULKAN_LLVM_DIS", xsh.llvm_dis, TRUE);
    envp = g_environ_setenv(envp, "METAL2VULKAN_SPIRV_VAL", xsh.spirv_val, TRUE);
    {
        /* attempt 0 translates the AIR as is; if that fails, attempt 1 first runs LLVM's -O1 over the module (AIR
         * kernels built by Core Image / MPS pass textures and samplers through structs returned by non-inlined
         * helpers; the translator only recovers a sampler's state once those aggregates are folded away). */
        char ll_path[700];
        int attempt;
        bool tried_opt = false;

        snprintf(ll_path, sizeof(ll_path), "%s.ll", air_path);
        for (attempt = 0; attempt < 2 && !ok; attempt++) {
            const char *in_path = air_path;

            g_free(so);
            g_free(se);
            so = se = NULL;
            status = 0;
            if (attempt == 1) {
                char *opt_dir = g_path_get_dirname(xsh.llvm_dis);
                char cmd[2560];
                gchar *sargv[6];
                gint pst = 0;

                snprintf(cmd, sizeof(cmd), "'%s' '%s' -o - | grep -v '^target triple\\|^target datalayout' | "
                         "'%s/opt' -S -passes='default<O1>' -o - - | sed -e 's/ samesign / /g' -e 's/ nneg / /g' > '%s'", xsh.llvm_dis, air_path, opt_dir, ll_path);
                g_free(opt_dir);
                sargv[0] = (gchar *)"sh";
                sargv[1] = (gchar *)"-c";
                sargv[2] = cmd;
                sargv[3] = NULL;
                if (!g_spawn_sync(NULL, sargv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &pst, NULL) ||
                    !g_spawn_check_exit_status(pst, NULL)) {
                    break;
                }
                tried_opt = true;
                in_path = ll_path;
            }
            argv[0] = (gchar *)"timeout";
            argv[1] = (gchar *)"180";
            argv[2] = xsh.m2v;
            argv[3] = (gchar *)in_path;
            argv[4] = spv_path;
            argv[5] = (gchar *)"--emit-meta";
            argv[6] = json_path;
            argv[7] = NULL;
            if (!g_spawn_sync(NULL, argv, envp, G_SPAWN_SEARCH_PATH, NULL, NULL, &so, &se, &status, &gerr)) {
                snprintf(sh->err, sizeof(sh->err), "spawn failed: %s", gerr ? gerr->message : "?");
                g_clear_error(&gerr);
                infra = true;
                break;
            }
            /* timeout(1) answers 125 (itself failed), 126 (command found but not invocable), 127 (command not found):
             * the translator never ran, so this is the environment, not the shader. */
            if (WIFEXITED(status) && WEXITSTATUS(status) >= 125 && WEXITSTATUS(status) <= 127) {
                infra = true;
            }
            if (g_spawn_check_exit_status(status, NULL)) {
                if (xsh_load_outputs(sh, spv_path, json_path)) {
                    ok = true;
                    if (attempt == 1) {
                        gbpvg_logf(GBC_VK, GBL_INFO, "shader %016" PRIx64 ": translated after an LLVM -O1 prepass", sh->key);
                    }
                }
            }
        }
        if (tried_opt) {
            unlink(ll_path);
        }
    }
    if (!ok && se && status) {
        /* keep the LAST lines of stderr (the first one is just "auto-detected stage ..."), and keep the input
         * so the failure can be reproduced offline: <cache>/failed/<key>.air + .err */
        char tail[360] = "";
        const char *ln = se ? se + strlen(se) : "";
        int nl_cnt = 0;
        char fdir[600], fpath[700];

        while (se && ln > se && nl_cnt < 4) {            /* walk back over up to 4 non-empty lines */
            const char *e = ln;

            while (e > se && (e[-1] == '\n' || e[-1] == '\r')) {
                e--;
            }
            ln = e;
            while (ln > se && ln[-1] != '\n') {
                ln--;
            }
            if (e > ln) {
                char one[140];

                snprintf(one, sizeof(one), "%.*s", (int)MIN((size_t)(e - ln), sizeof(one) - 1), ln);
                snprintf(tail + strlen(tail), sizeof(tail) - strlen(tail), "%s%s", nl_cnt ? " | " : "", one);
                nl_cnt++;
            }
        }
        snprintf(sh->err, sizeof(sh->err), "translator failed (%d): %.300s", status, tail);
        if (!infra) {                   /* an environment failure is retried, it is not a reproducible shader failure */
            snprintf(fdir, sizeof(fdir), "%s/failed", xsh.cache);
            g_mkdir_with_parents(fdir, 0755);
            snprintf(fpath, sizeof(fpath), "%s/%016" PRIx64 ".air", fdir, sh->key);
            if (sh->air && sh->air_len) {
                g_file_set_contents(fpath, (const gchar *)sh->air, (gssize)sh->air_len, NULL);
            }
            snprintf(fpath, sizeof(fpath), "%s/%016" PRIx64 ".err", fdir, sh->key);
            g_file_set_contents(fpath, se ? se : "", -1, NULL);
        }
    }
    g_strfreev(envp);
    g_free(so);
    g_free(se);
    unlink(air_path);
done:
    sh->infra = !ok && infra;
    if (ok && sh->retries) {
        gbpvg_logf(GBC_VK, GBL_INFO, "shader %016" PRIx64 " translated after %u retries (the translator is available again)",
                   sh->key, sh->retries);
    }
    if (sh->infra) {
        /* keep the AIR: xsh_ready queues it again after a backoff (2 s, 4 s ... 60 s) */
        sh->retry_at_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + MIN(60000, 2000 << MIN(sh->retries, 5u));
    } else {
        g_free(sh->air);
        sh->air = NULL;
    }
    qemu_mutex_lock(&xsh.mu);
    xsh.translate_ms += (uint64_t)(qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - t0);
    if (ok) {
        xsh.ready++;
    } else {
        xsh.failed++;
    }
    sh->state = ok ? XSH_READY : XSH_FAILED;
    qemu_cond_broadcast(&xsh.cv);
    qemu_mutex_unlock(&xsh.mu);
}

static void *xsh_worker(void *opaque)
{
    (void)opaque;
    for (;;) {
        XvkShader *sh;

        qemu_mutex_lock(&xsh.mu);
        while (xsh.qhead == xsh.qtail && !xsh.stop) {
            qemu_cond_wait(&xsh.cv, &xsh.mu);
        }
        if (xsh.stop) {
            qemu_mutex_unlock(&xsh.mu);
            return NULL;
        }
        sh = xsh.queue[xsh.qhead++ % XSH_MAX_QUEUE];
        qemu_mutex_unlock(&xsh.mu);
        xsh_translate(sh);
    }
}

/* ---- main-thread API ------------------------------------------------------------------ */

/* True when the tool can be run: an absolute/relative path that is an executable file, or a name found on PATH. */
static bool xsh_tool_ok(const char *tool)
{
    gchar *p;
    bool ok;

    if (strchr(tool, '/')) {
        return g_file_test(tool, G_FILE_TEST_IS_EXECUTABLE) && !g_file_test(tool, G_FILE_TEST_IS_DIR);
    }
    p = g_find_program_in_path(tool);
    ok = p != NULL;
    g_free(p);
    return ok;
}

static void xsh_init(void)
{
    const char *e;
    uint32_t i, n = 4;

    if (xsh.init) {
        return;
    }
    xsh.init = true;
    qemu_mutex_init(&xsh.mu);
    qemu_cond_init(&xsh.cv);
    e = getenv("GBPVG_M2V");
    snprintf(xsh.m2v, sizeof(xsh.m2v), "%s", e ? e :
             "metal2vulkan");
    e = getenv("GBPVG_LLVM_DIS");
    snprintf(xsh.llvm_dis, sizeof(xsh.llvm_dis), "%s", e ? e : "/usr/lib/llvm-21/bin/llvm-dis");
    e = getenv("GBPVG_SPIRV_VAL");
    snprintf(xsh.spirv_val, sizeof(xsh.spirv_val), "%s", e ? e : "spirv-val");
    e = getenv("GBPVG_CACHE");
    if (e) {
        snprintf(xsh.cache, sizeof(xsh.cache), "%s", e);
    } else {
        snprintf(xsh.cache, sizeof(xsh.cache), "%s/.cache/gbpvg-shaders", g_get_home_dir());
    }
    snprintf(xsh.tmp, sizeof(xsh.tmp), "%s/tmp", xsh.cache);
    g_mkdir_with_parents(xsh.cache, 0755);
    g_mkdir_with_parents(xsh.tmp, 0755);
    /* Say it once, loudly, at the start: a missing translator used to show only as dropped draws (missing text, blank tiles). */
    if (!xsh_tool_ok(xsh.m2v)) {
        gbpvg_logf(GBC_VK, GBL_ERROR, "shader translator '%s' is not executable or not on PATH: every shader missing from the "
                   "cache will fail to translate (draws dropped, blank or missing content). Set GBPVG_M2V, or build it with "
                   "'cargo build --release --features serde'. Failed translations are retried every few seconds.", xsh.m2v);
    }
    if (!xsh_tool_ok(xsh.llvm_dis)) {
        gbpvg_logf(GBC_VK, GBL_WARN, "llvm-dis '%s' is not executable: the LLVM -O1 retry for hard shaders cannot run (GBPVG_LLVM_DIS)",
                   xsh.llvm_dis);
    }
    if (!xsh_tool_ok(xsh.spirv_val)) {
        gbpvg_logf(GBC_VK, GBL_WARN, "spirv-val '%s' is not executable or not on PATH: translator output cannot be validated (GBPVG_SPIRV_VAL)",
                   xsh.spirv_val);
    }
    e = getenv("GBPVG_XLATE_THREADS");
    if (e) {
        n = (uint32_t)strtoul(e, NULL, 0);
    }
    if (n < 1) n = 1;
    if (n > XSH_MAX_THREADS) n = XSH_MAX_THREADS;
    for (i = 0; i < n; i++) {
        qemu_thread_create(&xsh.thr[i], "gbpvg-xlate", xsh_worker, NULL, QEMU_THREAD_JOINABLE);
        xsh.nthr++;
    }
    gbpvg_logf(GBC_VK, GBL_INFO, "shader service: %u workers, translator=%s cache=%s", n,
               xsh.m2v, xsh.cache);
}

static void xsh_finalize(void)
{
    uint32_t i;

    if (!xsh.init) {
        return;
    }
    qemu_mutex_lock(&xsh.mu);
    xsh.stop = true;
    qemu_cond_broadcast(&xsh.cv);
    qemu_mutex_unlock(&xsh.mu);
    for (i = 0; i < xsh.nthr; i++) {
        qemu_thread_join(&xsh.thr[i]);
    }
    for (i = 0; i < XSH_MAX_SHADERS; i++) {
        g_free(xsh.sh[i].spv);
        g_free(xsh.sh[i].air);
    }
    xsh.init = false;
}

/* Extract the LLVM bitcode (still inside its wrapper) from an MTLB container. */
static bool xsh_extract_air(const uint8_t *blob, size_t len, const uint8_t **air, size_t *air_len)
{
    size_t i;

    for (i = 0; i + 20 <= len; i++) {
        uint32_t magic, off, size;

        memcpy(&magic, blob + i, 4);
        if (magic != 0x0b17c0deu) {
            continue;
        }
        memcpy(&off, blob + i + 8, 4);
        memcpy(&size, blob + i + 12, 4);
        if ((uint64_t)i + off + size <= len && size > 0) {
            *air = blob + i;
            *air_len = (size_t)off + size;
            return true;
        }
    }
    return false;
}

/* The shader for a guest function object, queueing its translation on first sight. */
/* 2026-10-08: instance_id excludes the base instance, base_instance/base_vertex builtins exist, storage images are format-less. */
#define XSH_CACHE_SALT 0x20261009b1ull   /* instance_id includes baseInstance (2026-10-09) */

/* Why a function could not be turned into a shader job, once per (task, function): stderr (launcher.log). */
static void xsh_note_fail(const char *why, uint32_t task, uint32_t fn_ref, uint32_t dl, uint32_t type, uint64_t blob)
{
    static uint32_t seen[128];
    static uint32_t nseen;
    uint32_t q, key = (task << 16) ^ fn_ref;

    for (q = 0; q < nseen; q++) {
        if (seen[q] == key) {
            return;
        }
    }
    if (nseen < 128) {
        seen[nseen++] = key;
        fprintf(stderr, "XSHDBG task=%u fn=%u: %s (desc_len=%u type=%u blob=%"PRIu64")\n", task, fn_ref, why, dl, type, blob);
    }
}

static XvkShader *xsh_request(GBPvgState *s, uint32_t task, uint32_t fn_ref)
{
    uint8_t d[64];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_function fn = { 0 };
    uint32_t dl, i, slot;
    uint64_t dsig;
    uint8_t *blob;
    const uint8_t *air;
    size_t air_len;
    XvkShader *sh = NULL;
    uint64_t key;

    xsh_init();
    dl = gbpvg_exec_fetch_desc(&s->decode, task, fn_ref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_FUNCTION || !gbpvg_res_decode_function(d, dl, &fn) ||
        fn.blob_size == 0 || fn.blob_size > (64u << 20)) {
        xsh_note_fail("function descriptor", task, fn_ref, dl, dl ? e.object_type : 0, dl ? fn.blob_size : 0);
        return NULL;
    }
    dsig = xsh_fnv(d, dl);
    slot = (task * 31u + fn_ref) % 1024u;
    if (xsh.memo[slot].sh && xsh.memo[slot].task == task && xsh.memo[slot].ref == fn_ref &&
        xsh.memo[slot].sig == dsig) {
        return xsh.memo[slot].sh;
    }
    blob = g_malloc(fn.blob_size);
    if (!gbpvg_exec_task_read(&s->decode, task, fn.blob_gva, blob, fn.blob_size) ||
        !xsh_extract_air(blob, fn.blob_size, &air, &air_len)) {
        xsh_note_fail("no AIR in the function library", task, fn_ref, dl, e.object_type, fn.blob_size);
        g_free(blob);
        return NULL;
    }
    key = xsh_fnv(air, air_len) ^ XSH_CACHE_SALT;       /* bump the salt when the translator's output changes */
    qemu_mutex_lock(&xsh.mu);
    for (i = 0; i < XSH_MAX_SHADERS; i++) {
        if (xsh.sh[i].used && xsh.sh[i].key == key) {
            sh = &xsh.sh[i];
            break;
        }
    }
    if (!sh) {
        for (i = 0; i < XSH_MAX_SHADERS; i++) {
            if (!xsh.sh[i].used) {
                sh = &xsh.sh[i];
                memset(sh, 0, sizeof(*sh));
                sh->used = true;
                sh->key = key;
                sh->air = g_memdup2(air, air_len);
                sh->air_len = air_len;
                sh->state = XSH_PENDING;
                xsh.queue[xsh.qtail++ % XSH_MAX_QUEUE] = sh;
                xsh.queued++;
                qemu_cond_broadcast(&xsh.cv);
                break;
            }
        }
    }
    qemu_mutex_unlock(&xsh.mu);
    g_free(blob);
    if (!sh) {
        xsh_note_fail("shader table full", task, fn_ref, dl, e.object_type, fn.blob_size);
    }
    if (sh) {
        xsh.memo[slot].task = task;
        xsh.memo[slot].ref = fn_ref;
        xsh.memo[slot].sig = dsig;
        xsh.memo[slot].sh = sh;
    }
    return sh;
}

/* A guest object was deleted (and its ref may now name another): forget what was memoised for it. */
static void xsh_forget(uint32_t task, uint32_t ref)
{
    uint32_t slot = (task * 31u + ref) % 1024u;

    if (xsh.memo[slot].sh && xsh.memo[slot].task == task && xsh.memo[slot].ref == ref) {
        xsh.memo[slot].sh = NULL;
    }
}

/* True when the shader is ready; waits up to wait_ms for a pending translation. */
static bool xsh_ready(XvkShader *sh, int wait_ms)
{
    int64_t deadline = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + wait_ms;

    if (!sh) {
        return false;
    }
    if (sh->state == XSH_READY) {
        return true;
    }
    if (sh->state == XSH_FAILED && sh->infra && sh->air && qemu_clock_get_ms(QEMU_CLOCK_REALTIME) >= sh->retry_at_ms) {
        /* the translator could not run (not the shader's fault): queue it again, the tool may be installed by now */
        qemu_mutex_lock(&xsh.mu);
        if (sh->state == XSH_FAILED && sh->infra) {
            sh->infra = false;
            sh->retries++;
            sh->state = XSH_PENDING;
            xsh.failed--;
            xsh.queue[xsh.qtail++ % XSH_MAX_QUEUE] = sh;
            qemu_cond_broadcast(&xsh.cv);
        }
        qemu_mutex_unlock(&xsh.mu);
    }
    if (sh->state == XSH_FAILED) {
        if (!sh->err_logged) {
            sh->err_logged = true;
            gbpvg_logf(GBC_VK, GBL_WARN, "shader %016" PRIx64 " translation failed: %s", sh->key,
                       sh->err);
        }
        return false;
    }
    if (wait_ms <= 0) {
        return false;
    }
    {
        int64_t w0 = g_get_monotonic_time();

        qemu_mutex_lock(&xsh.mu);
        xsh.waits++;
        while (sh->state == XSH_PENDING) {
            int64_t left = deadline - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

            if (left <= 0) {
                xsh.wait_timeouts++;
                break;
            }
            qemu_cond_timedwait(&xsh.cv, &xsh.mu, (int)left);
        }
        qemu_mutex_unlock(&xsh.mu);
        xsh.wait_us += (uint64_t)(g_get_monotonic_time() - w0);
        return sh->state == XSH_READY;
    }
    qemu_mutex_lock(&xsh.mu);
    xsh.waits++;
    while (sh->state == XSH_PENDING) {
        int64_t left = deadline - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

        if (left <= 0) {
            xsh.wait_timeouts++;
            break;
        }
        qemu_cond_timedwait(&xsh.cv, &xsh.mu, (int)left);
    }
    qemu_mutex_unlock(&xsh.mu);
    return sh->state == XSH_READY;
}
