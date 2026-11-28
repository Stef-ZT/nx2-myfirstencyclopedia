/* LexiKIDS port: sound. waveOut (one device, any PCM rate, 8/16 bit, mono/stereo) mixed to 22050 Hz stereo s16.
 * The program opens the device with CALLBACK_NULL and polls WHDR_DONE in its WAVEHDRs, so the mixer marks headers done.
 * MIDI music (MCI sequencer + FM synth) lives in lk_midi.c. */
#include "lk_cpu.h"
#include "lk_win.h"
#include "lk_host.h"
#include "lk_vfs.h"
#include "lk_cpu32.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define WHDR_DONE 1u
#define WHDR_PREPARED 2u
#define WHDR_INQUEUE 0x10u
#define HWAVE 0x0abc

/* pointer argument: 16:16 alias (selector from our table) or flat */
static uint32_t gptr(uint32_t p) {
  uint16_t s = (uint16_t)(p >> 16);
  if (s && sel_valid(s)) return far2flat(p);
  return p;
}

typedef struct { uint32_t hdr, data, len; } wbuf;
#define NQ 64
static wbuf g_q[NQ];
static int g_qh, g_qt;           /* ring: [g_qh, g_qt) */
static uint32_t g_pos;           /* byte position in the current buffer */
static uint32_t g_frac;          /* 16.16 resampling phase */
static uint32_t g_step;          /* source frames per output frame, 16.16 */
static int g_open, g_paused, g_ch = 1, g_bits = 8, g_rate = 11025, g_align = 1;
static uint32_t g_played_bytes;
static uint32_t g_vol = 0xffffffffu;
int lk_audio_out_rate = LK_AUDIO_RATE;

static void mark_done(uint32_t hdr) {
  uint32_t f = M32(hdr + 16);
  W32(hdr + 16, (f | WHDR_DONE) & ~WHDR_INQUEUE);
}

uint32_t midi_api(const char *name, const uint32_t *a, int *handled);
void midi_mix(int16_t *out, int frames);
void midi_pump(void);
static void wave_mix(int16_t *out, int frames);
static void sp_mix(int16_t *out, int frames);
void lk_audio_mix(int16_t *out, int frames) {
  memset(out, 0, (size_t)frames * 4);
  wave_mix(out, frames);
  sp_mix(out, frames);
  midi_mix(out, frames);
}

/* ---- sndPlaySound: one WAV file at a time, independent of the waveOut device */
static int16_t *g_sp;            /* stereo s16 frames at the file's rate */
static uint32_t g_sp_frames, g_sp_rate;
static uint64_t g_sp_pos;        /* 32.32 frame position */
static int g_sp_loop;
static volatile int g_sp_on;
static void sp_mix(int16_t *out, int frames) {
  if (!g_sp_on) return;
  uint64_t step = ((uint64_t)g_sp_rate << 32) / (uint32_t)lk_audio_out_rate;
  for (int i = 0; i < frames; i++) {
    uint32_t f = (uint32_t)(g_sp_pos >> 32);
    if (f >= g_sp_frames) {
      if (g_sp_loop && g_sp_frames) { g_sp_pos = 0; f = 0; }
      else { g_sp_on = 0; return; }
    }
    int l = out[i * 2] + g_sp[f * 2], r = out[i * 2 + 1] + g_sp[f * 2 + 1];
    out[i * 2] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
    out[i * 2 + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    g_sp_pos += step;
  }
}
static void sp_stop(void) {
  host_audio_lock();
  g_sp_on = 0;
  free(g_sp); g_sp = NULL; g_sp_frames = 0;
  host_audio_unlock();
}
/* parse a RIFF WAVE (PCM 8/16 bit, mono/stereo) into stereo s16 */
static int sp_load(const uint8_t *d, size_t n) {
  if (n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return 0;
  int ch = 0, bits = 0; uint32_t rate = 0; const uint8_t *data = NULL; uint32_t dlen = 0;
  for (size_t o = 12; o + 8 <= n;) {
    uint32_t l = d[o + 4] | (d[o + 5] << 8) | (d[o + 6] << 16) | ((uint32_t)d[o + 7] << 24);
    if (!memcmp(d + o, "fmt ", 4) && l >= 16) {
      if ((d[o + 8] | (d[o + 9] << 8)) != 1) return 0;
      ch = d[o + 10] | (d[o + 11] << 8);
      rate = d[o + 12] | (d[o + 13] << 8) | (d[o + 14] << 16) | ((uint32_t)d[o + 15] << 24);
      bits = d[o + 22] | (d[o + 23] << 8);
    } else if (!memcmp(d + o, "data", 4)) { data = d + o + 8; dlen = l; if (o + 8 + dlen > n) dlen = (uint32_t)(n - o - 8); }
    o += 8 + l + (l & 1);
  }
  if (!data || !ch || ch > 2 || (bits != 8 && bits != 16) || rate < 2000) return 0;
  uint32_t fr = dlen / (uint32_t)(ch * bits / 8);
  int16_t *b = (int16_t *)malloc((size_t)(fr ? fr : 1) * 4);
  for (uint32_t i = 0; i < fr; i++) {
    int l, r;
    if (bits == 8) { l = ((int)data[i * ch] - 128) << 8; r = ch == 2 ? ((int)data[i * ch + 1] - 128) << 8 : l; }
    else { const uint8_t *p = data + i * ch * 2; l = (int16_t)(p[0] | (p[1] << 8)); r = ch == 2 ? (int16_t)(p[2] | (p[3] << 8)) : l; }
    b[i * 2] = (int16_t)l; b[i * 2 + 1] = (int16_t)r;
  }
  host_audio_lock();
  free(g_sp);
  g_sp = b; g_sp_frames = fr; g_sp_rate = rate; g_sp_pos = 0;
  host_audio_unlock();
  return 1;
}
/* sndPlaySound(name, flags): SND_ASYNC 1, SND_NODEFAULT 2, SND_MEMORY 4, SND_LOOP 8, SND_NOSTOP 0x10 */
static uint32_t snd_play_sound(uint32_t name, uint32_t flags) {
  if (!name) { sp_stop(); return 1; }
  if ((flags & 0x10) && g_sp_on) return 0;
  int ok = 0;
  if (flags & 4) ok = sp_load(MEM + name, 1u << 20);
  else {
    char hp[1024], alt[300];
    const char *nm = (const char *)MEM + name;
    snprintf(alt, sizeof alt, "\\%s", nm);   /* the current dir, then the Windows dir (= base dir) */
    if (dos_to_host(nm, hp, sizeof hp, 0) || dos_to_host(alt, hp, sizeof hp, 0)) {
      FILE *f = vfs_fopen(hp, "rb");
      if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc((size_t)(n > 0 ? n : 1));
        size_t got = fread(buf, 1, (size_t)(n > 0 ? n : 0), f);
        fclose(f);
        ok = sp_load(buf, got);
        free(buf);
      }
    }
    if (!ok) lk_log("sndPlaySound(%s): not found / not PCM", nm);
  }
  if (!ok) return 0;
  g_sp_loop = (flags & 8) != 0;
  g_sp_on = 1;
  /* SND_SYNC: wait for the length of the sound (the Linux test host mixes on this thread, so not for g_sp_on) */
  if (!(flags & 1) && !g_sp_loop && g_sp_rate) {
    uint32_t ms = (uint32_t)((uint64_t)g_sp_frames * 1000 / g_sp_rate), t0 = host_ticks_ms();
    while (g_sp_on && host_ticks_ms() - t0 < ms) host_sleep_ms(5);
  }
  return 1;
}
uint64_t g_underrun_frames, g_underruns;   /* gaps between buffers (< 2 s), reported by the host at exit */
static uint64_t g_gap_frames;
static void wave_mix(int16_t *out, int frames) {
  if (!g_open || g_paused) return;
  int vl = (int)(g_vol & 0xffff), vr = (int)(g_vol >> 16);
  for (int i = 0; i < frames;) {
    if (g_qh == g_qt) {
      /* underrun statistics: frames the device wanted while the program had nothing queued */
      g_gap_frames += (uint32_t)(frames - i);
      break;
    }
    wbuf *b = &g_q[g_qh];
    if (g_pos + (uint32_t)g_align > b->len) {
      mark_done(b->hdr);
      g_qh = (g_qh + 1) % NQ;
      g_pos = 0;
      continue;
    }
    const uint8_t *p = MEM + b->data + g_pos;
    int l, r;
    if (g_bits == 8) { l = ((int)p[0] - 128) << 8; r = g_ch == 2 ? ((int)p[1] - 128) << 8 : l; }
    else { l = (int16_t)(p[0] | (p[1] << 8)); r = g_ch == 2 ? (int16_t)(p[2] | (p[3] << 8)) : l; }
    out[i * 2] = (int16_t)((l * vl) >> 16);
    out[i * 2 + 1] = (int16_t)((r * vr) >> 16);
    i++;
    g_frac += g_step;
    uint32_t adv = g_frac >> 16;
    g_frac &= 0xffff;
    g_pos += adv * (uint32_t)g_align;
    g_played_bytes += adv * (uint32_t)g_align;
  }
}

static uint32_t wave_reset(void) {
  host_audio_lock();
  while (g_qh != g_qt) { mark_done(g_q[g_qh].hdr); g_qh = (g_qh + 1) % NQ; }
  g_pos = 0; g_frac = 0;
  host_audio_unlock();
  return 0;
}

uint32_t snd_api(const char *name, const uint32_t *a, int n, int *handled) {
  (void)n;
  *handled = 1;
  if (!strcmp(name, "waveOutGetNumDevs")) return 1;
  if (!strcmp(name, "sndPlaySound")) return snd_play_sound(a[0], a[1] & 0xffff);
  if (!strcmp(name, "waveOutGetDevCaps")) {
    uint32_t p = gptr(a[1]);
    uint32_t sz = a[2] & 0xffff;
    uint8_t caps[52] = {0};
    caps[0] = 1; caps[2] = 1; caps[4] = 0x00; caps[5] = 3;
    memcpy(caps + 6, "LexiKIDS Wave", 13);
    caps[38] = 0xff; caps[39] = 0x0f;          /* dwFormats: all 11/22/44 kHz formats */
    caps[42] = 2;                              /* wChannels */
    caps[44] = 0x0c;                           /* WAVECAPS_VOLUME | WAVECAPS_LRVOLUME */
    memcpy(MEM + p, caps, sz < sizeof caps ? sz : sizeof caps);
    return 0;
  }
  if (!strcmp(name, "waveOutOpen")) {
    uint32_t fmt = gptr(a[2]);
    int tag = (int)M16(fmt), ch = (int)M16(fmt + 2), rate = (int)M32(fmt + 4), align = (int)M16(fmt + 12), bits = (int)M16(fmt + 14);
    uint32_t flags = a[5];
    lk_log("waveOutOpen tag %d %d ch %d Hz %d bit align %d flags %x cb %x", tag, ch, rate, bits, align, flags, a[3]);
    if (tag != 1 || (bits != 8 && bits != 16) || ch < 1 || ch > 2 || rate < 4000) return 32; /* WAVERR_BADFORMAT */
    if (flags & 1) return 0;                    /* WAVE_FORMAT_QUERY */
    host_audio_lock();
    g_ch = ch; g_bits = bits; g_rate = rate; g_align = align ? align : ch * bits / 8;
    g_step = (uint32_t)(((uint64_t)rate << 16) / (uint32_t)lk_audio_out_rate);
    g_qh = g_qt = 0; g_pos = 0; g_frac = 0; g_played_bytes = 0; g_paused = 0;
    g_open = 1;
    host_audio_unlock();
    if (a[0]) W16(gptr(a[0]), HWAVE);
    return 0;
  }
  if (!strcmp(name, "waveOutClose")) { wave_reset(); g_open = 0; return 0; }
  if (!strcmp(name, "waveOutPrepareHeader")) { uint32_t h = gptr(a[1]); W32(h + 16, M32(h + 16) | WHDR_PREPARED); return 0; }
  if (!strcmp(name, "waveOutUnprepareHeader")) {
    uint32_t h = gptr(a[1]);
    if (M32(h + 16) & WHDR_INQUEUE) return 33;  /* WAVERR_STILLPLAYING */
    W32(h + 16, M32(h + 16) & ~WHDR_PREPARED);
    return 0;
  }
  if (!strcmp(name, "waveOutWrite")) {
    uint32_t h = gptr(a[1]);
    static int logged;
    uint32_t data = gptr(M32(h)), len = M32(h + 4);
    { static int wl = -1; if (wl < 0) wl = getenv("LK_WAVELOG") != NULL; if (wl) lk_log("wavewrite t=%u len=%u ic=%llu", host_ticks_ms(), len, &cpu32_icount ? (unsigned long long)cpu32_icount : 0ull); }
    if (logged++ < 3) lk_log("waveOutWrite(%x, %x, %x) hdr %08x data %08x->%08x len %u", a[0], a[1], a[2], h, M32(h), data, len);
    host_audio_lock();
    int nt = (g_qt + 1) % NQ;
    if (nt == g_qh) { host_audio_unlock(); return 11; }
    if (g_qh == g_qt && g_gap_frames) {
      if (g_gap_frames < 2u * LK_AUDIO_RATE) { g_underrun_frames += g_gap_frames; g_underruns++; }
      g_gap_frames = 0;
    }
    W32(h + 16, (M32(h + 16) & ~WHDR_DONE) | WHDR_INQUEUE);
    g_q[g_qt] = (wbuf){h, data, len};
    g_qt = nt;
    host_audio_unlock();
    return 0;
  }
  if (!strcmp(name, "waveOutGetPosition")) {
    uint32_t p = gptr(a[1]);
    uint32_t type = M16(p);
    uint32_t bytes = g_played_bytes;
    /* the movie player waits for the sound by polling this position in a tight loop: when it has not moved for a few
     * polls, give the CPU away for a millisecond (the position only advances when the mixer runs) */
    { static uint32_t last; static unsigned same;
      if (bytes == last && g_open && !g_paused && g_qh != g_qt) { if (++same >= 4) { same = 0; host_sleep_ms(1); bytes = g_played_bytes; } }
      else { same = 0; last = bytes; } }
    { static unsigned c; if ((c++ & 0xfffff) == 0) lk_log("waveOutGetPosition type %u bytes %u q %d-%d open %d paused %d", type, bytes, g_qh, g_qt, g_open, g_paused); }
    if (type == 2) W32(p + 2, bytes / (uint32_t)g_align);                                  /* TIME_SAMPLES */
    else if (type == 1) W32(p + 2, (uint32_t)((uint64_t)bytes / (uint32_t)g_align * 1000 / (uint32_t)g_rate)); /* TIME_MS */
    else { W16(p, 4); W32(p + 2, bytes); }                                                  /* TIME_BYTES */
    return 0;
  }
  if (!strcmp(name, "waveOutReset")) return wave_reset();
  if (!strcmp(name, "waveOutPause")) { g_paused = 1; return 0; }
  if (!strcmp(name, "waveOutRestart")) { g_paused = 0; return 0; }
  if (!strcmp(name, "waveOutGetVolume")) { if (a[1]) W32(gptr(a[1]), g_vol); return 0; }
  if (!strcmp(name, "waveOutSetVolume")) { g_vol = a[1]; return 0; }
  if (!strcmp(name, "waveOutGetErrorText")) { uint32_t p = gptr(a[1]); if ((a[2] & 0xffff) > 6) strcpy((char *)MEM + p, "error"); return 0; }
  /* no aux devices; midiOut and MCI go to lk_midi.c */
  if (!strcmp(name, "auxGetNumDevs")) return 0;
  if (!strncmp(name, "aux", 3)) return 2; /* MMSYSERR_BADDEVICEID */
  { uint32_t r = midi_api(name, a, handled); if (*handled) return r; *handled = 1; }
  *handled = 0;
  return 0;
}
void snd_pump(void) { midi_pump(); }
void midi_reset(void);
void snd_reset(void) {
  host_audio_lock();
  g_qh = g_qt = 0; g_pos = 0; g_frac = 0; g_step = 0;
  g_open = 0; g_paused = 0; g_ch = 1; g_bits = 8; g_rate = 11025; g_align = 1;
  g_played_bytes = 0; g_vol = 0xffffffffu;
  host_audio_unlock();
  sp_stop();
  midi_reset();
}
