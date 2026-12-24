/*
 * usb_ops.h - Stage 2-5 engine: USB mass0: detection, Backup, Restore,
 *             Card-to-Card Copy, Byte-Verify, Safe Move & Recursive Delete
 */
#ifndef SAVEMGR_USB_OPS_H
#define SAVEMGR_USB_OPS_H

#include <tamtypes.h>
#include "mc_ops.h"

#define USB_ROOT_DIR   "mass0:/"
#define USB_BACKUP_DIR "mass0:/PS2SAVES"
#define META_FILENAME  "_savemgr.meta"

/* Transfer result codes */
enum {
    XFER_OK = 0,
    XFER_ERR_NO_USB,
    XFER_ERR_NO_CARD,
    XFER_ERR_NO_SPACE,
    XFER_ERR_MKDIR,
    XFER_ERR_OPEN_SRC,
    XFER_ERR_OPEN_DST,
    XFER_ERR_IO,
    XFER_ERR_VERIFY,
    XFER_ERR_DELETE
};

typedef struct {
    int connected;     /* 1 if mass0:/ is mounted and readable */
    int has_backupdir; /* 1 if mass0:/PS2SAVES exists */
    int save_count;    /* Number of backed-up saves found */
    u32 total_bytes;   /* Sum of backed-up save sizes */
} UsbInfo;

/* Progress callback invoked during copy / verify / delete operations */
typedef void (*XferProgressCb)(const char *phase, const char *file_name,
                               u32 bytes_done, u32 bytes_total);

extern UsbInfo g_usb;

/* Detection & browsing */
int  usb_detect(void);
void usb_scan(void);
int  usb_list_save_files(const SaveEntry *save, SaveFileInfo *out_files, int max_files);
int  usb_backup_exists(const char *folder_name);
int  mc_save_exists(int port, const char *folder_name);

/* Core transfer operations (all include byte-by-byte verification when verify != 0) */
int  save_backup_to_usb(const SaveEntry *src, int verify, XferProgressCb cb, char *err_out, int err_sz);
int  save_restore_to_mc(const SaveEntry *src, int dst_port, int verify, XferProgressCb cb, char *err_out, int err_sz);
int  save_copy_mc_to_mc(const SaveEntry *src, int dst_port, int verify, XferProgressCb cb, char *err_out, int err_sz);
int  save_delete(const SaveEntry *save, XferProgressCb cb, char *err_out, int err_sz);

const char *xfer_error_text(int code);

#endif /* SAVEMGR_USB_OPS_H */
