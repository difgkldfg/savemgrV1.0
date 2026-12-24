/*
 * usb_ops.c - Stage 2-5 engine for SAVEMGR.ELF
 *
 * Implements:
 *   - Stage 2: USB detection on mass0: (bdm + bdmfs_fatfs + usbd + usbmass_bd)
 *   - Stage 3: Backup mc0:/mc1: -> mass0:/PS2SAVES/<save>/ (+ _savemgr.meta)
 *   - Stage 4: Restore mass0:/PS2SAVES/<save>/ -> mc0:/mc1:
 *              (free-space check + exact attributes/timestamps via mcSetFileInfo)
 *   - Stage 5: Byte-by-byte verify + safe Move (caller confirms delete original)
 *   - Bonus:   Direct mc0 <-> mc1 copy + safe recursive Delete on MC or USB
 */
#include "usb_ops.h"

#include <fileXio_rpc.h>
#include <iox_stat.h>
#include <io_common.h>
#include <libmc.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>

#define COPY_CHUNK_SZ  65536
#define META_MAGIC     "SMGM"
#define META_VERSION   1
#define META_MAX_ITEMS 192

/* mcSetFileInfo flags */
#define MC_SFI_CREATE  0x01
#define MC_SFI_MODIFY  0x02
#define MC_SFI_ATTR    0x04
#define MC_SFI_ALL     (MC_SFI_CREATE | MC_SFI_MODIFY | MC_SFI_ATTR)

/* Sidecar metadata record saved inside mass0:/PS2SAVES/<folder>/_savemgr.meta */
typedef struct {
    char            rel_path[128]; /* "" for root save folder, else "sub/file" */
    u16             attr;
    u16             reserved;
    sceMcStDateTime created;
    sceMcStDateTime modified;
} MetaRecord;

typedef struct {
    char       magic[4];
    u32        version;
    u32        count;
    MetaRecord items[META_MAX_ITEMS];
} MetaTable;

UsbInfo g_usb;

/* DMA-aligned scratch buffers (separate from mc_ops.c to avoid recursion clobber) */
static u8             copy_buf[COPY_CHUNK_SZ] __attribute__((aligned(64)));
static u8             ver_buf[COPY_CHUNK_SZ]  __attribute__((aligned(64)));
static u8             u_icon_buf[964]         __attribute__((aligned(64)));
static sceMcTblGetDir u_dirbuf[MAX_DEPTH + 1][DIR_ENTRIES] __attribute__((aligned(64)));
static sceMcTblGetDir sfi_buf __attribute__((aligned(64)));
static MetaTable      g_meta;
static char           g_usb_folders[MAX_SAVES][64];
static SaveDate       g_usb_mtimes[MAX_SAVES];
static char           g_rec_names[MAX_DEPTH + 1][DIR_ENTRIES][64];
static u8             g_rec_isdir[MAX_DEPTH + 1][DIR_ENTRIES];

/* ---------------------------------------------------------------------------
 * Generic path / stat helpers
 * ------------------------------------------------------------------------- */
static void usb_date_from_stat(SaveDate *dst, const unsigned char *mtime)
{
    /* PS2 iox_stat_t timestamp layout: [0]=resv,[1]=sec,[2]=min,[3]=hour,[4]=day,[5]=month,[6]=yr_lo,[7]=yr_hi */
    dst->sec   = mtime[1];
    dst->min   = mtime[2];
    dst->hour  = mtime[3];
    dst->day   = mtime[4];
    dst->month = mtime[5];
    dst->year  = (u16)mtime[6] | ((u16)mtime[7] << 8);
}

static void join_path(char *out, int out_sz, const char *base, const char *name)
{
    int blen = (int)strlen(base);
    if (blen > 0 && base[blen - 1] == '/')
        snprintf(out, (size_t)out_sz, "%s%s", base, name);
    else
        snprintf(out, (size_t)out_sz, "%s/%s", base, name);
}

static void join_rel(char *out, int out_sz, const char *rel, const char *name)
{
    if (!rel || !rel[0])
        snprintf(out, (size_t)out_sz, "%s", name);
    else
        snprintf(out, (size_t)out_sz, "%s/%s", rel, name);
}

static int usb_dir_exists(const char *path)
{
    int fd = fileXioDopen(path);
    if (fd >= 0) {
        fileXioDclose(fd);
        return 1;
    }
    return 0;
}

static int usb_ensure_dir(const char *path)
{
    if (usb_dir_exists(path))
        return 0;
    if (fileXioMkdir(path, 0777) >= 0)
        return 0;
    return usb_dir_exists(path) ? 0 : -1;
}

static int mc_dir_exists(int port, const char *path)
{
    char pat[256];
    int n;
    snprintf(pat, sizeof(pat), "%s/*", path);
    mcGetDir(port, 0, pat, 0, 1, u_dirbuf[MAX_DEPTH]);
    n = mc_sync_wait();
    return (n >= 0) ? 1 : 0;
}

static int mc_ensure_dir(int port, const char *path)
{
    int r;
    if (mc_dir_exists(port, path))
        return 0;
    mcMkDir(port, 0, path);
    r = mc_sync_wait();
    if (r >= 0)
        return 0;
    return mc_dir_exists(port, path) ? 0 : -1;
}

static int is_meta_file(const char *name)
{
    return strcmp(name, META_FILENAME) == 0;
}

/* ---------------------------------------------------------------------------
 * Sidecar metadata helpers (_savemgr.meta)
 * ------------------------------------------------------------------------- */
static void meta_reset(void)
{
    memset(&g_meta, 0, sizeof(g_meta));
    memcpy(g_meta.magic, META_MAGIC, 4);
    g_meta.version = META_VERSION;
}

static void meta_add(const char *rel_path, const sceMcTblGetDir *t)
{
    MetaRecord *m;
    if (g_meta.count >= META_MAX_ITEMS)
        return;
    m = &g_meta.items[g_meta.count++];
    snprintf(m->rel_path, sizeof(m->rel_path), "%s", rel_path ? rel_path : "");
    m->attr     = t->AttrFile;
    m->reserved = 0;
    m->created  = t->_Create;
    m->modified = t->_Modify;
}

static const MetaRecord *meta_find(const char *rel_path)
{
    u32 i;
    const char *target = rel_path ? rel_path : "";
    for (i = 0; i < g_meta.count; i++) {
        if (strcmp(g_meta.items[i].rel_path, target) == 0)
            return &g_meta.items[i];
    }
    return NULL;
}

static void meta_save_usb(const char *usb_save_dir)
{
    char path[256];
    int fd, total, written = 0;

    if (g_meta.count == 0)
        return;

    join_path(path, sizeof(path), usb_save_dir, META_FILENAME);
    fd = fileXioOpen(path, FIO_O_WRONLY | FIO_O_CREAT | FIO_O_TRUNC, 0666);
    if (fd < 0)
        return;

    total = (int)(offsetof(MetaTable, items) + g_meta.count * sizeof(MetaRecord));
    while (written < total) {
        int w = fileXioWrite(fd, ((const u8 *)&g_meta) + written, total - written);
        if (w <= 0) break;
        written += w;
    }
    fileXioClose(fd);
}

static void meta_load_usb(const char *usb_save_dir)
{
    char path[256];
    int fd, rd;

    meta_reset();
    join_path(path, sizeof(path), usb_save_dir, META_FILENAME);
    fd = fileXioOpen(path, FIO_O_RDONLY, 0);
    if (fd < 0)
        return;

    rd = fileXioRead(fd, &g_meta, (int)sizeof(g_meta));
    fileXioClose(fd);

    if (rd < 12 || memcmp(g_meta.magic, META_MAGIC, 4) != 0 ||
        g_meta.version != META_VERSION || g_meta.count > META_MAX_ITEMS) {
        meta_reset();
    }
}

static void apply_mc_meta(int port, const char *mc_path, const char *rel_path, int is_dir)
{
    const MetaRecord *m = meta_find(rel_path);
    memset(&sfi_buf, 0, sizeof(sfi_buf));

    if (m) {
        sfi_buf.AttrFile = m->attr;
        sfi_buf._Create  = m->created;
        sfi_buf._Modify  = m->modified;
        mcSetFileInfo(port, 0, mc_path, &sfi_buf, MC_SFI_ALL);
        mc_sync_wait();
    } else if (!is_dir) {
        /* Default safe PS2 save file flags if no _savemgr.meta was present */
        sfi_buf.AttrFile = (u16)(MC_ATTR_READABLE | MC_ATTR_WRITEABLE |
                                 MC_ATTR_EXECUTABLE | MC_ATTR_FILE | MC_ATTR_EXISTS);
        mcSetFileInfo(port, 0, mc_path, &sfi_buf, MC_SFI_ATTR);
        mc_sync_wait();
    }
}

/* ---------------------------------------------------------------------------
 * Stage 2: USB detection & backup browsing
 * ------------------------------------------------------------------------- */
int usb_detect(void)
{
    int fd;
    g_usb.connected     = 0;
    g_usb.has_backupdir = 0;

    fd = fileXioDopen(USB_ROOT_DIR);
    if (fd >= 0) {
        fileXioDclose(fd);
        g_usb.connected = 1;
        g_usb.has_backupdir = usb_dir_exists(USB_BACKUP_DIR);
        return 1;
    }
    return 0;
}

static void usb_parse_icon_sys(const char *save_dir, SaveEntry *e)
{
    char path[256];
    int fd, rd;

    save_set_default_swatch(e);
    e->has_icon_sys = 0;

    join_path(path, sizeof(path), save_dir, "icon.sys");
    fd = fileXioOpen(path, FIO_O_RDONLY, 0);
    if (fd < 0)
        return;

    memset(u_icon_buf, 0, sizeof(u_icon_buf));
    rd = fileXioRead(fd, u_icon_buf, (int)sizeof(u_icon_buf));
    fileXioClose(fd);

    save_parse_icon_sys_buf(u_icon_buf, rd, e);
}

static u32 usb_calc_dir_size(const char *path, int depth, int *count, int *has_meta)
{
    int  subcount = 0, i;
    int  fd;
    u32  total = 0;
    iox_dirent_t de;

    if (depth >= MAX_DEPTH)
        return 0;

    fd = fileXioDopen(path);
    if (fd < 0)
        return 0;

    while (fileXioDread(fd, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, ".."))
            continue;
        if (FIO_S_ISDIR(de.stat.mode)) {
            if (subcount < DIR_ENTRIES)
                snprintf(g_rec_names[depth][subcount++], 64, "%s", de.name);
        } else {
            if (is_meta_file(de.name)) {
                if (has_meta) *has_meta = 1;
                continue;
            }
            total += (u32)de.stat.size;
            if (count) (*count)++;
        }
    }
    fileXioDclose(fd);

    /* Recurse after closing parent directory handle */
    for (i = 0; i < subcount; i++) {
        char sub[256];
        join_path(sub, sizeof(sub), path, g_rec_names[depth][i]);
        total += usb_calc_dir_size(sub, depth + 1, count, has_meta);
    }

    return total;
}

void usb_scan(void)
{
    int fcount = 0, i, fd;
    iox_dirent_t de;

    memset(&g_usb, 0, sizeof(g_usb));
    if (!usb_detect())
        return;

    if (!g_usb.has_backupdir)
        return;

    fd = fileXioDopen(USB_BACKUP_DIR);
    if (fd < 0)
        return;

    while (fileXioDread(fd, &de) > 0 && fcount < MAX_SAVES) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, ".."))
            continue;
        if (!FIO_S_ISDIR(de.stat.mode))
            continue;
        snprintf(g_usb_folders[fcount], 64, "%s", de.name);
        usb_date_from_stat(&g_usb_mtimes[fcount], de.stat.mtime);
        fcount++;
    }
    fileXioDclose(fd);

    for (i = 0; i < fcount && g_save_count < MAX_SAVES; i++) {
        char full[256];
        SaveEntry *e = &g_saves[g_save_count];

        memset(e, 0, sizeof(*e));
        e->card = SRC_USB;
        snprintf(e->name, sizeof(e->name), "%s", g_usb_folders[i]);
        e->modified = g_usb_mtimes[i];
        e->created  = g_usb_mtimes[i];

        join_path(full, sizeof(full), USB_BACKUP_DIR, e->name);
        e->size_bytes = usb_calc_dir_size(full, 0, &e->file_count, &e->has_meta);
        save_detect_region(e);
        usb_parse_icon_sys(full, e);

        g_usb.save_count++;
        g_usb.total_bytes += e->size_bytes;
        g_save_count++;
    }
}

int usb_list_save_files(const SaveEntry *save, SaveFileInfo *out_files, int max_files)
{
    char full[256];
    iox_dirent_t de;
    int fd, count = 0;

    if (!save || !out_files || max_files <= 0)
        return 0;

    join_path(full, sizeof(full), USB_BACKUP_DIR, save->name);
    fd = fileXioDopen(full);
    if (fd < 0)
        return 0;

    while (fileXioDread(fd, &de) > 0 && count < max_files) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, ".."))
            continue;
        if (is_meta_file(de.name))
            continue;
        snprintf(out_files[count].name, sizeof(out_files[count].name), "%s", de.name);
        out_files[count].size_bytes = (u32)de.stat.size;
        out_files[count].is_dir     = FIO_S_ISDIR(de.stat.mode) ? 1 : 0;
        usb_date_from_stat(&out_files[count].modified, de.stat.mtime);
        count++;
    }
    fileXioDclose(fd);
    return count;
}

int usb_backup_exists(const char *folder_name)
{
    char full[256];
    if (!g_usb.connected)
        return 0;
    join_path(full, sizeof(full), USB_BACKUP_DIR, folder_name);
    return usb_dir_exists(full);
}

int mc_save_exists(int port, const char *folder_name)
{
    char full[256];
    if (g_cards[port].state != CARD_PS2)
        return 0;
    snprintf(full, sizeof(full), "/%s", folder_name);
    return mc_dir_exists(port, full);
}

/* ---------------------------------------------------------------------------
 * Generic file copy / verify primitives (MC <-> USB, MC <-> MC)
 * ------------------------------------------------------------------------- */
typedef struct {
    const char    *phase;
    u32            done;
    u32            total;
    XferProgressCb cb;
} XferCtx;

static int copy_mc_to_usb_file(int port, const char *mc_path, const char *usb_path,
                               const char *display_name, XferCtx *ctx)
{
    int sfd, dfd, rd;

    mcOpen(port, 0, mc_path, FIO_O_RDONLY);
    sfd = mc_sync_wait();
    if (sfd < 0) return XFER_ERR_OPEN_SRC;

    dfd = fileXioOpen(usb_path, FIO_O_WRONLY | FIO_O_CREAT | FIO_O_TRUNC, 0666);
    if (dfd < 0) {
        mcClose(sfd); mc_sync_wait();
        return XFER_ERR_OPEN_DST;
    }

    for (;;) {
        int written = 0;
        mcRead(sfd, copy_buf, COPY_CHUNK_SZ);
        rd = mc_sync_wait();
        if (rd < 0) {
            fileXioClose(dfd);
            mcClose(sfd); mc_sync_wait();
            return XFER_ERR_IO;
        }
        if (rd == 0) break;

        while (written < rd) {
            int w = fileXioWrite(dfd, copy_buf + written, rd - written);
            if (w <= 0) {
                fileXioClose(dfd);
                mcClose(sfd); mc_sync_wait();
                return XFER_ERR_IO;
            }
            written += w;
        }
        ctx->done += (u32)rd;
        if (ctx->cb) ctx->cb(ctx->phase, display_name, ctx->done, ctx->total);
    }

    fileXioClose(dfd);
    mcClose(sfd); mc_sync_wait();
    return XFER_OK;
}

static int verify_mc_vs_usb_file(int port, const char *mc_path, const char *usb_path,
                                  const char *display_name, XferCtx *ctx)
{
    int sfd, dfd, r1, r2;
    int rc = XFER_OK;

    mcOpen(port, 0, mc_path, FIO_O_RDONLY);
    sfd = mc_sync_wait();
    if (sfd < 0) return XFER_ERR_VERIFY;

    dfd = fileXioOpen(usb_path, FIO_O_RDONLY, 0);
    if (dfd < 0) {
        mcClose(sfd); mc_sync_wait();
        return XFER_ERR_VERIFY;
    }

    for (;;) {
        mcRead(sfd, copy_buf, COPY_CHUNK_SZ);
        r1 = mc_sync_wait();
        r2 = fileXioRead(dfd, ver_buf, COPY_CHUNK_SZ);

        if (r1 < 0 || r2 < 0 || r1 != r2) {
            rc = XFER_ERR_VERIFY;
            break;
        }
        if (r1 == 0) break;
        if (memcmp(copy_buf, ver_buf, (size_t)r1) != 0) {
            rc = XFER_ERR_VERIFY;
            break;
        }
        ctx->done += (u32)r1;
        if (ctx->cb) ctx->cb(ctx->phase, display_name, ctx->done, ctx->total);
    }

    fileXioClose(dfd);
    mcClose(sfd); mc_sync_wait();
    return rc;
}

static int copy_usb_to_mc_file(const char *usb_path, int dst_port, const char *mc_path,
                               const char *display_name, XferCtx *ctx)
{
    int sfd, dfd, rd;

    sfd = fileXioOpen(usb_path, FIO_O_RDONLY, 0);
    if (sfd < 0) return XFER_ERR_OPEN_SRC;

    mcOpen(dst_port, 0, mc_path, FIO_O_WRONLY | FIO_O_CREAT | FIO_O_TRUNC);
    dfd = mc_sync_wait();
    if (dfd < 0) {
        fileXioClose(sfd);
        return XFER_ERR_OPEN_DST;
    }

    for (;;) {
        int written = 0;
        rd = fileXioRead(sfd, copy_buf, COPY_CHUNK_SZ);
        if (rd < 0) {
            mcClose(dfd); mc_sync_wait();
            fileXioClose(sfd);
            return XFER_ERR_IO;
        }
        if (rd == 0) break;

        while (written < rd) {
            int w;
            mcWrite(dfd, copy_buf + written, rd - written);
            w = mc_sync_wait();
            if (w <= 0) {
                mcClose(dfd); mc_sync_wait();
                fileXioClose(sfd);
                return XFER_ERR_IO;
            }
            written += w;
        }
        ctx->done += (u32)rd;
        if (ctx->cb) ctx->cb(ctx->phase, display_name, ctx->done, ctx->total);
    }

    mcClose(dfd); mc_sync_wait();
    fileXioClose(sfd);
    return XFER_OK;
}

static int copy_mc_to_mc_file(int src_port, const char *src_path,
                              int dst_port, const char *dst_path,
                              const char *display_name, XferCtx *ctx)
{
    int sfd, dfd, rd;

    mcOpen(src_port, 0, src_path, FIO_O_RDONLY);
    sfd = mc_sync_wait();
    if (sfd < 0) return XFER_ERR_OPEN_SRC;

    mcOpen(dst_port, 0, dst_path, FIO_O_WRONLY | FIO_O_CREAT | FIO_O_TRUNC);
    dfd = mc_sync_wait();
    if (dfd < 0) {
        mcClose(sfd); mc_sync_wait();
        return XFER_ERR_OPEN_DST;
    }

    for (;;) {
        int written = 0;
        mcRead(sfd, copy_buf, COPY_CHUNK_SZ);
        rd = mc_sync_wait();
        if (rd < 0) {
            mcClose(dfd); mc_sync_wait();
            mcClose(sfd); mc_sync_wait();
            return XFER_ERR_IO;
        }
        if (rd == 0) break;

        while (written < rd) {
            int w;
            mcWrite(dfd, copy_buf + written, rd - written);
            w = mc_sync_wait();
            if (w <= 0) {
                mcClose(dfd); mc_sync_wait();
                mcClose(sfd); mc_sync_wait();
                return XFER_ERR_IO;
            }
            written += w;
        }
        ctx->done += (u32)rd;
        if (ctx->cb) ctx->cb(ctx->phase, display_name, ctx->done, ctx->total);
    }

    mcClose(dfd); mc_sync_wait();
    mcClose(sfd); mc_sync_wait();
    return XFER_OK;
}

static int verify_mc_vs_mc_file(int src_port, const char *src_path,
                                 int dst_port, const char *dst_path,
                                 const char *display_name, XferCtx *ctx)
{
    int sfd, dfd, r1, r2;
    int rc = XFER_OK;

    mcOpen(src_port, 0, src_path, FIO_O_RDONLY);
    sfd = mc_sync_wait();
    if (sfd < 0) return XFER_ERR_VERIFY;

    mcOpen(dst_port, 0, dst_path, FIO_O_RDONLY);
    dfd = mc_sync_wait();
    if (dfd < 0) {
        mcClose(sfd); mc_sync_wait();
        return XFER_ERR_VERIFY;
    }

    for (;;) {
        mcRead(sfd, copy_buf, COPY_CHUNK_SZ);
        r1 = mc_sync_wait();
        mcRead(dfd, ver_buf, COPY_CHUNK_SZ);
        r2 = mc_sync_wait();

        if (r1 < 0 || r2 < 0 || r1 != r2) {
            rc = XFER_ERR_VERIFY;
            break;
        }
        if (r1 == 0) break;
        if (memcmp(copy_buf, ver_buf, (size_t)r1) != 0) {
            rc = XFER_ERR_VERIFY;
            break;
        }
        ctx->done += (u32)r1;
        if (ctx->cb) ctx->cb(ctx->phase, display_name, ctx->done, ctx->total);
    }

    mcClose(dfd); mc_sync_wait();
    mcClose(sfd); mc_sync_wait();
    return rc;
}

/* ---------------------------------------------------------------------------
 * Recursive directory operations
 * ------------------------------------------------------------------------- */
static int backup_mc_dir_rec(int port, const char *mc_dir, const char *usb_dir,
                             const char *rel_dir, int depth, int do_verify, XferCtx *ctx)
{
    char pat[256];
    int n, i, rc;

    if (depth >= MAX_DEPTH) return XFER_OK;
    if (usb_ensure_dir(usb_dir) < 0) return XFER_ERR_MKDIR;

    snprintf(pat, sizeof(pat), "%s/*", mc_dir);
    mcGetDir(port, 0, pat, 0, DIR_ENTRIES, u_dirbuf[depth]);
    n = mc_sync_wait();
    if (n < 0) return XFER_ERR_OPEN_SRC;

    for (i = 0; i < n; i++) {
        sceMcTblGetDir *t  = &u_dirbuf[depth][i];
        const char     *nm = (const char *)t->EntryName;
        char mc_sub[256], usb_sub[256], rel_sub[128];

        if (!strcmp(nm, ".") || !strcmp(nm, ".."))
            continue;

        join_path(mc_sub,  sizeof(mc_sub),  mc_dir,  nm);
        join_path(usb_sub, sizeof(usb_sub), usb_dir, nm);
        join_rel (rel_sub, sizeof(rel_sub), rel_dir, nm);

        if (!do_verify)
            meta_add(rel_sub, t);

        if (t->AttrFile & MC_ATTR_SUBDIR) {
            rc = backup_mc_dir_rec(port, mc_sub, usb_sub, rel_sub, depth + 1, do_verify, ctx);
        } else {
            rc = do_verify
                ? verify_mc_vs_usb_file(port, mc_sub, usb_sub, nm, ctx)
                : copy_mc_to_usb_file  (port, mc_sub, usb_sub, nm, ctx);
        }
        if (rc != XFER_OK)
            return rc;
    }
    return XFER_OK;
}

static int restore_usb_dir_rec(const char *usb_dir, int dst_port, const char *mc_dir,
                               const char *rel_dir, int depth, int do_verify, XferCtx *ctx)
{
    int  count = 0, i, fd, rc;
    iox_dirent_t de;

    if (depth >= MAX_DEPTH) return XFER_OK;
    if (!do_verify && mc_ensure_dir(dst_port, mc_dir) < 0)
        return XFER_ERR_MKDIR;

    fd = fileXioDopen(usb_dir);
    if (fd < 0) return XFER_ERR_OPEN_SRC;

    while (fileXioDread(fd, &de) > 0 && count < DIR_ENTRIES) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, ".."))
            continue;
        if (is_meta_file(de.name))
            continue;
        snprintf(g_rec_names[depth][count], 64, "%s", de.name);
        g_rec_isdir[depth][count] = FIO_S_ISDIR(de.stat.mode) ? 1 : 0;
        count++;
    }
    fileXioDclose(fd);

    for (i = 0; i < count; i++) {
        char usb_sub[256], mc_sub[256], rel_sub[128];
        join_path(usb_sub, sizeof(usb_sub), usb_dir, g_rec_names[depth][i]);
        join_path(mc_sub,  sizeof(mc_sub),  mc_dir,  g_rec_names[depth][i]);
        join_rel (rel_sub, sizeof(rel_sub), rel_dir, g_rec_names[depth][i]);

        if (g_rec_isdir[depth][i]) {
            rc = restore_usb_dir_rec(usb_sub, dst_port, mc_sub, rel_sub, depth + 1, do_verify, ctx);
            if (rc == XFER_OK && !do_verify)
                apply_mc_meta(dst_port, mc_sub, rel_sub, 1);
        } else {
            rc = do_verify
                ? verify_mc_vs_usb_file(dst_port, mc_sub, usb_sub, g_rec_names[depth][i], ctx)
                : copy_usb_to_mc_file  (usb_sub, dst_port, mc_sub, g_rec_names[depth][i], ctx);
            if (rc == XFER_OK && !do_verify)
                apply_mc_meta(dst_port, mc_sub, rel_sub, 0);
        }
        if (rc != XFER_OK)
            return rc;
    }

    if (!do_verify)
        apply_mc_meta(dst_port, mc_dir, rel_dir, 1);
    return XFER_OK;
}

static int copy_mc_dir_rec(int src_port, const char *src_dir,
                           int dst_port, const char *dst_dir,
                           int depth, int do_verify, XferCtx *ctx)
{
    char pat[256];
    int n, i, rc;

    if (depth >= MAX_DEPTH) return XFER_OK;
    if (!do_verify && mc_ensure_dir(dst_port, dst_dir) < 0)
        return XFER_ERR_MKDIR;

    snprintf(pat, sizeof(pat), "%s/*", src_dir);
    mcGetDir(src_port, 0, pat, 0, DIR_ENTRIES, u_dirbuf[depth]);
    n = mc_sync_wait();
    if (n < 0) return XFER_ERR_OPEN_SRC;

    for (i = 0; i < n; i++) {
        sceMcTblGetDir *t  = &u_dirbuf[depth][i];
        const char     *nm = (const char *)t->EntryName;
        char s_sub[256], d_sub[256];

        if (!strcmp(nm, ".") || !strcmp(nm, ".."))
            continue;

        join_path(s_sub, sizeof(s_sub), src_dir, nm);
        join_path(d_sub, sizeof(d_sub), dst_dir, nm);

        if (t->AttrFile & MC_ATTR_SUBDIR) {
            rc = copy_mc_dir_rec(src_port, s_sub, dst_port, d_sub, depth + 1, do_verify, ctx);
        } else {
            rc = do_verify
                ? verify_mc_vs_mc_file(src_port, s_sub, dst_port, d_sub, nm, ctx)
                : copy_mc_to_mc_file  (src_port, s_sub, dst_port, d_sub, nm, ctx);
        }
        if (rc != XFER_OK)
            return rc;

        if (!do_verify) {
            sfi_buf = *t;
            mcSetFileInfo(dst_port, 0, d_sub, &sfi_buf, MC_SFI_ALL);
            mc_sync_wait();
        }
    }
    return XFER_OK;
}

static int delete_mc_dir_rec(int port, const char *mc_dir, int depth, XferProgressCb cb)
{
    char pat[256];
    int n, i, rc;

    if (depth >= MAX_DEPTH) return XFER_OK;

    snprintf(pat, sizeof(pat), "%s/*", mc_dir);
    mcGetDir(port, 0, pat, 0, DIR_ENTRIES, u_dirbuf[depth]);
    n = mc_sync_wait();
    if (n < 0) return XFER_ERR_DELETE;

    for (i = 0; i < n; i++) {
        sceMcTblGetDir *t  = &u_dirbuf[depth][i];
        const char     *nm = (const char *)t->EntryName;
        char sub[256];

        if (!strcmp(nm, ".") || !strcmp(nm, ".."))
            continue;

        join_path(sub, sizeof(sub), mc_dir, nm);
        if (t->AttrFile & MC_ATTR_SUBDIR) {
            rc = delete_mc_dir_rec(port, sub, depth + 1, cb);
            if (rc != XFER_OK) return rc;
        } else {
            if (cb) cb("Deleting", nm, 0, 0);
            mcDelete(port, 0, sub);
            if (mc_sync_wait() < 0)
                return XFER_ERR_DELETE;
        }
    }

    mcDelete(port, 0, mc_dir);
    if (mc_sync_wait() < 0)
        return XFER_ERR_DELETE;
    return XFER_OK;
}

static int delete_usb_dir_rec(const char *usb_dir, int depth, XferProgressCb cb)
{
    int  count = 0, i, fd, rc;
    iox_dirent_t de;

    if (depth >= MAX_DEPTH) return XFER_OK;

    fd = fileXioDopen(usb_dir);
    if (fd < 0) return XFER_ERR_DELETE;

    while (fileXioDread(fd, &de) > 0 && count < DIR_ENTRIES) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, ".."))
            continue;
        snprintf(g_rec_names[depth][count], 64, "%s", de.name);
        g_rec_isdir[depth][count] = FIO_S_ISDIR(de.stat.mode) ? 1 : 0;
        count++;
    }
    fileXioDclose(fd);

    for (i = 0; i < count; i++) {
        char sub[256];
        join_path(sub, sizeof(sub), usb_dir, g_rec_names[depth][i]);
        if (g_rec_isdir[depth][i]) {
            rc = delete_usb_dir_rec(sub, depth + 1, cb);
            if (rc != XFER_OK) return rc;
        } else {
            if (cb) cb("Deleting", g_rec_names[depth][i], 0, 0);
            if (fileXioRemove(sub) < 0)
                return XFER_ERR_DELETE;
        }
    }

    if (fileXioRmdir(usb_dir) < 0)
        return XFER_ERR_DELETE;
    return XFER_OK;
}

/* ---------------------------------------------------------------------------
 * Public high-level transfer API
 * ------------------------------------------------------------------------- */
int save_backup_to_usb(const SaveEntry *src, int verify, XferProgressCb cb, char *err_out, int err_sz)
{
    char mc_dir[256], usb_dir[256];
    XferCtx ctx;
    int rc;

    if (!src || src->card == SRC_USB) return XFER_ERR_OPEN_SRC;
    if (!usb_detect()) return XFER_ERR_NO_USB;

    if (usb_ensure_dir(USB_BACKUP_DIR) < 0) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "Cannot create PS2SAVES/");
        return XFER_ERR_MKDIR;
    }

    snprintf(mc_dir, sizeof(mc_dir), "/%s", src->name);
    join_path(usb_dir, sizeof(usb_dir), USB_BACKUP_DIR, src->name);

    /* Record root folder attributes/timestamps */
    meta_reset();
    mcGetDir(src->card, 0, src->name, 0, 1, u_dirbuf[MAX_DEPTH]);
    if (mc_sync_wait() > 0)
        meta_add("", &u_dirbuf[MAX_DEPTH][0]);

    ctx.phase = "Copying to USB";
    ctx.done  = 0;
    ctx.total = src->size_bytes ? src->size_bytes : 1;
    ctx.cb    = cb;

    rc = backup_mc_dir_rec(src->card, mc_dir, usb_dir, "", 0, 0, &ctx);
    if (rc != XFER_OK) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "%s", xfer_error_text(rc));
        return rc;
    }

    meta_save_usb(usb_dir);

    if (verify) {
        ctx.phase = "Verifying bytes";
        ctx.done  = 0;
        rc = backup_mc_dir_rec(src->card, mc_dir, usb_dir, "", 0, 1, &ctx);
        if (rc != XFER_OK) {
            if (err_out) snprintf(err_out, (size_t)err_sz, "Byte mismatch during verify!");
            return rc;
        }
    }

    return XFER_OK;
}

int save_restore_to_mc(const SaveEntry *src, int dst_port, int verify, XferProgressCb cb, char *err_out, int err_sz)
{
    char usb_dir[256], mc_dir[256];
    XferCtx ctx;
    int free_kb, need_kb, rc;

    if (!src || src->card != SRC_USB) return XFER_ERR_OPEN_SRC;
    if (dst_port < 0 || dst_port > 1) return XFER_ERR_NO_CARD;
    if (!usb_detect()) return XFER_ERR_NO_USB;

    free_kb = mc_get_free_kb(dst_port);
    if (free_kb < 0) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "Target mc%d not ready", dst_port);
        return XFER_ERR_NO_CARD;
    }

    /* Conservative free-space check (file bytes rounded up + folder overhead) */
    need_kb = (int)((src->size_bytes + 1023U) / 1024U) + src->file_count + 4;
    if (!mc_save_exists(dst_port, src->name) && free_kb < need_kb) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "Need ~%d KB, only %d KB free", need_kb, free_kb);
        return XFER_ERR_NO_SPACE;
    }

    join_path(usb_dir, sizeof(usb_dir), USB_BACKUP_DIR, src->name);
    snprintf(mc_dir, sizeof(mc_dir), "/%s", src->name);

    meta_load_usb(usb_dir);

    ctx.phase = (dst_port == 0) ? "Restoring to mc0" : "Restoring to mc1";
    ctx.done  = 0;
    ctx.total = src->size_bytes ? src->size_bytes : 1;
    ctx.cb    = cb;

    rc = restore_usb_dir_rec(usb_dir, dst_port, mc_dir, "", 0, 0, &ctx);
    if (rc != XFER_OK) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "%s", xfer_error_text(rc));
        return rc;
    }

    if (verify) {
        ctx.phase = "Verifying bytes";
        ctx.done  = 0;
        rc = restore_usb_dir_rec(usb_dir, dst_port, mc_dir, "", 0, 1, &ctx);
        if (rc != XFER_OK) {
            if (err_out) snprintf(err_out, (size_t)err_sz, "Byte mismatch during verify!");
            return rc;
        }
    }

    return XFER_OK;
}

int save_copy_mc_to_mc(const SaveEntry *src, int dst_port, int verify, XferProgressCb cb, char *err_out, int err_sz)
{
    char mc_dir[256];
    XferCtx ctx;
    int free_kb, need_kb, rc;

    if (!src || src->card == SRC_USB || src->card == dst_port) return XFER_ERR_OPEN_SRC;
    if (dst_port < 0 || dst_port > 1) return XFER_ERR_NO_CARD;

    free_kb = mc_get_free_kb(dst_port);
    if (free_kb < 0) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "Target mc%d not ready", dst_port);
        return XFER_ERR_NO_CARD;
    }

    need_kb = (int)((src->size_bytes + 1023U) / 1024U) + src->file_count + 4;
    if (!mc_save_exists(dst_port, src->name) && free_kb < need_kb) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "Need ~%d KB, only %d KB free", need_kb, free_kb);
        return XFER_ERR_NO_SPACE;
    }

    snprintf(mc_dir, sizeof(mc_dir), "/%s", src->name);

    ctx.phase = (dst_port == 0) ? "Copying to mc0" : "Copying to mc1";
    ctx.done  = 0;
    ctx.total = src->size_bytes ? src->size_bytes : 1;
    ctx.cb    = cb;

    rc = copy_mc_dir_rec(src->card, mc_dir, dst_port, mc_dir, 0, 0, &ctx);
    if (rc != XFER_OK) {
        if (err_out) snprintf(err_out, (size_t)err_sz, "%s", xfer_error_text(rc));
        return rc;
    }

    /* Copy root folder metadata */
    mcGetDir(src->card, 0, src->name, 0, 1, u_dirbuf[MAX_DEPTH]);
    if (mc_sync_wait() > 0) {
        sfi_buf = u_dirbuf[MAX_DEPTH][0];
        mcSetFileInfo(dst_port, 0, mc_dir, &sfi_buf, MC_SFI_ALL);
        mc_sync_wait();
    }

    if (verify) {
        ctx.phase = "Verifying bytes";
        ctx.done  = 0;
        rc = copy_mc_dir_rec(src->card, mc_dir, dst_port, mc_dir, 0, 1, &ctx);
        if (rc != XFER_OK) {
            if (err_out) snprintf(err_out, (size_t)err_sz, "Byte mismatch during verify!");
            return rc;
        }
    }

    return XFER_OK;
}

int save_delete(const SaveEntry *save, XferProgressCb cb, char *err_out, int err_sz)
{
    char path[256];
    int rc;

    if (!save) return XFER_ERR_DELETE;

    if (save->card == SRC_USB) {
        if (!usb_detect()) return XFER_ERR_NO_USB;
        join_path(path, sizeof(path), USB_BACKUP_DIR, save->name);
        rc = delete_usb_dir_rec(path, 0, cb);
    } else {
        snprintf(path, sizeof(path), "/%s", save->name);
        rc = delete_mc_dir_rec(save->card, path, 0, cb);
    }

    if (rc != XFER_OK && err_out)
        snprintf(err_out, (size_t)err_sz, "%s", xfer_error_text(rc));
    return rc;
}

const char *xfer_error_text(int code)
{
    switch (code) {
        case XFER_OK:           return "OK";
        case XFER_ERR_NO_USB:   return "No USB drive detected (mass0:)";
        case XFER_ERR_NO_CARD:  return "Memory card not ready";
        case XFER_ERR_NO_SPACE: return "Not enough free space";
        case XFER_ERR_MKDIR:    return "Could not create folder";
        case XFER_ERR_OPEN_SRC: return "Could not open source file";
        case XFER_ERR_OPEN_DST: return "Could not open destination file";
        case XFER_ERR_IO:       return "Read/write I/O error";
        case XFER_ERR_VERIFY:   return "Byte verification FAILED";
        case XFER_ERR_DELETE:   return "Could not delete original";
        default:                return "Unknown error";
    }
}
