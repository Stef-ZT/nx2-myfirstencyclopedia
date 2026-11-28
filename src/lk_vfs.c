/* lk_vfs: read the user's LexiKIDS disc straight from its image (.iso, .bin/.cue, .img), ISO 9660 primary volume
 * (8.3 names, as the 1996 program sees them). Raw images (2352-byte sectors, MODE1 or MODE2/XA) are detected
 * by looking for the volume descriptor. Nothing is ever written to the image. */
#define _GNU_SOURCE
#include "lk_vfs.h"
#include "lk_cpu.h"
#include "lk_host.h"
#include "lk_win.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

int dos_to_host(const char *dos, char *out, size_t outn, int create);
int lk_acer_load(const uint8_t *exe, size_t len, uint8_t **img, uint32_t *imglen);

/* ---------------------------------------------------------------------------------------------- image access */
static FILE *g_img;
static uint32_t g_ss = 2048, g_off;          /* sector size in the file, offset of the 2048 user bytes in a sector */
static char g_name[256], g_label[33];

#define CHUNK 16                              /* sectors per cached read */
static uint8_t g_cache[CHUNK * 2048];
static uint32_t g_cache_lba = 0xffffffffu, g_cache_n;
static uint8_t g_raw[CHUNK * 2352];

/* the user data of sectors lba .. lba+CHUNK-1 into the cache; returns the number of sectors available */
static uint32_t load_chunk(uint32_t lba) {
  if (g_cache_lba != 0xffffffffu && lba >= g_cache_lba && lba < g_cache_lba + g_cache_n) return g_cache_n;
  g_cache_lba = lba;
  g_cache_n = 0;
  if (fseek(g_img, (long)lba * (long)g_ss, SEEK_SET)) return 0;
  if (g_ss == 2048) {
    size_t got = fread(g_cache, 1, sizeof g_cache, g_img);
    g_cache_n = (uint32_t)(got / 2048);
  } else {
    size_t got = fread(g_raw, 1, (size_t)CHUNK * g_ss, g_img);
    uint32_t n = (uint32_t)(got / g_ss);
    for (uint32_t i = 0; i < n; i++) memcpy(g_cache + i * 2048, g_raw + i * g_ss + g_off, 2048);
    g_cache_n = n;
  }
  return g_cache_n;
}
/* read n bytes at byte offset pos of the extent starting at lba */
static size_t img_read(uint32_t lba, uint64_t pos, void *buf, size_t n) {
  uint8_t *o = (uint8_t *)buf;
  size_t done = 0;
  while (done < n) {
    uint32_t s = lba + (uint32_t)(pos / 2048), in = (uint32_t)(pos % 2048);
    if (!load_chunk(s)) break;
    uint32_t idx = s - g_cache_lba;
    if (idx >= g_cache_n) break;
    size_t avail = (size_t)(g_cache_n - idx) * 2048 - in;
    size_t k = n - done < avail ? n - done : avail;
    memcpy(o + done, g_cache + idx * 2048 + in, k);
    done += k;
    pos += k;
  }
  return done;
}
/* large reads (movies): straight from the file into the buffer, one sector at a time for raw images */
static size_t img_read_big(uint32_t lba, uint64_t pos, void *buf, size_t n) {
  if (g_ss != 2048 || n < sizeof g_cache) return img_read(lba, pos, buf, n);
  if (pos % 2048) {
    size_t head = 2048 - (size_t)(pos % 2048);
    size_t got = img_read(lba, pos, buf, head);
    if (got < head) return got;
    return head + img_read_big(lba, pos + head, (uint8_t *)buf + head, n - head);
  }
  size_t whole = n & ~(size_t)2047;
  if (fseek(g_img, (long)(lba + pos / 2048) * 2048L, SEEK_SET)) return 0;
  size_t got = fread(buf, 1, whole, g_img);
  if (got < whole) return got;
  return whole + img_read(lba, pos + whole, (uint8_t *)buf + whole, n - whole);
}

/* ------------------------------------------------------------------------------------------- directories */
typedef struct { char name[32]; uint32_t lba, size; uint8_t isdir; } dent;
typedef struct { uint32_t lba; int n; dent *e; } dcache;
static dcache *g_dirs;
static int g_ndirs;
static dent g_root;

static const dcache *dir_entries(const dent *d) {
  for (int i = 0; i < g_ndirs; i++) if (g_dirs[i].lba == d->lba) return &g_dirs[i];
  uint8_t *data = (uint8_t *)malloc(d->size ? d->size : 1);
  size_t got = img_read(d->lba, 0, data, d->size);
  dcache c = {d->lba, 0, NULL};
  int cap = 0;
  for (size_t p = 0; p < got;) {
    uint32_t l = data[p];
    if (!l) { p = (p / 2048 + 1) * 2048; continue; }
    if (p + l > got || l < 34) break;
    const uint8_t *r = data + p;
    p += l;
    uint32_t nl = r[32];
    if (nl == 1 && (r[33] == 0 || r[33] == 1)) continue;   /* . and .. */
    dent e;
    memset(&e, 0, sizeof e);
    uint32_t k = 0;
    for (; k < nl && k < sizeof e.name - 1 && r[33 + k] != ';'; k++) e.name[k] = (char)r[33 + k];
    e.name[k] = 0;
    if (k && e.name[k - 1] == '.') e.name[k - 1] = 0;      /* "NAME." = no extension */
    e.lba = (uint32_t)r[2] | (uint32_t)r[3] << 8 | (uint32_t)r[4] << 16 | (uint32_t)r[5] << 24;
    e.size = (uint32_t)r[10] | (uint32_t)r[11] << 8 | (uint32_t)r[12] << 16 | (uint32_t)r[13] << 24;
    e.isdir = (r[25] & 2) != 0;
    if (c.n == cap) { cap = cap ? cap * 2 : 32; c.e = (dent *)realloc(c.e, (size_t)cap * sizeof(dent)); }
    c.e[c.n++] = e;
  }
  free(data);
  g_dirs = (dcache *)realloc(g_dirs, (size_t)(g_ndirs + 1) * sizeof(dcache));
  g_dirs[g_ndirs] = c;
  return &g_dirs[g_ndirs++];
}
/* "disc:/A/B" -> entry (case-insensitive) */
static int disc_find(const char *path, dent *out) {
  if (!g_img || strncmp(path, "disc:", 5)) return 0;
  const char *s = path + 5;
  dent cur = g_root;
  while (*s) {
    while (*s == '/') s++;
    if (!*s) break;
    char comp[64];
    int k = 0;
    while (*s && *s != '/' && k < 63) comp[k++] = *s++;
    comp[k] = 0;
    if (!cur.isdir) return 0;
    const dcache *c = dir_entries(&cur);
    int found = 0;
    for (int i = 0; i < c->n; i++)
      if (!strcasecmp(c->e[i].name, comp)) { cur = c->e[i]; found = 1; break; }
    if (!found) return 0;
  }
  *out = cur;
  return 1;
}

int vfs_disc_lookup(const char *discdir, const char *name, char *out, size_t outn, int *isdir) {
  dent d;
  if (!disc_find(discdir, &d) || !d.isdir) return 0;
  const dcache *c = dir_entries(&d);
  for (int i = 0; i < c->n; i++)
    if (!strcasecmp(c->e[i].name, name)) {
      const char *base = discdir + 5;
      snprintf(out, outn, "disc:%s%s%s", base, (*base && base[strlen(base) - 1] == '/') ? "" : "/", c->e[i].name);
      if (isdir) *isdir = c->e[i].isdir;
      return 1;
    }
  return 0;
}

/* ------------------------------------------------------------------------------------------------ files */
typedef struct { uint32_t lba, size; uint64_t pos; } dfile;

static ssize_t df_read(void *c, char *buf, size_t n) {
  dfile *f = (dfile *)c;
  if (f->pos >= f->size) return 0;
  if (n > f->size - f->pos) n = (size_t)(f->size - f->pos);
  size_t got = img_read_big(f->lba, f->pos, buf, n);
  f->pos += got;
  return (ssize_t)got;
}
static ssize_t df_write(void *c, const char *buf, size_t n) { (void)c; (void)buf; (void)n; return -1; }
#ifdef __NEWLIB__
static int df_seek(void *c, off_t *off, int whence)
#else
static int df_seek(void *c, off64_t *off, int whence)
#endif
{
  dfile *f = (dfile *)c;
  int64_t p = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)f->pos : (int64_t)f->size;
  p += *off;
  if (p < 0) return -1;
  f->pos = (uint64_t)p;
  *off = p;
  return 0;
}
static int df_close(void *c) { free(c); return 0; }

FILE *vfs_fopen(const char *path, const char *mode) {
  if (strncmp(path, "disc:", 5)) return fopen(path, mode);
  if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) return NULL;
  dent d;
  if (!disc_find(path, &d) || d.isdir) return NULL;
  dfile *c = (dfile *)calloc(1, sizeof *c);
  c->lba = d.lba;
  c->size = d.size;
  cookie_io_functions_t io = {df_read, df_write, df_seek, df_close};
  FILE *f = fopencookie(c, "rb", io);
  if (!f) { free(c); return NULL; }
  setvbuf(f, NULL, _IOFBF, 16384);
  return f;
}

int vfs_stat(const char *path, int *isdir, uint32_t *size) {
  if (!strncmp(path, "disc:", 5)) {
    dent d;
    if (!disc_find(path, &d)) return -1;
    if (isdir) *isdir = d.isdir;
    if (size) *size = d.size;
    return 0;
  }
  struct stat st;
  if (stat(path, &st)) return -1;
  if (isdir) *isdir = S_ISDIR(st.st_mode);
  if (size) *size = (uint32_t)st.st_size;
  return 0;
}

/* ------------------------------------------------------------------------------------------ listings */
struct vfs_dir {
  int n, i;
  dent *e;
};
static dent *dir_add(vfs_dir *v, int *cap) {
  if (v->n == *cap) { *cap = *cap ? *cap * 2 : 32; v->e = (dent *)realloc(v->e, (size_t)*cap * sizeof(dent)); }
  return &v->e[v->n++];
}
/* disc entries first (a mounted disc wins), then the game folder's own files */
vfs_dir *vfs_opendir2(const char *hostdir, const char *discdir) {
  vfs_dir *v = (vfs_dir *)calloc(1, sizeof *v);
  int cap = 0;
  dent dd;
  if (discdir && disc_find(discdir, &dd) && dd.isdir) {
    const dcache *c = dir_entries(&dd);
    for (int i = 0; i < c->n; i++) *dir_add(v, &cap) = c->e[i];
  }
  int ndisc = v->n;
  if (hostdir) {
    DIR *d = opendir(hostdir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
      if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof v->e[0].name) continue;   /* the program only uses 8.3 names */
      int dup = 0;
      for (int k = 0; k < ndisc && !dup; k++) dup = !strcasecmp(v->e[k].name, e->d_name);
      if (dup) continue;
      char hp[1024];
      snprintf(hp, sizeof hp, "%s/%s", hostdir, e->d_name);
      struct stat st;
      if (stat(hp, &st)) continue;
      dent *o = dir_add(v, &cap);
      memset(o, 0, sizeof *o);
      snprintf(o->name, sizeof o->name, "%s", e->d_name);
      o->size = (uint32_t)st.st_size;
      o->isdir = S_ISDIR(st.st_mode);
    }
    if (d) closedir(d);
  }
  return v;
}
const char *vfs_readdir(vfs_dir *v, int *isdir, uint32_t *size) {
  if (!v || v->i >= v->n) return NULL;
  dent *e = &v->e[v->i++];
  if (isdir) *isdir = e->isdir;
  if (size) *size = e->size;
  return e->name;
}
void vfs_closedir(vfs_dir *v) { if (v) { free(v->e); free(v); } }

/* -------------------------------------------------------------------------------------------- mounting */
static int ends_with(const char *s, const char *ext) {
  size_t a = strlen(s), b = strlen(ext);
  return a > b && !strcasecmp(s + a - b, ext);
}
/* the data file a .cue sheet names (first FILE line), resolved case-insensitively next to the cue */
static int cue_bin(const char *dir, const char *cue, char *out, size_t outn) {
  char p[1024];
  snprintf(p, sizeof p, "%s/%s", dir, cue);
  FILE *f = fopen(p, "rb");
  if (!f) return 0;
  char line[512], name[512] = "";
  while (fgets(line, sizeof line, f)) {
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    if (strncasecmp(s, "FILE", 4)) continue;
    s += 4;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '"') { char *e = strchr(s + 1, '"'); if (!e) break; snprintf(name, sizeof name, "%.*s", (int)(e - s - 1), s + 1); }
    else { int k = 0; while (s[k] && s[k] != ' ' && s[k] != '\t' && s[k] != '\r' && s[k] != '\n') k++; snprintf(name, sizeof name, "%.*s", k, s); }
    break;
  }
  fclose(f);
  if (!name[0]) return 0;
  const char *base = strrchr(name, '/'); if (!base) base = strrchr(name, '\\');
  base = base ? base + 1 : name;
  DIR *d = opendir(dir);
  struct dirent *e;
  int ok = 0;
  while (d && (e = readdir(d)))
    if (!strcasecmp(e->d_name, base)) { snprintf(out, outn, "%s/%s", dir, e->d_name); ok = 1; break; }
  if (d) closedir(d);
  return ok;
}
static void unmount(void) {
  if (g_img) fclose(g_img);
  g_img = NULL;
  for (int i = 0; i < g_ndirs; i++) free(g_dirs[i].e);
  free(g_dirs); g_dirs = NULL; g_ndirs = 0;
  g_cache_lba = 0xffffffffu;
  g_name[0] = g_label[0] = 0;
}
/* open path as a disc image; 1 if it holds an ISO 9660 volume with the LexiKIDS program on it */
static int try_mount(const char *path) {
  unmount();
  g_img = fopen(path, "rb");
  if (!g_img) return 0;
  static const uint32_t fmt[3][2] = {{2048, 0}, {2352, 16}, {2352, 24}};   /* iso, raw MODE1, raw MODE2/XA */
  int ok = 0;
  uint8_t pvd[2048];
  for (int i = 0; i < 3 && !ok; i++) {
    g_ss = fmt[i][0]; g_off = fmt[i][1];
    g_cache_lba = 0xffffffffu;
    if (img_read(16, 0, pvd, 2048) == 2048 && pvd[0] == 1 && !memcmp(pvd + 1, "CD001", 5)) ok = 1;
  }
  if (!ok) { unmount(); return 0; }
  memset(&g_root, 0, sizeof g_root);
  const uint8_t *r = pvd + 156;
  g_root.lba = (uint32_t)r[2] | (uint32_t)r[3] << 8 | (uint32_t)r[4] << 16 | (uint32_t)r[5] << 24;
  g_root.size = (uint32_t)r[10] | (uint32_t)r[11] << 8 | (uint32_t)r[12] << 16 | (uint32_t)r[13] << 24;
  g_root.isdir = 1;
  memcpy(g_label, pvd + 40, 32);
  g_label[32] = 0;
  for (int k = 31; k >= 0 && g_label[k] == ' '; k--) g_label[k] = 0;
  dent d;
  if (!disc_find("disc:/SUPPORT/ACER.EXE", &d) && !disc_find("disc:/SUPPORT/CMN/ACER.EXE", &d)) {
    lk_log("vfs: %s (label %s) has no SUPPORT\\ACER.EXE: not a LexiKIDS / My First Encyclopedia disc", path, g_label);
    unmount();
    return 0;
  }
  const char *b = strrchr(path, '/');
  snprintf(g_name, sizeof g_name, "%s", b ? b + 1 : path);
  setvbuf(g_img, NULL, _IOFBF, 65536);
  lk_log("vfs: mounted %s: label %s, %u-byte sectors", path, g_label, g_ss);
  return 1;
}

int vfs_init(const char *dir) {
  const char *env = getenv("LK_DISC");
  if (env && *env) return try_mount(env);
  /* candidates in the folder, by preference: .cue (names its .bin), .iso, .bin, .img */
  static const char *const exts[] = {".cue", ".iso", ".bin", ".img"};
  for (int x = 0; x < 4; x++) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    char names[16][256];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 16)
      if (ends_with(e->d_name, exts[x])) snprintf(names[n++], sizeof names[0], "%s", e->d_name);
    closedir(d);
    /* alphabetical, so the choice is stable when there is more than one */
    for (int i = 0; i < n; i++)
      for (int j = i + 1; j < n; j++)
        if (strcasecmp(names[j], names[i]) < 0) { char t[256]; memcpy(t, names[i], 256); memcpy(names[i], names[j], 256); memcpy(names[j], t, 256); }
    for (int i = 0; i < n; i++) {
      char p[1024];
      if (x == 0) { if (!cue_bin(dir, names[i], p, sizeof p)) { lk_log("vfs: %s: data file not found", names[i]); continue; } }
      else snprintf(p, sizeof p, "%s/%s", dir, names[i]);
      if (try_mount(p)) return 1;
    }
  }
  return 0;
}
const char *vfs_disc_name(void) { return g_name; }
const char *vfs_disc_label(void) { return g_label; }

/* ----------------------------------------------------------------------------------------------- boot */
#ifdef LK_INTERP
int lk_boot(const char *dir, uint8_t **img, uint32_t *imglen, char *cmd, size_t cmdn, char *err, size_t errn) {
  extern int lk_acer_load_file(uint8_t **, uint32_t *);
  if (!vfs_init(dir)) lk_log("vfs: no disc image in %s, using the files in the folder", dir);
  if (!lk_acer_load_file(img, imglen)) {
    snprintf(err, errn, "No My First Encyclopedia / LexiKIDS disc found. Put the disc image (.iso, or .cue + .bin) into %s", dir);
    return 0;
  }
  /* the command line: CMDLINE.TXT (German disc), else what the English launcher passes */
  snprintf(cmd, cmdn, "TREE\\START.PAC");
  char hp[1024];
  if (dos_to_host("C:\\CMDLINE.TXT", hp, sizeof hp, 0)) {
    FILE *f = vfs_fopen(hp, "rb");
    if (f) {
      size_t k = fread(cmd, 1, cmdn - 1, f);
      cmd[k] = 0;
      fclose(f);
      char *e = cmd + strlen(cmd);
      while (e > cmd && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
    }
  }
  lk_log("boot: disc '%s' (%s), command line '%s'", vfs_disc_name(), vfs_disc_label(), cmd);
  return 1;
}
#endif
