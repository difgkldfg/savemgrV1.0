/*
 * ============================================================================
 *  SAVEMGR.ELF v1.0  -  Complete PlayStation 2 Memory Card <-> USB Save Manager
 * ----------------------------------------------------------------------------
 *  Full 5-stage feature set + modern PS2 OSDSYS-inspired GS interface:
 *    * Stage 1: Browse mc0:/mc1: with real icon.sys titles, 4-corner color
 *               swatches, region badges, sizes, timestamps, file inspector
 *    * Stage 2: Live USB mass0: detection (bdm + bdmfs_fatfs + usbd + usbmass_bd)
 *    * Stage 3: Backup single / marked / all saves -> mass0:/PS2SAVES/
 *               (+ _savemgr.meta sidecar for exact PS2 attributes & timestamps)
 *    * Stage 4: Restore USB -> mc0:/mc1: with free-space check & mcSetFileInfo
 *    * Stage 5: Safe Move = Copy + Byte-Verify + User Confirm -> Delete Original
 *    * Bonus:   Direct mc0 <-> mc1 copy, recursive delete, live progress bar,
 *               overwrite warnings, NTSC/PAL auto-detect, clean exit to OSDSYS
 * ============================================================================
 */

#include <tamtypes.h>
#include <kernel.h>
#include <graph.h>
#include <libpad.h>
#include <stdio.h>
#include <string.h>

#include "gfx.h"
#include "mc_ops.h"
#include "usb_ops.h"

/* ---------------------------------------------------------------------------
 * Palette — PlayStation 2 Midnight Obsidian & Electric Azure
 * ------------------------------------------------------------------------- */
#define C_BG_TOP        gfx_rgb(4, 10, 26)
#define C_BG_BOT        gfx_rgb(9, 24, 58)
#define C_ACCENT        gfx_rgb(56, 165, 255)
#define C_ACCENT_SOFT   gfx_rgb(96, 190, 255)
#define C_MC0           gfx_rgb(56, 189, 248)   /* Cyan blue for Slot 1 */
#define C_MC1           gfx_rgb(167, 139, 250)  /* Violet for Slot 2    */
#define C_USB           gfx_rgb(52, 211, 153)   /* Emerald for USB      */
#define C_USB_DIM       gfx_rgb(100, 116, 139)  /* Slate when offline   */
#define C_OK            gfx_rgb(52, 211, 153)
#define C_WARN          gfx_rgb(251, 191, 36)
#define C_ERR           gfx_rgb(248, 113, 113)
#define C_TEXT          gfx_rgb(236, 244, 255)
#define C_TEXT_DIM      gfx_rgb(148, 168, 200)
#define C_TEXT_MUTED    gfx_rgb(96, 118, 152)

#define C_GLASS_TOP     gfx_rgba(14, 28, 56, 218)
#define C_GLASS_BOT     gfx_rgba(8, 17, 36, 228)
#define C_BORDER        gfx_rgba(68, 112, 178, 125)
#define C_BORDER_BRIGHT gfx_rgba(92, 172, 255, 200)
#define C_SHEEN         gfx_rgba(140, 195, 255, 58)

/* DualShock 2 button glyph colors */
#define C_BTN_CROSS     gfx_rgb(96, 165, 250)
#define C_BTN_CIRCLE    gfx_rgb(248, 113, 113)
#define C_BTN_SQUARE    gfx_rgb(244, 114, 182)
#define C_BTN_TRIANGLE  gfx_rgb(74, 222, 128)

/* Fixed-point sine LUT (64 entries, amplitude -256..256) */
static const int SIN64[64] = {
       0,   25,   50,   74,   98,  121,  142,  162,
     181,  198,  213,  226,  237,  245,  251,  255,
     256,  255,  251,  245,  237,  226,  213,  198,
     181,  162,  142,  121,   98,   74,   50,   25,
       0,  -25,  -50,  -74,  -98, -121, -142, -162,
    -181, -198, -213, -226, -237, -245, -251, -255,
    -256, -255, -251, -245, -237, -226, -213, -198,
    -181, -162, -142, -121,  -98,  -74,  -50,  -25
};

static inline int sin_lut(int angle) { return SIN64[angle & 63]; }
static inline int cos_lut(int angle) { return SIN64[(angle + 16) & 63]; }

/* ---------------------------------------------------------------------------
 * App state & modal types
 * ------------------------------------------------------------------------- */
enum {
    MODAL_NONE = 0,
    MODAL_ACTIONS,
    MODAL_FILES,
    MODAL_CONFIRM,
    MODAL_ALERT,
    MODAL_QUIT
};

enum {
    ACT_BACKUP_USB = 0,
    ACT_MOVE_USB,
    ACT_COPY_OTHER_MC,
    ACT_BACKUP_MARKED,
    ACT_BACKUP_ALL_CARD,
    ACT_RESTORE_MC0,
    ACT_RESTORE_MC1,
    ACT_MOVE_MC0,
    ACT_MOVE_MC1,
    ACT_VIEW_FILES,
    ACT_DELETE
};

enum {
    CONFIRM_DELETE_SAVE = 0,
    CONFIRM_MOVE_DELETE_ORIG,
    CONFIRM_OVERWRITE_EXEC
};

typedef struct {
    int  id;
    char label[40];
    int  danger;
    int  disabled;
} ActionItem;

typedef struct {
    char name[16];
    char status[8];
    int  ok;
} BootLogItem;

static u8 padBuf[256] __attribute__((aligned(64)));

static BootLogItem g_boot_log[12];
static int         g_boot_count = 0;

static int  g_view_idx[MAX_SAVES];
static int  g_view_count = 0;
static int  g_filter     = FILTER_ALL;
static int  g_sort       = SORT_NAME;
static int  g_sel        = 0;
static int  g_top        = 0;
static int  g_cursor_y   = 0;

static int  g_modal       = MODAL_NONE;
static int  g_quit_choice = 1;  /* 0 = Exit, 1 = Cancel */

/* Contextual actions menu state */
static ActionItem g_actions[10];
static int        g_action_count = 0;
static int        g_action_sel   = 0;

/* Files viewer modal state */
static SaveFileInfo g_modal_files[MAX_SAVE_FILES];
static int          g_modal_file_count = 0;
static int          g_modal_file_top   = 0;

/* Confirmation dialog state */
static int       g_confirm_kind   = 0;
static int       g_confirm_choice = 1; /* Always default to safe Cancel/Keep */
static int       g_confirm_action = 0;
static char      g_confirm_title[40];
static char      g_confirm_line1[64];
static char      g_confirm_line2[64];
static char      g_confirm_ok_lbl[24];
static char      g_confirm_no_lbl[24];
static int       g_confirm_danger = 0;
static SaveEntry g_pending_save;

/* Alert dialog state */
static char g_alert_title[40];
static char g_alert_msg1[64];
static char g_alert_msg2[64];
static int  g_alert_is_err = 0;

/* Progress overlay state */
static char g_prog_title[48];
static char g_prog_phase[48];
static char g_prog_file[64];
static u32  g_prog_done  = 0;
static u32  g_prog_total = 0;
static int  g_prog_tick  = 0;

/* Toast state */
static char g_toast[64];
static int  g_toast_timer = 0;
static int  g_frame = 0;

/* Forward declarations */
static void render_ui_base(int draw_overlay);
static void render_progress_frame(void);

/* ---------------------------------------------------------------------------
 * Input & view helpers
 * ------------------------------------------------------------------------- */
static u32 pad_poll(void)
{
    static u32 old_pad = 0;
    static int hold_frames = 0;
    static u32 hold_dir = 0;
    struct padButtonStatus btns;
    u32 cur = 0, pressed, dir;
    int state = padGetState(0, 0);

    if ((state == PAD_STATE_STABLE || state == PAD_STATE_FINDCTP1) &&
        padRead(0, 0, &btns) != 0) {
        cur = 0xFFFFU ^ (u32)btns.btns;
    }

    pressed = cur & ~old_pad;
    old_pad = cur;

    dir = cur & (PAD_UP | PAD_DOWN);
    if (dir != 0 && dir == hold_dir) {
        hold_frames++;
        if (hold_frames >= 18 && ((hold_frames - 18) % 4 == 0))
            pressed |= dir;
    } else {
        hold_dir = dir;
        hold_frames = 0;
    }
    return pressed;
}

static void show_toast(const char *msg)
{
    snprintf(g_toast, sizeof(g_toast), "%s", msg);
    g_toast_timer = 135;
}

static void show_alert(const char *title, const char *m1, const char *m2, int is_err)
{
    snprintf(g_alert_title, sizeof(g_alert_title), "%s", title);
    snprintf(g_alert_msg1,  sizeof(g_alert_msg1),  "%s", m1 ? m1 : "");
    snprintf(g_alert_msg2,  sizeof(g_alert_msg2),  "%s", m2 ? m2 : "");
    g_alert_is_err = is_err;
    g_modal = MODAL_ALERT;
}

static void show_confirm(int kind, const char *title, const char *l1, const char *l2,
                         const char *ok_lbl, const char *no_lbl, int danger)
{
    g_confirm_kind   = kind;
    g_confirm_choice = 1; /* Default safely to Cancel / Keep */
    g_confirm_danger = danger;
    snprintf(g_confirm_title,  sizeof(g_confirm_title),  "%s", title);
    snprintf(g_confirm_line1,  sizeof(g_confirm_line1),  "%s", l1 ? l1 : "");
    snprintf(g_confirm_line2,  sizeof(g_confirm_line2),  "%s", l2 ? l2 : "");
    snprintf(g_confirm_ok_lbl, sizeof(g_confirm_ok_lbl), "%s", ok_lbl);
    snprintf(g_confirm_no_lbl, sizeof(g_confirm_no_lbl), "%s", no_lbl);
    g_modal = MODAL_CONFIRM;
}

static void rebuild_view(int keep_folder)
{
    char prev_name[64] = "";
    int  prev_card = -1;
    int  i;

    if (keep_folder && g_view_count > 0 && g_sel >= 0 && g_sel < g_view_count) {
        const SaveEntry *e = &g_saves[g_view_idx[g_sel]];
        snprintf(prev_name, sizeof(prev_name), "%s", e->name);
        prev_card = e->card;
    }

    mc_sort_saves(g_sort);
    g_view_count = mc_build_view(g_filter, g_view_idx, MAX_SAVES);

    if (g_view_count == 0) {
        g_sel = 0;
        g_top = 0;
        return;
    }

    if (keep_folder && prev_name[0]) {
        for (i = 0; i < g_view_count; i++) {
            const SaveEntry *e = &g_saves[g_view_idx[i]];
            if (e->card == prev_card && strcmp(e->name, prev_name) == 0) {
                g_sel = i;
                return;
            }
        }
    }

    if (g_sel >= g_view_count) g_sel = g_view_count - 1;
    if (g_sel < 0) g_sel = 0;
}

static GfxColor src_color(int src)
{
    if (src == SRC_MC0) return C_MC0;
    if (src == SRC_MC1) return C_MC1;
    return C_USB;
}

/* ---------------------------------------------------------------------------
 * Live transfer progress callback
 * ------------------------------------------------------------------------- */
static void xfer_progress_cb(const char *phase, const char *file_name,
                             u32 bytes_done, u32 bytes_total)
{
    snprintf(g_prog_phase, sizeof(g_prog_phase), "%s", phase ? phase : "Working...");
    snprintf(g_prog_file,  sizeof(g_prog_file),  "%s", file_name ? file_name : "");
    g_prog_done  = bytes_done;
    g_prog_total = bytes_total;
    g_prog_tick++;
    render_progress_frame();
}

/* ---------------------------------------------------------------------------
 * Ambient cosmic PS2 backdrop & boot splash
 * ------------------------------------------------------------------------- */
static void draw_backdrop(int frame)
{
    int w = gfx_width();
    int h = gfx_height();
    int a1 = frame >> 3;
    int a2 = (frame >> 4) + 21;
    int a3 = (frame >> 3) + 42;

    gfx_rect_vgrad(0, 0, w, h, C_BG_TOP, C_BG_BOT);

    gfx_glow_orb(130 + (cos_lut(a1) * 55) / 256,
                 120 + (sin_lut(a2) * 35) / 256,
                 165, gfx_rgba(24, 102, 235, 36));
    gfx_glow_orb(505 + (sin_lut(a2) * 45) / 256,
                 300 + (cos_lut(a3) * 40) / 256,
                 185, gfx_rgba(14, 165, 233, 30));
    gfx_glow_orb(320 + (cos_lut(a3) * 65) / 256,
                 220 + (sin_lut(a1) * 30) / 256,
                 140, gfx_rgba(99, 102, 241, 22));

    gfx_rect_hgrad(0, 0, w / 2, 2, gfx_rgba(10, 40, 90, 0), gfx_rgba(56, 165, 255, 190));
    gfx_rect_hgrad(w / 2, 0, w / 2, 2, gfx_rgba(56, 165, 255, 190), gfx_rgba(10, 40, 90, 0));
}

static void render_boot_screen(const char *stage_label, int progress_pct)
{
    int w = gfx_width();
    int h = gfx_height();
    int bx = (w - 380) / 2;
    int by = (h - 282) / 2;
    int i;

    gfx_begin_frame(C_BG_TOP);
    draw_backdrop(g_frame++);

    gfx_panel(bx, by, 380, 282, C_GLASS_TOP, C_GLASS_BOT, C_BORDER_BRIGHT, C_SHEEN);
    gfx_rect(bx + 1, by + 1, 378, 3, C_ACCENT);

    gfx_text_center(bx, 380, by + 20, 2, C_TEXT, "SAVEMGR");
    gfx_text_center(bx, 380, by + 42, 1, C_ACCENT_SOFT, "PS2 MEMORY <-> USB MANAGER  v1.0");

    gfx_text(bx + 24, by + 68, 1, C_TEXT_DIM, stage_label ? stage_label : "Starting...");
    gfx_round_rect(bx + 24, by + 82, 332, 8, gfx_rgba(20, 36, 68, 220));
    if (progress_pct > 0) {
        int fw = (328 * progress_pct) / 100;
        if (fw > 328) fw = 328;
        gfx_rect_hgrad(bx + 26, by + 84, fw, 4, gfx_rgb(37, 130, 255), gfx_rgb(56, 210, 255));
    }

    gfx_rect(bx + 24, by + 102, 332, 1, gfx_rgba(70, 110, 170, 90));

    /* Two-column compact IRX status checklist (fits all 11 modules cleanly) */
    for (i = 0; i < g_boot_count && i < 12; i++) {
        int rx = bx + 28 + (i / 6) * 168;
        int ry = by + 114 + (i % 6) * 24;
        GfxColor st_col = C_OK;
        if (!g_boot_log[i].ok)
            st_col = C_ERR;
        else if (strcmp(g_boot_log[i].status, "ROM") == 0)
            st_col = C_ACCENT_SOFT;
        else if (strcmp(g_boot_log[i].status, "SKIP") == 0)
            st_col = C_WARN;

        gfx_text(rx, ry, 1, C_TEXT_DIM, g_boot_log[i].name);
        gfx_text_right(rx + 150, ry, 1, st_col, g_boot_log[i].status);
    }

    gfx_end_frame();
}

static void boot_status_cb(const char *name, const char *status, int ok)
{
    if (g_boot_count < 12) {
        snprintf(g_boot_log[g_boot_count].name,   sizeof(g_boot_log[0].name),   "%s", name);
        snprintf(g_boot_log[g_boot_count].status, sizeof(g_boot_log[0].status), "%s", status);
        g_boot_log[g_boot_count].ok = ok;
        g_boot_count++;
    }
    render_boot_screen("Loading IOP & USB modules...", 10 + g_boot_count * 7);
}

/* ---------------------------------------------------------------------------
 * Main UI Sections
 * ------------------------------------------------------------------------- */
static void draw_header(void)
{
    int x = 20, y = 16;
    char buf[36];
    u32 marked_bytes = 0;
    int marked = mc_count_marked(&marked_bytes, 0);

    gfx_rect(x, y + 2, 4, 24, C_ACCENT);
    gfx_text_shadow(x + 12, y + 4, 2, C_TEXT, "SAVEMGR");
    gfx_pill_badge(x + 132, y + 9, "PS2", gfx_rgba(24, 96, 200, 215), C_TEXT);
    gfx_text(x + 174, y + 12, 1, C_TEXT_MUTED, "v1.0");

    {
        int rx = 620;
        const char *mode_str = gfx_is_pal() ? "PAL" : "NTSC";
        rx -= (int)strlen(mode_str) * 8 + 12;
        gfx_pill_badge(rx, y + 8, mode_str, gfx_rgba(20, 38, 72, 215), C_TEXT_DIM);

        snprintf(buf, sizeof(buf), "%d saves", g_save_count);
        rx -= (int)strlen(buf) * 8 + 18;
        gfx_pill_badge(rx, y + 8, buf, gfx_rgba(18, 48, 86, 215), C_ACCENT_SOFT);

        if (marked > 0) {
            char msz[20];
            format_size(marked_bytes, msz, sizeof(msz));
            snprintf(buf, sizeof(buf), "%d marked %s", marked, msz);
            rx -= (int)strlen(buf) * 8 + 18;
            gfx_pill_badge(rx, y + 8, buf, gfx_rgba(16, 82, 62, 225), C_OK);
        }
    }

    gfx_rect_hgrad(20, 48, 600, 1, gfx_rgba(56, 165, 255, 130), gfx_rgba(56, 165, 255, 20));
}

static void draw_card_slot(int x, int y, int w, int h, int port)
{
    const CardInfo *ci = &g_cards[port];
    GfxColor accent = (port == 0) ? C_MC0 : C_MC1;
    GfxColor border = (ci->state == CARD_PS2)
        ? gfx_rgba(accent.r, accent.g, accent.b, 150)
        : C_BORDER;
    char title[24], line[40], free_str[20];
    const char *badge = "EMPTY";
    GfxColor badge_bg = gfx_rgba(40, 52, 78, 200);
    GfxColor badge_fg = C_TEXT_MUTED;
    int pct = 0;

    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, border, C_SHEEN);
    gfx_rect(x + 1, y + 6, 3, h - 12,
             (ci->state == CARD_PS2) ? accent : gfx_rgba(70, 90, 120, 120));

    gfx_icon(x + 10, y + 9, 14, GFX_ICON_MC,
             (ci->state == CARD_PS2) ? accent : C_TEXT_MUTED);
    snprintf(title, sizeof(title), "mc%d SLOT %d", port, port + 1);
    gfx_text_shadow(x + 28, y + 12, 1, C_TEXT, title);

    switch (ci->state) {
        case CARD_PS2:
            badge    = "PS2";
            badge_bg = gfx_rgba(accent.r / 4, accent.g / 4, accent.b / 3, 225);
            badge_fg = accent;
            break;
        case CARD_PS1:
            badge    = "PS1";
            badge_bg = gfx_rgba(68, 56, 20, 220);
            badge_fg = C_WARN;
            break;
        case CARD_UNFORMATTED:
            badge    = "RAW";
            badge_bg = gfx_rgba(88, 58, 16, 220);
            badge_fg = C_WARN;
            break;
        case CARD_ERROR:
            badge    = "ERR";
            badge_bg = gfx_rgba(92, 24, 28, 220);
            badge_fg = C_ERR;
            break;
        default:
            break;
    }

    gfx_pill_badge(x + w - ((int)strlen(badge) * 8 + 18), y + 8, badge, badge_bg, badge_fg);

    if (ci->state == CARD_PS2) {
        int used_kb = ci->total_kb - ci->free_kb;
        GfxColor bar_col = C_OK;
        if (used_kb < 0) used_kb = 0;
        if (ci->total_kb > 0) pct = (used_kb * 100) / ci->total_kb;
        if (pct > 100) pct = 100;
        if (pct >= 85) bar_col = C_ERR;
        else if (pct >= 65) bar_col = C_WARN;

        format_size((u32)ci->free_kb * 1024U, free_str, sizeof(free_str));
        snprintf(line, sizeof(line), "%s free", free_str);
        gfx_text(x + 10, y + 29, 1, C_TEXT_DIM, line);

        snprintf(line, sizeof(line), "%d", ci->save_count);
        gfx_text_right(x + w - 10, y + 29, 1, accent, line);

        gfx_round_rect(x + 10, y + 42, w - 20, 6, gfx_rgba(16, 28, 52, 225));
        if (pct > 0) {
            int bw = ((w - 22) * pct) / 100;
            if (bw < 3) bw = 3;
            gfx_rect_hgrad(x + 11, y + 43, bw, 4,
                           gfx_rgb(bar_col.r / 2, bar_col.g / 2, bar_col.b / 2),
                           bar_col);
        }
    } else if (ci->state == CARD_UNFORMATTED) {
        gfx_text(x + 10, y + 32, 1, C_WARN, "Unformatted card");
    } else if (ci->state == CARD_PS1) {
        gfx_text(x + 10, y + 32, 1, C_TEXT_DIM, "PS1 card (skipped)");
    } else if (ci->state == CARD_ERROR) {
        gfx_text(x + 10, y + 32, 1, C_ERR, "Card read error");
    } else {
        gfx_text(x + 10, y + 32, 1, C_TEXT_MUTED, "No card inserted");
    }
}

static void draw_usb_card(int x, int y, int w, int h)
{
    int on = g_usb.connected;
    GfxColor accent = on ? C_USB : C_USB_DIM;
    GfxColor border = on ? gfx_rgba(52, 211, 153, 155) : C_BORDER;
    char line[36], sz[20];

    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, border, C_SHEEN);
    gfx_rect(x + 1, y + 6, 3, h - 12,
             on ? C_USB : gfx_rgba(70, 90, 120, 120));

    gfx_icon(x + 10, y + 9, 14, GFX_ICON_USB, accent);
    gfx_text_shadow(x + 28, y + 12, 1, on ? C_TEXT : C_TEXT_DIM, "mass0 USB");

    if (on) {
        gfx_pill_badge(x + w - 58, y + 8, "READY", gfx_rgba(14, 72, 54, 225), C_USB);
        format_size(g_usb.total_bytes, sz, sizeof(sz));
        snprintf(line, sizeof(line), "%d backup%s",
                 g_usb.save_count, (g_usb.save_count == 1) ? "" : "s");
        gfx_text(x + 10, y + 29, 1, C_TEXT_DIM, line);
        gfx_text_right(x + w - 10, y + 29, 1, C_USB, sz);

        gfx_round_rect(x + 10, y + 42, w - 20, 6, gfx_rgba(16, 28, 52, 225));
        gfx_rect_hgrad(x + 11, y + 43, w - 22, 4,
                       gfx_rgb(16, 120, 88), C_USB);
    } else {
        gfx_pill_badge(x + w - 50, y + 8, "NONE", gfx_rgba(40, 52, 78, 200), C_TEXT_MUTED);
        gfx_text(x + 10, y + 32, 1, C_TEXT_MUTED, "Plug FAT32 & press O");
    }
}

static void draw_toolbar(int y)
{
    int x = 20, f;
    char sort_lbl[28];

    gfx_pill_badge(x, y + 2, "L1", gfx_rgba(22, 38, 68, 215), C_TEXT_DIM);
    x += 32;

    for (f = 0; f < FILTER_COUNT; f++) {
        const char *lbl = filter_mode_name(f);
        int pw = (int)strlen(lbl) * 8 + 16;
        if (f == g_filter) {
            gfx_rect_hgrad(x, y + 1, pw, 16, gfx_rgb(24, 112, 232), gfx_rgb(56, 178, 255));
            gfx_rect_outline(x, y + 1, pw, 16, 1, gfx_rgba(150, 220, 255, 195));
            gfx_text_center(x, pw, y + 5, 1, C_TEXT, lbl);
        } else {
            gfx_round_rect(x, y + 1, pw, 16, gfx_rgba(16, 30, 56, 190));
            gfx_rect_outline(x, y + 1, pw, 16, 1, C_BORDER);
            gfx_text_center(x, pw, y + 5, 1, C_TEXT_DIM, lbl);
        }
        x += pw + 5;
    }

    gfx_pill_badge(x + 1, y + 2, "R1", gfx_rgba(22, 38, 68, 215), C_TEXT_DIM);

    /* Sort pill + SELECT hint */
    snprintf(sort_lbl, sizeof(sort_lbl), "SORT: %s", sort_mode_name(g_sort));
    {
        int sw = (int)strlen(sort_lbl) * 8 + 16;
        gfx_pill_badge(620 - sw - 66, y + 2, "SELECT", gfx_rgba(22, 38, 68, 215), C_TEXT_DIM);
        gfx_round_rect(620 - sw, y + 1, sw, 16, gfx_rgba(18, 34, 62, 205));
        gfx_rect_outline(620 - sw, y + 1, sw, 16, 1, C_BORDER);
        gfx_text_center(620 - sw, sw, y + 5, 1, C_ACCENT_SOFT, sort_lbl);
    }
}

static void draw_save_swatch(int x, int y, int size, const SaveEntry *e)
{
    gfx_rect_grad4(x, y, size, size, e->bg_tl, e->bg_tr, e->bg_bl, e->bg_br);
    gfx_rect(x, y, size, size / 3, gfx_rgba(255, 255, 255, 32));
    gfx_rect_outline(x, y, size, size, 1,
                     e->marked ? C_OK : gfx_rgba(170, 210, 255, 110));
    if (e->marked) {
        gfx_rect(x + size - 10, y + size - 10, 10, 10, gfx_rgba(12, 92, 64, 240));
        gfx_icon(x + size - 9, y + size - 9, 8, GFX_ICON_CHECK, C_OK);
    }
}

static void draw_save_list(int x, int y, int w, int h, int vis_rows, int row_h)
{
    int list_y = y + 22;
    int target_y, i, end;

    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, C_BORDER, C_SHEEN);

    gfx_rect(x + 1, y + 1, w - 2, 18, gfx_rgba(18, 36, 68, 205));
    gfx_text(x + 36, y + 6, 1, C_TEXT_MUTED, "SAVE / TITLE");
    gfx_text_right(x + w - 18, y + 6, 1, C_TEXT_MUTED, "SIZE");
    gfx_rect(x + 1, y + 19, w - 2, 1, gfx_rgba(68, 112, 178, 90));

    if (g_view_count == 0) {
        int empty_icon = (g_filter == FILTER_USB) ? GFX_ICON_USB : GFX_ICON_MC;
        const char *l1 = (g_filter == FILTER_USB)
            ? (g_usb.connected ? "No backups in PS2SAVES/" : "No USB drive detected")
            : "No saves found";
        const char *l2 = (g_filter == FILTER_USB)
            ? (g_usb.connected ? "Back up a save from mc0/mc1" : "Plug FAT32 USB and press O")
            : "Insert a card and press O";

        gfx_icon(x + (w - 28) / 2, y + h / 2 - 30, 28, empty_icon, gfx_rgba(80, 120, 180, 145));
        gfx_text_center(x, w, y + h / 2 + 8, 1, C_TEXT_DIM, l1);
        gfx_text_center(x, w, y + h / 2 + 22, 1, C_TEXT_MUTED, l2);
        return;
    }

    target_y = (g_sel - g_top) * row_h * 16;
    g_cursor_y += (target_y - g_cursor_y) / 3;
    if (g_cursor_y < 0) g_cursor_y = 0;

    gfx_set_scissor(x + 2, list_y, w - 10, vis_rows * row_h);

    {
        int hy = list_y + (g_cursor_y / 16) + 1;
        gfx_rect_hgrad(x + 4, hy, w - 14, row_h - 2,
                       gfx_rgba(24, 108, 224, 200),
                       gfx_rgba(18, 62, 138, 135));
        gfx_rect_outline(x + 4, hy, w - 14, row_h - 2, 1,
                         gfx_rgba(104, 192, 255, 195));
        gfx_rect(x + 4, hy + 2, 3, row_h - 6, C_ACCENT_SOFT);
    }

    end = g_top + vis_rows;
    if (end > g_view_count) end = g_view_count;

    for (i = g_top; i < end; i++) {
        const SaveEntry *e = &g_saves[g_view_idx[i]];
        int ry = list_y + (i - g_top) * row_h;
        int is_sel = (i == g_sel);
        const char *main_txt = e->title[0] ? e->title : e->name;
        GfxColor sc = src_color(e->card);
        char sz_str[20], meta[48];

        if (!is_sel && i < end - 1)
            gfx_rect(x + 12, ry + row_h - 1, w - 28, 1, gfx_rgba(68, 100, 150, 35));

        draw_save_swatch(x + 10, ry + 5, 22, e);

        gfx_text_trunc_shadow(x + 38, ry + 6, 1,
                              is_sel ? C_TEXT : gfx_rgb(206, 220, 240),
                              main_txt, 31);

        gfx_text(x + 38, ry + 18, 1, sc, source_name(e->card));
        snprintf(meta, sizeof(meta), "%s  %df", e->name, e->file_count);
        gfx_text_trunc(x + 68, ry + 18, 1,
                       is_sel ? gfx_rgb(196, 224, 255) : C_TEXT_MUTED,
                       meta, 27);

        format_size(e->size_bytes, sz_str, sizeof(sz_str));
        gfx_text_right(x + w - 16, ry + 6, 1,
                       is_sel ? C_TEXT : C_ACCENT_SOFT, sz_str);
    }

    gfx_reset_scissor();

    if (g_view_count > vis_rows) {
        int track_x = x + w - 7;
        int track_y = list_y + 2;
        int track_h = vis_rows * row_h - 4;
        int thumb_h = (track_h * vis_rows) / g_view_count;
        int thumb_y;
        if (thumb_h < 18) thumb_h = 18;
        thumb_y = track_y + ((track_h - thumb_h) * g_top) / (g_view_count - vis_rows);

        gfx_rect(track_x, track_y, 3, track_h, gfx_rgba(40, 62, 100, 140));
        gfx_rect(track_x, thumb_y, 3, thumb_h, C_ACCENT);
    }
}

static void draw_inspector(int x, int y, int w, int h)
{
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, C_BORDER, C_SHEEN);

    if (g_view_count == 0) {
        gfx_text_center(x, w, y + h / 2 - 4, 1, C_TEXT_MUTED, "No save selected");
        return;
    }

    {
        const SaveEntry *e = &g_saves[g_view_idx[g_sel]];
        GfxColor sc = src_color(e->card);
        char sz_str[24], exact_str[28], date_str[24];
        int py;

        gfx_rect_grad4(x + 1, y + 1, w - 2, 54, e->bg_tl, e->bg_tr, e->bg_bl, e->bg_br);
        gfx_rect_vgrad(x + 1, y + 23, w - 2, 32,
                       gfx_rgba(6, 12, 26, 0), gfx_rgba(8, 17, 36, 238));

        gfx_pill_badge(x + 8, y + 8, source_name(e->card),
                       gfx_rgba(8, 16, 34, 215), sc);
        if (e->region[0]) {
            int rw = (int)strlen(e->region) * 8 + 12;
            gfx_pill_badge(x + w - rw - 8, y + 8, e->region,
                           gfx_rgba(8, 16, 34, 215), C_TEXT);
        }

        py = y + 61;
        if (e->title_l1[0]) {
            gfx_text_trunc_shadow(x + 10, py, 1, C_TEXT, e->title_l1, 22);
            py += 11;
        }
        if (e->title_l2[0]) {
            gfx_text_trunc_shadow(x + 10, py, 1, C_TEXT_DIM, e->title_l2, 22);
            py += 11;
        }
        if (!e->title_l1[0] && !e->title_l2[0]) {
            gfx_text_trunc_shadow(x + 10, py, 1, C_TEXT, e->name, 22);
            py += 11;
        }

        gfx_text_trunc(x + 10, py + 2, 1, C_ACCENT_SOFT, e->name, 22);
        py += 15;

        gfx_rect(x + 10, py, w - 20, 1, gfx_rgba(68, 112, 178, 90));
        py += 7;

        format_size(e->size_bytes, sz_str, sizeof(sz_str));
        snprintf(exact_str, sizeof(exact_str), "%u B", e->size_bytes);
        gfx_text(x + 10, py, 1, C_TEXT_MUTED, "SIZE");
        gfx_text_right(x + w - 10, py, 1, C_TEXT, sz_str);
        py += 11;
        gfx_text_right(x + w - 10, py, 1, C_TEXT_MUTED, exact_str);
        py += 13;

        gfx_text(x + 10, py, 1, C_TEXT_MUTED, "FILES");
        snprintf(exact_str, sizeof(exact_str), "%d", e->file_count);
        gfx_text_right(x + w - 10, py, 1, C_TEXT, exact_str);
        py += 13;

        gfx_text(x + 10, py, 1, C_TEXT_MUTED, "MODIFIED");
        py += 10;
        format_date(&e->modified, date_str, sizeof(date_str));
        gfx_text(x + 10, py, 1, C_TEXT_DIM, date_str);
        py += 13;

        if (e->card == SRC_USB) {
            gfx_text(x + 10, py, 1, C_TEXT_MUTED, "META");
            gfx_text_right(x + w - 10, py, 1,
                           e->has_meta ? C_OK : C_WARN,
                           e->has_meta ? "EXACT" : "DEFAULT");
        } else {
            gfx_text(x + 10, py, 1, C_TEXT_MUTED, "CREATED");
            py += 10;
            format_date(&e->created, date_str, sizeof(date_str));
            gfx_text(x + 10, py, 1, C_TEXT_DIM, date_str);
        }

        if (y + h - 24 > py + 12) {
            gfx_rect(x + 10, y + h - 24, w - 20, 1, gfx_rgba(68, 112, 178, 70));
            gfx_icon(x + 10, y + h - 18, 10, GFX_ICON_CROSS, C_BTN_CROSS);
            gfx_text(x + 25, y + h - 17, 1, C_TEXT_DIM,
                     (e->card == SRC_USB) ? "Restore / More" : "Backup / More");
        }
    }
}

static void draw_footer(void)
{
    int y = gfx_height() - 32;
    int x = 28;

    gfx_panel(20, y - 4, 600, 26,
              gfx_rgba(12, 24, 48, 228),
              gfx_rgba(6, 13, 28, 238),
              C_BORDER, C_SHEEN);

    x += gfx_btn_badge(x, y + 1, GFX_ICON_CROSS,    C_BTN_CROSS,    "Act");
    x += gfx_btn_badge(x, y + 1, GFX_ICON_TRIANGLE, C_BTN_TRIANGLE, "Files");
    x += gfx_btn_badge(x, y + 1, GFX_ICON_SQUARE,   C_BTN_SQUARE,   "Mark");
    x += gfx_btn_badge(x, y + 1, GFX_ICON_CIRCLE,   C_BTN_CIRCLE,   "Scan");

    gfx_pill_badge(x + 4, y + 2, "L1/R1", gfx_rgba(24, 42, 78, 220), C_ACCENT_SOFT);
    gfx_text_shadow(x + 60, y + 5, 1, C_TEXT_DIM, "Filter");

    gfx_pill_badge(514, y + 2, "START", gfx_rgba(24, 42, 78, 220), C_TEXT);
    gfx_text_shadow(572, y + 5, 1, C_TEXT_DIM, "Quit");
}

static void draw_toast(void)
{
    int tw, tx, ty;
    u8 a;
    if (g_toast_timer <= 0 || !g_toast[0]) return;

    a = (g_toast_timer < 24) ? (u8)((g_toast_timer * 240) / 24) : 240;
    tw = (int)strlen(g_toast) * 8 + 28;
    tx = (gfx_width() - tw) / 2;
    ty = 52;

    gfx_rect(tx + 2, ty + 2, tw, 20, gfx_rgba(0, 0, 0, (u8)(a / 3)));
    gfx_round_rect(tx, ty, tw, 20, gfx_rgba(14, 72, 138, a));
    gfx_rect_outline(tx, ty, tw, 20, 1, gfx_rgba(110, 205, 255, a));
    gfx_text_center(tx, tw, ty + 6, 1, gfx_rgba(240, 248, 255, a), g_toast);
}

/* ---------------------------------------------------------------------------
 * Modals
 * ------------------------------------------------------------------------- */
static void draw_actions_modal(void)
{
    const SaveEntry *e = &g_saves[g_view_idx[g_sel]];
    int w = 340;
    int h = 76 + g_action_count * 26;
    int x = (gfx_width() - w) / 2;
    int y = (gfx_height() - h) / 2;
    int i;

    gfx_rect(0, 0, gfx_width(), gfx_height(), gfx_rgba(0, 0, 0, 145));
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, C_BORDER_BRIGHT, C_SHEEN);

    gfx_rect_grad4(x + 1, y + 1, w - 2, 42, e->bg_tl, e->bg_tr, e->bg_bl, e->bg_br);
    gfx_rect_vgrad(x + 1, y + 12, w - 2, 31, gfx_rgba(0, 0, 0, 0), gfx_rgba(8, 17, 36, 238));
    gfx_text_trunc_shadow(x + 14, y + 10, 1, C_TEXT, e->title[0] ? e->title : e->name, 34);
    gfx_text_trunc(x + 14, y + 25, 1, src_color(e->card), source_name(e->card), 8);
    gfx_text_trunc(x + 48, y + 25, 1, C_TEXT_DIM, e->name, 30);

    for (i = 0; i < g_action_count; i++) {
        int ry = y + 50 + i * 26;
        int sel = (i == g_action_sel);
        const ActionItem *it = &g_actions[i];
        GfxColor fg = it->disabled ? C_TEXT_MUTED : (it->danger ? C_ERR : C_TEXT);

        if (sel) {
            if (it->danger && !it->disabled) {
                gfx_rect_hgrad(x + 10, ry, w - 20, 22,
                               gfx_rgba(165, 36, 48, 220), gfx_rgba(95, 22, 32, 165));
                gfx_rect_outline(x + 10, ry, w - 20, 22, 1, gfx_rgba(255, 130, 135, 200));
            } else {
                gfx_rect_hgrad(x + 10, ry, w - 20, 22,
                               gfx_rgba(24, 108, 224, 215), gfx_rgba(18, 62, 138, 150));
                gfx_rect_outline(x + 10, ry, w - 20, 22, 1, gfx_rgba(110, 198, 255, 200));
            }
            if (!it->disabled && !it->danger)
                fg = C_TEXT;
        }
        gfx_text_shadow(x + 22, ry + 7, 1, fg, it->label);
    }

    gfx_text_center(x, w, y + h - 16, 1, C_TEXT_MUTED, "X select    O cancel");
}

static void draw_files_modal(void)
{
    const SaveEntry *e = &g_saves[g_view_idx[g_sel]];
    int w = 480, h = 290;
    int x = (gfx_width() - w) / 2;
    int y = (gfx_height() - h) / 2;
    int vis = 11, i, end;
    char hdr[56], sz[20], dt[24];

    gfx_rect(0, 0, gfx_width(), gfx_height(), gfx_rgba(0, 0, 0, 145));
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, C_BORDER_BRIGHT, C_SHEEN);

    gfx_rect_grad4(x + 1, y + 1, w - 2, 46, e->bg_tl, e->bg_tr, e->bg_bl, e->bg_br);
    gfx_rect_vgrad(x + 1, y + 16, w - 2, 31, gfx_rgba(0, 0, 0, 0), gfx_rgba(8, 17, 36, 238));
    gfx_text_trunc_shadow(x + 14, y + 10, 1, C_TEXT, e->title[0] ? e->title : e->name, 42);
    format_size(e->size_bytes, sz, sizeof(sz));
    snprintf(hdr, sizeof(hdr), "%s  |  %d files  |  %s", e->name, g_modal_file_count, sz);
    gfx_text_trunc(x + 14, y + 26, 1, C_ACCENT_SOFT, hdr, 52);

    gfx_rect(x + 1, y + 48, w - 2, 18, gfx_rgba(18, 36, 68, 215));
    gfx_text(x + 16, y + 53, 1, C_TEXT_MUTED, "FILENAME");
    gfx_text_right(x + 328, y + 53, 1, C_TEXT_MUTED, "SIZE");
    gfx_text_right(x + w - 16, y + 53, 1, C_TEXT_MUTED, "MODIFIED");

    if (g_modal_file_count == 0) {
        gfx_text_center(x, w, y + 148, 1, C_TEXT_DIM, "No files found inside this folder.");
    } else {
        end = g_modal_file_top + vis;
        if (end > g_modal_file_count) end = g_modal_file_count;
        for (i = g_modal_file_top; i < end; i++) {
            const SaveFileInfo *fi = &g_modal_files[i];
            int ry = y + 72 + (i - g_modal_file_top) * 17;
            if ((i & 1) == 0)
                gfx_rect(x + 8, ry - 2, w - 16, 16, gfx_rgba(24, 42, 76, 65));
            gfx_text_trunc(x + 16, ry + 2, 1, fi->is_dir ? C_ACCENT_SOFT : C_TEXT, fi->name, 29);
            if (fi->is_dir)
                gfx_text_right(x + 328, ry + 2, 1, C_ACCENT_SOFT, "<DIR>");
            else {
                format_size(fi->size_bytes, sz, sizeof(sz));
                gfx_text_right(x + 328, ry + 2, 1, C_TEXT_DIM, sz);
            }
            format_date(&fi->modified, dt, sizeof(dt));
            dt[10] = '\0';
            gfx_text_right(x + w - 16, ry + 2, 1, C_TEXT_MUTED, dt);
        }
    }

    gfx_rect(x + 12, y + h - 28, w - 24, 1, gfx_rgba(68, 112, 178, 90));
    gfx_text_center(x, w, y + h - 18, 1, C_TEXT_DIM,
                    "UP/DOWN scroll    X / O / TRIANGLE close");
}

static void draw_confirm_modal(void)
{
    int w = 400, h = 156;
    int x = (gfx_width() - w) / 2;
    int y = (gfx_height() - h) / 2;
    int bw = 166, by = y + 96;
    int bx0 = x + 24, bx1 = x + w - 24 - bw;

    gfx_rect(0, 0, gfx_width(), gfx_height(), gfx_rgba(0, 0, 0, 160));
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT,
              g_confirm_danger ? gfx_rgba(248, 113, 113, 190) : C_BORDER_BRIGHT, C_SHEEN);
    gfx_rect(x + 1, y + 1, w - 2, 3, g_confirm_danger ? C_ERR : C_ACCENT);

    gfx_text_center(x, w, y + 22, 1, g_confirm_danger ? C_ERR : C_ACCENT_SOFT, g_confirm_title);
    gfx_text_center(x, w, y + 48, 1, C_TEXT, g_confirm_line1);
    gfx_text_center(x, w, y + 66, 1, C_TEXT_DIM, g_confirm_line2);

    if (g_confirm_choice == 0) {
        if (g_confirm_danger)
            gfx_rect_hgrad(bx0, by, bw, 28, gfx_rgb(185, 42, 54), gfx_rgb(235, 82, 82));
        else
            gfx_rect_hgrad(bx0, by, bw, 28, gfx_rgb(16, 138, 96), gfx_rgb(52, 211, 153));
        gfx_rect_outline(bx0, by, bw, 28, 1, gfx_rgba(255, 225, 225, 210));
        gfx_text_center(bx0, bw, by + 10, 1, C_TEXT, g_confirm_ok_lbl);
    } else {
        gfx_round_rect(bx0, by, bw, 28, gfx_rgba(24, 38, 66, 215));
        gfx_rect_outline(bx0, by, bw, 28, 1, C_BORDER);
        gfx_text_center(bx0, bw, by + 10, 1, C_TEXT_DIM, g_confirm_ok_lbl);
    }

    if (g_confirm_choice == 1) {
        gfx_rect_hgrad(bx1, by, bw, 28, gfx_rgb(24, 112, 232), gfx_rgb(56, 178, 255));
        gfx_rect_outline(bx1, by, bw, 28, 1, gfx_rgba(170, 225, 255, 210));
        gfx_text_center(bx1, bw, by + 10, 1, C_TEXT, g_confirm_no_lbl);
    } else {
        gfx_round_rect(bx1, by, bw, 28, gfx_rgba(24, 38, 66, 215));
        gfx_rect_outline(bx1, by, bw, 28, 1, C_BORDER);
        gfx_text_center(bx1, bw, by + 10, 1, C_TEXT_DIM, g_confirm_no_lbl);
    }

    gfx_text_center(x, w, y + h - 18, 1, C_TEXT_MUTED, "LEFT/RIGHT select   X confirm   O cancel");
}

static void draw_alert_modal(void)
{
    int w = 390, h = 148;
    int x = (gfx_width() - w) / 2;
    int y = (gfx_height() - h) / 2;

    gfx_rect(0, 0, gfx_width(), gfx_height(), gfx_rgba(0, 0, 0, 160));
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT,
              g_alert_is_err ? gfx_rgba(248, 113, 113, 200) : gfx_rgba(52, 211, 153, 200),
              C_SHEEN);
    gfx_rect(x + 1, y + 1, w - 2, 3, g_alert_is_err ? C_ERR : C_OK);

    gfx_text_center(x, w, y + 24, 1, g_alert_is_err ? C_ERR : C_OK, g_alert_title);
    gfx_text_center(x, w, y + 50, 1, C_TEXT, g_alert_msg1);
    if (g_alert_msg2[0])
        gfx_text_center(x, w, y + 68, 1, C_TEXT_DIM, g_alert_msg2);

    gfx_rect_hgrad(x + (w - 130) / 2, y + 96, 130, 26,
                   gfx_rgb(24, 112, 232), gfx_rgb(56, 178, 255));
    gfx_rect_outline(x + (w - 130) / 2, y + 96, 130, 26, 1,
                     gfx_rgba(170, 225, 255, 215));
    gfx_text_center(x + (w - 130) / 2, 130, y + 105, 1, C_TEXT, "OK");
}

static void draw_quit_modal(void)
{
    int w = 360, h = 148;
    int x = (gfx_width() - w) / 2;
    int y = (gfx_height() - h) / 2;
    int bx0 = x + 22, bx1 = x + 190, bw = 148, by = y + 86;

    gfx_rect(0, 0, gfx_width(), gfx_height(), gfx_rgba(0, 0, 0, 155));
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, C_BORDER_BRIGHT, C_SHEEN);
    gfx_rect(x + 1, y + 1, w - 2, 3, C_ACCENT);

    gfx_text_center(x, w, y + 24, 2, C_TEXT, "EXIT");
    gfx_text_center(x, w, y + 52, 1, C_TEXT_DIM, "Return to the PlayStation 2 Browser?");

    if (g_quit_choice == 0) {
        gfx_rect_hgrad(bx0, by, bw, 28, gfx_rgb(185, 48, 58), gfx_rgb(232, 82, 82));
        gfx_rect_outline(bx0, by, bw, 28, 1, gfx_rgba(255, 190, 190, 210));
        gfx_text_center(bx0, bw, by + 10, 1, C_TEXT, "Exit to Browser");
    } else {
        gfx_round_rect(bx0, by, bw, 28, gfx_rgba(24, 38, 66, 210));
        gfx_rect_outline(bx0, by, bw, 28, 1, C_BORDER);
        gfx_text_center(bx0, bw, by + 10, 1, C_TEXT_DIM, "Exit to Browser");
    }

    if (g_quit_choice == 1) {
        gfx_rect_hgrad(bx1, by, bw, 28, gfx_rgb(24, 112, 232), gfx_rgb(56, 178, 255));
        gfx_rect_outline(bx1, by, bw, 28, 1, gfx_rgba(170, 225, 255, 210));
        gfx_text_center(bx1, bw, by + 10, 1, C_TEXT, "Cancel");
    } else {
        gfx_round_rect(bx1, by, bw, 28, gfx_rgba(24, 38, 66, 210));
        gfx_rect_outline(bx1, by, bw, 28, 1, C_BORDER);
        gfx_text_center(bx1, bw, by + 10, 1, C_TEXT_DIM, "Cancel");
    }

    gfx_text_center(x, w, y + h - 18, 1, C_TEXT_MUTED, "LEFT/RIGHT select    X confirm");
}

static void render_progress_frame(void)
{
    int w = 410, h = 134;
    int x = (gfx_width() - w) / 2;
    int y = (gfx_height() - h) / 2;
    int pct = 0;
    char dstr[20], tstr[20], pstr[40];

    render_ui_base(0);

    gfx_rect(0, 0, gfx_width(), gfx_height(), gfx_rgba(0, 0, 0, 165));
    gfx_panel(x, y, w, h, C_GLASS_TOP, C_GLASS_BOT, C_BORDER_BRIGHT, C_SHEEN);
    gfx_rect(x + 1, y + 1, w - 2, 3, C_ACCENT);

    gfx_text_center(x, w, y + 18, 1, C_ACCENT_SOFT, g_prog_title);
    gfx_text_center(x, w, y + 38, 1, C_TEXT, g_prog_phase);
    gfx_text_trunc(x + 24, y + 58, 1, C_TEXT_DIM, g_prog_file, 44);

    /* Progress bar */
    gfx_round_rect(x + 24, y + 78, w - 48, 14, gfx_rgba(16, 28, 52, 235));
    if (g_prog_total > 0) {
        pct = (int)((g_prog_done * 100U) / g_prog_total);
        if (pct > 100) pct = 100;
        {
            int fw = ((w - 52) * pct) / 100;
            if (fw > 0)
                gfx_rect_hgrad(x + 26, y + 80, fw, 10,
                               gfx_rgb(28, 122, 245), gfx_rgb(56, 212, 180));
        }
        format_size(g_prog_done, dstr, sizeof(dstr));
        format_size(g_prog_total, tstr, sizeof(tstr));
        snprintf(pstr, sizeof(pstr), "%s / %s  (%d%%)", dstr, tstr, pct);
        gfx_text_center(x, w, y + 102, 1, C_TEXT_DIM, pstr);
    } else {
        /* Indeterminate animated bar for deletes */
        int bar_w = 90;
        int pos = (g_prog_tick * 12) % (w - 52 - bar_w);
        gfx_rect_hgrad(x + 26 + pos, y + 80, bar_w, 10,
                       gfx_rgb(200, 60, 70), gfx_rgb(248, 120, 120));
        gfx_text_center(x, w, y + 102, 1, C_TEXT_DIM, "Please wait...");
    }

    gfx_end_frame();
}

static void render_ui_base(int draw_overlay)
{
    int h = gfx_height();
    int body_y = 148;
    int body_h = h - body_y - 44;
    int row_h  = 32;
    int vis_rows = (body_h - 28) / row_h;

    if (vis_rows < 5) vis_rows = 5;
    if (g_sel < g_top) g_top = g_sel;
    if (g_sel >= g_top + vis_rows) g_top = g_sel - vis_rows + 1;

    gfx_begin_frame(C_BG_TOP);
    draw_backdrop(g_frame++);

    draw_header();
    draw_card_slot(20,  58, 194, 54, 0);
    draw_card_slot(223, 58, 194, 54, 1);
    draw_usb_card (426, 58, 194, 54);
    draw_toolbar(122);

    draw_save_list(20,  body_y, 392, body_h, vis_rows, row_h);
    draw_inspector(422, body_y, 198, body_h);
    draw_footer();

    if (draw_overlay) {
        if (g_modal == MODAL_ACTIONS)      draw_actions_modal();
        else if (g_modal == MODAL_FILES)   draw_files_modal();
        else if (g_modal == MODAL_CONFIRM) draw_confirm_modal();
        else if (g_modal == MODAL_ALERT)   draw_alert_modal();
        else if (g_modal == MODAL_QUIT)    draw_quit_modal();
        draw_toast();
    }
}

/* ---------------------------------------------------------------------------
 * Action menu builder & transfer dispatcher
 * ------------------------------------------------------------------------- */
static void add_action(int id, const char *label, int danger, int disabled)
{
    ActionItem *it = &g_actions[g_action_count++];
    it->id = id;
    snprintf(it->label, sizeof(it->label), "%s", label);
    it->danger   = danger;
    it->disabled = disabled;
}

static void open_actions_menu(void)
{
    const SaveEntry *e;
    int marked_mc;

    if (g_view_count == 0) return;
    e = &g_saves[g_view_idx[g_sel]];
    g_action_count = 0;
    g_action_sel   = 0;

    if (e->card == SRC_USB) {
        int mc0_ok = (g_cards[0].state == CARD_PS2);
        int mc1_ok = (g_cards[1].state == CARD_PS2);
        add_action(ACT_RESTORE_MC0, "Restore to mc0 (verify)", 0, !mc0_ok);
        add_action(ACT_RESTORE_MC1, "Restore to mc1 (verify)", 0, !mc1_ok);
        add_action(ACT_MOVE_MC0,    "Move to mc0 (safe move)", 0, !mc0_ok);
        add_action(ACT_MOVE_MC1,    "Move to mc1 (safe move)", 0, !mc1_ok);
        add_action(ACT_VIEW_FILES,  "View Files",              0, 0);
        add_action(ACT_DELETE,      "Delete from USB",         1, 0);
    } else {
        int other = (e->card == SRC_MC0) ? 1 : 0;
        int other_ok = (g_cards[other].state == CARD_PS2);
        char copy_lbl[40], all_lbl[40];

        snprintf(copy_lbl, sizeof(copy_lbl), "Copy to mc%d (verify)", other);
        snprintf(all_lbl, sizeof(all_lbl), "Backup ALL on mc%d to USB", e->card);

        add_action(ACT_BACKUP_USB,    "Backup to USB (verify)", 0, !g_usb.connected);
        add_action(ACT_MOVE_USB,      "Move to USB (safe move)",0, !g_usb.connected);
        add_action(ACT_COPY_OTHER_MC, copy_lbl,                 0, !other_ok);

        marked_mc = mc_count_marked(NULL, 1);
        if (marked_mc > 0) {
            char mlbl[40];
            snprintf(mlbl, sizeof(mlbl), "Backup %d Marked to USB", marked_mc);
            add_action(ACT_BACKUP_MARKED, mlbl, 0, !g_usb.connected);
        }
        add_action(ACT_BACKUP_ALL_CARD, all_lbl,    0, !g_usb.connected);
        add_action(ACT_VIEW_FILES,      "View Files", 0, 0);
        add_action(ACT_DELETE,          "Delete from Card", 1, 0);
    }

    g_modal = MODAL_ACTIONS;
}

static void run_single_transfer(int action_id, const SaveEntry *target)
{
    char err[64] = "";
    int rc = XFER_OK;
    int is_move = 0;

    snprintf(g_prog_title, sizeof(g_prog_title), "%s",
             target->title[0] ? target->title : target->name);
    g_prog_done  = 0;
    g_prog_total = target->size_bytes ? target->size_bytes : 1;
    g_prog_tick  = 0;

    switch (action_id) {
        case ACT_BACKUP_USB:
            rc = save_backup_to_usb(target, 1, xfer_progress_cb, err, sizeof(err));
            break;
        case ACT_MOVE_USB:
            is_move = 1;
            rc = save_backup_to_usb(target, 1, xfer_progress_cb, err, sizeof(err));
            break;
        case ACT_COPY_OTHER_MC:
            rc = save_copy_mc_to_mc(target, (target->card == SRC_MC0) ? 1 : 0,
                                    1, xfer_progress_cb, err, sizeof(err));
            break;
        case ACT_RESTORE_MC0:
            rc = save_restore_to_mc(target, 0, 1, xfer_progress_cb, err, sizeof(err));
            break;
        case ACT_RESTORE_MC1:
            rc = save_restore_to_mc(target, 1, 1, xfer_progress_cb, err, sizeof(err));
            break;
        case ACT_MOVE_MC0:
            is_move = 1;
            rc = save_restore_to_mc(target, 0, 1, xfer_progress_cb, err, sizeof(err));
            break;
        case ACT_MOVE_MC1:
            is_move = 1;
            rc = save_restore_to_mc(target, 1, 1, xfer_progress_cb, err, sizeof(err));
            break;
        default:
            return;
    }

    if (rc != XFER_OK) {
        show_alert("TRANSFER FAILED",
                   err[0] ? err : xfer_error_text(rc),
                   is_move ? "Original save was NOT deleted." : "Please check card / USB.",
                   1);
        return;
    }

    if (is_move) {
        /* Stage 5 safety gate: ask user AFTER 100% byte verification! */
        g_pending_save = *target;
        show_confirm(CONFIRM_MOVE_DELETE_ORIG,
                     "VERIFIED OK - DELETE ORIGINAL?",
                     "All bytes matched 100% at destination.",
                     target->name,
                     "Delete Original", "Keep Both", 1);
        return;
    }

    mc_rescan();
    rebuild_view(1);
    show_alert("TRANSFER COMPLETE",
               "Copied and verified byte-for-byte!",
               target->name, 0);
}

static SaveEntry g_batch[MAX_SAVES];

static void run_batch_backup(int only_marked, int card_port)
{
    int bcount = 0, ok_count = 0, fail_count = 0, i;
    char err[64] = "", s1[64], s2[64];

    for (i = 0; i < g_save_count && bcount < MAX_SAVES; i++) {
        if (g_saves[i].card == SRC_USB) continue;
        if (only_marked && !g_saves[i].marked) continue;
        if (!only_marked && g_saves[i].card != card_port) continue;
        g_batch[bcount++] = g_saves[i];
    }

    if (bcount == 0) {
        show_alert("NOTHING TO BACKUP", "No saves matched this batch.", "", 1);
        return;
    }

    for (i = 0; i < bcount; i++) {
        snprintf(g_prog_title, sizeof(g_prog_title), "[%d/%d] %s",
                 i + 1, bcount, g_batch[i].name);
        g_prog_done  = 0;
        g_prog_total = g_batch[i].size_bytes ? g_batch[i].size_bytes : 1;
        g_prog_tick  = 0;
        if (save_backup_to_usb(&g_batch[i], 1, xfer_progress_cb, err, sizeof(err)) == XFER_OK)
            ok_count++;
        else
            fail_count++;
    }

    if (only_marked) mc_clear_marks();
    mc_rescan();
    rebuild_view(1);

    snprintf(s1, sizeof(s1), "%d of %d saves backed up & verified.", ok_count, bcount);
    if (fail_count > 0)
        snprintf(s2, sizeof(s2), "%d failed (%s)", fail_count, err);
    else
        snprintf(s2, sizeof(s2), "Saved to mass0:/PS2SAVES/");

    show_alert(fail_count > 0 ? "BATCH FINISHED WITH ERRORS" : "BATCH BACKUP COMPLETE",
               s1, s2, fail_count > 0);
}

static void trigger_action(const ActionItem *it)
{
    const SaveEntry *e;
    int dst_exists = 0;

    if (it->disabled) {
        show_toast("Unavailable - check card or USB");
        return;
    }
    if (g_view_count == 0) return;
    e = &g_saves[g_view_idx[g_sel]];

    switch (it->id) {
        case ACT_VIEW_FILES:
            g_modal_file_count = mc_list_save_files(e, g_modal_files, MAX_SAVE_FILES);
            g_modal_file_top   = 0;
            g_modal            = MODAL_FILES;
            break;

        case ACT_DELETE:
            g_pending_save = *e;
            show_confirm(CONFIRM_DELETE_SAVE,
                         "DELETE SAVE PERMANENTLY?",
                         e->title[0] ? e->title : e->name,
                         e->name,
                         "Delete", "Cancel", 1);
            break;

        case ACT_BACKUP_MARKED:
            run_batch_backup(1, 0);
            break;

        case ACT_BACKUP_ALL_CARD:
            run_batch_backup(0, e->card);
            break;

        case ACT_BACKUP_USB:
        case ACT_MOVE_USB:
            dst_exists = usb_backup_exists(e->name);
            if (dst_exists) {
                g_pending_save   = *e;
                g_confirm_action = it->id;
                show_confirm(CONFIRM_OVERWRITE_EXEC,
                             "OVERWRITE USB BACKUP?",
                             "A backup with this ID exists on USB.",
                             e->name,
                             "Overwrite", "Cancel", 1);
            } else {
                run_single_transfer(it->id, e);
            }
            break;

        case ACT_COPY_OTHER_MC: {
            int other = (e->card == SRC_MC0) ? 1 : 0;
            if (mc_save_exists(other, e->name)) {
                g_pending_save   = *e;
                g_confirm_action = it->id;
                show_confirm(CONFIRM_OVERWRITE_EXEC,
                             "OVERWRITE ON TARGET CARD?",
                             "This save already exists on target.",
                             e->name,
                             "Overwrite", "Cancel", 1);
            } else {
                run_single_transfer(it->id, e);
            }
            break;
        }

        case ACT_RESTORE_MC0:
        case ACT_MOVE_MC0:
            if (mc_save_exists(0, e->name)) {
                g_pending_save   = *e;
                g_confirm_action = it->id;
                show_confirm(CONFIRM_OVERWRITE_EXEC,
                             "OVERWRITE SAVE ON mc0?",
                             "Existing mc0 save will be replaced.",
                             e->name,
                             "Overwrite", "Cancel", 1);
            } else {
                run_single_transfer(it->id, e);
            }
            break;

        case ACT_RESTORE_MC1:
        case ACT_MOVE_MC1:
            if (mc_save_exists(1, e->name)) {
                g_pending_save   = *e;
                g_confirm_action = it->id;
                show_confirm(CONFIRM_OVERWRITE_EXEC,
                             "OVERWRITE SAVE ON mc1?",
                             "Existing mc1 save will be replaced.",
                             e->name,
                             "Overwrite", "Cancel", 1);
            } else {
                run_single_transfer(it->id, e);
            }
            break;

        default:
            break;
    }
}

/* ---------------------------------------------------------------------------
 * Entry point
 * ------------------------------------------------------------------------- */
int main(void)
{
    int tries, state;
    char msg[64];

    gfx_init();
    render_boot_screen("Resetting IOP & loading drivers...", 6);

    if (mc_init_system(boot_status_cb) < 0)
        render_boot_screen("WARNING: Core module load failed", 100);

    padInit(0);
    padPortOpen(0, 0, padBuf);

    render_boot_screen("Waiting for DualShock controller...", 88);
    tries = 0;
    do {
        state = padGetState(0, 0);
        graph_wait_vsync();
    } while (state != PAD_STATE_STABLE &&
             state != PAD_STATE_FINDCTP1 && ++tries < 90);

    /* Brief settle window for real PS2 USB sticks to enumerate */
    render_boot_screen("Detecting mc0 / mc1 / mass0 USB...", 94);
    {
        int w;
        for (w = 0; w < 30; w++) {
            if (usb_detect()) break;
            graph_wait_vsync();
        }
    }

    mc_rescan();
    rebuild_view(0);
    g_cursor_y = 0;

    if (g_usb.connected)
        snprintf(msg, sizeof(msg), "%d saves | USB ready", g_save_count);
    else
        snprintf(msg, sizeof(msg), "%d saves loaded", g_save_count);
    show_toast(msg);

    for (;;) {
        u32 b;

        render_ui_base(1);
        gfx_end_frame();
        if (g_toast_timer > 0) g_toast_timer--;

        b = pad_poll();
        if (!b) continue;

        /* Modal input routing */
        if (g_modal == MODAL_QUIT) {
            if (b & (PAD_LEFT | PAD_UP))   g_quit_choice = 0;
            if (b & (PAD_RIGHT | PAD_DOWN)) g_quit_choice = 1;
            if (b & (PAD_CIRCLE | PAD_START)) g_modal = MODAL_NONE;
            if (b & PAD_CROSS) {
                if (g_quit_choice == 0) sys_exit_to_osdsys();
                else g_modal = MODAL_NONE;
            }
            continue;
        }

        if (g_modal == MODAL_ALERT) {
            if (b & (PAD_CROSS | PAD_CIRCLE | PAD_START))
                g_modal = MODAL_NONE;
            continue;
        }

        if (g_modal == MODAL_CONFIRM) {
            if (b & (PAD_LEFT | PAD_UP))   g_confirm_choice = 0;
            if (b & (PAD_RIGHT | PAD_DOWN)) g_confirm_choice = 1;
            if (b & (PAD_CIRCLE | PAD_START)) {
                if (g_confirm_kind == CONFIRM_MOVE_DELETE_ORIG) {
                    mc_rescan();
                    rebuild_view(1);
                    show_toast("Kept both copies");
                }
                g_modal = MODAL_NONE;
            }
            if (b & PAD_CROSS) {
                if (g_confirm_choice == 1) {
                    if (g_confirm_kind == CONFIRM_MOVE_DELETE_ORIG) {
                        mc_rescan();
                        rebuild_view(1);
                        show_toast("Kept both copies");
                    }
                    g_modal = MODAL_NONE;
                } else {
                    if (g_confirm_kind == CONFIRM_OVERWRITE_EXEC) {
                        run_single_transfer(g_confirm_action, &g_pending_save);
                    } else if (g_confirm_kind == CONFIRM_DELETE_SAVE ||
                               g_confirm_kind == CONFIRM_MOVE_DELETE_ORIG) {
                        char err[64] = "";
                        int rc;
                        snprintf(g_prog_title, sizeof(g_prog_title), "Deleting %s", g_pending_save.name);
                        g_prog_done  = 0;
                        g_prog_total = 0;
                        g_prog_tick  = 0;
                        rc = save_delete(&g_pending_save, xfer_progress_cb, err, sizeof(err));
                        mc_rescan();
                        rebuild_view(0);
                        if (rc == XFER_OK)
                            show_alert(g_confirm_kind == CONFIRM_MOVE_DELETE_ORIG ? "MOVE COMPLETE" : "DELETED",
                                       g_confirm_kind == CONFIRM_MOVE_DELETE_ORIG
                                           ? "Moved, verified & original removed."
                                           : "Save deleted successfully.",
                                       g_pending_save.name, 0);
                        else
                            show_alert("DELETE FAILED", err, g_pending_save.name, 1);
                    }
                }
            }
            continue;
        }

        if (g_modal == MODAL_ACTIONS) {
            if ((b & PAD_UP) && g_action_sel > 0)
                g_action_sel--;
            if ((b & PAD_DOWN) && g_action_sel < g_action_count - 1)
                g_action_sel++;
            if (b & (PAD_CIRCLE | PAD_START))
                g_modal = MODAL_NONE;
            if (b & PAD_CROSS)
                trigger_action(&g_actions[g_action_sel]);
            continue;
        }

        if (g_modal == MODAL_FILES) {
            if ((b & PAD_UP) && g_modal_file_top > 0)
                g_modal_file_top--;
            if ((b & PAD_DOWN) && g_modal_file_top + 11 < g_modal_file_count)
                g_modal_file_top++;
            if (b & (PAD_CROSS | PAD_CIRCLE | PAD_TRIANGLE | PAD_START))
                g_modal = MODAL_NONE;
            continue;
        }

        /* Main browser controls */
        if ((b & PAD_UP) && g_sel > 0)
            g_sel--;
        if ((b & PAD_DOWN) && g_sel < g_view_count - 1)
            g_sel++;

        if (b & PAD_L1) {
            g_filter = (g_filter + FILTER_COUNT - 1) % FILTER_COUNT;
            rebuild_view(0);
            g_cursor_y = 0;
            snprintf(msg, sizeof(msg), "Filter: %s", filter_mode_name(g_filter));
            show_toast(msg);
        }
        if (b & PAD_R1) {
            g_filter = (g_filter + 1) % FILTER_COUNT;
            rebuild_view(0);
            g_cursor_y = 0;
            snprintf(msg, sizeof(msg), "Filter: %s", filter_mode_name(g_filter));
            show_toast(msg);
        }

        if (b & PAD_SELECT) {
            g_sort = (g_sort + 1) % SORT_COUNT;
            rebuild_view(1);
            snprintf(msg, sizeof(msg), "Sort: %s", sort_mode_name(g_sort));
            show_toast(msg);
        }

        if ((b & PAD_SQUARE) && g_view_count > 0) {
            SaveEntry *e = &g_saves[g_view_idx[g_sel]];
            u32 mbytes = 0;
            int mc;
            e->marked ^= 1;
            mc = mc_count_marked(&mbytes, 0);
            if (mc > 0) {
                char msz[20];
                format_size(mbytes, msz, sizeof(msz));
                snprintf(msg, sizeof(msg), "Marked %d (%s)", mc, msz);
            } else {
                snprintf(msg, sizeof(msg), "Marks cleared");
            }
            show_toast(msg);
        }

        if ((b & PAD_TRIANGLE) && g_view_count > 0) {
            const SaveEntry *e = &g_saves[g_view_idx[g_sel]];
            g_modal_file_count = mc_list_save_files(e, g_modal_files, MAX_SAVE_FILES);
            g_modal_file_top   = 0;
            g_modal            = MODAL_FILES;
        }

        if (b & PAD_CIRCLE) {
            mc_rescan();
            rebuild_view(1);
            if (g_usb.connected)
                snprintf(msg, sizeof(msg), "Scanned %d saves | USB OK", g_save_count);
            else
                snprintf(msg, sizeof(msg), "Scanned %d saves | No USB", g_save_count);
            show_toast(msg);
        }

        if (b & PAD_CROSS)
            open_actions_menu();

        if (b & PAD_START) {
            g_quit_choice = 1;
            g_modal = MODAL_QUIT;
        }
    }

    return 0;
}
