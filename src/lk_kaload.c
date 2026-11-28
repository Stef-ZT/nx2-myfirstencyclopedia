/* LexiKIDS port: the KALOAD.EXE loop. On the PC, KALOAD starts ACER.EXE; when the engine wants to run another
 * program (the Paint program) it writes ACE.RET and exits:
 *     -BMP plswait.bmp \paint\paint.exe 5
 *     -BMP plswait.bmp \acer.exe \TREE\START.PAC -KALOAD ACE.RET -run show_product -entry 25 -GetLockable
 * KALOAD then runs each line in turn. Here the engine's exit returns to this loop (same process): the runtime is reset
 * and the next program starts. */
#include "lk_cpu.h"
#include "lk_win.h"
#include "lk_host.h"
#include "lk_vfs.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int lk_run_program(const uint8_t *img, uint32_t imglen, const char *cmdline);
void rt_reset(void);
void win_reset(void);
void snd_reset(void);
int dos_to_host(const char *dos, char *out, size_t outn, int create);
/* the Paint program (lk_paint.c); returns when the child closes it */
int paint_main(const char *args) __attribute__((weak));

#define NLINES 8
static char g_lines[NLINES][512];
static int g_nlines, g_iline;

/* read ACE.RET into the queue and remove it */
static void read_ace_ret(void) {
  char hp[1024];
  dos_to_host("ACE.RET", hp, sizeof hp, 0);
  FILE *f = vfs_fopen(hp, "rb");
  if (!f) return;
  char line[512];
  g_nlines = g_iline = 0;
  while (g_nlines < NLINES && fgets(line, sizeof line, f)) {
    char *e = line + strlen(line);
    while (e > line && isspace((unsigned char)e[-1])) *--e = 0;
    char *p = line;
    while (isspace((unsigned char)*p)) p++;
    if (*p) snprintf(g_lines[g_nlines++], sizeof g_lines[0], "%s", p);
  }
  fclose(f);
  remove(hp);
  lk_log("kaload: ACE.RET has %d line(s)", g_nlines);
}

/* split one line into the program (base name, lower case) and its arguments, dropping KALOAD's own options */
static void parse_line(const char *line, char *prog, size_t pn, char *args, size_t an) {
  char tmp[512];
  snprintf(tmp, sizeof tmp, "%s", line);
  char *tok[64];
  int n = 0;
  for (char *t = strtok(tmp, " \t"); t && n < 64; t = strtok(NULL, " \t")) tok[n++] = t;
  int i = 0;
  *prog = 0; *args = 0;
  /* KALOAD options before the program name */
  while (i < n && tok[i][0] == '-') {
    if (!strcasecmp(tok[i], "-BMP") || !strcasecmp(tok[i], "-FIRSTBMP") || !strcasecmp(tok[i], "-Timeout") ||
        !strcasecmp(tok[i], "-VFreeMem") || !strcasecmp(tok[i], "-VFreeBlock") || !strcasecmp(tok[i], "-PFree") ||
        !strcasecmp(tok[i], "-Title") || !strcasecmp(tok[i], "-EnvVar") || !strcasecmp(tok[i], "-GetEnvVar"))
      i += 2;
    else i++;
  }
  if (i >= n) return;
  const char *b = tok[i];
  for (const char *q = tok[i]; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') b = q + 1;
  snprintf(prog, pn, "%s", b);
  for (char *q = prog; *q; q++) *q = (char)tolower((unsigned char)*q);
  size_t o = 0;
  for (i++; i < n; i++) {
    /* KALOAD measures and passes these itself; lk_start adds the values */
    if (!strcasecmp(tok[i], "-GetLockable") || !strcasecmp(tok[i], "-GetVFreeMem") || !strcasecmp(tok[i], "-GetVFreeBlock") ||
        !strcasecmp(tok[i], "-GetPFree"))
      continue;
    o += (size_t)snprintf(args + o, o < an ? an - o : 0, "%s%s", o ? " " : "", tok[i]);
  }
}

int lk_main(const uint8_t *img, uint32_t imglen, const char *cmdline) {
  char cmd[512];
  snprintf(cmd, sizeof cmd, "%s", cmdline);
  /* a stale ACE.RET (the app was closed while Paint ran) must not redirect a fresh start */
  { char hp[1024]; dos_to_host("ACE.RET", hp, sizeof hp, 0); remove(hp); }
  /* test hook: run the Paint program first (LK_RUNPAINT="5 PIC1.BMP ...") */
  if (getenv("LK_RUNPAINT") && paint_main) { rt_reset(); paint_main(getenv("LK_RUNPAINT")); snd_reset(); win_reset(); rt_reset(); }
  for (;;) {
    int code = lk_run_program(img, imglen, cmd);
    lk_log("kaload: program ended (%d)", code);
    snd_reset();
    win_reset();
    rt_reset();
    read_ace_ret();
    int next = 0;
    while (g_iline < g_nlines) {
      char prog[64], args[512];
      parse_line(g_lines[g_iline++], prog, sizeof prog, args, sizeof args);
      lk_log("kaload: run '%s' '%s'", prog, args);
      if (!strcmp(prog, "acer.exe")) { snprintf(cmd, sizeof cmd, "%s", args); next = 1; break; }
      if (!strcmp(prog, "paint.exe")) {
        if (paint_main) { paint_main(args); snd_reset(); win_reset(); rt_reset(); }
        else lk_log("kaload: the Paint program is not available");
        continue;
      }
      lk_log("kaload: unknown program %s skipped", prog);
    }
    if (!next) return code;
  }
}
