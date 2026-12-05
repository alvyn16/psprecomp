/* psprecomp — sceGe_user.
 *
 * The GE is the PSP's GPU. It is not driven by function calls: user code builds
 * a **display list** — an array of 32-bit words, each an 8-bit command and 24
 * bits of argument — and hands the GE a pointer plus a *stall address*. The GE
 * consumes commands up to the stall, and the CPU moves the stall forward as it
 * writes more. That producer/consumer arrangement is the whole API.
 *
 * So `sceGu*` (the list-building library) is ordinary user code and gets
 * recompiled like anything else. Only list *execution* is emulated, and that is
 * this file.
 *
 * ## What this does and does not do
 *
 * It walks the list, follows control flow (JUMP/CALL/RET/END/FINISH), tracks
 * the state commands that matter, decodes and transforms vertices, and hands
 * assembled primitives plus a psp_draw_state to the render backend, which
 * rasterizes them (src/render.c). See the rasterizer section below for what
 * is and is not decoded.
 *
 * psp_ge_dump_stats() reports what the game asked for, including every
 * command not decoded, by opcode, with the last argument it carried. During
 * bring-up that census answers "what is the game drawing, and with what state"
 * before any pixel is trusted.
 */

#include "psprecomp/hle.h"
#include "psprecomp/render.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int      g_prof_ge = -1;
static uint64_t g_prof_ge_ns = 0;

static uint64_t ge_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    return 0;
#endif
}

/* Display-list opcodes. Only the ones the walk needs to be correct about are
 * named; everything else is counted rather than guessed at, because a
 * misidentified state command silently changes rendering. */
#define GE_NOP          0x00
#define GE_VADDR        0x01
#define GE_IADDR        0x02
#define GE_PRIM         0x04
#define GE_BEZIER       0x05
#define GE_SPLINE       0x06
#define GE_JUMP         0x08
#define GE_BJUMP        0x09
#define GE_CALL         0x0A
#define GE_RET          0x0B
#define GE_END          0x0C
#define GE_SIGNAL       0x0E
#define GE_FINISH       0x0F
#define GE_BASE         0x10
#define GE_VTYPE        0x12
#define GE_OFFSET_ADDR  0x13
#define GE_ORIGIN_ADDR  0x14
#define GE_REGION1      0x15
#define GE_REGION2      0x16
#define GE_LTE          0x17
#define GE_GCLIP        0x1C
#define GE_BCE          0x1D
#define GE_TME          0x1E
#define GE_FGE          0x1F
#define GE_ABE          0x21
#define GE_ATE          0x22
#define GE_ZTE          0x23
#define GE_STE          0x24
#define GE_BOFFSET      0x2A
#define GE_BONE         0x2B
#define GE_MORPH0       0x2C
#define GE_MORPH7       0x33
#define GE_TMS          0x40
#define GE_TMATRIX      0x41
#define GE_ZSCALE       0x44
#define GE_ZPOS         0x47
#define GE_RNORM        0x51
#define GE_CMAT         0x53
#define GE_EMC          0x54
#define GE_DMC          0x56
#define GE_SMC          0x57
#define GE_SPOW         0x5B
#define GE_ALC          0x5C
#define GE_ALA          0x5D
#define GE_ZBP          0x9E
#define GE_ZBW          0x9F
#define GE_ZTST         0xDE
#define GE_ZMSK         0xE7
#define GE_WMS          0x3A
#define GE_WORLD        0x3B
#define GE_VMS          0x3C
#define GE_VIEW         0x3D
#define GE_PMS          0x3E
#define GE_PROJ         0x3F
#define GE_XSCALE       0x42
#define GE_YSCALE       0x43
#define GE_XPOS         0x45
#define GE_YPOS         0x46
#define GE_USCALE       0x48
#define GE_VSCALE       0x49
#define GE_UOFFSET      0x4A
#define GE_VOFFSET      0x4B
#define GE_OFFSETX      0x4C
#define GE_OFFSETY      0x4D
#define GE_SHADE        0x50
#define GE_AMC          0x55
#define GE_AMA          0x58
#define GE_FBP          0x9C
#define GE_FBW          0x9D
#define GE_FFACE        0x9B
#define GE_TBP0         0xA0
#define GE_TBW0         0xA8
#define GE_CBP          0xB0
#define GE_CBPH         0xB1
#define GE_TSIZE0       0xB8
#define GE_TMAP         0xC0
#define GE_TPROJ        0xC1
#define GE_TMODE        0xC2
#define GE_TPSM         0xC3
#define GE_CLOAD        0xC4
#define GE_CMODE        0xC5
#define GE_TFLT         0xC6
#define GE_TWRAP        0xC7
#define GE_TFUNC        0xC9
#define GE_TEC          0xCA
#define GE_TFLUSH       0xCB
#define GE_TSYNC        0xCC
#define GE_FFAR         0xCD
#define GE_FDIST        0xCE
#define GE_FCOL         0xCF
#define GE_PSM          0xD2
#define GE_CLEAR        0xD3
#define GE_SCISSOR1     0xD4
#define GE_SCISSOR2     0xD5
#define GE_MINZ         0xD6
#define GE_MAXZ         0xD7
#define GE_ATST         0xDB
#define GE_STST         0xDC
#define GE_SOP          0xDD
#define GE_ALPHA        0xDF
#define GE_SFIX         0xE0
#define GE_DFIX         0xE1
#define GE_PMSKC        0xE8
#define GE_PMSKA        0xE9

#define MAX_QUEUES 8
#define GE_STACK   8

/* Primitive types, from the PRIM argument's type field. */
static const char *const PRIM_NAME[8] = {
    "points", "lines", "line-strip", "triangles",
    "triangle-strip", "triangle-fan", "sprites", "?"
};

typedef struct {
    uint32_t id;
    uint32_t list;      /* current read pointer */
    uint32_t stall;     /* stop before this address; 0 means "no stall" */
    uint32_t base;      /* GE_BASE: bits 27:24 for addresses */
    uint32_t offset;    /* GE_OFFSET_ADDR / GE_ORIGIN_ADDR */
    uint32_t stack_pc[GE_STACK];
    uint32_t stack_off[GE_STACK];
    int      sp;
    int      used;
    int      done;
} ge_queue;

static ge_queue g_queue[MAX_QUEUES];
static uint32_t g_next_id;

static uint64_t g_unsupported;     /* vertices in a format we do not read */

/* Draw state handed to the backend with every primitive, and the raw words it
 * is decoded from where one value spans two commands. */
static psp_draw_state g_ds;
static uint32_t g_tbp, g_tbw, g_cbp, g_psm;
static uint8_t  g_clut[1024];      /* the GE's CLUT cache, filled by CLOAD */
/* A vertex with no colour takes the material colour: AMC's RGB, AMA's alpha. */
static uint32_t g_material = 0xFFFFFFFFu;

/* Lighting. Up to four lights, in world space like the normals they are
 * compared with. CMAT says which material colours the vertex colour stands in
 * for: bit 0 ambient, 1 diffuse, 2 specular. */
static struct {
    int      enable, on[4], type[4], comp[4], cmat, rnorm;
    uint32_t emissive, diffuse, specular;       /* EMC, DMC, SMC */
    uint32_t ambient;                           /* ALC | ALA << 24 */
    float    spow;
    float    pos[4][3], dir[4][3], att[4][3], spot_exp[4], spot_cut[4];
    uint32_t col[4][3];                         /* ambient, diffuse, specular */
} g_lt;
static uint32_t g_zbp, g_zbw;

/* The transform pipeline. Matrices are uploaded one float per command, column
 * by column: world and view are 4x3 (the last column is the translation),
 * projection is 4x4. The viewport maps clip space into the GE's 4096-wide
 * drawing space, and the offset moves the screen's top-left within it. */
static struct {
    float world[12], view[12], proj[16], bone[8][12], tmat[12], wv[12], wvp[16];
    float morph[8];
    int   wi, vi, pi, bi, ti, wvp_dirty;
    int   tmap, tproj, tenv_u, tenv_v, gclip;
    float xscale, yscale, xpos, ypos;
    float offx, offy;                   /* pixels */
    float uscale, vscale, uoff, voff;
    float zscale, zpos;
    float fog_far, fog_dist;
    uint64_t behind;                    /* vertices behind the eye */
} g_xf;

/* GE floats are the top 24 bits of an IEEE single. */
static float f24(uint32_t arg) {
    union { uint32_t u; float f; } c;
    c.u = arg << 8;
    return c.f;
}

static void xf_reset(void) {
    memset(&g_xf, 0, sizeof g_xf);
    g_xf.world[0] = g_xf.world[4] = g_xf.world[8] = 1;
    g_xf.view[0] = g_xf.view[4] = g_xf.view[8] = 1;
    g_xf.proj[0] = g_xf.proj[5] = g_xf.proj[10] = g_xf.proj[15] = 1;
    g_xf.tmat[0] = g_xf.tmat[4] = g_xf.tmat[8] = 1;
    for (int i = 0; i < 8; i++) g_xf.bone[i][0] = g_xf.bone[i][4] = g_xf.bone[i][8] = 1;
    g_xf.morph[0] = 1.0f;
    g_xf.tenv_u = 0;
    g_xf.tenv_v = 1;
    g_xf.uscale = g_xf.vscale = 1;
    g_xf.fog_far = 1.0f;
    g_xf.wvp_dirty = 1;
}

static void update_wvp(void) {
    const float *W = g_xf.world, *V = g_xf.view, *P = g_xf.proj;
    float vw[12];
    for (int j = 0; j < 3; j++)
        for (int r = 0; r < 3; r++)
            vw[j * 3 + r] = V[r] * W[j * 3] + V[3 + r] * W[j * 3 + 1] + V[6 + r] * W[j * 3 + 2];
    for (int r = 0; r < 3; r++)
        vw[9 + r] = V[r] * W[9] + V[3 + r] * W[10] + V[6 + r] * W[11] + V[9 + r];
    memcpy(g_xf.wv, vw, sizeof vw);
    for (int j = 0; j < 3; j++)
        for (int r = 0; r < 4; r++)
            g_xf.wvp[j * 4 + r] = P[r] * vw[j * 3] + P[4 + r] * vw[j * 3 + 1] + P[8 + r] * vw[j * 3 + 2];
    for (int r = 0; r < 4; r++)
        g_xf.wvp[12 + r] = P[r] * vw[9] + P[4 + r] * vw[10] + P[8 + r] * vw[11] + P[12 + r];
    g_xf.wvp_dirty = 0;
}

/* Clip-space near plane. A small positive w is used rather than zero so the
 * intersection's projected coordinates stay bounded for the integer rasterizer. */
#define NEAR_EPS 0.01f

/* Model space to clip space, then to screen pixels. Returns 0 when the point
 * is behind the eye; the clip coordinates are still written so a triangle
 * straddling the plane can be clipped and reprojected. */
static int transform(const float p[3], float *sx, float *sy, float *sz, float c[4]) {
    if (g_xf.wvp_dirty) update_wvp();
    const float *M = g_xf.wvp;
    for (int r = 0; r < 4; r++)
        c[r] = M[r] * p[0] + M[4 + r] * p[1] + M[8 + r] * p[2] + M[12 + r];
    if (!(c[3] > NEAR_EPS) || !isfinite(c[0]) || !isfinite(c[1]) ||
        !isfinite(c[2]) || !isfinite(c[3]))
        return 0;
    const float invw = 1.0f / c[3];
    *sx = c[0] * invw * g_xf.xscale + g_xf.xpos - g_xf.offx;
    *sy = c[1] * invw * g_xf.yscale + g_xf.ypos - g_xf.offy;
    *sz = c[2] * invw * g_xf.zscale + g_xf.zpos;
    return 1;
}

/* ---- lighting ------------------------------------------------------------ */

static void unpack(uint32_t c, float out[4]) {
    for (int i = 0; i < 4; i++) out[i] = (float)((c >> (8 * i)) & 0xFF);
}

static float norm3(float v[3]) {
    const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0) for (int i = 0; i < 3; i++) v[i] /= l;
    return l;
}

/* The lit colour of a vertex at model-space `p` with normal `n`, in world
 * space: emissive + ambient light x ambient material, plus for each enabled
 * light its ambient, its diffuse by N.L, and its specular by (N.H)^SPOW with
 * the viewer along +z, all scaled by distance attenuation and the spot cone.
 * Alpha is the ambient material's. */
static uint32_t light_vertex(const float p[3], const float n[3], uint32_t vcol) {
    const float *W = g_xf.world;
    float wp[3], wn[3];
    for (int r = 0; r < 3; r++) {
        wp[r] = W[r] * p[0] + W[3 + r] * p[1] + W[6 + r] * p[2] + W[9 + r];
        wn[r] = W[r] * n[0] + W[3 + r] * n[1] + W[6 + r] * n[2];
    }
    if (g_lt.rnorm) for (int r = 0; r < 3; r++) wn[r] = -wn[r];
    norm3(wn);

    float ma[4], md[4], ms[4], e[4], al[4], out[4];
    unpack(g_lt.cmat & 1 ? vcol : g_material, ma);
    unpack(g_lt.cmat & 2 ? vcol : g_lt.diffuse, md);
    unpack(g_lt.cmat & 4 ? vcol : g_lt.specular, ms);
    unpack(g_lt.emissive, e);
    unpack(g_lt.ambient, al);
    for (int k = 0; k < 3; k++) out[k] = e[k] + al[k] * ma[k] / 255.0f;

    for (int i = 0; i < 4; i++) {
        if (!g_lt.on[i]) continue;
        float L[3], att = 1.0f;
        if (g_lt.type[i] == 0) {                /* directional: pos is the direction */
            for (int r = 0; r < 3; r++) L[r] = g_lt.pos[i][r];
            norm3(L);
        } else {
            for (int r = 0; r < 3; r++) L[r] = g_lt.pos[i][r] - wp[r];
            const float d = norm3(L);
            const float den = g_lt.att[i][0] + g_lt.att[i][1] * d + g_lt.att[i][2] * d * d;
            att = den > 0 ? 1.0f / den : 1.0f;
            if (att > 1.0f) att = 1.0f;
            if (g_lt.type[i] == 2) {            /* spot */
                float D[3] = { g_lt.dir[i][0], g_lt.dir[i][1], g_lt.dir[i][2] };
                norm3(D);
                const float cs = -(L[0] * D[0] + L[1] * D[1] + L[2] * D[2]);
                att *= cs > g_lt.spot_cut[i] ? powf(cs, g_lt.spot_exp[i]) : 0.0f;
            }
        }
        float la[4], ld[4], ls[4];
        unpack(g_lt.col[i][0], la);
        unpack(g_lt.col[i][1], ld);
        unpack(g_lt.col[i][2], ls);
        float ndl = wn[0] * L[0] + wn[1] * L[1] + wn[2] * L[2];
        if (ndl < 0) ndl = 0;
        if (g_lt.comp[i] == 2) ndl = powf(ndl, g_lt.spow);
        float spec = 0;
        if (g_lt.comp[i] == 1 && ndl > 0) {
            float H[3] = { L[0], L[1], L[2] + 1.0f };
            norm3(H);
            const float ndh = wn[0] * H[0] + wn[1] * H[1] + wn[2] * H[2];
            if (ndh > 0) spec = powf(ndh, g_lt.spow);
        }
        for (int k = 0; k < 3; k++)
            out[k] += att * (la[k] * ma[k] + ld[k] * md[k] * ndl + ls[k] * ms[k] * spec) / 255.0f;
    }
    uint32_t c = (uint32_t)ma[3] << 24;
    for (int k = 0; k < 3; k++) {
        const int v = out[k] > 255.0f ? 255 : (int)out[k];
        c |= (uint32_t)v << (8 * k);
    }
    return c;
}

/* Light and material commands, which come in blocks of three or four. */
static int light_cmd(uint32_t cmd, uint32_t arg) {
    if (cmd >= 0x18 && cmd <= 0x1B) { g_lt.on[cmd - 0x18] = arg & 1; return 1; }
    if (cmd >= 0x5F && cmd <= 0x62) {
        g_lt.comp[cmd - 0x5F] = (int)(arg & 3);
        g_lt.type[cmd - 0x5F] = (int)((arg >> 8) & 3);
        return 1;
    }
    if (cmd >= 0x63 && cmd <= 0x6E) { g_lt.pos[(cmd - 0x63) / 3][(cmd - 0x63) % 3] = f24(arg); return 1; }
    if (cmd >= 0x6F && cmd <= 0x7A) { g_lt.dir[(cmd - 0x6F) / 3][(cmd - 0x6F) % 3] = f24(arg); return 1; }
    if (cmd >= 0x7B && cmd <= 0x86) { g_lt.att[(cmd - 0x7B) / 3][(cmd - 0x7B) % 3] = f24(arg); return 1; }
    if (cmd >= 0x87 && cmd <= 0x8A) { g_lt.spot_exp[cmd - 0x87] = f24(arg); return 1; }
    if (cmd >= 0x8B && cmd <= 0x8E) { g_lt.spot_cut[cmd - 0x8B] = f24(arg); return 1; }
    if (cmd >= 0x8F && cmd <= 0x9A) { g_lt.col[(cmd - 0x8F) / 3][(cmd - 0x8F) % 3] = arg; return 1; }
    switch (cmd) {
    case GE_LTE:   g_lt.enable = arg & 1; return 1;
    case GE_RNORM: g_lt.rnorm = arg & 1; return 1;
    case GE_CMAT:  g_lt.cmat = (int)(arg & 7); return 1;
    case GE_EMC:   g_lt.emissive = arg; return 1;
    case GE_DMC:   g_lt.diffuse = arg; return 1;
    case GE_SMC:   g_lt.specular = arg; return 1;
    case GE_SPOW:  g_lt.spow = f24(arg); return 1;
    case GE_ALC:   g_lt.ambient = (g_lt.ambient & 0xFF000000u) | arg; return 1;
    case GE_ALA:   g_lt.ambient = (g_lt.ambient & 0x00FFFFFFu) | ((arg & 0xFF) << 24); return 1;
    default:       return 0;
    }
}

/* Tracked state, and the counters that make the report worth reading. */
static struct {
    uint32_t fbp, fbw, vtype, vaddr, iaddr;
    uint64_t commands;
    uint64_t prims[8];
    uint64_t vertices;
    uint64_t unknown;
    uint64_t lists;
    uint64_t finishes;
    uint64_t op_count[256];     /* undecoded commands, by opcode */
    uint32_t op_last[256];      /* and the last argument each one carried */
} g_ge;

void psp_ge_reset(void) {
    memset(g_queue, 0, sizeof g_queue);
    memset(&g_ge, 0, sizeof g_ge);
    memset(&g_ds, 0, sizeof g_ds);
    memset(g_clut, 0, sizeof g_clut);
    g_tbp = g_tbw = g_cbp = 0;
    g_psm = 3;
    g_material = 0xFFFFFFFFu;
    g_ds.clut = g_clut;
    g_ds.clut_mask = 0xFF;
    g_ds.atest_func = 1;
    g_ds.atest_mask = 0xFF;
    g_ds.sfunc = 1;
    g_ds.smask = 0xFF;
    g_ds.tex_w = g_ds.tex_h = 1;
    g_ds.tex_alpha = 1;
    g_ds.sc_x1 = 479;
    g_ds.sc_y1 = 271;
    g_ds.zwrite = 1;
    g_ds.minz = 0;
    g_ds.maxz = 65535;
    memset(&g_lt, 0, sizeof g_lt);
    g_zbp = g_zbw = 0;
    xf_reset();
    psp_render_reset_pixels();
    g_unsupported = 0;
    g_next_id = 0x00080000u;
}

void psp_ge_init(void) { psp_ge_reset(); }

void psp_ge_dump_stats(FILE *out) {
    fprintf(out, "GE: %llu lists, %llu commands, %llu finishes\n",
            (unsigned long long)g_ge.lists,
            (unsigned long long)g_ge.commands,
            (unsigned long long)g_ge.finishes);
    fprintf(out, "    framebuffer 0x%08X stride %u, vertex type 0x%06X\n",
            g_ge.fbp, g_ge.fbw, g_ge.vtype);
    fprintf(out, "    vertices submitted: %llu\n", (unsigned long long)g_ge.vertices);
    for (int i = 0; i < 8; i++)
        if (g_ge.prims[i])
            fprintf(out, "    %-15s %llu\n", PRIM_NAME[i], (unsigned long long)g_ge.prims[i]);
    if (g_ge.unknown) {
        fprintf(out, "    %llu commands not individually decoded:\n",
                (unsigned long long)g_ge.unknown);
        for (int i = 0; i < 256; i++)
            if (g_ge.op_count[i])
                fprintf(out, "      0x%02X x%-8llu last arg 0x%06X\n", i,
                        (unsigned long long)g_ge.op_count[i], g_ge.op_last[i]);
    }
    fprintf(out, "    pixels written: %llu\n", (unsigned long long)psp_render_pixels());
    if (g_xf.behind)
        fprintf(out, "    %llu vertices behind the eye; their triangles dropped (no clipping)\n",
                (unsigned long long)g_xf.behind);
    if (psp_render_unsupported_texels())
        fprintf(out, "    %llu texels in an undecoded format (DXT), drawn magenta\n",
                (unsigned long long)psp_render_unsupported_texels());
    if (g_unsupported)
        fprintf(out, "    %llu vertices in an unsupported format (skinned, or no position)\n",
                (unsigned long long)g_unsupported);
    if (g_prof_ge > 0)
        fprintf(out, "prof_ge:   ge_ms=%.1f\n", (double)g_prof_ge_ns / 1000000.0);
}

uint64_t psp_ge_command_count(void) { return g_ge.commands; }
uint64_t psp_ge_vertex_count(void)  { return g_ge.vertices; }
uint64_t psp_ge_finish_count(void)  { return g_ge.finishes; }

/* ---- rasterizer ----------------------------------------------------------
 *
 * Enough of the GE to put pixels in the framebuffer. Deliberately narrow:
 *
 *  - "through" mode (VTYPE bit 23), where vertex coordinates are already in
 *    screen space and texture coordinates are texels, and transformed mode,
 *    where positions go through world, view and projection and the viewport,
 *    and texture coordinates are normalised and scaled by UV scale/offset.
 *    Transformed vertices are lit (four lights, per vertex) and get a depth.
 *    Skinning, morphing, the texture matrix and near-plane clipping are not
 *    done.
 *  - Position, normal and texture coordinates as 8- or 16-bit or float;
 *    colour as 8888, the 16-bit formats, or none; 8- or 16-bit indices.
 *  - Textures, CLUTs, the texture function, alpha test, depth test, blending,
 *    clear mode and scissor are decoded into psp_draw_state for the backend.
 *
 * The point is to close the loop from display list to visible pixels so the
 * rest can be measured against something. Everything omitted is omitted
 * loudly: unsupported vertex formats are counted, not guessed at.
 */

/* VTYPE field extraction. */
#define VT_TEX(v)     ((v) & 3)
#define VT_COLOR(v)   (((v) >> 2) & 7)
#define VT_NORMAL(v)  (((v) >> 5) & 3)
#define VT_POS(v)          (((v) >> 7) & 3)
#define VT_WEIGHT(v)       (((v) >> 9) & 3)
#define VT_INDEX(v)        (((v) >> 11) & 3)
#define VT_WEIGHT_COUNT(v) ((((v) >> 14) & 7) + 1)
#define VT_MORPH_COUNT(v)  ((((v) >> 18) & 7) + 1)
#define VT_THROUGH(v)      (((v) >> 23) & 1)


uint64_t psp_ge_pixels(void) { return psp_render_pixels(); }

/* Size of one vertex in bytes, and the offsets within it. Components appear in
 * a fixed order (weights, texture, colour, normal, position) and each is
 * aligned to its own size, which is what makes the stride awkward enough to be
 * worth computing rather than assuming. */
static int vertex_layout(uint32_t vtype, int *w_off, int *tex_off, int *col_off,
                         int *nrm_off, int *pos_off) {
    static const int w_sz[4]    = { 0, 1, 2, 4 };
    static const int tex_sz[4]  = { 0, 1, 2, 4 };
    static const int col_sz[8]  = { 0, 0, 0, 0, 2, 2, 2, 4 };
    static const int norm_sz[4] = { 0, 1, 2, 4 };
    static const int pos_sz[4]  = { 0, 1, 2, 4 };

    int off = 0, align = 1;
    int ws = w_sz[VT_WEIGHT(vtype)];
    int t = tex_sz[VT_TEX(vtype)] * 2;
    int c = col_sz[VT_COLOR(vtype)];
    int n = norm_sz[VT_NORMAL(vtype)] * 3;
    int p = pos_sz[VT_POS(vtype)] * 3;

    if (ws) { *w_off = 0; off += ws * (int)VT_WEIGHT_COUNT(vtype); if (ws > align) align = ws; }
    else *w_off = -1;

    int ts = tex_sz[VT_TEX(vtype)];
    if (ts) { off = (off + ts - 1) & ~(ts - 1); *tex_off = off; off += t; if (ts > align) align = ts; }
    else *tex_off = -1;
    int cs = col_sz[VT_COLOR(vtype)];
    if (cs) { off = (off + cs - 1) & ~(cs - 1); *col_off = off; off += c; if (cs > align) align = cs; }
    else *col_off = -1;
    int ns = norm_sz[VT_NORMAL(vtype)];
    if (ns) { off = (off + ns - 1) & ~(ns - 1); *nrm_off = off; off += n; if (ns > align) align = ns; }
    else *nrm_off = -1;
    int ps = pos_sz[VT_POS(vtype)];
    if (!ps) return 0;                        /* no position: nothing to draw */
    off = (off + ps - 1) & ~(ps - 1); *pos_off = off; off += p;
    if (ps > align) align = ps;

    return (off + align - 1) & ~(align - 1);  /* stride */
}

/* Skin position (and optional normal) across up to 8 4x3 bone matrices. */
static void skin_vec3_weights(const float weights[8], int wc, float pos[3],
                              float nrm[3], int have_nrm) {
    float sp[3] = { 0, 0, 0 }, sn[3] = { 0, 0, 0 };
    for (int i = 0; i < wc; i++) {
        const float w = weights[i];
        if (w == 0.0f) continue;
        const float *B = g_xf.bone[i];
        for (int r = 0; r < 3; r++) {
            sp[r] += w * (B[r] * pos[0] + B[3 + r] * pos[1] + B[6 + r] * pos[2] + B[9 + r]);
            if (have_nrm)
                sn[r] += w * (B[r] * nrm[0] + B[3 + r] * nrm[1] + B[6 + r] * nrm[2]);
        }
    }
    for (int r = 0; r < 3; r++) pos[r] = sp[r];
    if (have_nrm) for (int r = 0; r < 3; r++) nrm[r] = sn[r];
}

static void read_weights(uint32_t addr, uint32_t vtype, float out[8]) {
    const int wt = (int)VT_WEIGHT(vtype);
    const int wc = (int)VT_WEIGHT_COUNT(vtype);
    for (int i = 0; i < wc; i++) {
        switch (wt) {
        case 1:  out[i] = (float)psp_read8(addr + (uint32_t)i) / 128.0f; break;
        case 2:  out[i] = (float)psp_read16(addr + (uint32_t)i * 2u) / 32768.0f; break;
        default: out[i] = psp_read_f32(addr + (uint32_t)i * 4u); break;
        }
    }
}

/* Three components of 8 or 16 bits or float, as fixed point unless `raw`. */
static void read3(uint32_t a, int fmt, int raw, float v[3]) {
    for (int i = 0; i < 3; i++) {
        switch (fmt) {
        case 1:
            v[i] = (float)(int8_t)psp_read8(a + (uint32_t)i);
            if (!raw) v[i] /= 128.0f;
            break;
        case 2:
            v[i] = (float)(int16_t)psp_read16(a + (uint32_t)i * 2);
            if (!raw) v[i] /= 32768.0f;
            break;
        default: v[i] = psp_read_f32(a + (uint32_t)i * 4); break;
        }
    }
}

static uint32_t read_vertex_color(uint32_t addr, uint32_t vtype) {
    if (VT_COLOR(vtype) == 7) return psp_read32(addr);
    return psp_color_expand(psp_read16(addr), (int)VT_COLOR(vtype) - 4);
}

static void read_vertex_uv(uint32_t addr, uint32_t vtype, int through, float *u, float *v) {
    switch (VT_TEX(vtype)) {
    case 1:
        *u = psp_read8(addr);
        *v = psp_read8(addr + 1);
        if (!through) { *u /= 128.0f; *v /= 128.0f; }
        break;
    case 2:
        *u = psp_read16(addr);
        *v = psp_read16(addr + 2);
        if (!through) { *u /= 32768.0f; *v /= 32768.0f; }
        break;
    default:
        *u = psp_read_f32(addr);
        *v = psp_read_f32(addr + 4);
        break;
    }
}

static int read_vertex(uint32_t addr, uint32_t vtype, int sub_stride, int morph_count,
                       int w_off, int tex_off, int col_off, int nrm_off, int pos_off,
                       psp_vertex *out) {
    if (!VT_POS(vtype)) return 0;
    const int through = (int)VT_THROUGH(vtype);
    const int need_nrm = !through && nrm_off >= 0 &&
                         (g_lt.enable || g_xf.tmap == 2 ||
                          (g_xf.tmap == 1 && (g_xf.tproj == 2 || g_xf.tproj == 3)));

    float pos[3] = { 0, 0, 0 };
    float n[3] = { 0, 0, 1 };
    float weights[8] = { 0 };
    float raw_u = 0.0f, raw_v = 0.0f;
    uint32_t col = g_material;

    if (morph_count <= 1) {
        if (col_off >= 0) col = read_vertex_color(addr + (uint32_t)col_off, vtype);
        if (tex_off >= 0) read_vertex_uv(addr + (uint32_t)tex_off, vtype, through, &raw_u, &raw_v);
        read3(addr + (uint32_t)pos_off, (int)VT_POS(vtype), through, pos);
        if (need_nrm) read3(addr + (uint32_t)nrm_off, (int)VT_NORMAL(vtype), 0, n);
        if (w_off >= 0 && !through) read_weights(addr + (uint32_t)w_off, vtype, weights);
    } else {
        float cacc[4] = { 0, 0, 0, 0 };
        float nacc[3] = { 0, 0, 0 };
        const int wc = (int)VT_WEIGHT_COUNT(vtype);
        for (int m = 0; m < morph_count; m++) {
            const float mw = g_xf.morph[m];
            const uint32_t ma = addr + (uint32_t)m * (uint32_t)sub_stride;
            float mp[3];
            read3(ma + (uint32_t)pos_off, (int)VT_POS(vtype), through, mp);
            for (int r = 0; r < 3; r++) pos[r] += mw * mp[r];
            if (need_nrm) {
                float mn[3];
                read3(ma + (uint32_t)nrm_off, (int)VT_NORMAL(vtype), 0, mn);
                for (int r = 0; r < 3; r++) nacc[r] += mw * mn[r];
            }
            if (tex_off >= 0) {
                float mu = 0.0f, mv = 0.0f;
                read_vertex_uv(ma + (uint32_t)tex_off, vtype, through, &mu, &mv);
                raw_u += mw * mu;
                raw_v += mw * mv;
            }
            if (col_off >= 0) {
                uint32_t mc = read_vertex_color(ma + (uint32_t)col_off, vtype);
                for (int ch = 0; ch < 4; ch++)
                    cacc[ch] += mw * (float)((mc >> (8 * ch)) & 0xFFu);
            }
            if (w_off >= 0 && !through) {
                float lw[8];
                read_weights(ma + (uint32_t)w_off, vtype, lw);
                for (int i = 0; i < wc; i++) weights[i] += mw * lw[i];
            }
        }
        if (need_nrm) for (int r = 0; r < 3; r++) n[r] = nacc[r];
        if (col_off >= 0) {
            col = 0;
            for (int ch = 0; ch < 4; ch++) {
                float v = cacc[ch];
                if (v < 0.0f) v = 0.0f;
                if (v > 255.0f) v = 255.0f;
                col |= ((uint32_t)(v + 0.5f)) << (8 * ch);
            }
        }
    }

    out->rgba = col;
    out->behind = 0;
    out->clip[0] = out->clip[1] = out->clip[2] = 0.0f;
    out->clip[3] = 1.0f;
    out->uv_q = 1.0f;
    out->fog = 0.0f;

    if (through) {
        out->u = raw_u;
        out->v = raw_v;
        /* Through mode's depth is an unsigned 16-bit value. */
        out->fx = pos[0];
        out->fy = pos[1];
        out->x = (int)pos[0];
        out->y = (int)pos[1];
        out->z = VT_POS(vtype) == 2 ? (float)psp_read16(addr + (uint32_t)pos_off + 4) : pos[2];
        return 1;
    }

    if (w_off >= 0) skin_vec3_weights(weights, (int)VT_WEIGHT_COUNT(vtype), pos, n, need_nrm);
    if (g_lt.enable) out->rgba = light_vertex(pos, n, out->rgba);

    if (g_xf.tmap == 1) {
        float src[3] = { 0, 0, 0 };
        if (g_xf.tproj == 0) {
            src[0] = pos[0]; src[1] = pos[1]; src[2] = pos[2];
        } else if (g_xf.tproj == 1) {
            src[0] = raw_u; src[1] = raw_v; src[2] = 0.0f;
        } else if (g_xf.tproj == 2) {
            src[0] = n[0]; src[1] = n[1]; src[2] = n[2];
            norm3(src);
        } else {
            src[0] = n[0]; src[1] = n[1]; src[2] = n[2];
        }
        const float *T = g_xf.tmat;
        const float tx = T[0] * src[0] + T[3] * src[1] + T[6] * src[2] + T[9];
        const float ty = T[1] * src[0] + T[4] * src[1] + T[7] * src[2] + T[10];
        const float tq = T[2] * src[0] + T[5] * src[1] + T[8] * src[2] + T[11];
        const float q_eff = (fabsf(tq) > 1e-6f) ? tq : 1.0f;
        out->uv_q = q_eff;
        out->u = (tx * g_xf.uscale + g_xf.uoff * q_eff) * (float)g_ds.tex_w;
        out->v = (ty * g_xf.vscale + g_xf.voff * q_eff) * (float)g_ds.tex_h;
    } else if (g_xf.tmap == 2) {
        const float *W = g_xf.world;
        float wn[3];
        for (int r = 0; r < 3; r++)
            wn[r] = W[r] * n[0] + W[3 + r] * n[1] + W[6 + r] * n[2];
        if (g_lt.rnorm) for (int r = 0; r < 3; r++) wn[r] = -wn[r];
        norm3(wn);
        float Lu[3] = { g_lt.pos[g_xf.tenv_u][0], g_lt.pos[g_xf.tenv_u][1], g_lt.pos[g_xf.tenv_u][2] };
        float Lv[3] = { g_lt.pos[g_xf.tenv_v][0], g_lt.pos[g_xf.tenv_v][1], g_lt.pos[g_xf.tenv_v][2] };
        norm3(Lu);
        norm3(Lv);
        const float eu = (wn[0] * Lu[0] + wn[1] * Lu[1] + wn[2] * Lu[2]) * 0.5f + 0.5f;
        const float ev = (wn[0] * Lv[0] + wn[1] * Lv[1] + wn[2] * Lv[2]) * 0.5f + 0.5f;
        out->u = (eu * g_xf.uscale + g_xf.uoff) * (float)g_ds.tex_w;
        out->v = (ev * g_xf.vscale + g_xf.voff) * (float)g_ds.tex_h;
    } else if (tex_off >= 0) {
        out->u = (raw_u * g_xf.uscale + g_xf.uoff) * (float)g_ds.tex_w;
        out->v = (raw_v * g_xf.vscale + g_xf.voff) * (float)g_ds.tex_h;
    } else {
        out->u = 0.0f;
        out->v = 0.0f;
    }

    if (g_ds.fog_enable) {
        if (g_xf.wvp_dirty) update_wvp();
        const float ez = g_xf.wv[2] * pos[0] + g_xf.wv[5] * pos[1] +
                         g_xf.wv[8] * pos[2] + g_xf.wv[11];
        float ff = 1.0f - (g_xf.fog_far + ez) * g_xf.fog_dist;
        if (ff < 0.0f) ff = 0.0f;
        if (ff > 1.0f) ff = 1.0f;
        out->fog = ff;
    }

    float sx, sy, sz;
    if (!transform(pos, &sx, &sy, &sz, out->clip)) {
        out->fx = out->fy = out->z = 0.0f;
        out->x = out->y = 0;
        out->behind = 1;
        g_xf.behind++;
        return 1;
    }
    out->fx = sx;
    out->fy = sy;
    if (sx < -16384.0f) sx = -16384.0f; else if (sx > 16384.0f) sx = 16384.0f;
    if (sy < -16384.0f) sy = -16384.0f; else if (sy > 16384.0f) sy = 16384.0f;
    out->x = (int)floorf(sx);
    out->y = (int)floorf(sy);
    out->z = sz;
    return 1;
}


/* ---- near-plane clipping --------------------------------------------------
 *
 * A primitive with a vertex behind the eye used to be dropped whole, which
 * punched holes in transformed geometry. Clip each triangle against w >= eps
 * instead, in homogeneous space: screen coordinates are c/w, so interpolating
 * them linearly would put the new vertex in the wrong place. Attributes are
 * perspective-correct -- interpolate attr/w and divide by the interpolated w.
 */

static psp_vertex clip_lerp(const psp_vertex *a, const psp_vertex *b, float t) {
    psp_vertex o = *a;
    for (int i = 0; i < 4; i++) o.clip[i] = a->clip[i] + t * (b->clip[i] - a->clip[i]);
    /* Because `t` is linear in 4D homogeneous clip space (w(t) = (1-t)*wa + t*wb),
     * rational perspective attributes attr(t) are also linear in `t` with w_t
     * cancelling identically, avoiding division by near-zero when wa and wb have
     * opposite signs across the near plane. */
    o.rgba = 0;
    for (int ch = 0; ch < 4; ch++) {
        const float va = (float)((a->rgba >> (8 * ch)) & 0xFFu);
        const float vb = (float)((b->rgba >> (8 * ch)) & 0xFFu);
        float x = va + t * (vb - va);
        if (x < 0) x = 0;
        if (x > 255) x = 255;
        o.rgba |= ((uint32_t)(x + 0.5f)) << (8 * ch);
    }
    o.u = a->u + t * (b->u - a->u);
    o.v = a->v + t * (b->v - a->v);
    o.uv_q = a->uv_q + t * (b->uv_q - a->uv_q);
    o.fog = a->fog + t * (b->fog - a->fog);
    o.behind = 0;
    return o;
}

static void clip_project(psp_vertex *v) {
    float w = v->clip[3];
    if (w < NEAR_EPS) w = NEAR_EPS;
    float sx = v->clip[0] / w * g_xf.xscale + g_xf.xpos - g_xf.offx;
    float sy = v->clip[1] / w * g_xf.yscale + g_xf.ypos - g_xf.offy;
    v->fx = sx;
    v->fy = sy;
    /* Edge functions are integer; keep clamped intersections from overflowing
     * them when a vertex is very close to the near plane. */
    if (sx < -16384.0f) sx = -16384.0f; else if (sx > 16384.0f) sx = 16384.0f;
    if (sy < -16384.0f) sy = -16384.0f; else if (sy > 16384.0f) sy = 16384.0f;
    v->x = (int)floorf(sx);
    v->y = (int)floorf(sy);
    v->z = v->clip[2] / w * g_xf.zscale + g_xf.zpos;
    v->behind = 0;
}

/* Sutherland-Hodgman against the near plane; a triangle yields 3 or 4 corners. */
static int clip_near(const psp_vertex tri[3], psp_vertex out[4]) {
    int n = 0;
    for (int i = 0; i < 3; i++) {
        const psp_vertex *cur = &tri[i], *nxt = &tri[(i + 1) % 3];
        const int ic = cur->clip[3] > NEAR_EPS, inx = nxt->clip[3] > NEAR_EPS;
        if (ic) out[n++] = *cur;
        if (ic != inx) {
            const float t = (NEAR_EPS - cur->clip[3]) / (nxt->clip[3] - cur->clip[3]);
            out[n++] = clip_lerp(cur, nxt, t);
        }
    }
    for (int i = 0; i < n; i++) clip_project(&out[i]);
    return n;
}

/* PSPRECOMP_TRACE_GE=<frame> logs every primitive drawn during that vblank:
 * what it is, its vertex format, and the texture state it is drawn with. */
static int trace_frame(void) {
    static long f = -2;
    if (f == -2) { const char *e = getenv("PSPRECOMP_TRACE_GE"); f = e ? atol(e) : -1; }
    return f >= 0 && (long)psp_display_vblanks() == f;
}

static void draw_prim(uint32_t type, uint32_t count) {
    if (trace_frame())
        fprintf(stderr, "GE prim %u x%u vtype %06X vaddr %08X tex %d fmt %d %dx%d bw %d at %08X sw %d func %d clut fmt %d blend %d atest %d clear %d z %d/%d/%d\n",
                type, count, g_ge.vtype, g_ge.vaddr, g_ds.tex_enable, g_ds.tex_fmt, g_ds.tex_w, g_ds.tex_h,
                g_ds.tex_bw, g_ds.tex_addr, g_ds.tex_swizzle, g_ds.tex_func, g_ds.clut_fmt, g_ds.blend,
                g_ds.atest, g_ds.clear, g_ds.ztest, g_ds.zfunc, g_ds.zwrite);
    if (!g_ge.vaddr) { g_unsupported += count; return; }

    int w_off = -1, tex_off = -1, col_off = -1, nrm_off = -1, pos_off = 0;
    const int sub_stride = vertex_layout(g_ge.vtype, &w_off, &tex_off, &col_off, &nrm_off, &pos_off);
    if (!sub_stride) { g_unsupported += count; return; }
    const int morph_count = (int)VT_MORPH_COUNT(g_ge.vtype);
    const int stride = sub_stride * morph_count;

    /* Indexed: the vertices are vaddr[index[i]], with 8- or 16-bit indices.
     * Format decoding stays here rather than in each backend: the stride
     * arithmetic and component alignment are fiddly, and duplicating them per
     * backend means every backend is wrong in its own way. */
    static const int ISZ[4] = { 0, 1, 2, 4 };
    const int isz = ISZ[VT_INDEX(g_ge.vtype)];
    if (isz && !g_ge.iaddr) { g_unsupported += count; return; }

    if (!VT_THROUGH(g_ge.vtype) && g_xf.wvp_dirty) update_wvp();

    static psp_vertex v[65536];
    static struct { uint32_t idx; psp_vertex v; } vcache[256];
    const int use_cache = isz && count > 12;
    if (use_cache)
        for (int i = 0; i < 256; i++) vcache[i].idx = 0xFFFFFFFFu;
    uint32_t n = 0;
    for (; n < count; n++) {
        uint32_t idx = n;
        if (isz == 1)      idx = psp_read8(g_ge.iaddr + n);
        else if (isz == 2) idx = psp_read16(g_ge.iaddr + n * 2);
        else if (isz == 4) idx = psp_read32(g_ge.iaddr + n * 4);
        if (use_cache && idx != 0xFFFFFFFFu) {
            const uint32_t slot = idx & 255u;
            if (vcache[slot].idx == idx) { v[n] = vcache[slot].v; continue; }
            if (!read_vertex(g_ge.vaddr + idx * (uint32_t)stride, g_ge.vtype,
                             sub_stride, morph_count,
                             w_off, tex_off, col_off, nrm_off, pos_off, &v[n])) break;
            vcache[slot].idx = idx;
            vcache[slot].v = v[n];
        } else {
            if (!read_vertex(g_ge.vaddr + idx * (uint32_t)stride, g_ge.vtype,
                             sub_stride, morph_count,
                             w_off, tex_off, col_off, nrm_off, pos_off, &v[n])) break;
        }
    }
    /* The GE leaves its read pointer after what a primitive consumed, so the
     * next PRIM continues from there without a new VADDR (or IADDR). */
    if (isz) g_ge.iaddr += count * (uint32_t)isz;
    else     g_ge.vaddr += count * (uint32_t)stride;

    if (trace_frame()) {
        fprintf(stderr, "  mat %08X cbp %08X lt %d tex0 %08X\n", g_material, g_cbp, g_lt.enable,
                psp_read32(g_ds.tex_addr));
        for (uint32_t k = 0; k < n && k < 16; k++)
            fprintf(stderr, "  v%u (%d,%d,%.0f) rgba %08X uv %.1f %.1f texel %08X\n", k, v[k].x, v[k].y,
                    (double)v[k].z, v[k].rgba, v[k].u, v[k].v, psp_tex_fetch(&g_ds, (int)v[k].u, (int)v[k].v));
    }
    if (!n) return;
    int any_behind = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (v[k].behind) { any_behind = 1; break; }
    }
    if (!any_behind) {
        psp_render_current()->draw((int)type, v, (int)n, &g_ds);
        return;
    }

    enum { CLIP_BATCH_CAP = 65536 * 2 };
    static psp_vertex clip_buf[CLIP_BATCH_CAP];
    if (type == PSP_PRIM_TRIANGLES || type == PSP_PRIM_TRIANGLE_STRIP ||
        type == PSP_PRIM_TRIANGLE_FAN) {
        static psp_vertex out[4];
        int cn = 0;
        const uint32_t step = (type == PSP_PRIM_TRIANGLES) ? 3u : 1u;
        const uint32_t start = (type == PSP_PRIM_TRIANGLE_FAN) ? 1u : 0u;
        const uint32_t end_off = (type == PSP_PRIM_TRIANGLE_FAN) ? 1u : 2u;
        for (uint32_t i = start; i + end_off < n; i += step) {
            const int odd_strip = (type == PSP_PRIM_TRIANGLE_STRIP) && (i & 1u);
            psp_vertex tri[3] = {
                type == PSP_PRIM_TRIANGLE_FAN ? v[0] : v[odd_strip ? i + 1 : i],
                type == PSP_PRIM_TRIANGLE_FAN ? v[i] : v[odd_strip ? i : i + 1],
                type == PSP_PRIM_TRIANGLE_FAN ? v[i + 1] : v[i + 2]
            };
            const int m = clip_near(tri, out);
            if (m >= 3) {
                if (cn + 6 > CLIP_BATCH_CAP) {
                    psp_render_current()->draw(PSP_PRIM_TRIANGLES, clip_buf, cn, &g_ds);
                    cn = 0;
                }
                /* Emit fan out[0..m-1] as triangles preserving provoking vertex. */
                clip_buf[cn++] = out[0];
                clip_buf[cn++] = out[1];
                clip_buf[cn++] = out[2];
                if (m == 4) {
                    clip_buf[cn++] = out[0];
                    clip_buf[cn++] = out[2];
                    clip_buf[cn++] = out[3];
                }
            }
        }
        if (cn > 0)
            psp_render_current()->draw(PSP_PRIM_TRIANGLES, clip_buf, cn, &g_ds);
    } else if (type == PSP_PRIM_SPRITES) {
        int cn = 0;
        for (uint32_t i = 0; i + 1 < n; i += 2u) {
            if (v[i].behind || v[i + 1].behind) continue;
            if (cn + 2 > CLIP_BATCH_CAP) {
                psp_render_current()->draw(PSP_PRIM_SPRITES, clip_buf, cn, &g_ds);
                cn = 0;
            }
            clip_buf[cn++] = v[i];
            clip_buf[cn++] = v[i + 1];
        }
        if (cn > 0)
            psp_render_current()->draw(PSP_PRIM_SPRITES, clip_buf, cn, &g_ds);
    } else if (type == PSP_PRIM_POINTS) {
        int cn = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (v[i].behind) continue;
            if (cn + 1 > CLIP_BATCH_CAP) {
                psp_render_current()->draw(PSP_PRIM_POINTS, clip_buf, cn, &g_ds);
                cn = 0;
            }
            clip_buf[cn++] = v[i];
        }
        if (cn > 0)
            psp_render_current()->draw(PSP_PRIM_POINTS, clip_buf, cn, &g_ds);
    } else if (type == PSP_PRIM_LINES || type == PSP_PRIM_LINE_STRIP) {
        int cn = 0;
        const uint32_t step = (type == PSP_PRIM_LINES) ? 2u : 1u;
        for (uint32_t i = 0; i + 1 < n; i += step) {
            psp_vertex a = v[i], b = v[i + 1];
            const int ia = a.clip[3] > NEAR_EPS, ib = b.clip[3] > NEAR_EPS;
            if (!ia && !ib) continue;
            if (ia != ib) {
                const float t = (NEAR_EPS - a.clip[3]) / (b.clip[3] - a.clip[3]);
                psp_vertex mid = clip_lerp(&a, &b, t);
                clip_project(&mid);
                if (!ia) a = mid;
                else     b = mid;
            }
            if (cn + 2 > CLIP_BATCH_CAP) {
                psp_render_current()->draw(PSP_PRIM_LINES, clip_buf, cn, &g_ds);
                cn = 0;
            }
            clip_buf[cn++] = a;
            clip_buf[cn++] = b;
        }
        if (cn > 0)
            psp_render_current()->draw(PSP_PRIM_LINES, clip_buf, cn, &g_ds);
    }
}

/* The framebuffer is always in eDRAM. Games send FBP relative to it, so a high
 * byte of 0 is the norm, and an absolute 0x04xxxxxx folds to the same place.
 * Taken literally, 0x88000 is main RAM: for a vaddr-0 module, its own code. */
static uint32_t fb_vram(void) { return PSP_VRAM_BASE | (g_ge.fbp & (PSP_VRAM_SIZE - 1)); }

static uint32_t ge_rel_addr(const ge_queue *q, uint32_t data24) {
    uint32_t base_ext = (q->base & 0x0F000000u) | (data24 & 0x00FFFFFFu);
    return (q->offset + base_ext) & 0x0FFFFFFFu;
}

/* Walk a list until END/FINISH, the stall address, or a step budget.
 *
 * The budget is not paranoia: a list whose JUMP forms a cycle is a normal
 * intermediate state while the CPU is still writing, and without a bound a
 * malformed or partially-written list hangs the host with no diagnostic. */
static void run_list(ge_queue *q) {
    uint64_t budget = 1u << 22;

    g_ge.lists++;

    while (budget--) {
        if (q->stall && (q->list & PSP_ADDR_MASK) == (q->stall & PSP_ADDR_MASK)) break;   /* caught up to the CPU */

        uint32_t word = psp_read32(q->list);
        uint32_t cmd  = word >> 24;
        uint32_t arg  = word & 0x00FFFFFF;
        q->list += 4;
        g_ge.commands++;
        if (trace_frame()) fprintf(stderr, "GE @%08X %02X %06X\n", q->list - 4, cmd, arg);

        switch (cmd) {
        case GE_NOP:
            break;

        case GE_PRIM: {
            uint32_t type  = (arg >> 16) & 7;
            uint32_t count = arg & 0xFFFF;
            g_ge.prims[type]++;
            g_ge.vertices += count;
            draw_prim(type, count);
            break;
        }
        case GE_BEZIER:
        case GE_SPLINE:
            /* Patches expand to triangles on hardware; counted as their own
             * thing rather than folded into the triangle count. */
            g_ge.prims[3]++;
            break;

        case GE_JUMP:
            q->list = ge_rel_addr(q, arg & 0xFFFFFCu);
            break;
        case GE_CALL:
            if (q->sp < GE_STACK) {
                q->stack_pc[q->sp] = q->list;
                q->stack_off[q->sp] = q->offset;
                q->sp++;
            }
            q->list = ge_rel_addr(q, arg & 0xFFFFFCu);
            break;
        case GE_RET:
            if (q->sp > 0) {
                q->sp--;
                q->list = q->stack_pc[q->sp] & 0x0FFFFFFFu;
                q->offset = q->stack_off[q->sp];
            }
            break;
        case GE_BJUMP:
            /* Conditional on the bounding-box test, which needs geometry we do
             * not process. Not taking it means we walk the enclosed commands
             * rather than skipping them -- the conservative direction, since
             * skipping would under-report what the game drew. */
            break;

        case GE_END:
        case GE_FINISH:
            if (cmd == GE_FINISH) {
                g_ge.finishes++;
                psp_render_current()->finish();
                psp_render_apply_pending();
            }
            /* A finished list gives its slot back. Keeping it used meant the
             * ninth enqueue failed, and WTF then dropped 3,870 of 3,885
             * frames while running at full speed. */
            q->done = 1;
            q->used = 0;
            return;

        case GE_SIGNAL:
            /* Raises a callback on hardware. Callbacks are not delivered yet
             * (no scheduler), so this is recorded and ignored. */
            break;

        case GE_BASE:        q->base = (arg & 0x0F0000u) << 8; break;
        case GE_ORIGIN_ADDR: q->offset = (q->list - 4) & 0x0FFFFFFFu; break;
        case GE_OFFSET_ADDR: q->offset = arg << 8; break;

        case GE_VTYPE: g_ge.vtype = arg; break;
        case GE_FBP:
            g_ge.fbp = (g_ge.fbp & 0xFF000000u) | arg;
            psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
            break;
        case GE_FBW:
            g_ge.fbw = arg & 0xFFFF;
            g_ge.fbp = (g_ge.fbp & 0x00FFFFFFu) | ((arg & 0xFF0000) << 8);
            psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
            break;

        case GE_PSM:
            g_psm = arg & 3;
            psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
            break;

        case GE_WMS:   g_xf.wi = (int)(arg & 0xF); break;
        case GE_WORLD: if (g_xf.wi < 12) { g_xf.world[g_xf.wi++] = f24(arg); g_xf.wvp_dirty = 1; } break;
        case GE_VMS:   g_xf.vi = (int)(arg & 0xF); break;
        case GE_VIEW:  if (g_xf.vi < 12) { g_xf.view[g_xf.vi++] = f24(arg); g_xf.wvp_dirty = 1; } break;
        case GE_PMS:   g_xf.pi = (int)(arg & 0xF); break;
        case GE_PROJ:  if (g_xf.pi < 16) { g_xf.proj[g_xf.pi++] = f24(arg); g_xf.wvp_dirty = 1; } break;
        case GE_XSCALE:  g_xf.xscale = f24(arg); break;
        case GE_YSCALE:  g_xf.yscale = f24(arg); break;
        case GE_XPOS:    g_xf.xpos = f24(arg); break;
        case GE_YPOS:    g_xf.ypos = f24(arg); break;
        case GE_USCALE:  g_xf.uscale = f24(arg); break;
        case GE_VSCALE:  g_xf.vscale = f24(arg); break;
        case GE_UOFFSET: g_xf.uoff = f24(arg); break;
        case GE_VOFFSET: g_xf.voff = f24(arg); break;
        case GE_OFFSETX: g_xf.offx = (float)(arg & 0xFFFF) / 16.0f; break;   /* 12.4 */
        case GE_OFFSETY: g_xf.offy = (float)(arg & 0xFFFF) / 16.0f; break;

        case GE_TME:    g_ds.tex_enable = arg & 1; break;
        case GE_FGE:    g_ds.fog_enable = arg & 1; break;
        case GE_GCLIP:  g_xf.gclip = arg & 1; break;
        case GE_REGION1:
        case GE_REGION2:
            break;
        case GE_BCE:    g_ds.cull = arg & 1; break;
        case GE_FFACE:  g_ds.cull_ccw = arg & 1; break;
        case GE_ABE:    g_ds.blend = arg & 1; break;
        case GE_ATE:    g_ds.atest = arg & 1; break;
        case GE_STE:    g_ds.stest = arg & 1; break;
        case GE_BOFFSET: g_xf.bi = (int)(arg & 0x7Fu); break;
        case GE_BONE:   if (g_xf.bi < 96) { g_xf.bone[g_xf.bi / 12][g_xf.bi % 12] = f24(arg); g_xf.bi++; } break;
        case GE_TMS:    g_xf.ti = (int)(arg & 0xFu); break;
        case GE_TMATRIX: if (g_xf.ti < 12) g_xf.tmat[g_xf.ti++] = f24(arg); break;
        case GE_SHADE: g_ds.gouraud = arg & 1; break;
        case GE_AMC:   g_material = (g_material & 0xFF000000u) | arg; break;
        case GE_AMA:   g_material = (g_material & 0x00FFFFFFu) | ((arg & 0xFF) << 24); break;
        case GE_CLEAR:
            g_ds.clear = arg & 1;
            g_ds.clear_color = (arg >> 8) & 1;
            g_ds.clear_alpha = (arg >> 9) & 1;
            g_ds.clear_depth = (arg >> 10) & 1;
            break;

        /* Depth. The buffer is 16 bits per pixel in VRAM; ZBW carries the
         * address's high byte like FBW does. */
        case GE_ZTE:    g_ds.ztest = arg & 1; break;
        case GE_ZTST:   g_ds.zfunc = (int)(arg & 7); break;
        case GE_ZMSK:   g_ds.zwrite = !(arg & 1); break;
        case GE_ZSCALE: g_xf.zscale = f24(arg); break;
        case GE_ZPOS:   g_xf.zpos = f24(arg); break;
        case GE_ZBP:
        case GE_ZBW:
            if (cmd == GE_ZBP) g_zbp = arg; else g_zbw = arg;
            g_ds.zaddr = PSP_VRAM_BASE | ((((g_zbw & 0xFF0000u) << 8) | g_zbp) & (PSP_VRAM_SIZE - 1));
            g_ds.zbw = (int)(g_zbw & 0xFFFF);
            break;

        /* TBP0 carries the low 24 bits and TBW0 bits 24-31 in its top byte. */
        case GE_TBP0:
            g_tbp = arg;
            g_ds.tex_addr = ((g_tbw & 0xFF0000u) << 8) | g_tbp;
            break;
        case GE_TBW0:
            g_tbw = arg;
            g_ds.tex_bw = (int)(arg & 0xFFFF);
            g_ds.tex_addr = ((g_tbw & 0xFF0000u) << 8) | g_tbp;
            break;
        case GE_TSIZE0:
            g_ds.tex_w = 1 << (arg & 0xF);
            g_ds.tex_h = 1 << ((arg >> 8) & 0xF);
            break;
        case GE_TMAP:
            g_xf.tmap = (int)(arg & 3u);
            g_xf.tproj = (int)((arg >> 8) & 3u);
            break;
        case GE_TPROJ:
            g_xf.tenv_u = (int)(arg & 3u);
            g_xf.tenv_v = (int)((arg >> 8) & 3u);
            break;
        case GE_TMODE: g_ds.tex_swizzle = arg & 1; break;
        case GE_TPSM:  g_ds.tex_fmt = (int)(arg & 0xF); break;
        case GE_TFLT:
        case GE_TFLUSH:
        case GE_TSYNC:
            break;
        case GE_FFAR:  g_xf.fog_far = f24(arg); break;
        case GE_FDIST: g_xf.fog_dist = f24(arg); break;
        case GE_FCOL:  g_ds.fog_col = arg & 0x00FFFFFFu; break;
        case GE_TWRAP:
            g_ds.tex_clamp_u = arg & 1;
            g_ds.tex_clamp_v = (arg >> 8) & 1;
            break;
        case GE_TFUNC:
            g_ds.tex_func = (int)(arg & 7);
            g_ds.tex_alpha = (arg >> 8) & 1;
            g_ds.tex_double = (arg >> 16) & 1;
            break;
        case GE_TEC:   g_ds.tex_env = arg; break;

        /* The CLUT is copied into the GE when CLOAD runs, so a game may
         * rewrite the memory afterwards. CBPH carries bits 24-27. */
        case GE_CBP:   g_cbp = (g_cbp & 0xFF000000u) | arg; break;
        case GE_CBPH:  g_cbp = (g_cbp & 0x00FFFFFFu) | ((arg & 0x0F0000u) << 8); break;
        case GE_CLOAD: {
            uint32_t n = (arg & 0x3F) * 32u;
            if (n > sizeof g_clut) n = sizeof g_clut;
            for (uint32_t i = 0; i < n; i++) g_clut[i] = psp_read8(g_cbp + i);
            break;
        }
        case GE_CMODE:
            g_ds.clut_fmt = (int)(arg & 3);
            g_ds.clut_shift = (int)((arg >> 2) & 0x1F);
            g_ds.clut_mask = (int)((arg >> 8) & 0xFF);
            g_ds.clut_start = (int)((arg >> 16) & 0x1F);
            break;

        case GE_SCISSOR1:
            g_ds.sc_x0 = (int)(arg & 0x3FF);
            g_ds.sc_y0 = (int)((arg >> 10) & 0x3FF);
            break;
        case GE_SCISSOR2:
            g_ds.sc_x1 = (int)(arg & 0x3FF);
            g_ds.sc_y1 = (int)((arg >> 10) & 0x3FF);
            break;
        case GE_MINZ: g_ds.minz = (int)(arg & 0xFFFFu); break;
        case GE_MAXZ: g_ds.maxz = (int)(arg & 0xFFFFu); break;

        case GE_ATST:
            g_ds.atest_func = (int)(arg & 7);
            g_ds.atest_ref = (int)((arg >> 8) & 0xFF);
            g_ds.atest_mask = (int)((arg >> 16) & 0xFF);
            break;
        case GE_STST:
            g_ds.sfunc = (int)(arg & 7);
            g_ds.sref = (int)((arg >> 8) & 0xFF);
            g_ds.smask = (int)((arg >> 16) & 0xFF);
            break;
        case GE_SOP:
            g_ds.sfail = (int)(arg & 7);
            g_ds.szfail = (int)((arg >> 8) & 7);
            g_ds.szpass = (int)((arg >> 16) & 7);
            break;
        case GE_ALPHA:
            g_ds.blend_src = (int)(arg & 0xF);
            g_ds.blend_dst = (int)((arg >> 4) & 0xF);
            g_ds.blend_op = (int)((arg >> 8) & 0xF);
            break;
        case GE_SFIX:  g_ds.blend_sfix = arg; break;
        case GE_DFIX:  g_ds.blend_dfix = arg; break;
        case GE_PMSKC: g_ds.mask_rgb = arg & 0xFFFFFFu; break;
        case GE_PMSKA: g_ds.mask_a = arg & 0xFFu; break;

        case GE_VADDR: g_ge.vaddr = ge_rel_addr(q, arg); break;
        case GE_IADDR: g_ge.iaddr = ge_rel_addr(q, arg); break;

        default:
            if (cmd >= GE_MORPH0 && cmd <= GE_MORPH7) {
                g_xf.morph[cmd - GE_MORPH0] = f24(arg);
                break;
            }
            if (light_cmd(cmd, arg)) break;
            /* A real state command we do not decode individually. Counted --
             * and, for the first few, named. "240 commands not individually
             * decoded" hides whether the game is configuring a draw or just
             * poking state, which is the difference between a rendering bug
             * and a game that has not asked to render yet. */
            g_ge.unknown++;
            g_ge.op_count[cmd]++;
            g_ge.op_last[cmd] = arg;
            break;
        }
    }
}

/* ---- the calls ----------------------------------------------------------- */

static ge_queue *find_queue(uint32_t id) {
    for (int i = 0; i < MAX_QUEUES; i++)
        if (g_queue[i].used && g_queue[i].id == id) return &g_queue[i];
    return NULL;
}

static void enqueue(int head) {
    /* (list, stall, cbid, arg) */
    ge_queue *q = NULL;
    for (int i = 0; i < MAX_QUEUES; i++) if (!g_queue[i].used) { q = &g_queue[i]; break; }
    if (!q) { psp_ret(SCE_KERNEL_ERROR_NO_MEMORY); return; }

    memset(q, 0, sizeof *q);
    q->id    = g_next_id++;
    q->list  = psp_arg(0) & ~3u;
    q->stall = psp_arg(1) & ~3u;
    q->used  = 1;
    (void)head;

    /* Hardware runs the list asynchronously. We run it here and finish before
     * returning, which is indistinguishable from the game's point of view
     * because every way it can observe progress -- ListSync, DrawSync -- then
     * reports completion. */
    if (g_prof_ge < 0) { const char *p = getenv("PSPRECOMP_PROFILE"); g_prof_ge = (p && p[0] == '1') ? 1 : 0; }
    uint64_t t0 = g_prof_ge ? ge_now_ns() : 0;
    run_list(q);
    if (g_prof_ge) g_prof_ge_ns += ge_now_ns() - t0;
    psp_ret(q->id);
}

static void hle_ListEnQueue(void)     { enqueue(0); }
static void hle_ListEnQueueHead(void) { enqueue(1); }

static void hle_ListUpdateStallAddr(void) {
    uint32_t id = psp_arg(0);
    ge_queue *q = find_queue(id);
    if (!q) {
        /* A list that already finished has released its slot; moving its
         * stall is harmless. An id never issued is an error. */
        psp_ret(id >= 0x00080000u && id < g_next_id ? SCE_KERNEL_ERROR_OK
                                                    : SCE_KERNEL_ERROR_UNKNOWN_UID);
        return;
    }
    q->stall = psp_arg(1) & ~3u;
    if (!q->done) {
        if (g_prof_ge < 0) { const char *p = getenv("PSPRECOMP_PROFILE"); g_prof_ge = (p && p[0] == '1') ? 1 : 0; }
        uint64_t t0 = g_prof_ge ? ge_now_ns() : 0;
        run_list(q);          /* the new stall released more commands */
        if (g_prof_ge) g_prof_ge_ns += ge_now_ns() - t0;
    }
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Lists are complete by the time they are enqueued, so every sync succeeds
 * immediately. */
static void hle_ListSync(void) { psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_DrawSync(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_Break(void)    { psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_Continue(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_SetCallback(void)   { psp_ret(0); }
static void hle_UnsetCallback(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* eDRAM is the GPU-visible VRAM window: 2 MB at 0x04000000. */
static void hle_EdramGetAddr(void) { psp_ret(PSP_VRAM_BASE); }
static void hle_EdramGetSize(void) { psp_ret(PSP_VRAM_SIZE); }

void psp_ge_register(void) {
    psp_hle_register(0xAB49E76A, "sceGe_user", "sceGeListEnQueue",         hle_ListEnQueue);
    psp_hle_register(0x1C0D95A6, "sceGe_user", "sceGeListEnQueueHead",     hle_ListEnQueueHead);
    psp_hle_register(0xE0D68148, "sceGe_user", "sceGeListUpdateStallAddr", hle_ListUpdateStallAddr);
    psp_hle_register(0x03444EB4, "sceGe_user", "sceGeListSync",            hle_ListSync);
    psp_hle_register(0xB287BD61, "sceGe_user", "sceGeDrawSync",            hle_DrawSync);
    psp_hle_register(0xB448EC0D, "sceGe_user", "sceGeBreak",               hle_Break);
    psp_hle_register(0x4C06E472, "sceGe_user", "sceGeContinue",            hle_Continue);
    psp_hle_register(0xA4FC06A4, "sceGe_user", "sceGeSetCallback",         hle_SetCallback);
    psp_hle_register(0x05DB22CE, "sceGe_user", "sceGeUnsetCallback",       hle_UnsetCallback);
    psp_hle_register(0xE47E40E4, "sceGe_user", "sceGeEdramGetAddr",        hle_EdramGetAddr);
    psp_hle_register(0x1F6752AD, "sceGe_user", "sceGeEdramGetSize",        hle_EdramGetSize);
}
