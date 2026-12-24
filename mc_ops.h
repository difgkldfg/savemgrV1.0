/*
 * mc_ops.h - PlayStation 2 Memory Card scanning, icon.sys parsing & IOP init
 */
#ifndef SAVEMGR_MC_OPS_H
#define SAVEMGR_MC_OPS_H

#include <tamtypes.h>
#include "gfx.h"

#define MAX_SAVES      256
#define MAX_DEPTH      4
#define MAX_SAVE_FILES 64
#define DIR_ENTRIES    128

/* Storage source identifiers */
enum {
    SRC_MC0 = 0,
    SRC_MC1 = 1,
    SRC_USB = 2
};

/* Memory card slot states */
enum {
    CARD_NONE = 0,
    CARD_PS2,
    CARD_PS1,
    CARD_UNFORMATTED,
    CARD_ERROR
};

/* Filter tabs */
enum {
    FILTER_ALL = 0,
    FILTER_MC0,
    FILTER_MC1,
    FILTER_USB,
    FILTER_COUNT
};

/* Sort modes */
enum {
    SORT_NAME = 0,
    SORT_SIZE,
    SORT_DATE,
    SORT_SLOT,
    SORT_COUNT
};

typedef struct {
    u16 year;
    u8  month;
    u8  day;
    u8  hour;
    u8  min;
    u8  sec;
} SaveDate;

typedef struct {
    int      card;             /* SRC_MC0 (0), SRC_MC1 (1), or SRC_USB (2) */
    char     name[64];         /* Folder name on memory card / mass0:/PS2SAVES/ */
    char     title[64];        /* Combined human-readable title (from icon.sys) */
    char     title_l1[40];     /* Line 1 of icon.sys title */
    char     title_l2[40];     /* Line 2 of icon.sys title */
    char     icon_name[64];    /* 3D icon filename from icon.sys */
    char     region[8];        /* "PAL", "NTSC-U", "NTSC-J", "SYS", or "" */
    u32      size_bytes;       /* Total recursive size of all files */
    int      file_count;       /* Number of files inside folder */
    int      has_icon_sys;     /* 1 if icon.sys parsed successfully */
    int      has_meta;         /* 1 if _savemgr.meta exists (USB backups) */
    int      marked;           /* Multi-select toggle for batch backup */
    GfxColor bg_tl, bg_tr;     /* icon.sys 4-corner gradient swatch */
    GfxColor bg_bl, bg_br;
    SaveDate created;
    SaveDate modified;
} SaveEntry;

typedef struct {
    char     name[64];
    u32      size_bytes;
    int      is_dir;
    SaveDate modified;
} SaveFileInfo;

typedef struct {
    int state;                 /* CARD_* enum */
    int free_kb;               /* Free space in KB (1 cluster = 1 KB on PS2 MC) */
    int total_kb;              /* Estimated total usable KB (8192 for standard 8MB) */
    int save_count;            /* Number of saves detected on this card */
    u32 used_bytes;            /* Sum of save sizes scanned on this card */
} CardInfo;

typedef void (*ModuleStatusCb)(const char *name, const char *status, int ok);

/* Global state exposed to UI */
extern SaveEntry g_saves[MAX_SAVES];
extern int       g_save_count;
extern CardInfo  g_cards[2];

/* System / IOP setup */
int  mc_init_system(ModuleStatusCb cb);
void sys_exit_to_osdsys(void);

/* Shared icon.sys / region helpers (reused by USB scanner) */
void save_parse_icon_sys_buf(const u8 *buf, int len, SaveEntry *e);
void save_set_default_swatch(SaveEntry *e);
void save_detect_region(SaveEntry *e);

/* Scanning & queries */
void mc_rescan(void);
void mc_rescan_only(void);
int  mc_get_free_kb(int port);
void mc_sort_saves(int sort_mode);
int  mc_build_view(int filter_mode, int *out_indices, int max_out);
int  mc_list_save_files(const SaveEntry *save, SaveFileInfo *out_files, int max_files);
int  mc_count_marked(u32 *out_bytes, int only_mc);
void mc_clear_marks(void);

/* Low-level MC wait helper (shared with usb_ops.c) */
int  mc_sync_wait(void);

/* Formatting helpers */
void format_size(u32 bytes, char *out, int out_sz);
void format_date(const SaveDate *d, char *out, int out_sz);
const char *sort_mode_name(int mode);
const char *filter_mode_name(int mode);
const char *source_name(int src);

#endif /* SAVEMGR_MC_OPS_H */
