/* LexiKIDS port: Win16 API (USER, GDI, KERNEL, KEYBOARD) for the recompiled Win386 program.
 *
 * Arguments arrive in C order in a[] (the Win386 covers are pascal: the first argument is deepest on the stack).
 * Structures are 16-bit Windows layouts; pointers inside them are flat 32-bit guest addresses unless noted.
 * Callbacks (window/timer procs) are CALLBACKPTR values from GetProc16 (lk_hle_getproc16 below). */
#include "lk_cpu.h"
#include "lk_win.h"
#include "lk_host.h"
#include "lk_vfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <ctype.h>

#define U16(x) ((uint32_t)(x) & 0xffffu)
#define S16(x) ((int32_t)(int16_t)(x))
static char *GS(uint32_t a) { return a ? (char *)MEM + a : (char *)""; }

/* ================================================================================================ callbacks */
#define NCB 256
typedef struct { uint32_t fn; int type; int nargs; uint8_t sizes[10]; } cbent;
static cbent g_cb[NCB];
static int g_ncb = 1;
static const int8_t CB_SIGS[18][10] = {
  {2, 2, 2, 4, -1}, {2, 2, -1}, {4, 4, 2, 4, -1}, {2, 4, 4, 2, 4, -1}, {4, 4, -1}, {2, 4, 2, -1}, {2, 2, 2, 2, -1},
  {2, 4, -1}, {2, -1}, {2, 2, 4, -1}, {2, 2, 2, -1}, {2, 2, 4, 4, 4, 4, 4, 4, -1}, {-1}, {2, 4, 4, 2, 4, 4, -1},
  {4, -1}, {4, 2, 4, -1}, {4, 2, 4, 4, -1}, {2, 4, -1}};
#define CBSEL 0xfff7u /* fake selector of CALLBACKPTR values */
static uint32_t cb_make(uint32_t fn, int type) {
  for (int i = 1; i < g_ncb; i++)
    if (g_cb[i].fn == fn && g_cb[i].type == type) return (CBSEL << 16) | (uint32_t)(i * 4);
  if (g_ncb >= NCB) lk_fatal("too many callbacks");
  cbent *c = &g_cb[g_ncb];
  c->fn = fn; c->type = type; c->nargs = 0;
  if (type >= 0 && type < 18)
    for (int k = 0; CB_SIGS[type][k] != -1; k++) c->sizes[c->nargs++] = (uint8_t)CB_SIGS[type][k];
  lk_log("GetProc16(%06x, type %d) -> callback %d", fn, type, g_ncb);
  return (CBSEL << 16) | (uint32_t)(g_ncb++ * 4);
}
static cbent *cb_get(uint32_t cbp) {
  if ((cbp >> 16) != CBSEL) return NULL;
  int i = (int)(cbp & 0xffff) / 4;
  if (i <= 0 || i >= g_ncb) return NULL;
  return &g_cb[i];
}
uint32_t (*win_cb16_hook)(uint32_t cbp, int n, const uint32_t *args);
/* call a CALLBACKPTR with 16-bit style arguments (words are zero-extended) */
static uint32_t cb_call(uint32_t cbp, int n, const uint32_t *args) {
  cbent *c = cb_get(cbp);
  if (!c && win_cb16_hook && (cbp >> 16) != CBSEL) return win_cb16_hook(cbp, n, args);
  if (!c) { lk_log("call of unknown callback %08x", cbp); return 0; }
  uint32_t a2[10];
  for (int i = 0; i < n && i < 10; i++) a2[i] = (i < c->nargs && c->sizes[i] == 2) ? (args[i] & 0xffff) : args[i];
  return lk_guest_call_far(c->fn, n, a2);
}
int lk_hle_getproc16(void) {
  uint32_t fn = R.eax, type = R.edx;
  if (type >= 0x65 && type <= 0x84) lk_fatal("GetProc16 user-defined type %u", type);
  R.eax = cb_make(fn, (int)type);
  return 0;
}
int lk_hle_releaseproc16(void) { return 4; }

/* ================================================================================================ palette */
typedef struct { uint8_t r, g, b, f; } palent;
static palent g_syspal[256];
static int g_syspal_dirty = 1;

static void syspal_default(void) {
  static const uint8_t st[20][3] = {{0, 0, 0}, {128, 0, 0}, {0, 128, 0}, {128, 128, 0}, {0, 0, 128}, {128, 0, 128},
                                    {0, 128, 128}, {192, 192, 192}, {192, 220, 192}, {166, 202, 240}, {255, 251, 240},
                                    {160, 160, 164}, {128, 128, 128}, {255, 0, 0}, {0, 255, 0}, {255, 255, 0},
                                    {0, 0, 255}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255}};
  for (int i = 0; i < 256; i++) g_syspal[i] = (palent){0, 0, 0, 0};
  for (int i = 0; i < 10; i++) g_syspal[i] = (palent){st[i][0], st[i][1], st[i][2], 0};
  for (int i = 0; i < 10; i++) g_syspal[246 + i] = (palent){st[10 + i][0], st[10 + i][1], st[10 + i][2], 0};
}
static int pal_nearest(uint8_t r, uint8_t g, uint8_t b) {
  int best = 0, bd = 1 << 30;
  for (int i = 0; i < 256; i++) {
    int dr = g_syspal[i].r - r, dg = g_syspal[i].g - g, db = g_syspal[i].b - b;
    int d = dr * dr + dg * dg + db * db;
    if (d < bd) { bd = d; best = i; if (!d) break; }
  }
  return best;
}
static int color_index(uint32_t cr) {
  if ((cr >> 24) == 1) return (int)(cr & 0xff);              /* PALETTEINDEX */
  return pal_nearest(cr & 0xff, (cr >> 8) & 0xff, (cr >> 16) & 0xff);
}

/* ================================================================================================ GDI objects */
enum { OBJ_FREE, OBJ_BITMAP, OBJ_PALETTE, OBJ_BRUSH, OBJ_PEN, OBJ_FONT, OBJ_DC, OBJ_META, OBJ_ICON };
typedef struct {
  int type;
  int stock;
  /* bitmap */
  int w, h, bpp;            /* bpp 1 or 8 (stored 8 bits per pixel) */
  uint8_t *pix;
  /* palette */
  int npal;
  palent pal[256];
  /* brush/pen */
  uint32_t color;
  int style;
  int width;                /* pen width */
  int hatch;                /* brush: BS_HATCHED style */
  int patbpp;               /* brush: BS_PATTERN 8x8 (pat) of a 1 or 8 bpp bitmap */
  uint8_t pat[64];
  /* font: LOGFONT height, weight, italic, serif face */
  int fh, fweight, fitalic, fserif;
  /* dc */
  int dckind;               /* 0 screen/window, 1 memory */
  uint16_t hwnd, bmp, pal_h, brush, pen, font;
  uint32_t bkcolor, textcolor;
  int bkmode, rop2;
  int curx, cury;
  int vorgx, vorgy, worgx, worgy, vextx, vexty, wextx, wexty, mapmode;
  int saved;                /* SaveDC level */
} gobj;
#define NOBJ 4096
static gobj *g_obj[NOBJ];
#define HBASE 0x2000
static uint16_t obj_new(int type) {
  for (int i = 1; i < NOBJ; i++)
    if (!g_obj[i]) {
      g_obj[i] = (gobj *)calloc(1, sizeof(gobj));
      g_obj[i]->type = type;
      return (uint16_t)(HBASE + i * 4);
    }
  lk_fatal("out of GDI handles");
}
static gobj *obj(uint32_t h) {
  h &= 0xffff;
  if (h < HBASE || (h - HBASE) % 4) return NULL;
  int i = (int)(h - HBASE) / 4;
  return (i > 0 && i < NOBJ) ? g_obj[i] : NULL;
}
static void obj_free(uint32_t h) {
  gobj *o = obj(h);
  if (!o || o->stock) return;
  free(o->pix);
  free(o);
  g_obj[(U16(h) - HBASE) / 4] = NULL;
}

static uint8_t g_screen[SCREEN_W * SCREEN_H];
static uint16_t g_stock[20];
static uint16_t g_scr_bmp;

static uint16_t bmp_new(int w, int h, int bpp) {
  uint16_t hb = obj_new(OBJ_BITMAP);
  gobj *b = obj(hb);
  b->w = w; b->h = h; b->bpp = bpp;
  b->pix = (uint8_t *)calloc((size_t)(w > 0 ? w : 1) * (size_t)(h > 0 ? h : 1), 1);
  if (bpp == 1) memset(b->pix, 1, (size_t)(w > 0 ? w : 1) * (size_t)(h > 0 ? h : 1));
  return hb;
}

/* ================================================================================================ windows */
typedef struct {
  int used;
  char cls[64];
  uint32_t wndproc;
  uint32_t style, exstyle;
  int x, y, w, h;           /* window rect in screen coords */
  uint16_t parent;
  int visible, enabled;
  char title[128];
  uint32_t words[32];       /* window extra bytes (GetWindowWord/Long) */
  uint32_t gwl_style;
  uint16_t menu, id;
  int invalid;              /* needs WM_PAINT */
  int erase;
  int builtin;              /* 1 = system "button" class (handled here) */
  int pressed;
} wnd;
typedef struct { char name[64]; uint32_t wndproc; uint32_t style; uint16_t hcursor, hicon, hbr; int cbwnd; } wclass;
#define NWND 64
static wnd g_wnd[NWND];
static wclass g_cls[32];
static int g_ncls;
#define HWND_BASE 0x1000
static wnd *W(uint32_t h) {
  h &= 0xffff;
  if (h < HWND_BASE + 4 || (h - HWND_BASE) % 4) return NULL;
  int i = (int)(h - HWND_BASE) / 4;
  return (i < NWND && g_wnd[i].used) ? &g_wnd[i] : NULL;
}
static uint16_t hwnd_of(wnd *w) { return (uint16_t)(HWND_BASE + (w - g_wnd) * 4); }
static uint16_t g_capture, g_focus, g_active;
static uint16_t g_cursor = 1;         /* current cursor handle (0 = hidden) */
static int g_cursor_x = SCREEN_W / 2, g_cursor_y = SCREEN_H / 2;

/* client origin in screen coords (no frames or captions: every window is a client area) */
static void client_origin(uint16_t h, int *x, int *y) {
  *x = 0; *y = 0;
  wnd *w = W(h);
  while (w) { *x += w->x; *y += w->y; w = W(w->parent); }
}

/* ================================================================================================ messages */
typedef struct { uint16_t hwnd, msg, wparam; uint32_t lparam, time; int16_t x, y; } qmsg;
#define NQ 512
static qmsg g_q[NQ];
static int g_qh, g_qt;
static int g_quit, g_quit_code;
static void post(uint16_t hwnd, uint16_t msg, uint16_t wp, uint32_t lp) {
  int n = (g_qt + 1) % NQ;
  if (n == g_qh) { lk_log("message queue full, dropping %04x", msg); return; }
  g_q[g_qt] = (qmsg){hwnd, msg, wp, lp, host_ticks_ms(), (int16_t)g_cursor_x, (int16_t)g_cursor_y};
  g_qt = n;
}
void win_post(uint16_t hwnd, uint16_t msg, uint16_t wp, uint32_t lp) { post(hwnd, msg, wp, lp); }
static uint32_t button_proc(uint16_t h, uint32_t msg, uint32_t wp, uint32_t lp);
static uint32_t send(uint16_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
  wnd *w = W(hwnd);
  if (w && w->builtin) return button_proc(hwnd, msg & 0xffff, wp & 0xffff, lp);
  if (!w || !w->wndproc) return 0;
  uint32_t args[4] = {hwnd, msg & 0xffff, wp & 0xffff, lp};
  return cb_call(w->wndproc, 4, args);
}

/* timers */
typedef struct { int used; uint16_t hwnd, id; uint32_t ms, next, proc; } wtimer;
static wtimer g_tm[32];

/* ================================================================================================ presentation */
static uint32_t g_last_present;
static uint32_t g_hostpal[256];
/* app cursor (CreateCursor): 32x32 AND/XOR */
typedef struct { int used, hx, hy, w, h; uint8_t andm[128], xorm[128]; } wcursor;
static wcursor g_cur[16];
#define HCUR_BASE 0x0e00
static void present(int force) {
  uint32_t now = host_ticks_ms();
  if (!force && now - g_last_present < 15) return;
  g_last_present = now;
  for (int i = 0; i < 256; i++) g_hostpal[i] = g_syspal[i].r | (g_syspal[i].g << 8) | ((uint32_t)g_syspal[i].b << 16);
  static uint8_t frame[SCREEN_W * SCREEN_H];
  memcpy(frame, g_screen, sizeof frame);
  /* cursor overlay */
  int ci = (int)U16(g_cursor) - HCUR_BASE;
  if (g_cursor && ci >= 0 && ci < 16 && g_cur[ci].used) {
    wcursor *c = &g_cur[ci];
    int wb = (c->w + 7) / 8;
    int black = pal_nearest(0, 0, 0), white = pal_nearest(255, 255, 255);
    for (int y = 0; y < c->h; y++)
      for (int x = 0; x < c->w; x++) {
        int sx = g_cursor_x - c->hx + x, sy = g_cursor_y - c->hy + y;
        if (sx < 0 || sy < 0 || sx >= SCREEN_W || sy >= SCREEN_H) continue;
        int bit = 7 - (x & 7);
        int a = (c->andm[y * wb + x / 8] >> bit) & 1, xo = (c->xorm[y * wb + x / 8] >> bit) & 1;
        uint8_t *p = &frame[sy * SCREEN_W + sx];
        if (!a) *p = xo ? (uint8_t)white : (uint8_t)black;
        else if (xo) *p = (uint8_t)(255 - *p);
      }
  } else if (g_cursor) {
    /* system arrow */
    static const char *arrow[] = {"X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X",
                                  "X........X", "X.....XXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "     X..X",
                                  "      XX"};
    int black = pal_nearest(0, 0, 0), white = pal_nearest(255, 255, 255);
    for (int y = 0; y < 17; y++)
      for (int x = 0; arrow[y][x]; x++) {
        int sx = g_cursor_x + x, sy = g_cursor_y + y;
        if (sx >= SCREEN_W || sy >= SCREEN_H) continue;
        if (arrow[y][x] == 'X') frame[sy * SCREEN_W + sx] = (uint8_t)black;
        else if (arrow[y][x] == '.') frame[sy * SCREEN_W + sx] = (uint8_t)white;
      }
  }
  host_present(frame, SCREEN_W, SCREEN_W, SCREEN_H, g_hostpal);
}

/* ================================================================================================ input pump */
static uint16_t window_at(int x, int y) {
  /* topmost visible window containing the point: deepest child first */
  uint16_t best = 0;
  int depth = -1;
  for (int i = 1; i < NWND; i++) {
    wnd *w = &g_wnd[i];
    if (!w->used || !w->visible) continue;
    int ox, oy;
    client_origin(hwnd_of(w), &ox, &oy);
    if (x < ox || y < oy || x >= ox + w->w || y >= oy + w->h) continue;
    int d = 0;
    for (wnd *p = W(w->parent); p; p = W(p->parent)) d++;
    if (d >= depth) { depth = d; best = hwnd_of(w); }
  }
  return best;
}
static int g_buttons;
static void mouse_msg(uint16_t msg, int x, int y) {
  uint16_t h = g_capture ? g_capture : window_at(x, y);
  if (!h) return;
  if (!g_capture) {
    uint32_t r = send(h, 0x0020 /*WM_SETCURSOR*/, h, (uint32_t)msg << 16 | 1 /*HTCLIENT*/);
    (void)r;
  }
  int ox, oy;
  client_origin(h, &ox, &oy);
  uint32_t lp = (U16(x - ox)) | (U16(y - oy) << 16);
  post(h, msg, (uint16_t)g_buttons, lp);
}
static uint16_t vk_state[256];
static void pump_host(void) {
  host_event ev;
  while (host_poll_event(&ev)) {
    switch (ev.type) {
      case HEV_QUIT: g_quit = 1; lk_log("host asked to quit"); host_exit(0);
      case HEV_MOUSEMOVE: g_cursor_x = ev.x; g_cursor_y = ev.y; mouse_msg(0x200, ev.x, ev.y); break;
      case HEV_LDOWN: g_cursor_x = ev.x; g_cursor_y = ev.y; g_buttons |= 1; vk_state[1] = 0x8000; mouse_msg(0x201, ev.x, ev.y); break;
      case HEV_LUP: g_cursor_x = ev.x; g_cursor_y = ev.y; g_buttons &= ~1; vk_state[1] = 0; mouse_msg(0x202, ev.x, ev.y); break;
      case HEV_RDOWN: g_buttons |= 2; vk_state[2] = 0x8000; mouse_msg(0x204, ev.x, ev.y); break;
      case HEV_RUP: g_buttons &= ~2; vk_state[2] = 0; mouse_msg(0x205, ev.x, ev.y); break;
      case HEV_KEYDOWN: vk_state[ev.key & 255] = 0x8000; if (g_focus || g_active) post(g_focus ? g_focus : g_active, 0x100, (uint16_t)ev.key, 1); break;
      case HEV_KEYUP: vk_state[ev.key & 255] = 0; if (g_focus || g_active) post(g_focus ? g_focus : g_active, 0x101, (uint16_t)ev.key, 0xc0000001u); break;
      case HEV_CHAR: if (g_focus || g_active) post(g_focus ? g_focus : g_active, 0x102, (uint16_t)ev.key, 1); break;
    }
  }
}

/* fill a guest MSG (16-bit layout, 18 bytes) */
static void put_msg(uint32_t p, const qmsg *m) {
  W16(p, m->hwnd); W16(p + 2, m->msg); W16(p + 4, m->wparam); W32(p + 6, m->lparam); W32(p + 10, m->time);
  W16(p + 14, (uint16_t)m->x); W16(p + 16, (uint16_t)m->y);
}

/* one round of message generation; returns 1 if a message is available in the queue */
static int g_paint_rr;
static int gen_messages(void) {
  pump_host();
  snd_pump();
  if (g_qh != g_qt) return 1;
  uint32_t now = host_ticks_ms();
  for (int i = 0; i < 32; i++) {
    wtimer *t = &g_tm[i];
    if (t->used && (int32_t)(now - t->next) >= 0) {
      t->next = now + (t->ms ? t->ms : 1);
      post(t->hwnd, 0x113, t->id, t->proc);
      return 1;
    }
  }
  for (int k = 0; k < NWND; k++) {
    int i = (g_paint_rr + k) % NWND;
    if (g_wnd[i].used && g_wnd[i].invalid && g_wnd[i].visible) {
      g_paint_rr = i + 1;
      post(hwnd_of(&g_wnd[i]), 0x000f, 0, 0);
      g_wnd[i].invalid = 0; /* re-set by InvalidateRect; BeginPaint validates */
      return 1;
    }
  }
  return 0;
}
static int next_timer_ms(void) {
  uint32_t now = host_ticks_ms();
  int best = 10;
  for (int i = 0; i < 32; i++)
    if (g_tm[i].used) {
      int d = (int)(g_tm[i].next - now);
      if (d < best) best = d < 0 ? 0 : d;
    }
  return best;
}

/* ================================================================================================ DCs */
static uint16_t dc_new(int kind, uint16_t hwnd) {
  uint16_t h = obj_new(OBJ_DC);
  gobj *d = obj(h);
  d->dckind = kind; d->hwnd = hwnd;
  d->bkcolor = 0xffffff; d->textcolor = 0; d->bkmode = 2; d->rop2 = 13;
  d->brush = g_stock[0]; d->pen = g_stock[7]; d->font = g_stock[13];
  d->vextx = d->vexty = d->wextx = d->wexty = 1; d->mapmode = 1;
  d->bmp = kind ? g_stock[19] : g_scr_bmp;
  return h;
}
/* surface + origin of a DC */
typedef struct { uint8_t *pix; int w, h, pitch, ox, oy; int clipx0, clipy0, clipx1, clipy1; int bpp; } surf;
static int dc_surf(uint32_t hdc, surf *s) {
  gobj *d = obj(hdc);
  if (!d || d->type != OBJ_DC) return 0;
  gobj *b = obj(d->bmp);
  if (!b || !b->pix) return 0;
  s->pix = b->pix; s->w = b->w; s->h = b->h; s->pitch = b->w; s->bpp = b->bpp;
  s->ox = 0; s->oy = 0;
  s->clipx0 = 0; s->clipy0 = 0; s->clipx1 = b->w; s->clipy1 = b->h;
  if (!d->dckind && d->hwnd) {
    wnd *w = W(d->hwnd);
    client_origin(d->hwnd, &s->ox, &s->oy);
    if (w) {
      s->clipx0 = s->ox; s->clipy0 = s->oy; s->clipx1 = s->ox + w->w; s->clipy1 = s->oy + w->h;
      if (s->clipx1 > b->w) s->clipx1 = b->w;
      if (s->clipy1 > b->h) s->clipy1 = b->h;
      if (s->clipx0 < 0) s->clipx0 = 0;
      if (s->clipy0 < 0) s->clipy0 = 0;
    }
  }
  /* logical -> device: MM_TEXT with viewport/window origins */
  s->ox += d->vorgx - d->worgx;
  s->oy += d->vorgy - d->worgy;
  return 1;
}
static inline void sput(surf *s, int x, int y, uint8_t c) {
  x += s->ox; y += s->oy;
  if (x < s->clipx0 || y < s->clipy0 || x >= s->clipx1 || y >= s->clipy1) return;
  s->pix[y * s->pitch + x] = c;
}
static void fill_rect(surf *s, int x0, int y0, int x1, int y1, uint8_t c) {
  x0 += s->ox; x1 += s->ox; y0 += s->oy; y1 += s->oy;
  if (x0 < s->clipx0) x0 = s->clipx0;
  if (y0 < s->clipy0) y0 = s->clipy0;
  if (x1 > s->clipx1) x1 = s->clipx1;
  if (y1 > s->clipy1) y1 = s->clipy1;
  for (int y = y0; y < y1; y++) memset(s->pix + y * s->pitch + x0, c, x1 > x0 ? (size_t)(x1 - x0) : 0);
}
static int brush_index(uint32_t hbr, int *hollow) {
  gobj *b = obj(hbr);
  *hollow = 0;
  if (!b) return 0;
  if (b->style == 1) { *hollow = 1; return 0; }
  return color_index(b->color);
}
static uint8_t rop3(uint32_t rop, uint8_t d, uint8_t s, uint8_t p) {
  switch (rop) {
    case 0x00CC0020: return s;
    case 0x008800C6: return d & s;
    case 0x00EE0086: return d | s;
    case 0x00660046: return d ^ s;
    case 0x00330008: return (uint8_t)~s;
    case 0x00440328: return s & (uint8_t)~d;
    case 0x00BB0226: return d | (uint8_t)~s;
    case 0x00F00021: return p;
    case 0x005A0049: return d ^ p;
    case 0x00550009: return (uint8_t)~d;
    case 0x00000042: return 0;
    case 0x00FF0062: return 255;
    case 0x00C000CA: return s & p;
    case 0x00B8074A: return (uint8_t)((s & d) | (~s & p)); /* PSDPxax: s ? d : p */
    case 0x00E20746: return (uint8_t)((s & p) | (~s & d)); /* DSPDxax */
    default: return s;
  }
}

/* ================================================================================================ DIBs */
typedef struct { int w, h, bpp, topdown; uint32_t bits; int ncol; uint8_t map[256]; int stride; } dibinfo;
static uint32_t g_dibpal_cache_key;
static uint8_t g_dibpal_cache[256];
static int dib_parse(uint32_t bmi, uint32_t bits, uint32_t usage, uint32_t hdc, dibinfo *d) {
  uint32_t hs = M32(bmi);
  if (hs == 40) {
    d->w = (int32_t)M32(bmi + 4);
    int32_t h = (int32_t)M32(bmi + 8);
    d->bpp = M16(bmi + 14);
    d->topdown = h < 0;
    d->h = h < 0 ? -h : h;
    d->ncol = (int)M32(bmi + 32);
    if (M32(bmi + 16) != 0) { lk_log("compressed DIB (%u) not supported", M32(bmi + 16)); return 0; }
  } else if (hs == 12) {
    d->w = M16(bmi + 4); d->h = M16(bmi + 6); d->bpp = M16(bmi + 10); d->topdown = 0; d->ncol = 0;
  } else { lk_log("bad DIB header size %u", hs); return 0; }
  if (d->bpp <= 8 && !d->ncol) d->ncol = 1 << d->bpp;
  d->bits = bits;
  d->stride = ((d->w * d->bpp + 31) / 32) * 4;
  uint32_t ct = bmi + hs;
  if (d->bpp > 8) { lk_log("DIB %d bpp not supported", d->bpp); return 0; }
  for (int i = 0; i < 256; i++) d->map[i] = (uint8_t)i;
  if (usage == 1) { /* DIB_PAL_COLORS: indices into the DC's logical palette = system palette (identity) */
    for (int i = 0; i < d->ncol && i < 256; i++) d->map[i] = (uint8_t)M16(ct + i * 2);
  } else {
    /* RGB table: map each entry to the nearest system palette color (cache by checksum) */
    uint32_t key = 0x811c9dc5u;
    for (int i = 0; i < d->ncol * 4; i++) key = (key ^ MEM[ct + i]) * 16777619u;
    for (int i = 0; i < 256; i++) key = (key ^ g_syspal[i].r ^ (g_syspal[i].g << 8) ^ (g_syspal[i].b << 16)) * 16777619u;
    if (key == g_dibpal_cache_key) memcpy(d->map, g_dibpal_cache, 256);
    else {
      for (int i = 0; i < d->ncol && i < 256; i++) {
        uint8_t b = MEM[ct + i * 4], g = MEM[ct + i * 4 + 1], r = MEM[ct + i * 4 + 2];
        if (g_syspal[i].r == r && g_syspal[i].g == g && g_syspal[i].b == b) d->map[i] = (uint8_t)i;
        else d->map[i] = (uint8_t)pal_nearest(r, g, b);
      }
      g_dibpal_cache_key = key;
      memcpy(g_dibpal_cache, d->map, 256);
    }
  }
  (void)hdc;
  return 1;
}
static inline uint8_t dib_px(const dibinfo *d, int x, int y) {
  if (x < 0 || y < 0 || x >= d->w || y >= d->h) return 0;
  int row = d->topdown ? y : d->h - 1 - y;
  const uint8_t *p = MEM + d->bits + (size_t)row * d->stride;
  switch (d->bpp) {
    case 8: return d->map[p[x]];
    case 4: return d->map[(p[x >> 1] >> ((x & 1) ? 0 : 4)) & 15];
    case 1: return d->map[(p[x >> 3] >> (7 - (x & 7))) & 1];
  }
  return 0;
}
/* blit a DIB rect (source rows in "top-down" coordinates) to a surface, optionally stretched */
static void dib_blit(surf *s, int dx, int dy, int dw, int dh, const dibinfo *d, int sx, int sy, int sw, int sh, uint32_t rop) {
  if (dw <= 0 || dh <= 0 || sw == 0 || sh == 0) return;
  int flipx = sw < 0, flipy = sh < 0;
  if (flipx) sw = -sw;
  if (flipy) sh = -sh;
  for (int y = 0; y < dh; y++) {
    int py = dy + y + s->oy;
    if (py < s->clipy0 || py >= s->clipy1) continue;
    int syy = sy + (int)((int64_t)y * sh / dh);
    if (flipy) syy = sy + sh - 1 - (syy - sy);
    int row = d->topdown ? syy : d->h - 1 - syy;
    if (row < 0 || row >= d->h) continue;
    uint8_t *dst = s->pix + (size_t)py * s->pitch;
    if (d->bpp == 8 && dw == sw && !flipx && rop == 0xCC0020) {
      const uint8_t *src = MEM + d->bits + (size_t)row * d->stride;
      int x0 = dx + s->ox, xs = sx;
      int n = dw;
      if (x0 < s->clipx0) { xs += s->clipx0 - x0; n -= s->clipx0 - x0; x0 = s->clipx0; }
      if (x0 + n > s->clipx1) n = s->clipx1 - x0;
      if (xs < 0) { x0 -= xs; n += xs; xs = 0; }
      if (xs + n > d->w) n = d->w - xs;
      for (int k = 0; k < n; k++) dst[x0 + k] = d->map[src[xs + k]];
      continue;
    }
    for (int x = 0; x < dw; x++) {
      int px = dx + x + s->ox;
      if (px < s->clipx0 || px >= s->clipx1) continue;
      int sxx = sx + (int)((int64_t)x * sw / dw);
      if (flipx) sxx = sx + sw - 1 - (sxx - sx);
      uint8_t c = dib_px(d, sxx, syy);
      dst[px] = rop == 0xCC0020 ? c : rop3(rop, dst[px], c, 0);
    }
  }
}

/* ================================================================================================ INI files */
typedef struct { char sec[64], key[64], val[256]; } inient;
typedef struct { char name[260]; int loaded; int n; inient e[256]; } inifile;
static inifile g_ini[4];
static inifile *ini_get(const char *file) {
  const char *b = strrchr(file, '\\');
  b = b ? b + 1 : file;
  for (int i = 0; i < 4; i++)
    if (g_ini[i].loaded && !strcasecmp(g_ini[i].name, b)) return &g_ini[i];
  for (int i = 0; i < 4; i++)
    if (!g_ini[i].loaded) {
      inifile *f = &g_ini[i];
      f->loaded = 1;
      snprintf(f->name, sizeof f->name, "%s", b);
      char hp[1024];
      char rp[300];
      snprintf(rp, sizeof rp, "\\%s", b);
      dos_to_host(rp, hp, sizeof hp, 1);  /* case-insensitive lookup in the base dir */
      FILE *fp = vfs_fopen(hp, "rb");
      if (!fp) { lk_log("ini %s: no file (defaults)", b); return f; }
      char line[512], sec[64] = "";
      while (fgets(line, sizeof line, fp)) {
        char *p = line;
        while (isspace((unsigned char)*p)) p++;
        char *e = p + strlen(p);
        while (e > p && isspace((unsigned char)e[-1])) *--e = 0;
        if (*p == ';' || !*p) continue;
        if (*p == '[') { char *q = strchr(p, ']'); if (q) *q = 0; snprintf(sec, sizeof sec, "%s", p + 1); continue; }
        char *eq = strchr(p, '=');
        if (!eq || f->n >= 256) continue;
        *eq = 0;
        char *k = p, *v = eq + 1;
        char *ke = k + strlen(k);
        while (ke > k && isspace((unsigned char)ke[-1])) *--ke = 0;
        while (isspace((unsigned char)*v)) v++;
        inient *en = &f->e[f->n++];
        snprintf(en->sec, sizeof en->sec, "%s", sec);
        snprintf(en->key, sizeof en->key, "%s", k);
        snprintf(en->val, sizeof en->val, "%s", v);
      }
      fclose(fp);
      lk_log("ini %s: %d entries", b, f->n);
      return f;
    }
  return &g_ini[0];
}
static uint32_t api_GetPrivateProfileString(const uint32_t *a) {
  const char *sec = GS(a[0]), *file = GS(a[5]);
  const char *def = GS(a[2]);
  uint32_t buf = a[3], size = U16(a[4]);
  inifile *f = ini_get(file);
  if (!size) return 0;
  if (!a[1]) { /* list keys of the section */
    uint32_t o = 0;
    for (int i = 0; i < f->n; i++)
      if (f->e[i].key[0] && !strcasecmp(f->e[i].sec, sec)) {
        size_t l = strlen(f->e[i].key);
        if (o + l + 2 > size) break;
        memcpy(MEM + buf + o, f->e[i].key, l + 1);
        o += (uint32_t)l + 1;
      }
    MEM[buf + o] = 0;
    return o;
  }
  const char *key = GS(a[1]);
  const char *v = def;
  /* what the original installer writes to KA.INI: General MIDI tunes (MidiChoice "Wave Table/General MIDI") */
  if (!strcasecmp(sec, "tree") && !strcasecmp(key, "tuneFileExtension") && !*def) v = ".WGM";
  /* the Paint program saves pictures to [PAINT] directoryout (chosen at install time): a BILDER folder here */
  if (!strcasecmp(sec, "PAINT") && !strcasecmp(key, "directoryout")) {
    v = "C:\\LEXIKIDS\\BILDER";
    char hp[1024];
    dos_to_host("\\BILDER", hp, sizeof hp, 1);
    mkdir(hp, 0777);
  }
  for (int i = 0; i < f->n; i++)
    if (f->e[i].key[0] && !strcasecmp(f->e[i].sec, sec) && !strcasecmp(f->e[i].key, key)) { v = f->e[i].val; break; }
  size_t l = strlen(v);
  if (l >= size) l = size - 1;
  memmove(MEM + buf, v, l);
  MEM[buf + l] = 0;
  lk_log("GetPrivateProfileString [%s] %s (%s) = '%s'", sec, key, file, GS(buf));
  return (uint32_t)l;
}
/* write an ini file back (Windows keeps them on disk; we save after every change) */
static void ini_save(inifile *f) {
  char hp[1024];
  { char rp[300]; snprintf(rp, sizeof rp, "\\%s", f->name); dos_to_host(rp, hp, sizeof hp, 1); }
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.new", hp);
  FILE *fp = fopen(tmp, "wb");
  if (!fp) { lk_log("ini %s: cannot write %s", f->name, tmp); return; }
  for (int i = 0; i < f->n; i++) {
    if (!f->e[i].sec[0] && !f->e[i].key[0]) continue;
    int first = 1;
    for (int j = 0; j < i; j++) if (!strcasecmp(f->e[j].sec, f->e[i].sec)) { first = 0; break; }
    if (!first) continue;
    fprintf(fp, "[%s]\r\n", f->e[i].sec);
    for (int j = i; j < f->n; j++)
      if (f->e[j].key[0] && !strcasecmp(f->e[j].sec, f->e[i].sec)) fprintf(fp, "%s=%s\r\n", f->e[j].key, f->e[j].val);
    fprintf(fp, "\r\n");
  }
  fclose(fp);
  remove(hp);
  if (rename(tmp, hp)) lk_log("ini %s: rename failed", f->name);
}
static uint32_t api_WritePrivateProfileString(const uint32_t *a) {
  lk_log("WritePrivateProfileString [%s] %s = %s (%s)", GS(a[0]), a[1] ? GS(a[1]) : "(null)", a[2] ? GS(a[2]) : "(null)", GS(a[3]));
  inifile *f = ini_get(GS(a[3]));
  int changed = 0;
  if (!a[1]) { /* delete the whole section */
    for (int i = 0; i < f->n; i++) if (!strcasecmp(f->e[i].sec, GS(a[0]))) { f->e[i].key[0] = 0; changed = 1; }
  } else {
    int i;
    for (i = 0; i < f->n; i++)
      if (f->e[i].key[0] && !strcasecmp(f->e[i].sec, GS(a[0])) && !strcasecmp(f->e[i].key, GS(a[1]))) break;
    if (i < f->n) {
      if (!a[2]) { f->e[i].key[0] = 0; changed = 1; }                              /* delete the key */
      else if (strcmp(f->e[i].val, GS(a[2]))) { snprintf(f->e[i].val, sizeof f->e[i].val, "%s", GS(a[2])); changed = 1; }
    } else if (a[2] && f->n < 256) {
      inient *e = &f->e[f->n++];
      snprintf(e->sec, sizeof e->sec, "%s", GS(a[0]));
      snprintf(e->key, sizeof e->key, "%s", GS(a[1]));
      snprintf(e->val, sizeof e->val, "%s", GS(a[2]));
      changed = 1;
    }
  }
  if (changed) ini_save(f);
  return 1;
}

/* ================================================================================================ API table */
typedef uint32_t (*apifn)(const uint32_t *a);
#define API(n) static uint32_t api_##n(const uint32_t *a)

/* ---- KERNEL */
API(GetModuleFileName) { const char *p = "D:\\SUPPORT\\ACER.EXE"; uint32_t n = U16(a[2]); if (n) { strncpy(GS(a[1]), p, n); MEM[a[1] + n - 1] = 0; } return (uint32_t)strlen(GS(a[1])); }
API(GetModuleHandle) { (void)a; return 0; }
API(GetProfileString) {
  const char *def = GS(a[2]);
  uint32_t n = U16(a[4]);
  if (n) { strncpy(GS(a[3]), def, n); MEM[a[3] + n - 1] = 0; }
  lk_log("GetProfileString [%s] %s -> default '%s'", GS(a[0]), GS(a[1]), def);
  return (uint32_t)strlen(GS(a[3]));
}
API(GetWindowsDirectory) { const char *p = "C:\\WINDOWS"; uint32_t n = U16(a[1]); if (n > strlen(p)) strcpy(GS(a[0]), p); return (uint32_t)strlen(p); }
API(GetWinFlags) { (void)a; return 0x0001 | 0x0020 | 0x0008 | 0x0400; }
static uint32_t g_env;
API(GetDOSEnvironment) {
  (void)a;
  uint32_t env = g_env;
  if (!env) {
    static const char e[] = "PATH=C:\\WINDOWS\0COMSPEC=C:\\COMMAND.COM\0TEMP=C:\\LEXIKIDS\\TEMP\0";
    env = gmalloc(sizeof e + 1);
    memcpy(MEM + env, e, sizeof e);
    MEM[env + sizeof e] = 0;
    /* the engine extracts tunes (and other single files) to ~~KA####.TMP files in TEMP */
    char hp[1024];
    dos_to_host("C:\\LEXIKIDS\\TEMP", hp, sizeof hp, 1);
    mkdir(hp, 0777);
    uint16_t s = sel_alloc(env, 0xffff);
    env = g_env = (uint32_t)s << 16;
  }
  return env;
}
API(SetErrorMode) { (void)a; return 0; }
API(GetSelectorBase) { return sel_base((uint16_t)a[0]); }
API(GlobalAlloc) {
  uint32_t size = a[1];
  uint32_t p = gmalloc(size ? size : 16);
  uint16_t s = sel_alloc(p, size ? size - 1 : 15);
  return s;
}
API(GlobalLock) { return U16(a[0]) ? (U16(a[0]) << 16) : 0; }
API(GlobalUnlock) { (void)a; return 0; }
API(GlobalFree) { uint32_t b = sel_base((uint16_t)a[0]); if (b) gfree(b); sel_free((uint16_t)a[0]); return 0; }
API(GlobalSize) { return sel_limit((uint16_t)a[0]) + 1; }
API(GlobalPageLock) { (void)a; return 1; }
API(GlobalPageUnlock) { (void)a; return 0; }
API(LoadLibrary) { lk_log("LoadLibrary(%s): not available", GS(a[0])); return 2; }
API(FreeLibrary) { (void)a; return 0; }
API(GetProcAddress) { lk_log("GetProcAddress(%x, %s)", a[0], (a[1] >> 16) ? GS(a[1]) : "#"); return 0; }
API(WinExec) { lk_log("WinExec(%s, %u): not supported", GS(a[0]), a[1]); return 2; }
extern uint32_t dos_read(int h, uint32_t buf, uint32_t n);
extern uint32_t dos_write(int h, uint32_t buf, uint32_t n);
API(_lread) { return dos_read((int)U16(a[0]), far2flat(a[1]), U16(a[2])); }
API(_lwrite) { return dos_write((int)U16(a[0]), a[1], U16(a[2])); }

/* ---- TOOLHELP: the engine sizes its caches and decides "low memory / slow system" (no music, no animation) from this */
extern uint32_t gheap_free(void);
API(MemManInfo) {
  uint32_t p = a[0];
  if ((p >> 16) && sel_valid((uint16_t)(p >> 16))) p = far2flat(p);
  uint32_t freeb = gheap_free(), pages = freeb / 4096;
  W32(p + 4, freeb);                   /* dwLargestFreeBlock */
  W32(p + 8, pages);                   /* dwMaxPagesAvailable */
  W32(p + 12, pages * 3 / 4);          /* dwMaxPagesLockable */
  W32(p + 16, LK_MEM_SIZE / 4096 * 4); /* dwTotalLinearSpace (pages) */
  W32(p + 20, pages);                  /* dwTotalUnlockedPages */
  W32(p + 24, pages);                  /* dwFreePages */
  W32(p + 28, LK_MEM_SIZE / 4096);     /* dwTotalPages */
  W32(p + 32, pages * 2);              /* dwFreeLinearSpace */
  W32(p + 36, 0);                      /* dwSwapFilePages */
  W16(p + 40, 4096);                   /* wPageSize */
  lk_log("MemManInfo(%x): %u KB free", a[0], freeb >> 10);
  return 1;
}
API(GlobalFirst) { (void)a; return 0; }
API(GlobalNext) { (void)a; return 0; }

/* Win386 supervisor services */
API(AllocAlias16) { uint16_t s = sel_alloc(a[0], 0xffff); W32(a[1], (uint32_t)s << 16); return 0; }
API(FreeAlias16) { sel_free((uint16_t)(a[0] >> 16)); return 0; }
API(w386_GrowHeap) { uint32_t p = gmalloc(a[0]); lk_log("heap grow %u -> %08x", a[0], p); return p; }
static int g_w386_errno;
API(w386_access) {
  char hp[1024];
  int ok = dos_to_host(GS(a[0]), hp, sizeof hp, 0);
  lk_log("w386_access(%s, %x, %x) -> %d", GS(a[0]), a[1], a[2], ok);
  g_w386_errno = ok ? 0 : 2;
  return ok ? 0 : 0xffffffffu;
}
API(w386_unlink) { char hp[1024]; dos_to_host(GS(a[0]), hp, sizeof hp, 0); lk_log("w386_unlink(%s)", GS(a[0])); return remove(hp) ? 0xffffffffu : 0; }
API(w386_errno) { (void)a; return (uint32_t)g_w386_errno; }
extern uint32_t w386_int(int no, uint32_t in, uint32_t out, uint32_t sregs);
API(w386_26) { return w386_int((int)a[0], a[1], a[2], 0); }
API(w386_27) { return w386_int((int)a[0], a[1], a[2], a[3]); }
API(w386_28) { return w386_int(0x21, a[0], a[1], 0); }
API(w386_36) { return w386_int(0x21, a[0], a[1], a[2]); }

/* ---- USER: windows */
API(RegisterClass) {
  uint32_t wc = a[0];
  if (g_ncls >= 32) return 0;
  wclass *c = &g_cls[g_ncls++];
  c->style = M16(wc);
  c->wndproc = M32(wc + 2);
  c->cbwnd = S16(M16(wc + 8));
  c->hcursor = (uint16_t)M16(wc + 12);
  c->hbr = (uint16_t)M16(wc + 14);
  uint32_t nm = M32(wc + 0x16);
  snprintf(c->name, sizeof c->name, "%s", (nm >> 16) && nm < LK_MEM_SIZE ? GS(nm) : "?");
  lk_log("RegisterClass %s proc %08x style %x", c->name, c->wndproc, c->style);
  return (uint32_t)(0xc000 + g_ncls);
}
static wclass *cls_find(const char *n) {
  for (int i = 0; i < g_ncls; i++)
    if (!strcasecmp(g_cls[i].name, n)) return &g_cls[i];
  return NULL;
}
API(CreateWindow) {
  const char *cn = GS(a[0]);
  wclass *c = cls_find(cn);
  int i;
  for (i = 1; i < NWND && g_wnd[i].used; i++);
  if (i == NWND) return 0;
  wnd *w = &g_wnd[i];
  memset(w, 0, sizeof *w);
  w->used = 1;
  snprintf(w->cls, sizeof w->cls, "%s", cn);
  snprintf(w->title, sizeof w->title, "%s", GS(a[1]));
  w->style = a[2];
  w->gwl_style = a[2];
  int x = S16(a[3]), y = S16(a[4]), cw = S16(a[5]), ch = S16(a[6]);
  w->parent = (uint16_t)a[7];
  w->menu = (uint16_t)a[8];
  w->id = (uint16_t)a[8];
  if (!w->parent) { /* top-level windows fill the screen (the program is full screen) */
    if (x == (int16_t)0x8000) x = 0;
    if (y == (int16_t)0x8000) y = 0;
    if (cw == (int16_t)0x8000 || cw <= 0) cw = SCREEN_W;
    if (ch == (int16_t)0x8000 || ch <= 0) ch = SCREEN_H;
  }
  w->x = x; w->y = y; w->w = cw; w->h = ch;
  w->wndproc = c ? c->wndproc : 0;
  if (!c && !strcasecmp(cn, "button")) w->builtin = 1;
  w->visible = (a[2] & 0x10000000u) != 0;
  w->enabled = 1;
  w->invalid = 1;
  uint16_t h = hwnd_of(w);
  lk_log("CreateWindow %s '%s' style %08x %d,%d %dx%d parent %x -> %x", cn, w->title, a[2], x, y, cw, ch, w->parent, h);
  if (!c && !w->builtin) lk_log("  class %s not registered", cn);
  /* WM_NCCREATE / WM_CREATE with a CREATESTRUCT (16-bit layout) addressed by a 16:16 pointer */
  uint32_t cs = gmalloc(32);
  W32(cs, a[10]); W16(cs + 4, WIN_HINSTANCE); W16(cs + 6, w->menu); W16(cs + 8, w->parent);
  W16(cs + 10, (uint16_t)ch); W16(cs + 12, (uint16_t)cw); W16(cs + 14, (uint16_t)y); W16(cs + 16, (uint16_t)x);
  W32(cs + 18, a[2]); W32(cs + 22, 0); W32(cs + 26, 0);
  uint16_t css = sel_alloc(cs, 31);
  uint32_t csfp = (uint32_t)css << 16;
  send(h, 0x0081 /*WM_NCCREATE*/, 0, csfp);
  uint32_t r = send(h, 0x0001 /*WM_CREATE*/, 0, csfp);
  if ((int32_t)(int16_t)r == -1) { lk_log("  WM_CREATE failed"); w->used = 0; return 0; }
  send(h, 0x0005 /*WM_SIZE*/, 0, U16(cw) | (U16(ch) << 16));
  send(h, 0x0003 /*WM_MOVE*/, 0, U16(x) | (U16(y) << 16));
  return h;
}
API(DestroyWindow) {
  wnd *w = W(a[0]);
  if (!w) return 0;
  uint16_t h = (uint16_t)a[0];
  for (int i = 1; i < NWND; i++)
    if (g_wnd[i].used && g_wnd[i].parent == h) api_DestroyWindow((uint32_t[]){hwnd_of(&g_wnd[i])});
  send(h, 0x0002 /*WM_DESTROY*/, 0, 0);
  send(h, 0x0082 /*WM_NCDESTROY*/, 0, 0);
  w->used = 0;
  if (g_capture == h) g_capture = 0;
  if (g_focus == h) g_focus = 0;
  if (g_active == h) g_active = 0;
  return 1;
}
API(ShowWindow) {
  wnd *w = W(a[0]);
  if (!w) return 0;
  int was = w->visible;
  int cmd = (int)U16(a[1]);
  w->visible = cmd != 0;
  if (w->visible && !was) {
    w->invalid = 1;
    send((uint16_t)a[0], 0x0018 /*WM_SHOWWINDOW*/, 1, 0);
    if (!w->parent) {
      g_active = (uint16_t)a[0];
      send((uint16_t)a[0], 0x001c /*WM_ACTIVATEAPP*/, 1, 0);
      send((uint16_t)a[0], 0x0006 /*WM_ACTIVATE*/, 1, 0);
      if (!g_focus) { g_focus = (uint16_t)a[0]; send(g_focus, 0x0007 /*WM_SETFOCUS*/, 0, 0); }
    }
  }
  return (uint32_t)was;
}
API(UpdateWindow) {
  wnd *w = W(a[0]);
  if (w && w->invalid && w->visible) { w->invalid = 0; send((uint16_t)a[0], 0x000f, 0, 0); }
  return 1;
}
API(InvalidateRect) {
  wnd *w = W(a[0]);
  if (w) { w->invalid = 1; if (U16(a[2])) w->erase = 1; }
  else if (!U16(a[0])) for (int i = 1; i < NWND; i++) if (g_wnd[i].used) g_wnd[i].invalid = 1;
  return 1;
}
API(BeginPaint) {
  wnd *w = W(a[0]);
  uint32_t ps = a[1];
  memset(MEM + ps, 0, 32);
  uint16_t dc = dc_new(0, (uint16_t)a[0]);
  W16(ps, dc);
  W16(ps + 2, 0);
  W16(ps + 4, 0); W16(ps + 6, 0);
  W16(ps + 8, w ? (uint16_t)w->w : SCREEN_W); W16(ps + 10, w ? (uint16_t)w->h : SCREEN_H);
  if (w) w->invalid = 0;
  return dc;
}
API(EndPaint) { obj_free(M16(a[1])); return 1; }
API(DefWindowProc) {
  uint32_t msg = U16(a[1]);
  switch (msg) {
    case 0x0010: api_DestroyWindow(a); return 0;            /* WM_CLOSE */
    case 0x000f: { wnd *w = W(a[0]); if (w) w->invalid = 0; return 0; }
    case 0x0014: return 1;                                  /* WM_ERASEBKGND */
    case 0x0081: return 1;                                  /* WM_NCCREATE */
    case 0x0084: return 1;                                  /* WM_NCHITTEST: HTCLIENT */
    case 0x0020: {                                          /* WM_SETCURSOR: class cursor */
      wnd *w = W(a[0]);
      wclass *c = w ? cls_find(w->cls) : NULL;
      if (c && c->hcursor) g_cursor = c->hcursor;
      return 1;
    }
  }
  return 0;
}
API(CallWindowProc) { uint32_t args[4] = {a[1], a[2], a[3], a[4]}; return cb_call(a[0], 4, args); }
API(SendMessage) { return send((uint16_t)a[0], a[1], a[2], a[3]); }
API(PostMessage) { post((uint16_t)a[0], (uint16_t)a[1], (uint16_t)a[2], a[3]); return 1; }
API(PostQuitMessage) { g_quit = 1; g_quit_code = (int)S16(a[0]); post(0, 0x0012, (uint16_t)a[0], 0); return 0; }
API(GetMessage) {
  for (;;) {
    if (g_qh != g_qt || gen_messages()) {
      qmsg m = g_q[g_qh];
      g_qh = (g_qh + 1) % NQ;
      put_msg(a[0], &m);
      return m.msg == 0x0012 ? 0 : 1;
    }
    present(0);
    int t = next_timer_ms();
    host_sleep_ms(t > 5 ? 5 : (uint32_t)t);
  }
}
static uint32_t g_peek_idle;
API(PeekMessage) {
  if (g_qh != g_qt || gen_messages()) {
    g_peek_idle = 0;
    qmsg m = g_q[g_qh];
    if (U16(a[4]) & 1) g_qh = (g_qh + 1) % NQ;
    put_msg(a[0], &m);
    return 1;
  }
  present(0);
  /* a program spinning on PeekMessage: give the host some time */
  if (++g_peek_idle > 50) { host_sleep_ms(1); g_peek_idle = 0; }
  return 0;
}
API(TranslateMessage) { (void)a; return 0; }
API(DispatchMessage) {
  uint32_t p = a[0];
  uint16_t h = (uint16_t)M16(p), msg = (uint16_t)M16(p + 2), wp = (uint16_t)M16(p + 4);
  uint32_t lp = M32(p + 6);
  if (msg == 0x0113 && lp) { uint32_t args[4] = {h, msg, wp, host_ticks_ms()}; return cb_call(lp, 4, args); }
  return send(h, msg, wp, lp);
}
API(IsDialogMessage) { (void)a; return 0; }
API(CallMsgFilter) { (void)a; return 0; }
API(SetTimer) {
  int i;
  uint16_t id = (uint16_t)a[1];
  for (i = 0; i < 32; i++) if (g_tm[i].used && g_tm[i].hwnd == (uint16_t)a[0] && g_tm[i].id == id) break;
  if (i == 32) for (i = 0; i < 32 && g_tm[i].used; i++);
  if (i == 32) return 0;
  if (!U16(a[0])) id = (uint16_t)(0x100 + i);
  g_tm[i] = (wtimer){1, (uint16_t)a[0], id, U16(a[2]), host_ticks_ms() + U16(a[2]), a[3]};
  lk_log("SetTimer(%x, %u, %u ms, %08x) -> %u", a[0], a[1], U16(a[2]), a[3], id);
  return id;
}
API(KillTimer) {
  for (int i = 0; i < 32; i++) if (g_tm[i].used && g_tm[i].hwnd == (uint16_t)a[0] && g_tm[i].id == (uint16_t)a[1]) { g_tm[i].used = 0; return 1; }
  return 0;
}
API(GetClientRect) { wnd *w = W(a[0]); W16(a[1], 0); W16(a[1] + 2, 0); W16(a[1] + 4, w ? (uint16_t)w->w : SCREEN_W); W16(a[1] + 6, w ? (uint16_t)w->h : SCREEN_H); return 1; }
API(GetWindowRect) {
  wnd *w = W(a[0]);
  int ox = 0, oy = 0;
  client_origin((uint16_t)a[0], &ox, &oy);
  W16(a[1], (uint16_t)ox); W16(a[1] + 2, (uint16_t)oy);
  W16(a[1] + 4, (uint16_t)(ox + (w ? w->w : SCREEN_W))); W16(a[1] + 6, (uint16_t)(oy + (w ? w->h : SCREEN_H)));
  return 1;
}
API(ClientToScreen) { int ox, oy; client_origin((uint16_t)a[0], &ox, &oy); W16(a[1], (uint16_t)(S16(M16(a[1])) + ox)); W16(a[1] + 2, (uint16_t)(S16(M16(a[1] + 2)) + oy)); return 0; }
API(ScreenToClient) { int ox, oy; client_origin((uint16_t)a[0], &ox, &oy); W16(a[1], (uint16_t)(S16(M16(a[1])) - ox)); W16(a[1] + 2, (uint16_t)(S16(M16(a[1] + 2)) - oy)); return 0; }
API(MoveWindow) {
  wnd *w = W(a[0]);
  if (!w) return 0;
  w->x = S16(a[1]); w->y = S16(a[2]); w->w = S16(a[3]); w->h = S16(a[4]);
  if (!w->parent && (w->w > SCREEN_W || w->h > SCREEN_H)) { w->x = 0; w->y = 0; w->w = SCREEN_W; w->h = SCREEN_H; }
  send((uint16_t)a[0], 0x0005, 0, U16(w->w) | (U16(w->h) << 16));
  if (U16(a[5])) w->invalid = 1;
  return 1;
}
API(SetWindowPos) {
  wnd *w = W(a[0]);
  if (!w) return 0;
  uint32_t fl = U16(a[6]);
  if (!(fl & 2)) { w->x = S16(a[2]); w->y = S16(a[3]); }
  if (!(fl & 1)) { w->w = S16(a[4]); w->h = S16(a[5]); }
  if (!w->parent) { w->x = 0; w->y = 0; w->w = SCREEN_W; w->h = SCREEN_H; }
  if (fl & 0x40) { w->visible = 1; w->invalid = 1; }
  if (fl & 0x80) w->visible = 0;
  if (!(fl & 1)) send((uint16_t)a[0], 0x0005, 0, U16(w->w) | (U16(w->h) << 16));
  return 1;
}
API(GetParent) { wnd *w = W(a[0]); return w ? w->parent : 0; }
API(IsIconic) { (void)a; return 0; }
API(EnableWindow) { wnd *w = W(a[0]); if (w) w->enabled = (int)U16(a[1]); return 0; }
API(SetFocus) { uint16_t old = g_focus; g_focus = (uint16_t)a[0]; if (old != g_focus) { if (old) send(old, 0x0008, g_focus, 0); if (g_focus) send(g_focus, 0x0007, old, 0); } return old; }
API(GetFocus) { (void)a; return g_focus; }
API(SetCapture) { uint16_t o = g_capture; g_capture = (uint16_t)a[0]; return o; }
API(ReleaseCapture) { (void)a; g_capture = 0; return 0; }
API(GetWindowWord) {
  wnd *w = W(a[0]);
  int idx = S16(a[1]);
  if (!w) return 0;
  if (idx == -6) return WIN_HINSTANCE;
  if (idx == -8) return w->parent;
  if (idx == -12) return w->id;
  if (idx >= 0 && idx < 126) { uint16_t v; memcpy(&v, (uint8_t *)w->words + idx, 2); return v; }
  return 0;
}
API(GetWindowLong) {
  wnd *w = W(a[0]);
  int idx = S16(a[1]);
  if (!w) return 0;
  if (idx == -4) return w->wndproc;
  if (idx == -16) return w->gwl_style;
  if (idx == -20) return w->exstyle;
  if (idx >= 0 && idx < 124) { uint32_t v; memcpy(&v, (uint8_t *)w->words + idx, 4); return v; }
  return 0;
}
API(SetWindowLong) {
  wnd *w = W(a[0]);
  int idx = S16(a[1]);
  if (!w) return 0;
  uint32_t old = api_GetWindowLong(a);
  if (idx == -4) w->wndproc = a[2];
  else if (idx == -16) w->gwl_style = w->style = a[2];
  else if (idx == -20) w->exstyle = a[2];
  else if (idx >= 0 && idx < 124) memcpy((uint8_t *)w->words + idx, &a[2], 4);
  return old;
}
API(SetClassWord) {
  wnd *w = W(a[0]);
  wclass *c = w ? cls_find(w->cls) : NULL;
  int idx = S16(a[1]);
  if (!c) return 0;
  uint32_t old = 0;
  if (idx == -12) { old = c->hcursor; c->hcursor = (uint16_t)a[2]; }
  else if (idx == -10) { old = c->hbr; c->hbr = (uint16_t)a[2]; }
  else if (idx == -14) { old = c->hicon; c->hicon = (uint16_t)a[2]; }
  return old;
}
API(GetClassName) { wnd *w = W(a[0]); const char *n = w ? w->cls : ""; uint32_t m = U16(a[2]); if (m) { strncpy(GS(a[1]), n, m); MEM[a[1] + m - 1] = 0; } return (uint32_t)strlen(GS(a[1])); }
API(SetWindowText) { wnd *w = W(a[0]); uint32_t p = far2flat(a[1]); if (w) snprintf(w->title, sizeof w->title, "%s", GS(p)); return 1; }
API(GetDlgItem) { for (int i = 1; i < NWND; i++) if (g_wnd[i].used && g_wnd[i].parent == (uint16_t)a[0] && g_wnd[i].id == (uint16_t)a[1]) return hwnd_of(&g_wnd[i]); return 0; }
API(WindowFromPoint) { return window_at(S16(a[0] & 0xffff), S16(a[0] >> 16)); }
API(GetSystemMetrics) {
  switch (S16(a[0])) {
    case 0: return SCREEN_W; case 1: return SCREEN_H;
    case 2: case 3: return 16;          /* scroll bar sizes */
    case 4: return 20;                  /* SM_CYCAPTION */
    case 5: case 6: return 1;           /* border */
    case 7: case 8: return 4;           /* dialog frame */
    case 11: case 12: return 32;        /* icon */
    case 13: case 14: return 32;        /* cursor */
    case 15: return 20;                 /* SM_CYMENU */
    case 16: return SCREEN_W; case 17: return SCREEN_H - 20;
    case 19: return 1;                  /* SM_MOUSEPRESENT */
    case 32: case 33: return 4;         /* frame */
    case 43: return 2;                  /* SM_CMOUSEBUTTONS */
  }
  return 0;
}
API(GetCursorPos) { W16(a[0], (uint16_t)g_cursor_x); W16(a[0] + 2, (uint16_t)g_cursor_y); return 1; }
API(SetCursorPos) { g_cursor_x = S16(a[0]); g_cursor_y = S16(a[1]); return 0; }
API(SetCursor) { uint16_t o = g_cursor; g_cursor = (uint16_t)a[0]; return o; }
API(LoadCursor) { (void)a; return 1; }
API(LoadIcon) { (void)a; return 2; }
API(CreateCursor) {
  int i;
  for (i = 0; i < 16 && g_cur[i].used; i++);
  if (i == 16) return 1;
  wcursor *c = &g_cur[i];
  c->used = 1; c->hx = S16(a[1]); c->hy = S16(a[2]); c->w = S16(a[3]); c->h = S16(a[4]);
  int wb = (c->w + 7) / 8;
  int n = wb * c->h;
  if (n > 128) n = 128;
  memcpy(c->andm, MEM + a[5], (size_t)n);
  memcpy(c->xorm, MEM + a[6], (size_t)n);
  return (uint32_t)(HCUR_BASE + i);
}
API(DestroyCursor) { int i = (int)U16(a[0]) - HCUR_BASE; if (i >= 0 && i < 16) g_cur[i].used = 0; return 1; }
API(CreateIcon) { (void)a; return 3; }
/* MessageBox: a modal box drawn over the screen; buttons by type (OK, OK/Cancel, Yes/No(/Cancel), Retry/Cancel) */
static uint32_t api_MessageBox(const uint32_t *a);
API(MessageBeep) { (void)a; return 0; }
API(GetKeyState) { return vk_state[U16(a[0]) & 255]; }
API(GetKeyboardState) { for (int i = 0; i < 256; i++) MEM[a[0] + i] = vk_state[i] ? 0x80 : 0; return 0; }
API(ToAscii) {
  uint32_t vk = U16(a[0]);
  int c = 0;
  if (vk >= 'A' && vk <= 'Z') c = (int)vk + ((vk_state[0x10] & 0x8000) ? 0 : 32);
  else if ((vk >= '0' && vk <= '9') || vk == ' ' || vk == 13 || vk == 8 || vk == 27) c = (int)vk;
  if (!c) return 0;
  W16(a[3], (uint16_t)c);
  return 1;
}
/* menus: kept as handles only */
static uint16_t g_menu_next = 0x0800;
API(CreateMenu) { (void)a; return g_menu_next++; }
API(CreatePopupMenu) { (void)a; return g_menu_next++; }
API(AppendMenu) { (void)a; return 1; }
API(DestroyMenu) { (void)a; return 1; }
API(SetMenu) { wnd *w = W(a[0]); if (w) w->menu = (uint16_t)a[1]; return 1; }
API(GetMenu) { wnd *w = W(a[0]); return w ? w->menu : 0; }
API(DrawMenuBar) { (void)a; return 0; }
API(EnableMenuItem) { (void)a; return 0; }
API(GetSystemMenu) { (void)a; return 0x7ff; }
API(TrackPopupMenu) { (void)a; return 0; }
API(CreateDialog) { lk_log("CreateDialog(%s) not supported", (a[1] >> 16) ? GS(a[1]) : "#id"); return 0; }
API(WinHelp) { (void)a; return 0; }
API(SetRectEmpty) { memset(MEM + a[0], 0, 8); return 0; }
API(FillRect) {
  surf s;
  if (!dc_surf(a[0], &s)) return 0;
  uint32_t r = a[1];
  int hollow;
  uint32_t hbr = U16(a[2]);
  int c;
  if (hbr >= 1 && hbr <= 31) c = color_index(0); /* system color brushes */
  else c = brush_index(hbr, &hollow);
  fill_rect(&s, S16(M16(r)), S16(M16(r + 2)), S16(M16(r + 4)), S16(M16(r + 6)), (uint8_t)c);
  return 1;
}
/* clipboard */
API(OpenClipboard) { (void)a; return 0; }
API(CloseClipboard) { (void)a; return 1; }
API(EmptyClipboard) { (void)a; return 1; }
API(GetClipboardData) { (void)a; return 0; }
API(SetClipboardData) { (void)a; return 0; }
API(IsClipboardFormatAvailable) { (void)a; return 0; }

/* ---- GDI */
API(GetDC) { return dc_new(0, (uint16_t)a[0]); }
API(ReleaseDC) { obj_free(a[1]); return 1; }
API(CreateDC) { lk_log("CreateDC(%s)", GS(a[0])); return dc_new(0, 0); }
API(CreateCompatibleDC) { return dc_new(1, 0); }
API(DeleteDC) { obj_free(a[0]); return 1; }
API(SaveDC) { gobj *d = obj(a[0]); return d ? (uint32_t)++d->saved : 0; }
API(RestoreDC) { gobj *d = obj(a[0]); if (d && d->saved) d->saved--; return 1; }
API(GetDeviceCaps) {
  switch (S16(a[1])) {
    case 0: return 0x30a;      /* DRIVERVERSION */
    case 2: return 1;          /* TECHNOLOGY: DT_RASDISPLAY */
    case 4: return 208; case 6: return 156; /* HORZSIZE/VERTSIZE mm */
    case 8: return SCREEN_W; case 10: return SCREEN_H;
    case 12: return 8;         /* BITSPIXEL */
    case 14: return 1;         /* PLANES */
    case 16: return 6; case 18: return 4; case 20: return 1; /* NUMBRUSHES/PENS/MARKERS */
    case 22: return 1;         /* NUMFONTS */
    case 24: return 20;        /* NUMCOLORS */
    case 26: return 32;        /* PDEVICESIZE */
    case 38: return 0x7f99;    /* RASTERCAPS: incl. RC_PALETTE, RC_BITBLT, RC_DI_BITMAP, RC_STRETCHDIB */
    case 40: return 36; case 42: return 36; case 44: return 51; /* ASPECTX/Y/XY */
    case 88: case 90: return 96; /* LOGPIXELSX/Y */
    case 104: return 256;      /* SIZEPALETTE */
    case 106: return 20;       /* NUMRESERVED */
    case 108: return 18;       /* COLORRES */
  }
  return 0;
}
API(GetStockObject) { int i = (int)U16(a[0]); return (i >= 0 && i < 20) ? g_stock[i] : 0; }
API(SelectObject) {
  gobj *d = obj(a[0]), *o = obj(a[1]);
  if (!d || !o) return 0;
  uint16_t old = 0;
  switch (o->type) {
    case OBJ_BITMAP: old = d->bmp; d->bmp = (uint16_t)a[1]; break;
    case OBJ_BRUSH: old = d->brush; d->brush = (uint16_t)a[1]; break;
    case OBJ_PEN: old = d->pen; d->pen = (uint16_t)a[1]; break;
    case OBJ_FONT: old = d->font; d->font = (uint16_t)a[1]; break;
    default: return 0;
  }
  return old;
}
API(DeleteObject) { obj_free(a[0]); return 1; }
API(CreateSolidBrush) { uint16_t h = obj_new(OBJ_BRUSH); obj(h)->color = a[0]; return h; }
API(CreateFontIndirect) {
  uint16_t h = obj_new(OBJ_FONT);
  gobj *f = obj(h);
  uint32_t lf = a[0];
  f->fh = S16(M16(lf)); f->fweight = S16(M16(lf + 8)); f->fitalic = MEM[lf + 10] != 0;
  char face[33];
  snprintf(face, sizeof face, "%s", (char *)MEM + lf + 18);
  for (char *q = face; *q; q++) *q = (char)tolower((unsigned char)*q);
  f->fserif = strstr(face, "times") || strstr(face, "roman") || strstr(face, "serif");
  lk_log("CreateFontIndirect h %d weight %d italic %d '%s'", f->fh, f->fweight, f->fitalic, face);
  return h;
}
API(SetBkColor) { gobj *d = obj(a[0]); uint32_t o = d ? d->bkcolor : 0; if (d) d->bkcolor = a[1]; return o; }
API(SetBkMode) { gobj *d = obj(a[0]); uint32_t o = d ? (uint32_t)d->bkmode : 0; if (d) d->bkmode = (int)U16(a[1]); return o; }
API(SetROP2) { gobj *d = obj(a[0]); uint32_t o = d ? (uint32_t)d->rop2 : 0; if (d) d->rop2 = (int)U16(a[1]); return o; }
API(SetStretchBltMode) { (void)a; return 1; }
API(SetMapMode) { gobj *d = obj(a[0]); uint32_t o = d ? (uint32_t)d->mapmode : 1; if (d) d->mapmode = (int)U16(a[1]); return o; }
API(SetViewportOrgEx) { gobj *d = obj(a[0]); if (!d) return 0; if (a[3]) { W16(a[3], (uint16_t)d->vorgx); W16(a[3] + 2, (uint16_t)d->vorgy); } d->vorgx = S16(a[1]); d->vorgy = S16(a[2]); return 1; }
API(SetViewportExtEx) { gobj *d = obj(a[0]); if (!d) return 0; if (a[3]) { W16(a[3], (uint16_t)d->vextx); W16(a[3] + 2, (uint16_t)d->vexty); } d->vextx = S16(a[1]); d->vexty = S16(a[2]); return 1; }
API(SetWindowExtEx) { gobj *d = obj(a[0]); if (!d) return 0; if (a[3]) { W16(a[3], (uint16_t)d->wextx); W16(a[3] + 2, (uint16_t)d->wexty); } d->wextx = S16(a[1]); d->wexty = S16(a[2]); return 1; }
API(DPtoLP) { gobj *d = obj(a[0]); int n = S16(a[2]); for (int i = 0; i < n && d; i++) { uint32_t p = a[1] + i * 4; W16(p, (uint16_t)(S16(M16(p)) - d->vorgx + d->worgx)); W16(p + 2, (uint16_t)(S16(M16(p + 2)) - d->vorgy + d->worgy)); } return 1; }
API(LPtoDP) { gobj *d = obj(a[0]); int n = S16(a[2]); for (int i = 0; i < n && d; i++) { uint32_t p = a[1] + i * 4; W16(p, (uint16_t)(S16(M16(p)) + d->vorgx - d->worgx)); W16(p + 2, (uint16_t)(S16(M16(p + 2)) + d->vorgy - d->worgy)); } return 1; }
API(MoveToEx) { gobj *d = obj(a[0]); if (!d) return 0; if (a[3]) { W16(a[3], (uint16_t)d->curx); W16(a[3] + 2, (uint16_t)d->cury); } d->curx = S16(a[1]); d->cury = S16(a[2]); return 1; }
API(PatBlt) {
  gobj *d = obj(a[0]);
  surf s;
  if (!d || !dc_surf(a[0], &s)) return 0;
  int x = S16(a[1]), y = S16(a[2]), w = S16(a[3]), h = S16(a[4]);
  uint32_t rop = a[5];
  if (w < 0) { x += w; w = -w; }
  if (h < 0) { y += h; h = -h; }
  int hollow;
  uint8_t p = (uint8_t)brush_index(d->brush, &hollow);
  for (int yy = 0; yy < h; yy++) {
    int py = y + yy + s.oy;
    if (py < s.clipy0 || py >= s.clipy1) continue;
    for (int xx = 0; xx < w; xx++) {
      int px = x + xx + s.ox;
      if (px < s.clipx0 || px >= s.clipx1) continue;
      uint8_t *q = &s.pix[py * s.pitch + px];
      *q = rop3(rop, *q, 0, p);
    }
  }
  return 1;
}
API(BitBlt) {
  surf ds, ss;
  if (!dc_surf(a[0], &ds)) return 0;
  int x = S16(a[1]), y = S16(a[2]), w = S16(a[3]), h = S16(a[4]);
  int sx = S16(a[6]), sy = S16(a[7]);
  uint32_t rop = a[8];
  gobj *dd = obj(a[0]);
  if (!U16(a[5]) || !dc_surf(a[5], &ss)) { return api_PatBlt((uint32_t[]){a[0], a[1], a[2], a[3], a[4], rop}); }
  gobj *sd = obj(a[5]);
  int hollow;
  uint8_t p = (uint8_t)brush_index(dd->brush, &hollow);
  uint8_t mono_fg = (uint8_t)color_index(dd->textcolor), mono_bg = (uint8_t)color_index(dd->bkcolor);
  int mono = ss.bpp == 1 && ds.bpp != 1;
  int tomono = ss.bpp != 1 && ds.bpp == 1;
  uint8_t bkidx = (uint8_t)color_index(sd->bkcolor);
  /* overlapping copies within the same surface: copy through a temp row */
  static uint8_t row[4096];
  for (int yy = 0; yy < h; yy++) {
    int yv = (ss.pix == ds.pix && sy + ss.oy < y + ds.oy) ? h - 1 - yy : yy;
    int psy = sy + yv + ss.oy, pdy = y + yv + ds.oy;
    if (pdy < ds.clipy0 || pdy >= ds.clipy1) continue;
    if (w > 4096) w = 4096;
    for (int xx = 0; xx < w; xx++) {
      int psx = sx + xx + ss.ox;
      row[xx] = (psy >= 0 && psy < ss.h && psx >= 0 && psx < ss.w) ? ss.pix[psy * ss.pitch + psx] : 0;
    }
    for (int xx = 0; xx < w; xx++) {
      int pdx = x + xx + ds.ox;
      if (pdx < ds.clipx0 || pdx >= ds.clipx1) continue;
      uint8_t sc = row[xx];
      if (mono) sc = sc ? mono_bg : mono_fg;  /* 1 = background (white) */
      else if (tomono) sc = sc == bkidx ? 1 : 0;
      uint8_t *q = &ds.pix[pdy * ds.pitch + pdx];
      if (ds.bpp == 1 && !tomono) { *q = rop3(rop, *q, sc, p) ? 1 : 0; continue; }
      if (rop == 0x8800C6 && (mono || ss.bpp == 1)) { *q = (uint8_t)(*q & (sc ? 0xff : 0)); continue; }
      *q = rop3(rop, *q, sc, p);
    }
  }
  return 1;
}
API(StretchDIBits) {
  surf s;
  dibinfo d;
  if (!dc_surf(a[0], &s) || !dib_parse(a[10], a[9], U16(a[11]), a[0], &d)) return 0;
  int xd = S16(a[1]), yd = S16(a[2]), wd = S16(a[3]), hd = S16(a[4]);
  int xs = S16(a[5]), ys = S16(a[6]), ws = S16(a[7]), hs = S16(a[8]);
  /* source y is from the bottom for bottom-up DIBs: convert to top-down rows */
  int ys_top = d.topdown ? ys : d.h - ys - hs;
  dib_blit(&s, xd, yd, wd, hd, &d, xs, ys_top, ws, hs, a[12]);
  return (uint32_t)hd;
}
API(SetDIBitsToDevice) {
  surf s;
  dibinfo d;
  if (!dc_surf(a[0], &s) || !dib_parse(a[10], a[9], U16(a[11]), a[0], &d)) return 0;
  int xd = S16(a[1]), yd = S16(a[2]), w = S16(a[3]), h = S16(a[4]);
  int xs = S16(a[5]), ys = S16(a[6]);
  uint32_t start = U16(a[7]), nscan = U16(a[8]);
  /* bits hold scan lines [start, start+nscan) of the full DIB */
  dibinfo band = d;
  band.h = (int)nscan;
  int full_h = d.h;
  if (d.topdown) {
    dib_blit(&s, xd, yd, w, h, &band, xs, ys - (int)start, w, h, 0xCC0020);
  } else {
    /* bottom-up: DIB row r (from bottom) is band row r - start; source rect top in top-down coords */
    int top = full_h - ys - h;                 /* top-down row of the rect's top */
    int band_top = full_h - (int)start - (int)nscan;
    dib_blit(&s, xd, yd, w, h, &band, xs, top - band_top, w, h, 0xCC0020);
  }
  return nscan;
}
API(CreateDIBitmap) {
  uint32_t bmih = a[1];
  int w = (int32_t)M32(bmih + 4), h = (int32_t)M32(bmih + 8);
  if (h < 0) h = -h;
  uint16_t hb = bmp_new(w, h, 8);
  if ((a[2] & 4) && a[3]) { /* CBM_INIT */
    dibinfo d;
    if (dib_parse(a[4], a[3], U16(a[5]), a[0], &d)) {
      gobj *b = obj(hb);
      for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) b->pix[y * w + x] = dib_px(&d, x, y);
    }
  }
  return hb;
}
API(CreateCompatibleBitmap) {
  int w = S16(a[1]), h = S16(a[2]);
  gobj *d = obj(a[0]);
  int bpp = 8;
  if (d && d->dckind == 1) { gobj *b = obj(d->bmp); if (b && b->bpp == 1) bpp = 1; }
  return bmp_new(w, h, bpp);
}
API(CreateBitmap) {
  int w = S16(a[0]), h = S16(a[1]), planes = (int)U16(a[2]), bpp = (int)U16(a[3]);
  int bits = planes * bpp;
  uint16_t hb = bmp_new(w, h, bits == 1 ? 1 : 8);
  gobj *b = obj(hb);
  if (a[4]) {
    if (bits == 1) {
      int wb = ((w + 15) / 16) * 2;
      for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) b->pix[y * w + x] = (MEM[a[4] + y * wb + x / 8] >> (7 - (x & 7))) & 1;
    } else if (bits == 8) {
      int wb = ((w + 1) / 2) * 2;
      for (int y = 0; y < h; y++) memcpy(b->pix + y * w, MEM + a[4] + y * wb, (size_t)w);
    }
  }
  return hb;
}
API(GetBitmapBits) {
  gobj *b = obj(a[0]);
  if (!b || b->type != OBJ_BITMAP) return 0;
  uint32_t n = a[1];
  if (b->bpp == 8) {
    int wb = ((b->w + 1) / 2) * 2;
    uint32_t o = 0;
    for (int y = 0; y < b->h && o < n; y++)
      for (int x = 0; x < wb && o < n; x++, o++) MEM[a[2] + o] = x < b->w ? b->pix[y * b->w + x] : 0;
    return o;
  }
  return 0;
}
API(GetObject) {
  gobj *o = obj(a[0]);
  if (!o) return 0;
  uint32_t p = a[2];
  int n = S16(a[1]);
  if (o->type == OBJ_BITMAP) {
    uint8_t t[14] = {0};
    int wb = o->bpp == 1 ? ((o->w + 15) / 16) * 2 : ((o->w + 1) / 2) * 2;
    t[2] = (uint8_t)o->w; t[3] = (uint8_t)(o->w >> 8); t[4] = (uint8_t)o->h; t[5] = (uint8_t)(o->h >> 8);
    t[6] = (uint8_t)wb; t[7] = (uint8_t)(wb >> 8); t[8] = 1; t[9] = (uint8_t)o->bpp;
    memcpy(MEM + p, t, (size_t)(n < 14 ? n : 14));
    return (uint32_t)(n < 14 ? n : 14);
  }
  if (o->type == OBJ_PALETTE) { if (n >= 2) W16(p, (uint16_t)o->npal); return 2; }
  if (o->type == OBJ_FONT) { memset(MEM + p, 0, (size_t)(n < 50 ? n : 50)); if (n >= 2) W16(p, (uint16_t)o->fh); return (uint32_t)(n < 50 ? n : 50); }
  if (o->type == OBJ_BRUSH) { if (n >= 6) { W16(p, 0); W32(p + 2, o->color); } return 6; }
  return 0;
}
/* palettes */
static uint16_t g_realized_pal;
API(CreatePalette) {
  uint32_t lp = a[0];
  uint16_t h = obj_new(OBJ_PALETTE);
  gobj *o = obj(h);
  o->npal = (int)M16(lp + 2);
  if (o->npal > 256) o->npal = 256;
  memcpy(o->pal, MEM + lp + 4, (size_t)o->npal * 4);
  return h;
}
API(SelectPalette) { gobj *d = obj(a[0]); uint16_t o = d ? d->pal_h : 0; if (d) d->pal_h = (uint16_t)a[1]; return o; }
static void realize(gobj *p) {
  for (int i = 0; i < p->npal; i++) g_syspal[i] = p->pal[i];
  g_syspal_dirty = 1;
}
API(RealizePalette) {
  gobj *d = obj(a[0]);
  gobj *p = d ? obj(d->pal_h) : NULL;
  if (!p || p->type != OBJ_PALETTE || p->stock) return 0;
  realize(p);
  g_realized_pal = d->pal_h;
  return (uint32_t)p->npal;
}
API(AnimatePalette) {
  gobj *p = obj(a[0]);
  if (!p) return 0;
  int st = (int)U16(a[1]), n = (int)U16(a[2]);
  for (int i = 0; i < n && st + i < 256; i++) memcpy(&p->pal[st + i], MEM + a[3] + i * 4, 4);
  if (U16(a[0]) == g_realized_pal)
    for (int i = 0; i < n && st + i < 256; i++) g_syspal[st + i] = p->pal[st + i];
  return 1;
}
API(GetSystemPaletteEntries) {
  int st = (int)U16(a[1]), n = (int)U16(a[2]);
  if (a[3]) for (int i = 0; i < n && st + i < 256; i++) memcpy(MEM + a[3] + i * 4, &g_syspal[st + i], 4);
  return (uint32_t)n;
}
API(SelectPalette_dummy) { (void)a; return 0; }
/* text: bitmap fonts rasterized from DejaVu Sans / Serif (tools/mkfont.py), Windows-1252 */
#include "lk_fonts.inc"
static const lkfont *font_pick(gobj *f) {
  int h = f ? f->fh : 0, serif = f ? f->fserif : 0, want, bycell;
  if (!f || f->stock || h == 0) { want = 17; bycell = 1; }   /* the system font: about 16-17 pixels */
  else if (h > 0) { want = h; bycell = 1; }
  else { want = -h; bycell = 0; }
  const lkfont *best = &g_fonts[0];
  int bd = 1 << 30;
  for (size_t i = 0; i < sizeof g_fonts / sizeof g_fonts[0]; i++) {
    if (g_fonts[i].serif != serif) continue;
    int v = bycell ? g_fonts[i].height : g_fonts[i].px, dd = abs(v - want);
    if (dd < bd) { bd = dd; best = &g_fonts[i]; }
  }
  return best;
}
static const lkglyph *glyph_of(const lkfont *fn, int ch) {
  if (ch < 32 || ch > 255) ch = '?';
  return &fn->g[ch - 32];
}
static int text_width(gobj *f, const char *t, int n) {
  const lkfont *fn = font_pick(f);
  int w = 0, bold = f && f->fweight >= 600;
  for (int i = 0; i < n; i++) w += glyph_of(fn, (unsigned char)t[i])->adv + bold;
  return w;
}
static int text_height(gobj *f) { return font_pick(f)->height; }
static void draw_text(surf *s, gobj *d, int x, int y, const char *t, int n) {
  uint8_t fg = (uint8_t)color_index(d->textcolor), bg = (uint8_t)color_index(d->bkcolor);
  gobj *f = obj(d->font);
  const lkfont *fn = font_pick(f);
  int bold = f && f->fweight >= 600, italic = f && f->fitalic;
  if (d->bkmode == 2) fill_rect(s, x, y, x + text_width(f, t, n), y + fn->height, bg);
  for (int i = 0; i < n; i++) {
    const lkglyph *g = glyph_of(fn, (unsigned char)t[i]);
    int bpr = (g->w + 7) / 8;
    const uint8_t *b = fn->bits + g->off;
    for (int yy = 0; yy < fn->height; yy++) {
      int sh = italic ? (fn->ascent - yy) / 4 : 0;
      for (int xx = 0; xx < g->w; xx++)
        if (b[yy * bpr + xx / 8] & (0x80 >> (xx & 7))) {
          sput(s, x + g->xoff + xx + sh, y + yy, fg);
          if (bold) sput(s, x + g->xoff + xx + sh + 1, y + yy, fg);
        }
    }
    x += g->adv + bold;
  }
}
API(TextOut) {
  gobj *d = obj(a[0]);
  surf s;
  if (!d || !dc_surf(a[0], &s)) return 0;
  int n = S16(a[4]);
  lk_log("TextOut %d,%d '%.*s'", S16(a[1]), S16(a[2]), n, GS(a[3]));
  draw_text(&s, d, S16(a[1]), S16(a[2]), GS(a[3]), n);
  return 1;
}
API(GetTextExtent) { gobj *d = obj(a[0]); gobj *f = d ? obj(d->font) : NULL; int n = S16(a[2]); return (uint32_t)text_width(f, GS(a[1]), n) | ((uint32_t)text_height(f) << 16); }
API(GetTextMetrics) {
  uint32_t p = a[1];
  gobj *d = obj(a[0]);
  gobj *f = d ? obj(d->font) : NULL;
  const lkfont *fn = font_pick(f);
  int maxw = 0;
  for (int c = 32; c < 256; c++) if (fn->g[c - 32].adv > maxw) maxw = fn->g[c - 32].adv;
  memset(MEM + p, 0, 31);
  W16(p, (uint32_t)fn->height); W16(p + 2, (uint32_t)fn->ascent); W16(p + 4, (uint32_t)(fn->height - fn->ascent));
  W16(p + 6, (uint32_t)(fn->height - fn->px)); W16(p + 10, (uint32_t)text_width(f, "x", 1)); W16(p + 12, (uint32_t)maxw);
  W16(p + 14, f && f->fweight ? (uint32_t)f->fweight : 400); W8(p + 16, f ? (uint32_t)f->fitalic : 0);
  W8(p + 19, 32); W8(p + 20, 255); W8(p + 21, '?'); W8(p + 22, ' '); W8(p + 23, fn->serif ? 0x16 : 0x26);
  return 1;
}
API(Escape) { (void)a; return 0; }
API(SetMetaFileBits) { (void)a; return 0; }
API(PlayMetaFile) { (void)a; return 0; }
API(DeleteMetaFile) { (void)a; return 1; }
API(PrintDlg) { (void)a; return 0; }

#include "lk_gdi16.inc"

static uint32_t api_MessageBox(const uint32_t *a) {
  const char *text = GS(a[1]), *cap = a[2] ? GS(a[2]) : "";
  int type = (int)(U16(a[3]) & 15);
  lk_log("MessageBox '%s': %s", cap, text);
  static const struct { const char *l[3]; int id[3]; int n; } kinds[] = {
    {{"OK"}, {1}, 1}, {{"OK", "Abbrechen"}, {1, 2}, 2}, {{"Abbruch", "Wiederholen", "Ignorieren"}, {3, 4, 5}, 3},
    {{"Ja", "Nein", "Abbrechen"}, {6, 7, 2}, 3}, {{"Ja", "Nein"}, {6, 7}, 2}, {{"Wiederholen", "Abbrechen"}, {4, 2}, 2}};
  const int k = type < 6 ? type : 0;
  uint8_t *save = (uint8_t *)malloc(sizeof g_screen);
  memcpy(save, g_screen, sizeof g_screen);
  uint16_t dc = dc_new(0, 0), fnt = obj_new(OBJ_FONT);
  gobj *d = obj(dc);
  obj(fnt)->fh = -20;
  d->font = fnt; d->bkmode = 1;
  surf s;
  dc_surf(dc, &s);
  /* lines of at most 26 characters */
  char lines[8][32];
  int nl = 0;
  for (const char *p = text; *p && nl < 8;) {
    int n = 0;
    while (p[n] && p[n] != '\n' && n < 26) n++;
    if (p[n] && p[n] != '\n' && n == 26) { int b = n; while (b > 0 && p[b] != ' ') b--; if (b > 0) n = b; }
    snprintf(lines[nl++], 32, "%.*s", n, p);
    p += n;
    while (*p == ' ' || *p == '\n' || *p == '\r') p++;
  }
  int bw = 380, bh = 90 + nl * 26, bx = (SCREEN_W - bw) / 2, by = (SCREEN_H - bh) / 2;
  uint8_t white = (uint8_t)pal_nearest(255, 255, 255), black = (uint8_t)pal_nearest(0, 0, 0), gray = (uint8_t)pal_nearest(192, 192, 192),
          blue = (uint8_t)pal_nearest(0, 0, 128);
  fill_rect(&s, bx - 2, by - 2, bx + bw + 2, by + bh + 2, black);
  fill_rect(&s, bx, by, bx + bw, by + bh, white);
  fill_rect(&s, bx, by, bx + bw, by + 22, blue);
  d->textcolor = 0xffffff;
  obj(fnt)->fh = 12;
  draw_text(&s, d, bx + 6, by + 5, cap, (int)strlen(cap));
  obj(fnt)->fh = -20;
  d->textcolor = 0;
  for (int i = 0; i < nl; i++) draw_text(&s, d, bx + (bw - (int)strlen(lines[i]) * 12) / 2, by + 32 + i * 26, lines[i], (int)strlen(lines[i]));
  int btw = 104, bth = 34, gap = 12, nb = kinds[k].n, tot = nb * btw + (nb - 1) * gap;
  int bty = by + bh - bth - 10, btx0 = bx + (bw - tot) / 2;
  obj(fnt)->fh = -14;
  for (int i = 0; i < nb; i++) {
    int x = btx0 + i * (btw + gap);
    fill_rect(&s, x - 1, bty - 1, x + btw + 1, bty + bth + 1, black);
    fill_rect(&s, x, bty, x + btw, bty + bth, gray);
    int l = (int)strlen(kinds[k].l[i]);
    draw_text(&s, d, x + (btw - text_width(obj(fnt), kinds[k].l[i], l)) / 2, bty + (bth - text_height(obj(fnt))) / 2, kinds[k].l[i], l);
  }
  obj_free(dc);
  obj_free(fnt);
  int result = 0;
  int was_cursor = g_cursor;
  if (!g_cursor) g_cursor = 1;
  while (!result) {
    host_event ev;
    while (!result && host_poll_event(&ev)) {
      switch (ev.type) {
        case HEV_QUIT: host_exit(0);
        case HEV_MOUSEMOVE: g_cursor_x = ev.x; g_cursor_y = ev.y; break;
        case HEV_LUP:
          g_cursor_x = ev.x; g_cursor_y = ev.y;
          for (int i = 0; i < nb; i++) {
            int x = btx0 + i * (btw + gap);
            if (ev.x >= x && ev.x < x + btw && ev.y >= bty && ev.y < bty + bth) result = kinds[k].id[i];
          }
          break;
        case HEV_KEYDOWN:
          if (ev.key == 13) result = kinds[k].id[0];
          else if (ev.key == 27) result = kinds[k].id[nb - 1];
          break;
      }
    }
    present(1);
    snd_pump();
    host_sleep_ms(10);
  }
  g_cursor = (uint16_t)was_cursor;
  memcpy(g_screen, save, sizeof g_screen);
  free(save);
  present(1);
  /* clicks inside the box must not reach the windows below */
  g_buttons = 0; vk_state[1] = 0;
  lk_log("MessageBox -> %d", result);
  return (uint32_t)result;
}

#define E(n) {#n, api_##n}
static const struct { const char *name; apifn fn; } g_impl[] = {
  E(GetModuleFileName), E(GetModuleHandle), E(GetProfileString), E(GetPrivateProfileString), E(WritePrivateProfileString),
  E(GetWindowsDirectory), E(GetWinFlags), E(GetDOSEnvironment), E(SetErrorMode), E(GetSelectorBase), E(GlobalAlloc),
  E(GlobalLock), E(GlobalUnlock), E(GlobalFree), E(GlobalSize), E(GlobalPageLock), E(GlobalPageUnlock), E(LoadLibrary),
  E(FreeLibrary), E(GetProcAddress), E(WinExec), E(MemManInfo), E(GlobalFirst), E(GlobalNext), E(_lread), E(_lwrite), E(AllocAlias16), E(FreeAlias16),
  E(w386_GrowHeap), E(w386_access), E(w386_26), E(w386_27), E(w386_28), E(w386_36), E(w386_unlink), E(w386_errno), E(RegisterClass), E(CreateWindow),
  E(DestroyWindow), E(ShowWindow), E(UpdateWindow), E(InvalidateRect), E(BeginPaint), E(EndPaint), E(DefWindowProc),
  E(CallWindowProc), E(SendMessage), E(PostMessage), E(PostQuitMessage), E(GetMessage), E(PeekMessage),
  E(TranslateMessage), E(DispatchMessage), E(IsDialogMessage), E(CallMsgFilter), E(SetTimer), E(KillTimer),
  E(GetClientRect), E(GetWindowRect), E(ClientToScreen), E(ScreenToClient), E(MoveWindow), E(SetWindowPos),
  E(GetParent), E(IsIconic), E(EnableWindow), E(SetFocus), E(GetFocus), E(SetCapture), E(ReleaseCapture),
  E(GetWindowWord), E(GetWindowLong), E(SetWindowLong), E(SetClassWord), E(GetClassName), E(SetWindowText),
  E(GetDlgItem), E(WindowFromPoint), E(GetSystemMetrics), E(GetCursorPos), E(SetCursorPos), E(SetCursor),
  E(LoadCursor), E(LoadIcon), E(CreateCursor), E(DestroyCursor), E(CreateIcon), E(DestroyIcon), E(MessageBox),
  E(MessageBeep), E(GetKeyState), E(GetKeyboardState), E(ToAscii), E(CreateMenu), E(CreatePopupMenu),
  E(AppendMenu), E(DestroyMenu), E(SetMenu), E(GetMenu), E(DrawMenuBar), E(EnableMenuItem), E(GetSystemMenu),
  E(TrackPopupMenu), E(CreateDialog), E(WinHelp), E(SetRectEmpty), E(FillRect), E(OpenClipboard),
  E(CloseClipboard), E(EmptyClipboard), E(GetClipboardData), E(SetClipboardData), E(IsClipboardFormatAvailable),
  E(GetDC), E(ReleaseDC), E(CreateDC), E(CreateCompatibleDC), E(DeleteDC), E(SaveDC), E(RestoreDC),
  E(GetDeviceCaps), E(GetStockObject), E(SelectObject), E(DeleteObject), E(CreateSolidBrush),
  E(CreateFontIndirect), E(SetBkColor), E(SetBkMode), E(SetROP2), E(SetStretchBltMode), E(SetMapMode),
  E(SetViewportOrgEx), E(SetViewportExtEx), E(SetWindowExtEx), E(DPtoLP), E(LPtoDP), E(MoveToEx), E(LineTo),
  E(PatBlt), E(BitBlt), E(StretchDIBits), E(SetDIBitsToDevice), E(CreateDIBitmap), E(CreateCompatibleBitmap),
  E(CreateBitmap), E(GetBitmapBits), E(GetObject), E(CreatePalette), E(SelectPalette), E(RealizePalette),
  E(AnimatePalette), E(GetSystemPaletteEntries), E(TextOut), E(GetTextExtent), E(GetTextMetrics), E(Escape),
  E(SetMetaFileBits), E(PlayMetaFile), E(DeleteMetaFile), E(PrintDlg),
  E(MoveTo), E(SetTextColor), E(GetTextColor), E(GetBkColor), E(CreatePen), E(CreateBrushIndirect), E(CreateHatchBrush),
  E(CreatePatternBrush), E(Rectangle), E(Ellipse), E(Polygon), E(Polyline), E(GetPixel), E(SetPixel), E(StretchBlt),
  E(ExtFloodFill), E(FloodFill), E(GetDIBits), E(GetPaletteEntries), E(SetPaletteEntries), E(SetRect), E(AdjustWindowRect),
  E(GetDesktopWindow), E(DrawText), E(DrawIcon),
};
static uint32_t win_api_lookup_call(const char *name, const uint32_t *a, int *found) {
  int handled = 0;
  uint32_t r = snd_api(name, a, 16, &handled);
  if (handled) { *found = 1; return r; }
  for (size_t k = 0; k < sizeof g_impl / sizeof g_impl[0]; k++)
    if (!strcmp(g_impl[k].name, name)) { *found = 1; return g_impl[k].fn(a); }
  *found = 0;
  return 0;
}

/* per-cover resolved implementation */
typedef struct { uint32_t cover, slot; const lk_apient *ent; apifn fn; int nargs; int warned, traced; unsigned calls; } apislot;
static apislot *g_slots;
static unsigned g_nslots;

/* back to the state before win_init (the KALOAD loop starts the next program in the same process) */
void win_reset(void) {
  for (int i = 0; i < NOBJ; i++) if (g_obj[i]) { if (g_obj[i]->pix != g_screen) free(g_obj[i]->pix); free(g_obj[i]); g_obj[i] = NULL; }
  memset(g_cb, 0, sizeof g_cb); g_ncb = 1;
  g_syspal_dirty = 1;
  memset(g_screen, 0, sizeof g_screen);
  memset(g_stock, 0, sizeof g_stock); g_scr_bmp = 0;
  memset(g_wnd, 0, sizeof g_wnd); memset(g_cls, 0, sizeof g_cls); g_ncls = 0;
  g_capture = g_focus = g_active = 0;
  g_cursor = 1; g_cursor_x = SCREEN_W / 2; g_cursor_y = SCREEN_H / 2;
  memset(g_q, 0, sizeof g_q); g_qh = g_qt = 0; g_quit = g_quit_code = 0;
  memset(g_tm, 0, sizeof g_tm);
  g_last_present = 0;
  memset(g_cur, 0, sizeof g_cur);
  g_buttons = 0; memset(vk_state, 0, sizeof vk_state);
  g_paint_rr = 0; g_dibpal_cache_key = 0;
  memset(g_ini, 0, sizeof g_ini);
  g_w386_errno = 0; g_peek_idle = 0; g_menu_next = 0x0800; g_realized_pal = 0;
  g_env = 0;
  free(g_slots); g_slots = NULL; g_nslots = 0;
}
void win_init(void) {
  syspal_default();
  unsigned napi;
  const lk_apient *api = lk_api_table(&napi);
  g_slots = (apislot *)calloc(napi, sizeof(apislot));
  g_nslots = napi;
  for (unsigned i = 0; i < napi; i++) {
    apislot *s = &g_slots[i];
    s->ent = &api[i];
    s->cover = api[i].cover;
    s->slot = api[i].slot;
    s->nargs = api[i].ret / 4;
    for (size_t k = 0; k < sizeof g_impl / sizeof g_impl[0]; k++)
      if (!strcmp(g_impl[k].name, api[i].name)) { s->fn = g_impl[k].fn; break; }
  }
  /* stock objects */
  static const uint32_t brushes[6] = {0xffffff, 0xc0c0c0, 0x808080, 0x404040, 0x000000, 0};
  for (int i = 0; i <= 5; i++) { g_stock[i] = obj_new(OBJ_BRUSH); obj(g_stock[i])->color = brushes[i]; obj(g_stock[i])->stock = 1; if (i == 5) obj(g_stock[i])->style = 1; }
  for (int i = 6; i <= 8; i++) { g_stock[i] = obj_new(OBJ_PEN); obj(g_stock[i])->color = i == 6 ? 0xffffff : 0; obj(g_stock[i])->style = i == 8 ? 5 : 0; obj(g_stock[i])->stock = 1; }
  for (int i = 10; i <= 17; i++) { g_stock[i] = obj_new(OBJ_FONT); obj(g_stock[i])->stock = 1; obj(g_stock[i])->fh = 12; }
  g_stock[15] = obj_new(OBJ_PALETTE);
  { gobj *p = obj(g_stock[15]); p->stock = 1; p->npal = 20; for (int i = 0; i < 10; i++) { p->pal[i] = g_syspal[i]; p->pal[10 + i] = g_syspal[246 + i]; } }
  g_stock[19] = bmp_new(1, 1, 1);
  obj(g_stock[19])->stock = 1;
  g_scr_bmp = obj_new(OBJ_BITMAP);
  { gobj *b = obj(g_scr_bmp); b->w = SCREEN_W; b->h = SCREEN_H; b->bpp = 8; b->pix = g_screen; b->stock = 1; }
}

static apislot *slot_by_cover(uint32_t cover) {
  unsigned lo = 0, hi = g_nslots;
  while (lo < hi) { unsigned m = (lo + hi) / 2; if (g_slots[m].cover < cover) lo = m + 1; else hi = m; }
  return (lo < g_nslots && g_slots[lo].cover == cover) ? &g_slots[lo] : NULL;
}
static uint32_t run_api(apislot *s, uint32_t lastarg) {
  uint32_t a[16] = {0};
  int n = s->nargs;
  for (int i = 0; i < n && i < 16; i++) a[i] = M32(lastarg + 4 * (n - 1 - i));
  int handled = 0;
  s->calls++;
  if (getenv("LK_TRACE_API") && s->traced++ < 2) lk_log("api %s.%s", s->ent->mod, s->ent->name);
  uint32_t r = snd_api(s->ent->name, a, n, &handled);
  if (handled) return r;
  if (!s->fn) {
    if (s->warned++ < 3) {
      char buf[256];
      int o = snprintf(buf, sizeof buf, "unimplemented %s.%s(", s->ent->mod, s->ent->name);
      for (int i = 0; i < n && o < 200; i++) o += snprintf(buf + o, sizeof buf - o, "%s%x", i ? ", " : "", a[i]);
      lk_log("%s)", buf);
    }
    return 0;
  }
  return s->fn(a);
}
void win_dump_apistats(void) {
  for (unsigned i = 0; i < g_nslots; i++) if (g_slots[i].calls) lk_log("apistat %8u %s", g_slots[i].calls, g_slots[i].ent->name);
}
/* test aid: LK_DUMPAT=n writes guest registers + memory at the n-th API call to LK_DUMPFILE and exits */
static void dump_at_api(uint32_t cover) {
  static long want = -2, count;
  if (want == -2) want = getenv("LK_DUMPAT") ? atol(getenv("LK_DUMPAT")) : -1;
  if (want == -1 && getenv("LK_APILOG")) want = -3;
  if (want == -3) {
    extern uint64_t cpu32_icount __attribute__((weak));
    lk_log("apicall %ld %06x esp %08x ic %llu", ++count, cover, R.esp, &cpu32_icount ? (unsigned long long)cpu32_icount : 0ull);
    return;
  }
  if (want < 0 || ++count != want) return;
  FILE *f = fopen(getenv("LK_DUMPFILE") ? getenv("LK_DUMPFILE") : "dump.bin", "wb");
  if (f) { fwrite(&R, sizeof R, 1, f); fwrite(&cover, 4, 1, f); fwrite(MEM, 1, 0x400000, f); fclose(f); }
  lk_log("dumped at api call %ld (cover %06x)", count, cover);
  exit(0);
}
void lk_api(uint32_t slot, uint32_t thunk, int retbytes, uint32_t cover, int conv) {
  (void)slot; (void)thunk; (void)retbytes;
  dump_at_api(cover);
  apislot *s = slot_by_cover(cover);
  if (!s) lk_fatal("no API entry for cover %06x", cover);
  uint32_t r = run_api(s, R.esp + 4);
  if (conv == 1) r = (uint32_t)(int32_t)(int16_t)r;
  else if (conv == 2) r &= 0xffff;
  R.eax = r;
  R.edx = r >> 16;
}
void win_api_gate(uint32_t slot, uint32_t lastarg) {
  for (unsigned i = 0; i < g_nslots; i++)
    if (g_slots[i].slot == slot) {
      uint32_t r = run_api(&g_slots[i], lastarg);
      R.eax = r;
      R.edx = r >> 16;
      return;
    }
  lk_fatal("gate call to unknown slot %x", slot);
}
void win_call16(uint32_t argp) {
  lk_log("_Call16(%08x, '%s') not supported", M32(argp), GS(M32(argp + 4)));
  R.eax = 0;
  R.edx = 0;
}
