/*
 * gfx.h - Hardware-accelerated PlayStation 2 GS 2D rendering engine
 * Pure PS2SDK (libdma + libgraph + libdraw + libpacket) - zero extra ports.
 *
 * Features:
 *   - Auto-detects NTSC (640x448) and PAL (640x512)
 *   - Double-buffered flicker-filtered 60fps / 50fps rendering
 *   - Smooth 4-corner Gouraud gradient quads (panels, backgrounds, icon.sys swatches)
 *   - Translucent alpha-blended glass cards with bevel/border highlights
 *   - Radial glowing orbs (PS2 OSDSYS ambient aesthetic) via Gouraud triangle fans
 *   - Embedded 8x8 font atlas + pixel-art PS2 button/device icons in VRAM
 */
#ifndef SAVEMGR_GFX_H
#define SAVEMGR_GFX_H

#include <tamtypes.h>

/* Color struct using standard 0..255 R,G,B,A (converted to GS 0..128 alpha internally) */
typedef struct {
    u8 r, g, b, a;
} GfxColor;

static inline GfxColor gfx_rgba(u8 r, u8 g, u8 b, u8 a)
{
    GfxColor c = { r, g, b, a };
    return c;
}

static inline GfxColor gfx_rgb(u8 r, u8 g, u8 b)
{
    GfxColor c = { r, g, b, 255 };
    return c;
}

/* Built-in pixel-art icon indices (uploaded into the VRAM atlas) */
enum {
    GFX_ICON_MC       = 0,  /* PS2 Memory Card */
    GFX_ICON_USB      = 1,  /* USB flash drive */
    GFX_ICON_FOLDER   = 2,  /* Save folder     */
    GFX_ICON_CHECK    = 3,  /* Checkmark       */
    GFX_ICON_CROSS    = 4,  /* PlayStation X   */
    GFX_ICON_CIRCLE   = 5,  /* PlayStation O   */
    GFX_ICON_SQUARE   = 6,  /* PlayStation []  */
    GFX_ICON_TRIANGLE = 7   /* PlayStation /\  */
};

/* Lifecycle */
void gfx_init(void);
int  gfx_width(void);
int  gfx_height(void);
int  gfx_is_pal(void);

void gfx_begin_frame(GfxColor clear_col);
void gfx_end_frame(void);

/* Scissor clipping */
void gfx_set_scissor(int x, int y, int w, int h);
void gfx_reset_scissor(void);

/* Primitives */
void gfx_rect(int x, int y, int w, int h, GfxColor col);
void gfx_rect_vgrad(int x, int y, int w, int h, GfxColor top, GfxColor bot);
void gfx_rect_hgrad(int x, int y, int w, int h, GfxColor left, GfxColor right);
void gfx_rect_grad4(int x, int y, int w, int h,
                    GfxColor tl, GfxColor tr, GfxColor bl, GfxColor br);
void gfx_rect_outline(int x, int y, int w, int h, int thickness, GfxColor col);
void gfx_panel(int x, int y, int w, int h,
               GfxColor bg_top, GfxColor bg_bot,
               GfxColor border, GfxColor top_highlight);
void gfx_round_rect(int x, int y, int w, int h, GfxColor col);
void gfx_line(int x0, int y0, int x1, int y1, GfxColor col);
void gfx_glow_orb(int cx, int cy, int radius, GfxColor center_col);

/* Text & icons */
void gfx_text(int x, int y, int scale, GfxColor col, const char *str);
void gfx_text_shadow(int x, int y, int scale, GfxColor col, const char *str);
void gfx_text_trunc(int x, int y, int scale, GfxColor col, const char *str, int max_chars);
void gfx_text_trunc_shadow(int x, int y, int scale, GfxColor col, const char *str, int max_chars);
void gfx_text_right(int x_right, int y, int scale, GfxColor col, const char *str);
void gfx_text_center(int x, int w, int y, int scale, GfxColor col, const char *str);
void gfx_icon(int x, int y, int size, int icon_id, GfxColor col);

/* Controller button badge helpers */
int  gfx_btn_badge(int x, int y, int icon_id, GfxColor icon_col, const char *label);
int  gfx_pill_badge(int x, int y, const char *text, GfxColor bg, GfxColor fg);

#endif /* SAVEMGR_GFX_H */
