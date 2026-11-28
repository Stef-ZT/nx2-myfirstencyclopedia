/* LexiKIDS port: headless Linux test host.
 * LK_BASE=<game dir> (default /work), LK_SHOTS=<dir> writes frames as PPM every LK_SHOT_MS (default 1000 ms),
 * LK_SCRIPT="t:ms click x y; t:ms move x y; t:ms quit" injects input, LK_MAXMS ends the run. */
#include "lk_host.h"
#include "lk_vfs.h"
#include "lk_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <execinfo.h>
#include "lk_cpu.h"

static const char *g_base;
static struct timespec g_t0;
static const char *g_shots;
static uint32_t g_shot_ms = 1000, g_next_shot, g_max_ms;
static int g_shotn;

const char *host_base_dir(void) { return g_base; }
void *host_alloc_guest(uint32_t size) { return aligned_alloc(4096, size); }
static unsigned g_presents;
static int g_faketime = -1;
static uint32_t g_fake_ms;
uint32_t host_ticks_ms(void) {
  /* LK_FAKETIME: a deterministic clock (+1 ms per read) so two builds can be compared call by call */
  if (g_faketime < 0) g_faketime = getenv("LK_FAKETIME") != NULL;
  if (g_faketime) return g_fake_ms++;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint32_t)((t.tv_sec - g_t0.tv_sec) * 1000 + (t.tv_nsec - g_t0.tv_nsec) / 1000000);
}
static uint64_t g_slept_us;
void host_sleep_ms(uint32_t ms) {
  if (g_faketime > 0) { g_fake_ms += ms; return; }
  if (!ms) return;
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  usleep(ms * 1000);
  clock_gettime(CLOCK_MONOTONIC, &b);
  g_slept_us += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000);
}
extern void win_dump_apistats(void);
extern uint64_t cpu32_icount __attribute__((weak));
extern uint64_t cpu32_host_ns __attribute__((weak));
extern uint64_t g_underrun_frames, g_underruns;
_Noreturn void host_exit(int code) { if (getenv("LK_APISTATS")) win_dump_apistats(); lk_log("audio gaps %llu, %llu ms", (unsigned long long)g_underruns, (unsigned long long)(g_underrun_frames * 1000 / LK_AUDIO_RATE)); lk_log("host_exit(%d) after %u ms, %llu guest instructions, slept %llu ms, %u presents, host code %llu ms", code, host_ticks_ms(), &cpu32_icount ? (unsigned long long)cpu32_icount : 0ull, (unsigned long long)(g_slept_us / 1000), g_presents, &cpu32_host_ns ? (unsigned long long)(cpu32_host_ns / 1000000) : 0ull); exit(code); }
void host_fatal(const char *msg) { fprintf(stderr, "FATAL: %s\n", msg); }

static FILE *g_wav;
static uint64_t g_wav_frames;
static void wav_close(void) {
  if (!g_wav) return;
  uint32_t data = (uint32_t)(g_wav_frames * 4);
  fseek(g_wav, 4, SEEK_SET); uint32_t v = 36 + data; fwrite(&v, 4, 1, g_wav);
  fseek(g_wav, 40, SEEK_SET); fwrite(&data, 4, 1, g_wav);
  fclose(g_wav); g_wav = NULL;
}
static void audio_pump(void) {
  static int tried;
  if (!g_wav && !tried && getenv("LK_WAV")) {
    tried = 1;
    g_wav = fopen(getenv("LK_WAV"), "wb");
    if (g_wav) {
    uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0";
    uint32_t rate = LK_AUDIO_RATE, br = rate * 4; uint16_t ba = 4, bits = 16;
    memcpy(h + 24, &rate, 4); memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);
    fwrite(h, 1, 44, g_wav);
    atexit(wav_close);
    }
  }
  uint64_t want = (uint64_t)host_ticks_ms() * LK_AUDIO_RATE / 1000;
  static int16_t buf[4096 * 2];
  while (g_wav_frames < want) {
    int n = (int)(want - g_wav_frames > 4096 ? 4096 : want - g_wav_frames);
    lk_audio_mix(buf, n);
    if (g_wav) fwrite(buf, 4, (size_t)n, g_wav);
    g_wav_frames += (uint64_t)n;
  }
}
void host_present(const uint8_t *pix, int pitch, int w, int h, const uint32_t *pal) {
  g_presents++;
  audio_pump();
  uint32_t now = host_ticks_ms();
  if (g_max_ms && now > g_max_ms) host_exit(0);
  if (!g_shots || now < g_next_shot) return;
  g_next_shot = now + g_shot_ms;
  char p[512];
  snprintf(p, sizeof p, "%s/f%04d.ppm", g_shots, g_shotn++);
  FILE *f = fopen(p, "wb");
  if (!f) return;
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      uint32_t c = pal[pix[y * pitch + x]];
      fputc(c & 255, f); fputc((c >> 8) & 255, f); fputc((c >> 16) & 255, f);
    }
  fclose(f);
}

/* scripted input */
typedef struct { uint32_t t; int type, x, y, key; } sev;
static sev g_ev[2048];
static int g_nev, g_iev;
static void parse_script(const char *s) {
  while (s && *s && g_nev < 2000) {
    uint32_t t; char cmd[16]; int x = 0, y = 0, x2 = 0, y2 = 0;
    if (sscanf(s, " %u:%15s %d %d %d %d", &t, cmd, &x, &y, &x2, &y2) >= 2) {
      if (!strcmp(cmd, "type")) { /* type <word>: WM_CHAR events, 80 ms apart */
        char wd[64] = "";
        sscanf(s, " %*u:%*s %63s", wd);
        for (int k = 0; wd[k] && g_nev < 2000; k++) g_ev[g_nev++] = (sev){t + (uint32_t)k * 80, HEV_CHAR, 0, 0, (unsigned char)wd[k]};
      }
      if (!strcmp(cmd, "down")) g_ev[g_nev++] = (sev){t, HEV_LDOWN, x, y, 0};
      if (!strcmp(cmd, "up")) g_ev[g_nev++] = (sev){t, HEV_LUP, x, y, 0};
      if (!strcmp(cmd, "drag")) { /* drag x y x2 y2 over 600 ms */
        g_ev[g_nev++] = (sev){t, HEV_MOUSEMOVE, x, y, 0};
        g_ev[g_nev++] = (sev){t + 30, HEV_LDOWN, x, y, 0};
        for (int k = 1; k <= 20; k++) g_ev[g_nev++] = (sev){t + 30 + (uint32_t)k * 30, HEV_MOUSEMOVE, x + (x2 - x) * k / 20, y + (y2 - y) * k / 20, 0};
        g_ev[g_nev++] = (sev){t + 700, HEV_LUP, x2, y2, 0};
      }
      if (!strcmp(cmd, "click")) {
        g_ev[g_nev++] = (sev){t, HEV_MOUSEMOVE, x, y, 0};
        g_ev[g_nev++] = (sev){t + 30, HEV_LDOWN, x, y, 0};
        g_ev[g_nev++] = (sev){t + 120, HEV_LUP, x, y, 0};
      } else if (!strcmp(cmd, "move")) g_ev[g_nev++] = (sev){t, HEV_MOUSEMOVE, x, y, 0};
      else if (!strcmp(cmd, "key")) { g_ev[g_nev++] = (sev){t, HEV_KEYDOWN, 0, 0, x}; g_ev[g_nev++] = (sev){t + 50, HEV_KEYUP, 0, 0, x}; }
      else if (!strcmp(cmd, "quit")) g_ev[g_nev++] = (sev){t, HEV_QUIT, 0, 0, 0};
    }
    const char *semi = strchr(s, ';');
    s = semi ? semi + 1 : NULL;
  }
}
int host_poll_event(host_event *ev) {
  if (getenv("LK_POLLSTAT")) { /* how often the program asks for input (test aid) */
    static uint32_t sec, n;
    uint32_t t = host_ticks_ms() / 1000;
    if (t != sec) { if (n) lk_log("pollstat %us: %u polls", sec, n); sec = t; n = 0; }
    n++;
  }
  if (g_iev < g_nev && host_ticks_ms() >= g_ev[g_iev].t) {
    sev *e = &g_ev[g_iev++];
    ev->type = e->type; ev->x = e->x; ev->y = e->y; ev->key = e->key;
    return 1;
  }
  return 0;
}
void host_audio_start(void) {}
void host_audio_lock(void) {}
void host_audio_unlock(void) {}

static void on_segv(int sig) {
  void *bt[64];
  int n = backtrace(bt, 64);
  fprintf(stderr, "signal %d: eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x\n", sig, R.eax, R.ebx,
          R.ecx, R.edx, R.esi, R.edi, R.ebp, R.esp);
  backtrace_symbols_fd(bt, n, 2);
  _exit(3);
}
int main(int argc, char **argv) {
  signal(SIGSEGV, on_segv);
  signal(SIGBUS, on_segv);
  clock_gettime(CLOCK_MONOTONIC, &g_t0);
  g_base = getenv("LK_BASE") ? getenv("LK_BASE") : "/work";
  g_shots = getenv("LK_SHOTS");
  if (getenv("LK_SHOT_MS")) g_shot_ms = (uint32_t)atoi(getenv("LK_SHOT_MS"));
  if (getenv("LK_MAXMS")) g_max_ms = (uint32_t)atoi(getenv("LK_MAXMS"));
  parse_script(getenv("LK_SCRIPT"));
  if (getenv("LK_MIDITEST")) {
    /* render a MIDI file through the synth to LK_WAV and exit */
    extern int midi_test_play(const char *);
    int ms = midi_test_play(getenv("LK_MIDITEST"));
    fprintf(stderr, "midi test: %d ms\n", ms);
    FILE *w = fopen(getenv("LK_WAV") ? getenv("LK_WAV") : "midi.wav", "wb");
    uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0";
    uint32_t rate = (uint32_t)lk_audio_out_rate, br = rate * 4, frames = (uint32_t)((uint64_t)(ms + 1500) * rate / 1000), data = frames * 4, riff = 36 + data;
    uint16_t ba = 4, bits = 16;
    memcpy(h + 4, &riff, 4); memcpy(h + 24, &rate, 4); memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &data, 4);
    fwrite(h, 1, 44, w);
    static int16_t buf[1024 * 2];
    for (uint32_t i = 0; i < frames; i += 1024) { int k = frames - i > 1024 ? 1024 : (int)(frames - i); lk_audio_mix(buf, k); fwrite(buf, 4, (size_t)k, w); }
    fclose(w);
    return 0;
  }
#ifdef LK_INTERP
  /* the program and its data come from the user's disc image (or extracted files) in the game folder */
  (void)argc; (void)argv;
  uint8_t *img = NULL;
  uint32_t n = 0;
  char cmd[256], err[512];
  if (!lk_boot(g_base, &img, &n, cmd, sizeof cmd, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 1; }
#else
  const char *imgp = argc > 1 ? argv[1] : "acer.bin";
  FILE *f = fopen(imgp, "rb");
  if (!f) { fprintf(stderr, "cannot open %s\n", imgp); return 1; }
  static uint8_t img[0xb0000];
  size_t n = fread(img, 1, sizeof img, f);
  fclose(f);
  char cmd[256] = "TREE\\START.PAC";
  char p[600];
  snprintf(p, sizeof p, "%s/CMDLINE.TXT", g_base);
  FILE *c = fopen(p, "rb");
  if (c) {
    size_t k = fread(cmd, 1, sizeof cmd - 1, c);
    cmd[k] = 0;
    fclose(c);
    char *e = cmd + strlen(cmd);
    while (e > cmd && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
  }
#endif
  extern int lk_main(const uint8_t *, uint32_t, const char *);
  return lk_main(img, (uint32_t)n, cmd);
}
