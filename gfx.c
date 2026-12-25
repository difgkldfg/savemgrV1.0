/*
 * gfx.c - Self-contained PlayStation 2 GS 2D rendering engine
 *
 * Uses raw GIF packets submitted over DMA_CHANNEL_GIF so register bit layouts
 * are 100% explicit and immune to macro variations across PS2SDK versions.
 */
#include "gfx.h"
#include "font8x8.h"

#include <kernel.h>
#include <dma.h>
#include <graph.h>
#include <draw.h>
#include <gs_psm.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * GS hardware register addresses (immutable PS2 silicon definitions)
 * ------------------------------------------------------------------------- */
#define GS_R_PRIM       0x00
#define GS_R_RGBAQ      0x01
#define GS_R_UV         0x03
#define GS_R_XYZ2       0x05
#define GS_R_TEX0_1     0x06
#define GS_R_CLAMP_1    0x08
#define GS_R_TEX1_1     0x14
#define GS_R_XYOFFSET_1 0x18
#define GS_R_PRMODECONT 0x1A
#define GS_R_TEXA       0x3B
#define GS_R_TEXFLUSH   0x3F
#define GS_R_SCISSOR_1  0x40
#define GS_R_ALPHA_1    0x42
#define GS_R_DTHE       0x45
#define GS_R_COLCLAMP   0x46
#define GS_R_TEST_1     0x47
#define GS_R_PABE       0x49
#define GS_R_FBA_1      0x4A
#define GS_R_FRAME_1    0x4C
#define GS_R_ZBUF_1     0x4E
#define GS_R_BITBLTBUF  0x50
#define GS_R_TRXPOS     0x51
#define GS_R_TRXREG     0x52
#define GS_R_TRXDIR     0x53
#define GS_R_FINISH     0x61

#define GIF_REG_AD      0x0E
#define GIF_FLG_PACKED  0
#define GIF_FLG_REGLIST 1
#define GIF_FLG_IMAGE   2

#define GS_PRIM_LINE_TYPE  1
#define GS_PRIM_TRI_STRIP  4
#define GS_PRIM_TRI_FAN    5
#define GS_PRIM_SPRITE     6

#define XY_OFFSET_BASE  2048

/* Atlas layout: 128 x 128 RGBA (GS_PSM_32) */
#define ATLAS_W         128
#define ATLAS_H         128
#define ATLAS_TBW       (ATLAS_W / 64)   /* 2 */
#define ATLAS_LOG2_W    7                /* 2^7 = 128 */
#define ATLAS_LOG2_H    7                /* 2^7 = 128 */

/* DMA packet size: 32768 qwords = 512 KB (< 65535 QWC hardware limit) */
#define PKT_MAX_QWORDS  32768

/* Fixed-point trig lookup for 16-segment radial glow orbs */
static const int ORB_COS16[17] = {
     256,  236,  181,   98,    0,  -98, -181, -236,
    -256, -236, -181,  -98,    0,   98,  181,  236,  256
};
static const int ORB_SIN16[17] = {
       0,   98,  181,  236,  256,  236,  181,   98,
       0,  -98, -181, -236, -256, -236, -181,  -98,    0
};

/* ---------------------------------------------------------------------------
 * Static graphics state
 * ------------------------------------------------------------------------- */
typedef struct {
    u64 lo;
    u64 hi;
} __attribute__((aligned(16))) GsQword;

static GsQword pkt_buf[PKT_MAX_QWORDS] __attribute__((aligned(64)));
static GsQword *qptr;
static GsQword *pkt_limit;

static GsQword tex_pkt_buf[10 + (ATLAS_W * ATLAS_H * 4) / 16] __attribute__((aligned(64)));
static u32     atlas_pixels[ATLAS_W * ATLAS_H] __attribute__((aligned(64)));

static int fb_addr[2];
static int tex_addr;
static int cur_buf;
static int scr_w = 640;
static int scr_h = 448;
static int is_pal = 0;

/* ---------------------------------------------------------------------------
 * GS register packing helpers
 * ------------------------------------------------------------------------- */
static inline u8 to_gs_alpha(u8 a)
{
    return (u8)(((u32)a * 128U + 127U) / 255U);
}

static inline u64 gs_giftag(u32 nloop, u32 eop, u32 pre, u32 prim, u32 flg, u32 nreg)
{
    return ((u64)(nloop & 0x7FFF))
         | ((u64)(eop & 1) << 15)
         | ((u64)(pre & 1) << 46)
         | ((u64)(prim & 0x7FF) << 47)
         | ((u64)(flg & 3) << 58)
         | ((u64)(nreg & 0xF) << 60);
}

static inline u64 gs_prim(u32 type, u32 iip, u32 tme, u32 abe, u32 fst)
{
    return ((u64)(type & 7))
         | ((u64)(iip & 1) << 3)
         | ((u64)(tme & 1) << 4)
         | ((u64)(abe & 1) << 6)
         | ((u64)(fst & 1) << 8);
}

static inline u64 gs_rgbaq(GfxColor c)
{
    u64 a = to_gs_alpha(c.a);
    return ((u64)c.r)
         | ((u64)c.g << 8)
         | ((u64)c.b << 16)
         | (a << 24)
         | ((u64)0x3F800000U << 32); /* Q = 1.0f */
}

static inline u64 gs_xyz2(int px, int py)
{
    u32 x = (u32)((XY_OFFSET_BASE + px) << 4) & 0xFFFFU;
    u32 y = (u32)((XY_OFFSET_BASE + py) << 4) & 0xFFFFU;
    return (u64)x | ((u64)y << 16);
}

static inline u64 gs_uv(int u, int v)
{
    u32 uf = (u32)(u << 4) & 0x3FFFU;
    u32 vf = (u32)(v << 4) & 0x3FFFU;
    return (u64)uf | ((u64)vf << 16);
}

static inline u64 gs_frame(int addr_words, int width, u32 psm)
{
    u64 fbp = (u64)(addr_words >> 11) & 0x1FFU;
    u64 fbw = (u64)(width >> 6) & 0x3FU;
    return fbp | (fbw << 16) | ((u64)(psm & 0x3F) << 24);
}

static inline u64 gs_tex0(int addr_words, int tbw, u32 psm, int log2w, int log2h)
{
    u64 tbp0 = (u64)(addr_words >> 6) & 0x3FFFU;
    return tbp0
         | ((u64)(tbw & 0x3F) << 14)
         | ((u64)(psm & 0x3F) << 20)
         | ((u64)(log2w & 0xF) << 26)
         | ((u64)(log2h & 0xF) << 30)
         | ((u64)1 << 34); /* TCC = 1 (RGBA), TFX = 0 (MODULATE) */
}

static inline u64 gs_scissor(int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > scr_w - 1) x1 = scr_w - 1;
    if (y1 > scr_h - 1) y1 = scr_h - 1;
    return ((u64)(x0 & 0x7FF))
         | ((u64)(x1 & 0x7FF) << 16)
         | ((u64)(y0 & 0x7FF) << 32)
         | ((u64)(y1 & 0x7FF) << 48);
}

static inline void emit_ad(u64 val, u64 reg)
{
    qptr->lo = val;
    qptr->hi = reg;
    qptr++;
}

static inline int has_space(int qw)
{
    return (qptr + qw + 16) < pkt_limit;
}

/* ---------------------------------------------------------------------------
 * Atlas generation (8x8 font + crisp 16x16 icons)
 *
 * Texel value 0x80808080 (R=128, G=128, B=128, A=128) is exact identity
 * in GS MODULATE mode so vertex RGBAQ produces true 1:1 RGB and alpha.
 * ------------------------------------------------------------------------- */
#define ATLAS_ON  0x80808080U

static void atlas_plot(int x, int y)
{
    if (x >= 0 && x < ATLAS_W && y >= 0 && y < ATLAS_H)
        atlas_pixels[y * ATLAS_W + x] = ATLAS_ON;
}

static void atlas_fill(int x, int y, int w, int h)
{
    int dx, dy;
    for (dy = 0; dy < h; dy++)
        for (dx = 0; dx < w; dx++)
            atlas_plot(x + dx, y + dy);
}

static void atlas_line(int x0, int y0, int x1, int y1)
{
    int dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = (y1 > y0) ? (y0 - y1) : (y1 - y0);
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    for (;;) {
        atlas_plot(x0, y0);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void atlas_thick_line(int x0, int y0, int x1, int y1)
{
    atlas_line(x0, y0, x1, y1);
    atlas_line(x0 + 1, y0, x1 + 1, y1);
    atlas_line(x0, y0 + 1, x1, y1 + 1);
}

static void build_atlas(void)
{
    int ch, row, col;

    memset(atlas_pixels, 0, sizeof(atlas_pixels));

    /* 1. Printable ASCII 32..126 in a 16x6 grid (y = 0..47) */
    for (ch = 0; ch < 95; ch++) {
        int gx = (ch & 15) * 8;
        int gy = (ch >> 4) * 8;
        for (row = 0; row < 8; row++) {
            u8 bits = FONT8X8[ch][row];
            for (col = 0; col < 8; col++) {
                if (bits & (1U << col))
                    atlas_plot(gx + col, gy + row);
            }
        }
    }

    /* 2. Pixel-art icons in row y = 56..71 (16x16 slots) */
    /* Slot 0: PS2 Memory Card (x=0, y=56) */
    {
        int ox = 0, oy = 56;
        atlas_fill(ox + 2, oy + 1, 12, 13);
        /* Cut out top-right corner & label slot */
        atlas_pixels[(oy + 1) * ATLAS_W + (ox + 13)] = 0;
        atlas_pixels[(oy + 2) * ATLAS_W + (ox + 13)] = 0;
        atlas_pixels[(oy + 1) * ATLAS_W + (ox + 12)] = 0;
        for (row = 4; row <= 9; row++)
            for (col = 4; col <= 11; col++)
                atlas_pixels[(oy + row) * ATLAS_W + (ox + col)] = 0;
        /* Grip notches at bottom */
        for (col = 4; col <= 11; col += 2)
            atlas_pixels[(oy + 13) * ATLAS_W + (ox + col)] = 0;
    }

    /* Slot 1: USB Flash Drive (x=16, y=56) */
    {
        int ox = 16, oy = 56;
        /* Metal plug */
        atlas_fill(ox + 4, oy + 1, 8, 4);
        atlas_pixels[(oy + 2) * ATLAS_W + (ox + 5)] = 0;
        atlas_pixels[(oy + 2) * ATLAS_W + (ox + 6)] = 0;
        atlas_pixels[(oy + 2) * ATLAS_W + (ox + 9)] = 0;
        atlas_pixels[(oy + 2) * ATLAS_W + (ox + 10)] = 0;
        /* Body */
        atlas_fill(ox + 3, oy + 5, 10, 9);
        atlas_fill(ox + 4, oy + 14, 8, 1);
        /* Keyring cutout */
        atlas_pixels[(oy + 12) * ATLAS_W + (ox + 7)] = 0;
        atlas_pixels[(oy + 12) * ATLAS_W + (ox + 8)] = 0;
    }

    /* Slot 2: Folder (x=32, y=56) */
    {
        int ox = 32, oy = 56;
        atlas_fill(ox + 1, oy + 3, 6, 2);
        atlas_fill(ox + 1, oy + 5, 14, 8);
        atlas_fill(ox + 2, oy + 13, 12, 1);
    }

    /* Slot 3: Checkmark (x=48, y=56) */
    {
        int ox = 48, oy = 56;
        atlas_thick_line(ox + 2, oy + 8, ox + 6, oy + 12);
        atlas_thick_line(ox + 6, oy + 12, ox + 13, oy + 3);
    }

    /* Slot 4: PlayStation Cross (x=64, y=56) */
    {
        int ox = 64, oy = 56;
        atlas_thick_line(ox + 3, oy + 3, ox + 11, oy + 11);
        atlas_thick_line(ox + 11, oy + 3, ox + 3, oy + 11);
    }

    /* Slot 5: PlayStation Circle (x=80, y=56) */
    {
        int ox = 80, oy = 56;
        int dy, dx;
        for (dy = -5; dy <= 5; dy++) {
            for (dx = -5; dx <= 5; dx++) {
                int d2 = dx * dx + dy * dy;
                if (d2 >= 14 && d2 <= 30)
                    atlas_plot(ox + 8 + dx, oy + 8 + dy);
            }
        }
    }

    /* Slot 6: PlayStation Square (x=96, y=56) */
    {
        int ox = 96, oy = 56;
        atlas_fill(ox + 3, oy + 3, 10, 2);
        atlas_fill(ox + 3, oy + 11, 10, 2);
        atlas_fill(ox + 3, oy + 3, 2, 10);
        atlas_fill(ox + 11, oy + 3, 2, 10);
    }

    /* Slot 7: PlayStation Triangle (x=112, y=56) */
    {
        int ox = 112, oy = 56;
        atlas_thick_line(ox + 7, oy + 2, ox + 2, oy + 12);
        atlas_thick_line(ox + 7, oy + 2, ox + 12, oy + 12);
        atlas_fill(ox + 2, oy + 12, 12, 2);
    }
}

static void upload_atlas(void)
{
    GsQword *p = tex_pkt_buf;
    int pixel_qwords = (ATLAS_W * ATLAS_H * 4) / 16; /* 4096 qwords */

    /* Setup transfer registers via A+D */
    p->lo = gs_giftag(4, 0, 0, 0, GIF_FLG_PACKED, 1);
    p->hi = GIF_REG_AD;
    p++;

    /* BITBLTBUF: dbp = tex_addr >> 6, dbw = ATLAS_TBW, dpsm = GS_PSM_32 (0) */
    p->lo = ((u64)(tex_addr >> 6) << 32) | ((u64)ATLAS_TBW << 48);
    p->hi = GS_R_BITBLTBUF;
    p++;

    /* TRXPOS: (0,0) -> (0,0) */
    p->lo = 0;
    p->hi = GS_R_TRXPOS;
    p++;

    /* TRXREG: rrw = ATLAS_W, rrh = ATLAS_H */
    p->lo = (u64)ATLAS_W | ((u64)ATLAS_H << 32);
    p->hi = GS_R_TRXREG;
    p++;

    /* TRXDIR: 0 (host -> local) */
    p->lo = 0;
    p->hi = GS_R_TRXDIR;
    p++;

    /* IMAGE tag (EOP=0 so we can flush & wait for FINISH cleanly) */
    p->lo = gs_giftag((u32)pixel_qwords, 0, 0, 0, GIF_FLG_IMAGE, 0);
    p->hi = 0;
    p++;

    memcpy(p, atlas_pixels, sizeof(atlas_pixels));
    p += pixel_qwords;

    /* Flush texture cache & trigger GS FINISH so VRAM upload completes before frame 1 */
    p->lo = gs_giftag(2, 1, 0, 0, GIF_FLG_PACKED, 1);
    p->hi = GIF_REG_AD;
    p++;
    p->lo = 0;
    p->hi = GS_R_TEXFLUSH;
    p++;
    p->lo = 1;
    p->hi = GS_R_FINISH;
    p++;

    FlushCache(0);
    dma_channel_send_normal(DMA_CHANNEL_GIF, tex_pkt_buf, (int)(p - tex_pkt_buf), 0, 0);
    dma_wait_fast();
    draw_wait_finish();
}

/* ---------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */
void gfx_init(void)
{
    int region;

    dma_channel_initialize(DMA_CHANNEL_GIF, NULL, 0);
    dma_channel_fast_waits(DMA_CHANNEL_GIF);

    region = graph_get_region();
    is_pal = (region == GRAPH_MODE_PAL);
    scr_w  = 640;
    scr_h  = is_pal ? 512 : 448;

    graph_set_mode(GRAPH_MODE_INTERLACED, region, GRAPH_MODE_FIELD, GRAPH_ENABLE);
    graph_set_screen(0, 0, scr_w, scr_h);
    graph_set_bgcolor(4, 8, 20);

    /* Allocate double framebuffers + 128x128 font/icon atlas in VRAM */
    fb_addr[0] = graph_vram_allocate(scr_w, scr_h, GS_PSM_32, GRAPH_ALIGN_PAGE);
    fb_addr[1] = graph_vram_allocate(scr_w, scr_h, GS_PSM_32, GRAPH_ALIGN_PAGE);
    tex_addr   = graph_vram_allocate(ATLAS_W, ATLAS_H, GS_PSM_32, GRAPH_ALIGN_BLOCK);

    cur_buf = 0;
    graph_set_framebuffer_filtered(fb_addr[1], scr_w, GS_PSM_32, 0, 0);
    graph_enable_output();

    build_atlas();
    upload_atlas();
}

int gfx_width(void)  { return scr_w; }
int gfx_height(void) { return scr_h; }
int gfx_is_pal(void) { return is_pal; }

void gfx_begin_frame(GfxColor clear_col)
{
    qptr      = pkt_buf;
    pkt_limit = pkt_buf + PKT_MAX_QWORDS;

    /* Setup full drawing context 0 for the active backbuffer (matching draw_setup_environment) */
    qptr->lo = gs_giftag(16, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;

    /* CRITICAL: PRMODECONT=1 ensures GS uses PRIM register (TME/ABE/FST/IIP) instead of PRMODE */
    emit_ad(1, GS_R_PRMODECONT);
    emit_ad(gs_frame(fb_addr[cur_buf], scr_w, GS_PSM_32), GS_R_FRAME_1);
    /* ZBUF_1: disable Z writes (bit 32 = ZMSK = 1) */
    emit_ad((u64)1 << 32, GS_R_ZBUF_1);
    emit_ad(((u64)(XY_OFFSET_BASE << 4)) | ((u64)(XY_OFFSET_BASE << 4) << 32), GS_R_XYOFFSET_1);
    emit_ad(gs_scissor(0, 0, scr_w - 1, scr_h - 1), GS_R_SCISSOR_1);
    /* TEST_1: ZTE=1, ZTST=1 (ALWAYS), ATE=0 */
    emit_ad(0x30000ULL, GS_R_TEST_1);
    /* ALPHA_1: Cd = (Cs - Cd) * As + Cd */
    emit_ad((0ULL << 0) | (1ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32), GS_R_ALPHA_1);
    /* Clean blending / clamping / dithering / alpha state */
    emit_ad(0, GS_R_PABE);
    emit_ad(0, GS_R_DTHE);
    emit_ad(1, GS_R_COLCLAMP);
    emit_ad(0, GS_R_FBA_1);
    emit_ad(0x0000008000000080ULL, GS_R_TEXA);
    /* Texture registers */
    emit_ad(0, GS_R_TEXFLUSH);
    emit_ad(gs_tex0(tex_addr, ATLAS_TBW, GS_PSM_32, ATLAS_LOG2_W, ATLAS_LOG2_H), GS_R_TEX0_1);
    /* TEX1_1: nearest-neighbor for crisp bitmap font */
    emit_ad(0, GS_R_TEX1_1);
    /* CLAMP_1: clamp both U and V */
    emit_ad(5, GS_R_CLAMP_1);

    /* Clear backbuffer */
    gfx_rect(0, 0, scr_w, scr_h, clear_col);
}

void gfx_end_frame(void)
{
    int qwc;

    /* Trigger GS FINISH event so draw_wait_finish() completes cleanly */
    if (qptr + 2 < pkt_limit) {
        qptr->lo = gs_giftag(1, 1, 0, 0, GIF_FLG_PACKED, 1);
        qptr->hi = GIF_REG_AD;
        qptr++;
        emit_ad(1, GS_R_FINISH);
    }

    qwc = (int)(qptr - pkt_buf);
    if (qwc > 0) {
        FlushCache(0);
        dma_channel_send_normal(DMA_CHANNEL_GIF, pkt_buf, qwc, 0, 0);
        dma_wait_fast();
        draw_wait_finish();
    }

    graph_wait_vsync();
    graph_set_framebuffer_filtered(fb_addr[cur_buf], scr_w, GS_PSM_32, 0, 0);
    cur_buf ^= 1;
}

void gfx_set_scissor(int x, int y, int w, int h)
{
    if (!has_space(2)) return;
    qptr->lo = gs_giftag(1, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;
    emit_ad(gs_scissor(x, y, x + w - 1, y + h - 1), GS_R_SCISSOR_1);
}

void gfx_reset_scissor(void)
{
    gfx_set_scissor(0, 0, scr_w, scr_h);
}

/* ---------------------------------------------------------------------------
 * 2D primitives
 * ------------------------------------------------------------------------- */
void gfx_rect(int x, int y, int w, int h, GfxColor col)
{
    if (w <= 0 || h <= 0 || !has_space(5)) return;

    qptr->lo = gs_giftag(4, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;
    emit_ad(gs_prim(GS_PRIM_SPRITE, 0, 0, (col.a < 255) ? 1 : 0, 0), GS_R_PRIM);
    emit_ad(gs_rgbaq(col), GS_R_RGBAQ);
    emit_ad(gs_xyz2(x, y), GS_R_XYZ2);
    emit_ad(gs_xyz2(x + w, y + h), GS_R_XYZ2);
}

void gfx_rect_grad4(int x, int y, int w, int h,
                    GfxColor tl, GfxColor tr, GfxColor bl, GfxColor br)
{
    u32 abe;
    if (w <= 0 || h <= 0 || !has_space(10)) return;
    abe = (tl.a < 255 || tr.a < 255 || bl.a < 255 || br.a < 255) ? 1 : 0;

    qptr->lo = gs_giftag(9, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;
    emit_ad(gs_prim(GS_PRIM_TRI_STRIP, 1, 0, abe, 0), GS_R_PRIM);
    emit_ad(gs_rgbaq(tl), GS_R_RGBAQ);
    emit_ad(gs_xyz2(x, y), GS_R_XYZ2);
    emit_ad(gs_rgbaq(tr), GS_R_RGBAQ);
    emit_ad(gs_xyz2(x + w, y), GS_R_XYZ2);
    emit_ad(gs_rgbaq(bl), GS_R_RGBAQ);
    emit_ad(gs_xyz2(x, y + h), GS_R_XYZ2);
    emit_ad(gs_rgbaq(br), GS_R_RGBAQ);
    emit_ad(gs_xyz2(x + w, y + h), GS_R_XYZ2);
}

void gfx_rect_vgrad(int x, int y, int w, int h, GfxColor top, GfxColor bot)
{
    gfx_rect_grad4(x, y, w, h, top, top, bot, bot);
}

void gfx_rect_hgrad(int x, int y, int w, int h, GfxColor left, GfxColor right)
{
    gfx_rect_grad4(x, y, w, h, left, right, left, right);
}

void gfx_rect_outline(int x, int y, int w, int h, int t, GfxColor col)
{
    if (w <= 0 || h <= 0 || t <= 0) return;
    gfx_rect(x, y, w, t, col);
    gfx_rect(x, y + h - t, w, t, col);
    gfx_rect(x, y + t, t, h - t * 2, col);
    gfx_rect(x + w - t, y + t, t, h - t * 2, col);
}

void gfx_panel(int x, int y, int w, int h,
               GfxColor bg_top, GfxColor bg_bot,
               GfxColor border, GfxColor top_highlight)
{
    /* Soft drop shadow */
    gfx_rect(x + 2, y + 3, w, h, gfx_rgba(0, 0, 0, 85));
    /* Main glass gradient body */
    gfx_rect_vgrad(x, y, w, h, bg_top, bg_bot);
    /* Crisp outer border */
    gfx_rect_outline(x, y, w, h, 1, border);
    /* Inner top specular sheen */
    if (w > 4)
        gfx_rect(x + 1, y + 1, w - 2, 1, top_highlight);
}

void gfx_round_rect(int x, int y, int w, int h, GfxColor col)
{
    if (w < 6 || h < 6) {
        gfx_rect(x, y, w, h, col);
        return;
    }
    gfx_rect(x + 1, y, w - 2, 1, col);
    gfx_rect(x, y + 1, w, h - 2, col);
    gfx_rect(x + 1, y + h - 1, w - 2, 1, col);
}

void gfx_line(int x0, int y0, int x1, int y1, GfxColor col)
{
    if (!has_space(5)) return;
    qptr->lo = gs_giftag(4, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;
    emit_ad(gs_prim(GS_PRIM_LINE_TYPE, 0, 0, (col.a < 255) ? 1 : 0, 0), GS_R_PRIM);
    emit_ad(gs_rgbaq(col), GS_R_RGBAQ);
    emit_ad(gs_xyz2(x0, y0), GS_R_XYZ2);
    emit_ad(gs_xyz2(x1, y1), GS_R_XYZ2);
}

void gfx_glow_orb(int cx, int cy, int radius, GfxColor center_col)
{
    int i;
    GfxColor edge = { center_col.r, center_col.g, center_col.b, 0 };

    if (radius <= 0 || !has_space(10 + 17 * 2)) return;

    qptr->lo = gs_giftag(3 + 17 * 2, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;
    emit_ad(gs_prim(GS_PRIM_TRI_FAN, 1, 0, 1, 0), GS_R_PRIM);
    emit_ad(gs_rgbaq(center_col), GS_R_RGBAQ);
    emit_ad(gs_xyz2(cx, cy), GS_R_XYZ2);

    for (i = 0; i <= 16; i++) {
        int px = cx + (ORB_COS16[i] * radius) / 256;
        int py = cy + (ORB_SIN16[i] * radius) / 256;
        emit_ad(gs_rgbaq(edge), GS_R_RGBAQ);
        emit_ad(gs_xyz2(px, py), GS_R_XYZ2);
    }
}

/* ---------------------------------------------------------------------------
 * Textured sprites (font glyphs & icons)
 * ------------------------------------------------------------------------- */
static void emit_glyph_run(int x, int y, int scale, GfxColor col, const char *str, int max_chars)
{
    int len = 0;
    int i, draw_count = 0;
    int cx = x;

    if (!str || scale <= 0) return;

    while (str[len] && (max_chars < 0 || len < max_chars)) {
        u8 ch = (u8)str[len];
        if (ch > 32 && ch <= 126) draw_count++;
        len++;
    }
    if (draw_count == 0 || !has_space(3 + draw_count * 4)) return;

    /* Pure PACKED A+D sprite batch — 100% compatible with all GS revisions & PCSX2 */
    qptr->lo = gs_giftag((u32)(2 + draw_count * 4), 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;

    emit_ad(gs_prim(GS_PRIM_SPRITE, 0, 1, 1, 1), GS_R_PRIM);
    emit_ad(gs_rgbaq(col), GS_R_RGBAQ);

    for (i = 0; i < len; i++) {
        u8 ch = (u8)str[i];
        if (ch > 32 && ch <= 126) {
            int idx = ch - 32;
            int sx  = (idx & 15) * 8;
            int sy  = (idx >> 4) * 8;
            int w   = 8 * scale;
            int h   = 8 * scale;

            emit_ad(gs_uv(sx, sy), GS_R_UV);
            emit_ad(gs_xyz2(cx, y), GS_R_XYZ2);
            emit_ad(gs_uv(sx + 8, sy + 8), GS_R_UV);
            emit_ad(gs_xyz2(cx + w, y + h), GS_R_XYZ2);
        }
        cx += 8 * scale;
    }
}

void gfx_text(int x, int y, int scale, GfxColor col, const char *str)
{
    emit_glyph_run(x, y, scale, col, str, -1);
}

void gfx_text_shadow(int x, int y, int scale, GfxColor col, const char *str)
{
    GfxColor sh = { 0, 0, 0, (u8)((col.a * 3) / 4) };
    emit_glyph_run(x + 1, y + 1, scale, sh, str, -1);
    emit_glyph_run(x, y, scale, col, str, -1);
}

void gfx_text_trunc(int x, int y, int scale, GfxColor col, const char *str, int max_chars)
{
    char buf[128];
    int len;
    if (!str || max_chars <= 0) return;
    len = (int)strlen(str);
    if (len <= max_chars) {
        emit_glyph_run(x, y, scale, col, str, -1);
        return;
    }
    if (max_chars >= (int)sizeof(buf)) max_chars = (int)sizeof(buf) - 1;
    if (max_chars <= 2) {
        emit_glyph_run(x, y, scale, col, str, max_chars);
        return;
    }
    memcpy(buf, str, (size_t)(max_chars - 2));
    buf[max_chars - 2] = '.';
    buf[max_chars - 1] = '.';
    buf[max_chars] = '\0';
    emit_glyph_run(x, y, scale, col, buf, -1);
}

void gfx_text_trunc_shadow(int x, int y, int scale, GfxColor col, const char *str, int max_chars)
{
    char buf[128];
    int len;
    if (!str || max_chars <= 0) return;
    len = (int)strlen(str);
    if (len <= max_chars) {
        gfx_text_shadow(x, y, scale, col, str);
        return;
    }
    if (max_chars >= (int)sizeof(buf)) max_chars = (int)sizeof(buf) - 1;
    if (max_chars <= 2) {
        GfxColor sh = { 0, 0, 0, (u8)((col.a * 3) / 4) };
        emit_glyph_run(x + 1, y + 1, scale, sh, str, max_chars);
        emit_glyph_run(x, y, scale, col, str, max_chars);
        return;
    }
    memcpy(buf, str, (size_t)(max_chars - 2));
    buf[max_chars - 2] = '.';
    buf[max_chars - 1] = '.';
    buf[max_chars] = '\0';
    gfx_text_shadow(x, y, scale, col, buf);
}

void gfx_text_right(int x_right, int y, int scale, GfxColor col, const char *str)
{
    int w;
    if (!str) return;
    w = (int)strlen(str) * 8 * scale;
    emit_glyph_run(x_right - w, y, scale, col, str, -1);
}

void gfx_text_center(int x, int w, int y, int scale, GfxColor col, const char *str)
{
    int tw;
    if (!str) return;
    tw = (int)strlen(str) * 8 * scale;
    emit_glyph_run(x + (w - tw) / 2, y, scale, col, str, -1);
}

void gfx_icon(int x, int y, int size, int icon_id, GfxColor col)
{
    int sx, sy;
    if (icon_id < 0 || icon_id > 7 || !has_space(7)) return;
    sx = icon_id * 16;
    sy = 56;

    qptr->lo = gs_giftag(6, 1, 0, 0, GIF_FLG_PACKED, 1);
    qptr->hi = GIF_REG_AD;
    qptr++;
    emit_ad(gs_prim(GS_PRIM_SPRITE, 0, 1, 1, 1), GS_R_PRIM);
    emit_ad(gs_rgbaq(col), GS_R_RGBAQ);
    emit_ad(gs_uv(sx, sy), GS_R_UV);
    emit_ad(gs_xyz2(x, y), GS_R_XYZ2);
    emit_ad(gs_uv(sx + 16, sy + 16), GS_R_UV);
    emit_ad(gs_xyz2(x + size, y + size), GS_R_XYZ2);
}

int gfx_btn_badge(int x, int y, int icon_id, GfxColor icon_col, const char *label)
{
    int lw = label ? (int)strlen(label) * 8 : 0;
    gfx_round_rect(x, y, 16, 16, gfx_rgba(20, 32, 58, 220));
    gfx_rect_outline(x, y, 16, 16, 1, gfx_rgba(90, 130, 195, 160));
    gfx_icon(x + 2, y + 2, 12, icon_id, icon_col);
    if (label && label[0]) {
        gfx_text_shadow(x + 21, y + 4, 1, gfx_rgba(220, 232, 248, 255), label);
        return 21 + lw + 12;
    }
    return 24;
}

int gfx_pill_badge(int x, int y, const char *text, GfxColor bg, GfxColor fg)
{
    int tw = text ? (int)strlen(text) * 8 : 0;
    int pw = tw + 12;
    gfx_round_rect(x, y, pw, 14, bg);
    gfx_text(x + 6, y + 3, 1, fg, text);
    return pw;
}
