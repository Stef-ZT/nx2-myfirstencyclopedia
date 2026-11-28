/* lk_vfs: the game folder (writable, on the host) layered over the user's disc image (read-only).
 * Host paths that start with "disc:" name files inside the image, e.g. "disc:/SUPPORT/ACER.EXE". */
#pragma once
#include <stdint.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif

/* look for a disc image (.cue/.iso/.bin/.img) in dir (or the file named by env LK_DISC) and mount it.
 * Returns 1 when a disc is mounted. Safe to call when the game files are extracted instead (returns 0). */
int vfs_init(const char *dir);
const char *vfs_disc_name(void);    /* image file name, "" if none */
const char *vfs_disc_label(void);   /* volume label (LEXIKIDS, MYFIRST, ...) */

FILE *vfs_fopen(const char *path, const char *mode);   /* "disc:" paths: read-only modes only (else NULL) */
int vfs_stat(const char *path, int *isdir, uint32_t *size);   /* 0 = exists */

/* case-insensitive lookup of name inside a disc directory ("disc:" = root); out = "disc:/DIR/NAME" */
int vfs_disc_lookup(const char *discdir, const char *name, char *out, size_t outn, int *isdir);

/* directory listing of a host directory merged with a disc directory (either may be NULL / missing) */
typedef struct vfs_dir vfs_dir;
vfs_dir *vfs_opendir2(const char *hostdir, const char *discdir);
const char *vfs_readdir(vfs_dir *d, int *isdir, uint32_t *size);   /* NULL at the end */
void vfs_closedir(vfs_dir *d);

/* startup shared by the hosts: mount the disc in dir, load ACER.EXE, read the command line (CMDLINE.TXT or the default).
 * Returns 0 with a message in err on failure. */
int lk_boot(const char *dir, uint8_t **img, uint32_t *imglen, char *cmd, size_t cmdn, char *err, size_t errn);

#ifdef __cplusplus
}
#endif
