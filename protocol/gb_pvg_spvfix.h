/*
 * gb-pvg SPIR-V fix-ups for host drivers.
 *
 * gbpvg_spv_widen_io16(): Metal fragment/vertex stages pass `half` values through Input/Output
 * interface variables. SPIR-V needs the StorageInputOutput16 capability for that, which NVIDIA's
 * Vulkan driver does not expose (VUID-RuntimeSpirv-storageInputOutput16-11162), and a pipeline
 * built from such a module is undefined. This pass retypes every 16-bit Input/Output variable to
 * its 32-bit counterpart and inserts OpFConvert/OpSConvert/OpUConvert at each load and store, so
 * the shader body keeps computing in half while the interface carries float. Vertex outputs and
 * fragment inputs are rewritten the same way, so the stage interface still matches.
 *
 * Pure function on a word array; no QEMU dependency (tools/gbpvg-spvfix.c and the replay tests
 * include it directly).
 */
#ifndef GB_PVG_SPVFIX_H
#define GB_PVG_SPVFIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    GBSPV_OP_ENTRYPOINT = 15, GBSPV_OP_CAPABILITY = 17, GBSPV_OP_TYPE_INT = 21,
    GBSPV_OP_TYPE_FLOAT = 22, GBSPV_OP_TYPE_VECTOR = 23, GBSPV_OP_TYPE_ARRAY = 28,
    GBSPV_OP_TYPE_STRUCT = 30, GBSPV_OP_TYPE_POINTER = 32, GBSPV_OP_VARIABLE = 59,
    GBSPV_OP_LOAD = 61, GBSPV_OP_STORE = 62, GBSPV_OP_ACCESS_CHAIN = 65,
    GBSPV_OP_IN_BOUNDS_ACCESS_CHAIN = 66, GBSPV_OP_UCONVERT = 113, GBSPV_OP_SCONVERT = 114,
    GBSPV_OP_FCONVERT = 115, GBSPV_OP_FUNCTION = 54,
    GBSPV_CAP_STORAGE_IO16 = 4778, GBSPV_SC_INPUT = 1, GBSPV_SC_OUTPUT = 3,
};

struct gbspv_ctx {
    const uint32_t *in;
    size_t nin;
    uint32_t bound, cap;
    /* per-id tables (index = id) */
    uint8_t *top;            /* opcode of the type that defines this id, 0 if not a type */
    uint32_t *ta, *tb;       /* type operands: elem/component type and width/count/signedness */
    uint32_t *tsc;           /* pointer: storage class */
    size_t *toff;            /* word offset of the defining instruction */
    uint32_t *wide;          /* memo: 32-bit counterpart of a type id (0 none) */
    uint32_t *wptr_of;       /* pointer id -> wide pointee type id (0: not a widened pointer) */
    uint32_t *optr_of;       /* pointer id -> original pointee type id */
    uint32_t *chain_ptr;     /* access-chain result id -> new pointer type id */
    uint32_t *var_ptr;       /* widened variable id -> new pointer type id */
    uint32_t *newt;          /* new type instructions */
    size_t nnewt, capnewt;
    size_t ins_off;
    uint32_t next_id;
    bool fail;
};

static inline bool gbspv_grow(uint32_t **p, size_t *cap, size_t need)
{
    if (need <= *cap) {
        return true;
    }
    size_t nc = *cap ? *cap : 256;
    while (nc < need) {
        nc *= 2;
    }
    uint32_t *n = realloc(*p, nc * sizeof(uint32_t));
    if (!n) {
        return false;
    }
    *p = n;
    *cap = nc;
    return true;
}

static inline bool gbspv_is16(const struct gbspv_ctx *c, uint32_t t)
{
    return t < c->cap && (c->top[t] == GBSPV_OP_TYPE_FLOAT || c->top[t] == GBSPV_OP_TYPE_INT) &&
           c->tb[t] == 16;
}

/* does the type contain a 16-bit scalar (through vector/array)? struct -> sets fail */
static inline bool gbspv_has16(struct gbspv_ctx *c, uint32_t t, int depth)
{
    if (t >= c->cap || depth > 8) {
        return false;
    }
    switch (c->top[t]) {
    case GBSPV_OP_TYPE_FLOAT:
    case GBSPV_OP_TYPE_INT:
        return c->tb[t] == 16;
    case GBSPV_OP_TYPE_VECTOR:
    case GBSPV_OP_TYPE_ARRAY:
        return gbspv_has16(c, c->ta[t], depth + 1);
    case GBSPV_OP_TYPE_STRUCT:
        return false;               /* user I/O structs are not produced by the translator */
    default:
        return false;
    }
}

static inline uint32_t gbspv_emit_type(struct gbspv_ctx *c, uint32_t op, const uint32_t *operands, uint32_t nops)
{
    uint32_t id = c->next_id++;

    if (!gbspv_grow(&c->newt, &c->capnewt, c->nnewt + 2 + nops)) {
        c->fail = true;
        return 0;
    }
    c->newt[c->nnewt++] = ((2 + nops) << 16) | op;
    c->newt[c->nnewt++] = id;
    memcpy(c->newt + c->nnewt, operands, nops * sizeof(uint32_t));
    c->nnewt += nops;
    return id;
}

static inline uint32_t gbspv_find_type(const struct gbspv_ctx *c, uint32_t op, uint32_t a, uint32_t b,
                                       uint32_t sc)
{
    uint32_t t;

    for (t = 1; t < c->next_id && t < c->cap; t++) {
        if (c->top[t] != op || c->toff[t] >= c->ins_off) {
            continue;
        }
        if (op == GBSPV_OP_TYPE_POINTER ? (c->tsc[t] == sc && c->ta[t] == a) :
            op == GBSPV_OP_TYPE_FLOAT   ? (c->tb[t] == b) :
            op == GBSPV_OP_TYPE_INT     ? (c->tb[t] == b && c->tsc[t] == sc) :
            (c->ta[t] == a && c->tb[t] == b)) {
            return t;
        }
    }
    return 0;
}

/* register a freshly created type in the tables so later lookups see it */
static inline void gbspv_note(struct gbspv_ctx *c, uint32_t id, uint32_t op, uint32_t a, uint32_t b, uint32_t sc)
{
    if (id < c->cap) {
        c->top[id] = (uint8_t)op;
        c->ta[id] = a;
        c->tb[id] = b;
        c->tsc[id] = sc;
        c->toff[id] = 0;            /* before ins_off: usable by later new types */
    }
}

static inline uint32_t gbspv_wide(struct gbspv_ctx *c, uint32_t t)
{
    uint32_t w, comp, id;

    if (c->wide[t]) {
        return c->wide[t];
    }
    switch (c->top[t]) {
    case GBSPV_OP_TYPE_FLOAT:
    case GBSPV_OP_TYPE_INT:
        if (c->tb[t] != 16) {
            return c->wide[t] = t;
        }
        w = gbspv_find_type(c, c->top[t], 0, 32, c->tsc[t]);
        if (!w) {
            uint32_t ops[2] = { 32, c->tsc[t] };

            w = gbspv_emit_type(c, c->top[t], ops, c->top[t] == GBSPV_OP_TYPE_INT ? 2 : 1);
            gbspv_note(c, w, c->top[t], 0, 32, c->tsc[t]);
        }
        return c->wide[t] = w;
    case GBSPV_OP_TYPE_VECTOR:
        comp = gbspv_wide(c, c->ta[t]);
        w = gbspv_find_type(c, GBSPV_OP_TYPE_VECTOR, comp, c->tb[t], 0);
        if (!w) {
            uint32_t ops[2] = { comp, c->tb[t] };

            id = gbspv_emit_type(c, GBSPV_OP_TYPE_VECTOR, ops, 2);
            gbspv_note(c, id, GBSPV_OP_TYPE_VECTOR, comp, c->tb[t], 0);
            w = id;
        }
        return c->wide[t] = w;
    default:
        c->fail = true;             /* arrays of half I/O: not produced; bail out */
        return t;
    }
}

static inline uint32_t gbspv_ptr_to(struct gbspv_ctx *c, uint32_t sc, uint32_t pointee)
{
    uint32_t p = gbspv_find_type(c, GBSPV_OP_TYPE_POINTER, pointee, 0, sc);

    if (!p) {
        uint32_t ops[2] = { sc, pointee };

        p = gbspv_emit_type(c, GBSPV_OP_TYPE_POINTER, ops, 2);
        gbspv_note(c, p, GBSPV_OP_TYPE_POINTER, pointee, 0, sc);
    }
    return p;
}

static inline void gbspv_free(struct gbspv_ctx *c)
{
    free(c->top); free(c->ta); free(c->tb); free(c->tsc); free(c->toff); free(c->wide);
    free(c->wptr_of); free(c->optr_of); free(c->chain_ptr); free(c->var_ptr); free(c->newt);
}

static inline uint32_t gbspv_conv_op(const struct gbspv_ctx *c, uint32_t half_ty)
{
    uint32_t s = half_ty;

    if (c->top[s] == GBSPV_OP_TYPE_VECTOR) {
        s = c->ta[s];
    }
    if (c->top[s] == GBSPV_OP_TYPE_FLOAT) {
        return GBSPV_OP_FCONVERT;
    }
    return c->tsc[s] ? GBSPV_OP_SCONVERT : GBSPV_OP_UCONVERT;   /* tsc holds Signedness for ints */
}

/*
 * Returns a malloc'ed widened module (*out_words set), or NULL when there is nothing to do
 * (*out_words = 0) or on failure (*out_words = SIZE_MAX). The caller keeps using the input then.
 */
static inline uint32_t *gbpvg_spv_widen_io16(const uint32_t *in, size_t nin, size_t *out_words)
{
    struct gbspv_ctx c;
    size_t i, nout = 0, capout = 0;
    uint32_t *out = NULL;
    bool any = false;

    *out_words = 0;
    if (nin < 5 || in[0] != 0x07230203u) {
        *out_words = SIZE_MAX;
        return NULL;
    }
    memset(&c, 0, sizeof(c));
    c.in = in;
    c.nin = nin;
    c.bound = in[3];
    c.next_id = c.bound;
    c.cap = c.bound + 512;
    c.top = calloc(c.cap, 1);
    c.ta = calloc(c.cap, 4);
    c.tb = calloc(c.cap, 4);
    c.tsc = calloc(c.cap, 4);
    c.toff = calloc(c.cap, sizeof(size_t));
    c.wide = calloc(c.cap, 4);
    c.wptr_of = calloc(c.cap, 4);
    c.optr_of = calloc(c.cap, 4);
    c.chain_ptr = calloc(c.cap, 4);
    c.var_ptr = calloc(c.cap, 4);
    if (!c.top || !c.ta || !c.tb || !c.tsc || !c.toff || !c.wide || !c.wptr_of || !c.optr_of ||
        !c.chain_ptr || !c.var_ptr) {
        goto fail;
    }
    c.ins_off = SIZE_MAX;

    /* pass 1: type tables + first affected variable */
    for (i = 5; i < nin;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;

        if (!wc || i + wc > nin) {
            goto fail;
        }
        switch (op) {
        case GBSPV_OP_TYPE_INT:
            c.top[in[i + 1]] = (uint8_t)op; c.tb[in[i + 1]] = in[i + 2]; c.tsc[in[i + 1]] = in[i + 3];
            c.toff[in[i + 1]] = i;
            break;
        case GBSPV_OP_TYPE_FLOAT:
            c.top[in[i + 1]] = (uint8_t)op; c.tb[in[i + 1]] = in[i + 2]; c.toff[in[i + 1]] = i;
            break;
        case GBSPV_OP_TYPE_VECTOR:
        case GBSPV_OP_TYPE_ARRAY:
            c.top[in[i + 1]] = (uint8_t)op; c.ta[in[i + 1]] = in[i + 2]; c.tb[in[i + 1]] = in[i + 3];
            c.toff[in[i + 1]] = i;
            break;
        case GBSPV_OP_TYPE_STRUCT:
            c.top[in[i + 1]] = (uint8_t)op; c.toff[in[i + 1]] = i;
            break;
        case GBSPV_OP_TYPE_POINTER:
            c.top[in[i + 1]] = (uint8_t)op; c.tsc[in[i + 1]] = in[i + 2]; c.ta[in[i + 1]] = in[i + 3];
            c.toff[in[i + 1]] = i;
            break;
        default:
            break;
        }
        i += wc;
    }
    for (i = 5; i < nin;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;

        if (op == GBSPV_OP_VARIABLE) {
            uint32_t pt = in[i + 1], sc = in[i + 3];

            if ((sc == GBSPV_SC_INPUT || sc == GBSPV_SC_OUTPUT) && c.top[pt] == GBSPV_OP_TYPE_POINTER &&
                gbspv_has16(&c, c.ta[pt], 0)) {
                any = true;
                if (c.ins_off == SIZE_MAX) {
                    c.ins_off = i;
                }
            }
        }
        i += wc;
    }
    if (!any) {
        gbspv_free(&c);
        return NULL;
    }

    /* pass 2: plan new types, widened variables and derived pointers */
    for (i = 5; i < nin;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;

        if (op == GBSPV_OP_VARIABLE) {
            uint32_t pt = in[i + 1], sc = in[i + 3], id = in[i + 2];

            if ((sc == GBSPV_SC_INPUT || sc == GBSPV_SC_OUTPUT) && c.top[pt] == GBSPV_OP_TYPE_POINTER &&
                gbspv_has16(&c, c.ta[pt], 0)) {
                uint32_t w = gbspv_wide(&c, c.ta[pt]);

                c.optr_of[id] = c.ta[pt];
                c.wptr_of[id] = w;
                c.var_ptr[id] = gbspv_ptr_to(&c, sc, w);
            }
        } else if ((op == GBSPV_OP_ACCESS_CHAIN || op == GBSPV_OP_IN_BOUNDS_ACCESS_CHAIN) && wc >= 5 &&
                   c.wptr_of[in[i + 3]]) {
            uint32_t base = in[i + 3], res = in[i + 2], t = c.optr_of[base], k, w;
            uint32_t sc = c.tsc[in[i + 1]];

            for (k = 4; k < wc; k++) {
                if (c.top[t] == GBSPV_OP_TYPE_VECTOR || c.top[t] == GBSPV_OP_TYPE_ARRAY) {
                    t = c.ta[t];
                } else {
                    c.fail = true;
                }
            }
            c.optr_of[res] = t;
            if (gbspv_has16(&c, t, 0)) {
                w = gbspv_wide(&c, t);
                c.wptr_of[res] = w;
                c.chain_ptr[res] = gbspv_ptr_to(&c, sc, w);
            } else {
                c.wptr_of[res] = 0;      /* chain reaches a non-16-bit element: leave as is */
                c.optr_of[res] = 0;
            }
        }
        i += wc;
        if (c.fail) {
            goto fail;
        }
    }
    if (c.fail) {
        goto fail;
    }

    /* pass 3: stream out */
    capout = nin + c.nnewt + nin / 4 + 64;
    out = malloc(capout * sizeof(uint32_t));
    if (!out) {
        goto fail;
    }
#define GBSPV_PUT(v) do { \
        if (nout >= capout) { \
            uint32_t *n_ = realloc(out, capout * 2 * 4); \
            if (!n_) { \
                goto fail; \
            } \
            out = n_; \
            capout *= 2; \
        } \
        out[nout++] = (v); \
    } while (0)
    memcpy(out, in, 5 * sizeof(uint32_t));
    nout = 5;
    for (i = 5; i < nin;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff, k;

        if (i == c.ins_off) {
            for (k = 0; k < c.nnewt; k++) {
                GBSPV_PUT(c.newt[k]);
            }
        }
        if (op == GBSPV_OP_CAPABILITY && in[i + 1] == GBSPV_CAP_STORAGE_IO16) {
            i += wc;
            continue;
        }
        if (op == GBSPV_OP_VARIABLE && c.var_ptr[in[i + 2]]) {
            GBSPV_PUT(in[i]);
            GBSPV_PUT(c.var_ptr[in[i + 2]]);
            for (k = 2; k < wc; k++) {
                GBSPV_PUT(in[i + k]);
            }
        } else if ((op == GBSPV_OP_ACCESS_CHAIN || op == GBSPV_OP_IN_BOUNDS_ACCESS_CHAIN) && wc >= 5 &&
                   c.chain_ptr[in[i + 2]]) {
            GBSPV_PUT(in[i]);
            GBSPV_PUT(c.chain_ptr[in[i + 2]]);
            for (k = 2; k < wc; k++) {
                GBSPV_PUT(in[i + k]);
            }
        } else if (op == GBSPV_OP_LOAD && wc >= 4 && c.wptr_of[in[i + 3]] && gbspv_has16(&c, in[i + 1], 0)) {
            uint32_t half_ty = in[i + 1], orig = in[i + 2], tmp = c.next_id++;
            uint32_t wide_ty = c.wptr_of[in[i + 3]];

            GBSPV_PUT(in[i]);
            GBSPV_PUT(wide_ty);
            GBSPV_PUT(tmp);
            for (k = 3; k < wc; k++) {
                GBSPV_PUT(in[i + k]);
            }
            GBSPV_PUT((4u << 16) | gbspv_conv_op(&c, half_ty));
            GBSPV_PUT(half_ty);
            GBSPV_PUT(orig);
            GBSPV_PUT(tmp);
        } else if (op == GBSPV_OP_STORE && wc >= 3 && c.wptr_of[in[i + 1]]) {
            uint32_t wide_ty = c.wptr_of[in[i + 1]], tmp = c.next_id++;
            uint32_t half_ty = c.optr_of[in[i + 1]];

            GBSPV_PUT((4u << 16) | gbspv_conv_op(&c, half_ty));
            GBSPV_PUT(wide_ty);
            GBSPV_PUT(tmp);
            GBSPV_PUT(in[i + 2]);
            GBSPV_PUT(in[i]);
            GBSPV_PUT(in[i + 1]);
            GBSPV_PUT(tmp);
            for (k = 3; k < wc; k++) {
                GBSPV_PUT(in[i + k]);
            }
        } else {
            for (k = 0; k < wc; k++) {
                GBSPV_PUT(in[i + k]);
            }
        }
        i += wc;
    }
#undef GBSPV_PUT
    out[3] = c.next_id;
    *out_words = nout;
    gbspv_free(&c);
    return out;

fail:
    free(out);
    gbspv_free(&c);
    *out_words = SIZE_MAX;
    return NULL;
}

/*
 * gbpvg_spv_explicit_lod(): Vulkan restricts what an unnormalizedCoordinates sampler may be used with
 * (VUID-vkCmdDraw/Dispatch-None-08610/08611): no implicit LOD, no Bias, no Offset/ConstOffset (Dref and
 * projective forms too). Metal's coord::pixel samplers cannot use mips either, so for every sample through one of
 * the given descriptor bindings: ImplicitLod becomes ExplicitLod with Lod = 0.0, Bias/Grad/MinLod are dropped, and
 * a ConstOffset/Offset operand (texels, the same unit as an unnormalized coordinate) is folded into the
 * coordinate: coord' = coord + float(offset) on the leading components. Dref/Proj forms cannot be expressed and
 * are left alone. Pure; returns a malloc'ed module, NULL with *out_words = 0 when nothing matched, NULL with
 * SIZE_MAX on a malformed module.
 */
#define GBSPV_OP_DECORATE 71
#define GBSPV_OP_SAMPLED_IMAGE 86
#define GBSPV_OP_SAMPLE_IMPLICIT 87
#define GBSPV_OP_SAMPLE_EXPLICIT 88
#define GBSPV_OP_CONSTANT 43
#define GBSPV_OP_CONVERT_STOF 111
#define GBSPV_OP_FADD 129
#define GBSPV_OP_COMPOSITE_CONSTRUCT 80
#define GBSPV_OP_COMPOSITE_EXTRACT 81

static inline uint32_t *gbpvg_spv_explicit_lod(const uint32_t *in, size_t nin, const uint32_t *bindings,
                                               uint32_t nbind, size_t *out_words)
{
    uint32_t bound = nin >= 5 ? in[3] : 0, i;
    uint8_t *var_marked = NULL, *id_marked = NULL, *istype = NULL;
    uint32_t *ty = NULL, *vcomp = NULL;             /* result type of an id; component count of a vector type */
    uint32_t fvec[5] = { 0 };                       /* float vecN type ids */
    uint32_t float_ty = 0, zero_const = 0, new_const = 0, n_conv = 0, next;
    size_t pos, nout = 0, cap;
    uint32_t *out = NULL;
    size_t first_fn = 0;

    *out_words = 0;
    if (nin < 5 || in[0] != 0x07230203u || !nbind) {
        return NULL;
    }
    var_marked = calloc(bound + 1, 1);
    id_marked = calloc(bound + 1, 1);
    istype = calloc(bound + 1, 1);
    ty = calloc(bound + 1, 4);
    vcomp = calloc(bound + 1, 4);
    if (!var_marked || !id_marked || !istype || !ty || !vcomp) {
        goto fail;
    }
    /* pass 1: marked sampler variables, types, constants, float type, existing 0.0 constant, first function */
    for (pos = 5; pos < nin;) {
        uint32_t wc = in[pos] >> 16, op = in[pos] & 0xffff;

        if (!wc || pos + wc > nin) {
            goto fail;
        }
        if (op == GBSPV_OP_DECORATE && wc >= 4 && in[pos + 2] == 33 && in[pos + 1] < bound) {
            for (i = 0; i < nbind; i++) {
                if (in[pos + 3] == bindings[i]) {
                    var_marked[in[pos + 1]] = 1;
                }
            }
        } else if (op >= 19 && op <= 38 && wc >= 2 && in[pos + 1] < bound) {
            istype[in[pos + 1]] = 1;
            if (op == GBSPV_OP_TYPE_FLOAT && in[pos + 2] == 32 && !float_ty) {
                float_ty = in[pos + 1];
            } else if (op == GBSPV_OP_TYPE_VECTOR && wc >= 4) {
                vcomp[in[pos + 1]] = in[pos + 3];
                if (float_ty && in[pos + 2] == float_ty && in[pos + 3] >= 2 && in[pos + 3] <= 4) {
                    fvec[in[pos + 3]] = in[pos + 1];
                }
            }
        } else if ((op == GBSPV_OP_CONSTANT || op == 44 || op == 46 || op == 50 || op == 51) && wc >= 3 &&
                   in[pos + 2] < bound) {
            ty[in[pos + 2]] = in[pos + 1];
            if (op == GBSPV_OP_CONSTANT && wc == 4 && float_ty && in[pos + 1] == float_ty && in[pos + 3] == 0) {
                zero_const = in[pos + 2];
            }
        } else if (op == GBSPV_OP_FUNCTION && !first_fn) {
            first_fn = pos;
        }
        pos += wc;
    }
    if (!float_ty || !first_fn) {
        goto none;
    }
    next = bound;
    if (!zero_const) {
        zero_const = new_const = next++;
    }
    {
        uint32_t nv;

        for (nv = 2; nv <= 4; nv++) {
            if (!fvec[nv]) {
                fvec[nv] = next++;
                new_const |= 0x80000000u;       /* marker: new vector types to declare (bit only, id kept separately) */
            }
        }
    }
    cap = nin + nin / 4 + 256;
    out = malloc(cap * sizeof(uint32_t));
    if (!out) {
        goto fail;
    }
    memcpy(out, in, 5 * sizeof(uint32_t));
    nout = 5;
#define GBSPV_EL_PUT(v) do { \
        if (nout >= cap) { \
            uint32_t *n_ = realloc(out, cap * 2 * 4); \
            if (!n_) { goto fail; } \
            out = n_; cap *= 2; \
        } \
        out[nout++] = (v); \
    } while (0)
    /* pass 2: propagate marks and rewrite */
    for (pos = 5; pos < nin;) {
        uint32_t wc = in[pos] >> 16, op = in[pos] & 0xffff, k;

        if (pos == first_fn) {
            uint32_t nv;

            if (new_const & 0x7fffffffu) {          /* the zero constant was missing */
                GBSPV_EL_PUT((4u << 16) | GBSPV_OP_CONSTANT);
                GBSPV_EL_PUT(float_ty);
                GBSPV_EL_PUT(zero_const);
                GBSPV_EL_PUT(0);
            }
            for (nv = 2; nv <= 4; nv++) {
                if (fvec[nv] >= bound) {
                    GBSPV_EL_PUT((4u << 16) | GBSPV_OP_TYPE_VECTOR);
                    GBSPV_EL_PUT(fvec[nv]);
                    GBSPV_EL_PUT(float_ty);
                    GBSPV_EL_PUT(nv);
                }
            }
        }
        if (first_fn && pos > first_fn && wc >= 3 && in[pos + 1] < bound && istype[in[pos + 1]] && in[pos + 2] < bound) {
            ty[in[pos + 2]] = in[pos + 1];           /* result type of this function-body instruction */
        }
        if (op == GBSPV_OP_LOAD && wc >= 4 && in[pos + 3] < bound && var_marked[in[pos + 3]] && in[pos + 2] < bound) {
            id_marked[in[pos + 2]] = 1;
        } else if (op == GBSPV_OP_SAMPLED_IMAGE && wc >= 5 && in[pos + 4] < bound && id_marked[in[pos + 4]] &&
                   in[pos + 2] < bound) {
            id_marked[in[pos + 2]] = 1;
        }
        if ((op == GBSPV_OP_SAMPLE_IMPLICIT || op == GBSPV_OP_SAMPLE_EXPLICIT) && wc >= 5 && in[pos + 3] < bound &&
            id_marked[in[pos + 3]] &&
            (op == GBSPV_OP_SAMPLE_IMPLICIT || (wc > 5 && (in[pos + 5] & (1u | 8u | 16u))))) {
            uint32_t mask = wc > 5 ? in[pos + 5] : 0, at = pos + 6, opv[8][2], bit, kk, nmask, coord = in[pos + 4];
            bool implicit = op == GBSPV_OP_SAMPLE_IMPLICIT;
            size_t start;

            memset(opv, 0, sizeof(opv));
            for (bit = 0; bit < 8; bit++) {
                uint32_t need = (bit == 2) ? 2 : 1;      /* Grad carries two ids */

                if (!(mask & (1u << bit))) {
                    continue;
                }
                for (kk = 0; kk < need && at < pos + wc; kk++, at++) {
                    opv[bit][kk] = in[at];
                }
            }
            /* fold ConstOffset / Offset into the coordinate */
            if (mask & (8u | 16u)) {
                uint32_t offid = (mask & 8u) ? opv[3][0] : opv[4][0];
                uint32_t ot = offid < bound ? ty[offid] : 0, ct = coord < bound ? ty[coord] : 0;
                uint32_t K = ot ? (vcomp[ot] ? vcomp[ot] : 1) : 0, C = ct ? (vcomp[ct] ? vcomp[ct] : 1) : 0;

                if (K && C && K <= C && C <= 4 && K <= 4 && ((C == 1 && ct == float_ty) || (C > 1 && ct == fvec[C]))) {
                    uint32_t cf = next++, pad = cf, nc, parts[4];

                    GBSPV_EL_PUT((4u << 16) | GBSPV_OP_CONVERT_STOF);
                    GBSPV_EL_PUT(K == 1 ? float_ty : fvec[K]);
                    GBSPV_EL_PUT(cf);
                    GBSPV_EL_PUT(offid);
                    if (K < C) {
                        uint32_t j;

                        for (j = 0; j < 4; j++) {
                            parts[j] = zero_const;
                        }
                        for (j = 0; j < K; j++) {
                            if (K == 1) {
                                parts[j] = cf;
                            } else {
                                parts[j] = next++;
                                GBSPV_EL_PUT((5u << 16) | GBSPV_OP_COMPOSITE_EXTRACT);
                                GBSPV_EL_PUT(float_ty);
                                GBSPV_EL_PUT(parts[j]);
                                GBSPV_EL_PUT(cf);
                                GBSPV_EL_PUT(j);
                            }
                        }
                        pad = next++;
                        GBSPV_EL_PUT(((3u + C) << 16) | GBSPV_OP_COMPOSITE_CONSTRUCT);
                        GBSPV_EL_PUT(ct);
                        GBSPV_EL_PUT(pad);
                        for (j = 0; j < C; j++) {
                            GBSPV_EL_PUT(parts[j]);
                        }
                    }
                    nc = next++;
                    GBSPV_EL_PUT((5u << 16) | GBSPV_OP_FADD);
                    GBSPV_EL_PUT(ct);
                    GBSPV_EL_PUT(nc);
                    GBSPV_EL_PUT(coord);
                    GBSPV_EL_PUT(pad);
                    coord = nc;
                    mask &= ~(8u | 16u);
                }
            }
            nmask = mask & ~1u;                         /* Bias is meaningless at a fixed LOD */
            if (implicit) {
                nmask = (nmask & ~(4u | 0x80u)) | 2u;   /* Grad/MinLod do not go with ExplicitLod; Lod = 0 */
            }
            start = nout;
            GBSPV_EL_PUT(0);                            /* header patched below */
            GBSPV_EL_PUT(in[pos + 1]);
            GBSPV_EL_PUT(in[pos + 2]);
            GBSPV_EL_PUT(in[pos + 3]);
            GBSPV_EL_PUT(coord);
            GBSPV_EL_PUT(nmask);
            for (bit = 0; bit < 8; bit++) {
                if (!(nmask & (1u << bit))) {
                    continue;
                }
                if (bit == 1 && implicit) {
                    GBSPV_EL_PUT(zero_const);
                } else {
                    uint32_t need = (bit == 2) ? 2 : 1;

                    for (kk = 0; kk < need; kk++) {
                        GBSPV_EL_PUT(opv[bit][kk]);
                    }
                }
            }
            out[start] = ((uint32_t)(nout - start) << 16) | GBSPV_OP_SAMPLE_EXPLICIT;
            n_conv++;
        } else {
            for (k = 0; k < wc; k++) {
                GBSPV_EL_PUT(in[pos + k]);
            }
        }
        pos += wc;
    }
#undef GBSPV_EL_PUT
    if (!n_conv) {
        goto none;
    }
    out[3] = next;
    free(var_marked); free(id_marked); free(istype); free(ty); free(vcomp);
    *out_words = nout;
    return out;

none:
    free(var_marked); free(id_marked); free(istype); free(ty); free(vcomp);
    free(out);
    return NULL;

fail:
    free(var_marked); free(id_marked); free(istype); free(ty); free(vcomp);
    free(out);
    *out_words = SIZE_MAX;
    return NULL;
}


/*
 * gbpvg_spv_storage_format_unknown(): the translator gives every storage image (OpTypeImage with Sampled = 2) the
 * format it guessed from the AIR type ("R32f" for a write-only float texture). A Metal texture bound there can have
 * any pixel format of the same kind, so those images become format-less (Unknown) with the
 * StorageImageRead/WriteWithoutFormat capabilities and Vulkan converts per view format, exactly like Metal.
 * Returns a malloc'ed module, NULL with *out_words = 0 when nothing changed, NULL with SIZE_MAX on a malformed module.
 */
static inline uint32_t *gbpvg_spv_storage_format_unknown(const uint32_t *in, size_t nin, size_t *out_words)
{
    size_t pos, last_cap_end = 0, n_changed = 0;
    uint32_t *out;
    bool have_read = false, have_write = false;

    *out_words = 0;
    if (nin < 5 || in[0] != 0x07230203u) {
        return NULL;
    }
    for (pos = 5; pos < nin;) {
        uint32_t wc = in[pos] >> 16, op = in[pos] & 0xffff;

        if (!wc || pos + wc > nin) {
            *out_words = SIZE_MAX;
            return NULL;
        }
        if (op == 17) {                                   /* OpCapability */
            last_cap_end = pos + wc;
            have_read |= in[pos + 1] == 55;
            have_write |= in[pos + 1] == 56;
        } else if (op == 25 && wc >= 9 && in[pos + 7] == 2 && in[pos + 8] != 0) {   /* OpTypeImage, Sampled == 2 */
            n_changed++;
        }
        pos += wc;
    }
    if (!n_changed || !last_cap_end) {
        return NULL;
    }
    out = malloc((nin + 4) * sizeof(uint32_t));
    if (!out) {
        *out_words = SIZE_MAX;
        return NULL;
    }
    memcpy(out, in, last_cap_end * 4);
    {
        size_t o = last_cap_end;

        if (!have_read) {
            out[o++] = (2u << 16) | 17u;
            out[o++] = 55;
        }
        if (!have_write) {
            out[o++] = (2u << 16) | 17u;
            out[o++] = 56;
        }
        memcpy(out + o, in + last_cap_end, (nin - last_cap_end) * 4);
        *out_words = o + (nin - last_cap_end);
    }
    for (pos = 5; pos < *out_words;) {
        uint32_t wc = out[pos] >> 16, op = out[pos] & 0xffff;

        if (op == 25 && wc >= 9 && out[pos + 7] == 2) {
            out[pos + 8] = 0;                             /* ImageFormat Unknown */
        }
        pos += wc;
    }
    return out;
}

/*
 * gbpvg_spv_storage_bgra_swap(): a B8G8R8A8 texture cannot be a storage image on this GPU, so the host binds an
 * R8G8B8A8 storage view of the same memory. The bytes are in B,G,R,A order, so every OpImageWrite of a swapped
 * binding gets its texel shuffled (r,g,b,a) -> (b,g,r,a), and every OpImageRead result is shuffled back the same
 * way. Storage image views cannot carry a swizzle, which is why this is done in the shader. Pure; returns a
 * malloc'ed module, NULL with *out_words = 0 when nothing matched, NULL with SIZE_MAX on a malformed module.
 */
static inline uint32_t *gbpvg_spv_storage_bgra_swap(const uint32_t *in, size_t nin, const uint32_t *bindings,
                                                    uint32_t nbind, size_t *out_words)
{
    uint32_t bound = nin >= 5 ? in[3] : 0, i, next;
    uint8_t *var_marked = NULL, *img_marked = NULL;
    uint32_t *ptr_pointee = NULL, *var_ptr = NULL, *image_sampled = NULL, *loaded_sampled = NULL, *vec4_of = NULL;
    uint32_t *out = NULL;
    size_t pos, nout = 0, cap, n_hit = 0;

    *out_words = 0;
    if (nin < 5 || in[0] != 0x07230203u || !nbind) {
        return NULL;
    }
    var_marked = calloc(bound + 1, 1);
    img_marked = calloc(bound + 1, 1);
    ptr_pointee = calloc(bound + 1, 4);
    var_ptr = calloc(bound + 1, 4);
    image_sampled = calloc(bound + 1, 4);
    loaded_sampled = calloc(bound + 1, 4);
    vec4_of = calloc(bound + 1, 4);            /* component type id -> its vec4 type id */
    if (!var_marked || !img_marked || !ptr_pointee || !var_ptr || !image_sampled || !loaded_sampled || !vec4_of) {
        goto fail;
    }
    for (pos = 5; pos < nin;) {
        uint32_t wc = in[pos] >> 16, op = in[pos] & 0xffff;

        if (!wc || pos + wc > nin) {
            goto fail;
        }
        if (op == 71 && wc >= 4 && in[pos + 2] == 33 && in[pos + 1] < bound) {              /* Decorate Binding */
            for (i = 0; i < nbind; i++) {
                if (in[pos + 3] == bindings[i]) {
                    var_marked[in[pos + 1]] = 1;
                }
            }
        } else if (op == 25 && wc >= 9 && in[pos + 1] < bound) {                              /* TypeImage */
            image_sampled[in[pos + 1]] = in[pos + 2];
        } else if (op == 23 && wc >= 4 && in[pos + 1] < bound && in[pos + 3] == 4 && in[pos + 2] < bound) {
            vec4_of[in[pos + 2]] = in[pos + 1];
        } else if (op == 32 && wc >= 4 && in[pos + 1] < bound) {                              /* TypePointer */
            ptr_pointee[in[pos + 1]] = in[pos + 3];
        } else if (op == 59 && wc >= 4 && in[pos + 2] < bound) {                              /* Variable */
            var_ptr[in[pos + 2]] = in[pos + 1];
        }
        pos += wc;
    }
    next = bound;
    cap = nin + nin / 8 + 64;
    out = malloc(cap * sizeof(uint32_t));
    if (!out) {
        goto fail;
    }
    memcpy(out, in, 5 * sizeof(uint32_t));
    nout = 5;
#define GBSPV_BG_PUT(v) do { \
        if (nout >= cap) { \
            uint32_t *n_ = realloc(out, cap * 2 * 4); \
            if (!n_) { goto fail; } \
            out = n_; cap *= 2; \
        } \
        out[nout++] = (v); \
    } while (0)
    for (pos = 5; pos < nin;) {
        uint32_t wc = in[pos] >> 16, op = in[pos] & 0xffff, k;
        bool handled = false;

        if (op == 61 && wc >= 4 && in[pos + 3] < bound && var_marked[in[pos + 3]] && in[pos + 2] < bound) {   /* Load */
            uint32_t img = ptr_pointee[var_ptr[in[pos + 3]]];

            if (img && image_sampled[img]) {
                img_marked[in[pos + 2]] = 1;
                loaded_sampled[in[pos + 2]] = image_sampled[img];
            }
        } else if (op == 99 && wc >= 4 && in[pos + 1] < bound && img_marked[in[pos + 1]] &&
                   vec4_of[loaded_sampled[in[pos + 1]]]) {                                  /* ImageWrite */
            uint32_t v4 = vec4_of[loaded_sampled[in[pos + 1]]], sw = next++;

            GBSPV_BG_PUT((9u << 16) | 79u);                                                /* OpVectorShuffle */
            GBSPV_BG_PUT(v4); GBSPV_BG_PUT(sw); GBSPV_BG_PUT(in[pos + 3]); GBSPV_BG_PUT(in[pos + 3]);
            GBSPV_BG_PUT(2); GBSPV_BG_PUT(1); GBSPV_BG_PUT(0); GBSPV_BG_PUT(3);
            for (k = 0; k < wc; k++) {
                GBSPV_BG_PUT(k == 3 ? sw : in[pos + k]);
            }
            handled = true;
            n_hit++;
        } else if (op == 98 && wc >= 5 && in[pos + 3] < bound && img_marked[in[pos + 3]]) {  /* ImageRead */
            uint32_t tmp = next++;

            for (k = 0; k < wc; k++) {
                GBSPV_BG_PUT(k == 2 ? tmp : in[pos + k]);
            }
            GBSPV_BG_PUT((9u << 16) | 79u);
            GBSPV_BG_PUT(in[pos + 1]); GBSPV_BG_PUT(in[pos + 2]); GBSPV_BG_PUT(tmp); GBSPV_BG_PUT(tmp);
            GBSPV_BG_PUT(2); GBSPV_BG_PUT(1); GBSPV_BG_PUT(0); GBSPV_BG_PUT(3);
            handled = true;
            n_hit++;
        }
        if (!handled) {
            for (k = 0; k < wc; k++) {
                GBSPV_BG_PUT(in[pos + k]);
            }
        }
        pos += wc;
    }
#undef GBSPV_BG_PUT
    if (!n_hit) {
        goto none;
    }
    out[3] = next;
    *out_words = nout;
    free(var_marked); free(img_marked); free(ptr_pointee); free(var_ptr); free(image_sampled); free(loaded_sampled);
    free(vec4_of);
    return out;
none:
    free(out); free(var_marked); free(img_marked); free(ptr_pointee); free(var_ptr); free(image_sampled);
    free(loaded_sampled); free(vec4_of);
    return NULL;
fail:
    free(out); free(var_marked); free(img_marked); free(ptr_pointee); free(var_ptr); free(image_sampled);
    free(loaded_sampled); free(vec4_of);
    *out_words = SIZE_MAX;
    return NULL;
}

#endif
