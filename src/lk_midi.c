/* LexiKIDS port: MIDI music. An MCI "sequencer" device (what the engine's tune module talks to) plays Standard MIDI
 * Files through a small built-in 2-operator FM synthesizer with General MIDI patch families and synthesized drums.
 * The sequencer runs inside lk_audio_mix (audio thread); MCI calls come from the guest thread under host_audio_lock.
 * End-of-tune notifications (MM_MCINOTIFY) are posted from midi_pump() on the guest thread. */
#include "lk_cpu.h"
#include "lk_win.h"
#include "lk_host.h"
#include "lk_vfs.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void win_post(uint16_t hwnd, uint16_t msg, uint16_t wp, uint32_t lp);
int dos_to_host(const char *dos, char *out, size_t outn, int create);

/* ============================================================================================ synthesizer */
#define NVOICE 32
#define TWO_PI 6.283185307179586f
#define SINE_BITS 12
#define SINE_N (1 << SINE_BITS)
static float g_sine[SINE_N];

typedef struct {
  float cr, mr;          /* carrier / modulator frequency ratios */
  float idx, idx_sus;    /* modulation index peak and sustained fraction */
  float idx_dec;         /* modulation index decay time (s) */
  float fb;              /* modulator self-feedback */
  float a, d, s, r;      /* carrier envelope: attack s, decay s (to s), sustain level, release s */
  float gain;
  float detune;          /* second carrier detuned in cents for chorus (0 = off) */
  float vib;             /* vibrato depth (semitones) */
  int perc;              /* 1: sound decays to zero even while held */
} patch;

/* one patch per GM family (8 programs each), then a few per-program overrides */
static const patch g_fam[16] = {
  /* piano        */ {1, 1, 1.6f, 0.15f, 0.6f, 0.0f, 0.002f, 2.5f, 0.0f, 0.35f, 1.0f, 0, 0, 1},
  /* chrom perc   */ {1, 3.5f, 1.2f, 0.1f, 0.25f, 0.0f, 0.001f, 1.2f, 0.0f, 0.5f, 0.9f, 0, 0, 1},
  /* organ        */ {1, 2, 1.0f, 1.0f, 1.0f, 0.15f, 0.01f, 0.1f, 1.0f, 0.06f, 0.6f, 4, 0, 0},
  /* guitar       */ {1, 1, 2.0f, 0.1f, 0.25f, 0.1f, 0.002f, 1.4f, 0.0f, 0.2f, 0.9f, 0, 0, 1},
  /* bass         */ {1, 1, 2.2f, 0.3f, 0.3f, 0.2f, 0.004f, 0.9f, 0.25f, 0.1f, 1.1f, 0, 0, 0},
  /* strings      */ {1, 1, 1.3f, 0.8f, 1.0f, 0.1f, 0.09f, 0.3f, 0.85f, 0.3f, 0.6f, 6, 0.12f, 0},
  /* ensemble     */ {1, 1, 1.1f, 0.8f, 1.0f, 0.05f, 0.15f, 0.4f, 0.85f, 0.45f, 0.55f, 8, 0.08f, 0},
  /* brass        */ {1, 1, 2.6f, 0.7f, 0.25f, 0.25f, 0.04f, 0.2f, 0.8f, 0.12f, 0.6f, 0, 0.05f, 0},
  /* reed         */ {1, 2, 1.7f, 0.75f, 0.3f, 0.1f, 0.03f, 0.2f, 0.85f, 0.1f, 0.6f, 0, 0.08f, 0},
  /* pipe         */ {1, 1, 0.45f, 0.6f, 0.3f, 0.0f, 0.05f, 0.2f, 0.9f, 0.12f, 0.6f, 0, 0.1f, 0},
  /* synth lead   */ {1, 1, 1.8f, 0.9f, 1.0f, 0.6f, 0.01f, 0.2f, 0.85f, 0.1f, 0.45f, 5, 0.06f, 0},
  /* synth pad    */ {1, 1, 0.9f, 0.8f, 1.0f, 0.1f, 0.3f, 0.5f, 0.85f, 0.6f, 0.5f, 10, 0.05f, 0},
  /* synth fx     */ {1, 1.41f, 1.4f, 0.6f, 1.0f, 0.2f, 0.2f, 0.6f, 0.6f, 0.6f, 0.45f, 12, 0, 0},
  /* ethnic       */ {1, 3, 1.5f, 0.1f, 0.3f, 0.1f, 0.002f, 1.0f, 0.0f, 0.25f, 0.8f, 0, 0, 1},
  /* percussive   */ {1, 1.5f, 2.0f, 0.0f, 0.15f, 0.2f, 0.001f, 0.4f, 0.0f, 0.15f, 1.0f, 0, 0, 1},
  /* sound fx     */ {1, 2.3f, 3.0f, 0.5f, 0.5f, 0.5f, 0.02f, 0.5f, 0.5f, 0.3f, 0.4f, 0, 0, 0},
};
static patch prog_patch(int prog) {
  patch p = g_fam[(prog >> 3) & 15];
  switch (prog) {
    case 4: case 5: p.mr = 1; p.idx = 1.0f; p.idx_sus = 0.3f; p.d = 2.0f; break;           /* electric pianos */
    case 6: p.mr = 3; p.idx = 1.5f; p.d = 1.0f; break;                                         /* harpsichord */
    case 8: case 10: p.mr = 3.5f; p.idx = 0.8f; break;                                         /* celesta, music box */
    case 11: case 12: case 13: p.mr = 4; p.idx = 0.7f; p.d = 0.5f; break;                     /* vibraphone, marimba, xylophone */
    case 14: p.mr = 3.5f; p.idx = 2.0f; p.d = 3.0f; break;                                     /* tubular bells */
    case 21: case 23: p.mr = 2; p.idx = 1.6f; p.fb = 0.3f; p.vib = 0.05f; break;              /* accordion, bandoneon */
    case 22: p.mr = 2; p.idx = 1.4f; p.idx_sus = 0.9f; p.fb = 0.35f; p.a = 0.03f; p.vib = 0.15f; p.gain = 0.5f; break; /* harmonica */
    case 24: case 25: p.mr = 1; p.idx = 1.6f; p.d = 1.6f; break;                               /* acoustic guitars */
    case 32: case 33: case 34: p.idx = 1.5f; break;                                            /* acoustic/finger/pick bass */
    case 35: p.idx = 0.8f; break;                                                              /* fretless */
    case 45: p.mr = 1; p.idx = 1.5f; p.idx_sus = 0.1f; p.a = 0.002f; p.d = 0.4f; p.s = 0; p.perc = 1; break; /* pizzicato */
    case 46: p.mr = 1; p.idx = 1.2f; p.idx_sus = 0.1f; p.a = 0.002f; p.d = 1.8f; p.s = 0; p.perc = 1; break; /* harp */
    case 47: p.mr = 1; p.idx = 2.5f; p.idx_sus = 0; p.idx_dec = 0.1f; p.a = 0.001f; p.d = 0.6f; p.s = 0; p.perc = 1; break; /* timpani */
    case 52: case 53: case 54: p.mr = 1; p.idx = 0.6f; p.vib = 0.2f; break;                   /* choir, voice */
    case 55: p.mr = 1; p.idx = 3; p.idx_sus = 0.1f; p.a = 0.002f; p.d = 0.5f; p.s = 0; p.perc = 1; break; /* orchestra hit */
    case 56: case 57: case 59: p.idx = 2.2f; break;                                            /* trumpet, trombone, muted */
    case 60: p.idx = 1.6f; p.a = 0.06f; break;                                                 /* french horn */
    case 64: case 65: case 66: case 67: p.mr = 1; p.idx = 2.0f; p.fb = 0.2f; break;           /* saxophones */
    case 68: case 69: p.mr = 1; p.idx = 1.3f; p.fb = 0.05f; break;                            /* oboe, english horn */
    case 70: p.mr = 1; p.idx = 1.5f; break;                                                    /* bassoon */
    case 71: p.mr = 2; p.cr = 1; p.idx = 1.2f; break;                                          /* clarinet: odd harmonics */
    case 72: case 73: case 74: case 75: case 79: p.idx = 0.35f; break;                         /* flutes */
    case 80: p.fb = 0.9f; p.idx = 1.2f; break;                                                 /* square lead */
    case 81: p.fb = 1.2f; p.idx = 2.0f; break;                                                 /* saw lead */
    case 105: case 106: case 107: p.mr = 1; p.idx = 1.8f; p.d = 0.8f; break;                  /* banjo, shamisen, koto */
    case 108: p.mr = 4; p.idx = 0.8f; p.d = 0.5f; break;                                       /* kalimba */
    case 109: p.cr = 1; p.mr = 2; p.idx = 1.8f; p.idx_sus = 0.9f; p.fb = 0.4f; p.a = 0.02f; p.d = 0.1f; p.s = 0.9f; p.r = 0.1f; p.perc = 0; break; /* bagpipe */
    case 110: p.mr = 1; p.idx = 1.4f; p.idx_sus = 0.8f; p.a = 0.06f; p.d = 0.3f; p.s = 0.85f; p.r = 0.2f; p.vib = 0.12f; p.perc = 0; break; /* fiddle */
    case 112: p.mr = 3.5f; p.idx = 1.0f; p.d = 1.5f; break;                                    /* tinkle bell */
    case 114: p.mr = 2.4f; p.idx = 1.0f; p.d = 0.7f; break;                                    /* steel drums */
    case 115: p.mr = 3.2f; p.idx = 1.5f; p.d = 0.12f; break;                                   /* woodblock */
  }
  return p;
}

typedef struct {
  int on, ch, note, drum, rel;    /* rel: 0 held, 1 releasing, 2 key up but held by the sustain pedal */
  float vel, age;
  float pc, pc2, pm, last_m;      /* phases (cycles) */
  float freq;
  patch p;
  /* envelopes, updated multiplicatively per sample */
  int stage;                      /* 0 attack, 1 decay/sustain */
  float env, att_inc, dpart, kd, kr, mpart, km;
  /* drums */
  float dk_f0, dk_f1, dk_sweep, dk_tone_dec, dk_noise_dec, dk_tone, dk_noise, dk_hp, nprev;
  float sw, ksw, te, kte, ne, kne;
  uint32_t rng;
} voice;

typedef struct {
  int prog, vol, expr, pan, sus, rpn_lsb, rpn_msb, bend_range;
  float bend;   /* semitones */
} chan;

static voice g_v[NVOICE];
static chan g_ch[16];
static float g_rate = 22050;
static float g_master = 1.0f;     /* midiOutSetVolume */
static uint32_t g_midivol = 0xffffffffu;

static void synth_reset_ch(void) {
  for (int i = 0; i < 16; i++) g_ch[i] = (chan){0, 100, 127, 64, 0, 127, 127, 2, 0};
}
static void synth_all_off(int hard) {
  for (int i = 0; i < NVOICE; i++) {
    voice *v = &g_v[i];
    if (!v->on) continue;
    if (hard) v->on = 0;
    else if (v->rel != 1) v->rel = 1;
  }
}
static void synth_init(void) {
  static int done;
  if (done) return;
  done = 1;
  for (int i = 0; i < SINE_N; i++) g_sine[i] = sinf(TWO_PI * (float)i / SINE_N);
  synth_reset_ch();
}
static inline float sn(float ph) {
  ph -= floorf(ph);
  return g_sine[(int)(ph * SINE_N) & (SINE_N - 1)];
}
static inline float frand(uint32_t *s) {
  *s = *s * 1664525u + 1013904223u;
  return (float)(int32_t)*s * (1.0f / 2147483648.0f);
}

static voice *alloc_voice(void) {
  voice *best = NULL;
  float bscore = -1;
  for (int i = 0; i < NVOICE; i++) {
    voice *v = &g_v[i];
    if (!v->on) return v;
    float score = v->age + (v->rel ? 100.0f : 0.0f);
    if (score > bscore) { bscore = score; best = v; }
  }
  return best;
}

static void drum_setup(voice *v, int note) {
  v->dk_f0 = v->dk_f1 = 0; v->dk_sweep = 0.05f; v->dk_tone = 0; v->dk_noise = 0; v->dk_hp = 0;
  v->dk_tone_dec = 0.1f; v->dk_noise_dec = 0.1f;
  switch (note) {
    case 35: case 36: v->dk_f0 = 160; v->dk_f1 = 48; v->dk_sweep = 0.04f; v->dk_tone = 1.4f; v->dk_tone_dec = 0.28f; v->dk_noise = 0.15f; v->dk_noise_dec = 0.01f; break;
    case 37: v->dk_f0 = v->dk_f1 = 800; v->dk_tone = 0.5f; v->dk_tone_dec = 0.03f; v->dk_noise = 0.4f; v->dk_noise_dec = 0.03f; v->dk_hp = 1; break;
    case 38: case 40: v->dk_f0 = 240; v->dk_f1 = 180; v->dk_tone = 0.6f; v->dk_tone_dec = 0.08f; v->dk_noise = 0.8f; v->dk_noise_dec = 0.17f; v->dk_hp = 0.5f; break;
    case 39: v->dk_noise = 0.9f; v->dk_noise_dec = 0.12f; v->dk_hp = 0.8f; break;
    case 41: case 43: case 45: case 47: case 48: case 50: {
      static const float tf[] = {0, 0, 0, 0, 0, 0, 82, 0, 98, 0, 117, 0, 139, 156, 0, 185};
      float f = tf[note - 35] ? tf[note - 35] : 120;
      v->dk_f0 = f * 1.4f; v->dk_f1 = f; v->dk_sweep = 0.08f; v->dk_tone = 1.1f; v->dk_tone_dec = 0.35f; v->dk_noise = 0.1f; v->dk_noise_dec = 0.03f;
      break;
    }
    case 42: case 44: v->dk_noise = 0.5f; v->dk_noise_dec = 0.045f; v->dk_hp = 1; break;
    case 46: v->dk_noise = 0.5f; v->dk_noise_dec = 0.35f; v->dk_hp = 1; break;
    case 49: case 52: case 55: case 57: v->dk_noise = 0.55f; v->dk_noise_dec = 1.3f; v->dk_hp = 1; break;
    case 51: case 59: v->dk_noise = 0.3f; v->dk_noise_dec = 0.7f; v->dk_hp = 1; v->dk_f0 = v->dk_f1 = 3200; v->dk_tone = 0.12f; v->dk_tone_dec = 0.5f; break;
    case 53: v->dk_f0 = v->dk_f1 = 2400; v->dk_tone = 0.4f; v->dk_tone_dec = 0.4f; v->dk_noise = 0.15f; v->dk_noise_dec = 0.3f; v->dk_hp = 1; break;
    case 54: v->dk_noise = 0.5f; v->dk_noise_dec = 0.14f; v->dk_hp = 1; break;
    case 56: v->dk_f0 = v->dk_f1 = 560; v->dk_tone = 0.7f; v->dk_tone_dec = 0.18f; break;
    case 60: case 61: case 62: case 63: case 64: {
      float f = 300 + (64 - note) * 60.0f;
      v->dk_f0 = f * 1.2f; v->dk_f1 = f; v->dk_tone = 0.9f; v->dk_tone_dec = 0.15f; v->dk_noise = 0.1f; v->dk_noise_dec = 0.02f;
      break;
    }
    case 75: case 76: case 77: v->dk_f0 = v->dk_f1 = note == 75 ? 2500.0f : note == 76 ? 1300.0f : 1000.0f; v->dk_tone = 0.6f; v->dk_tone_dec = 0.06f; break;
    case 69: case 70: case 82: v->dk_noise = 0.35f; v->dk_noise_dec = 0.08f; v->dk_hp = 1; break;
    case 81: case 80: v->dk_f0 = v->dk_f1 = 5000; v->dk_tone = 0.3f; v->dk_tone_dec = note == 81 ? 0.8f : 0.15f; break;
    default: v->dk_noise = 0.4f; v->dk_noise_dec = 0.1f; v->dk_hp = 0.6f; v->dk_f0 = v->dk_f1 = 400; v->dk_tone = 0.3f; v->dk_tone_dec = 0.06f; break;
  }
}

static void note_off(int ch, int note) {
  for (int i = 0; i < NVOICE; i++) {
    voice *v = &g_v[i];
    if (v->on && !v->rel && v->ch == ch && v->note == note) {
      if (g_ch[ch].sus && !v->drum) v->rel = 2;  /* held by the pedal */
      else if (!v->drum) v->rel = 1;
    }
  }
}
static void note_on(int ch, int note, int vel) {
  if (!vel) { note_off(ch, note); return; }
  /* retrigger: release the same note first */
  for (int i = 0; i < NVOICE; i++) if (g_v[i].on && g_v[i].ch == ch && g_v[i].note == note && !g_v[i].rel) g_v[i].rel = 1;
  voice *v = alloc_voice();
  memset(v, 0, sizeof *v);
  v->on = 1; v->ch = ch; v->note = note;
  v->vel = (float)vel / 127.0f;
  v->rng = 0x12345u + (uint32_t)note * 7919u + (uint32_t)(v - g_v) * 104729u;
  if (ch == 9) {
    v->drum = 1;
    drum_setup(v, note);
    v->sw = 1; v->ksw = expf(-1.0f / (v->dk_sweep * g_rate));
    v->te = v->dk_tone; v->kte = expf(-1.0f / (v->dk_tone_dec * g_rate));
    v->ne = v->dk_noise; v->kne = expf(-1.0f / (v->dk_noise_dec * g_rate));
    return;
  }
  patch *p = &v->p;
  *p = prog_patch(g_ch[ch].prog);
  v->freq = 440.0f * powf(2.0f, (note - 69) / 12.0f);
  v->att_inc = 1.0f / ((p->a > 0.0005f ? p->a : 0.0005f) * g_rate);
  v->dpart = 1;
  v->kd = expf(-4.0f / ((p->d > 0.01f ? p->d : 0.01f) * g_rate));
  v->kr = expf(-5.0f / ((p->r > 0.01f ? p->r : 0.01f) * g_rate));
  v->mpart = 1;
  v->km = expf(-1.0f / ((p->idx_dec > 0.001f ? p->idx_dec : 0.001f) * g_rate));
}

static void control(int ch, int c, int val) {
  chan *k = &g_ch[ch];
  switch (c) {
    case 6: if (k->rpn_msb == 0 && k->rpn_lsb == 0) k->bend_range = val; break;
    case 7: k->vol = val; break;
    case 10: k->pan = val; break;
    case 11: k->expr = val; break;
    case 64:
      k->sus = val >= 64;
      if (!k->sus) for (int i = 0; i < NVOICE; i++) if (g_v[i].on && g_v[i].ch == ch && g_v[i].rel == 2) g_v[i].rel = 1;
      break;
    case 100: k->rpn_lsb = val; break;
    case 101: k->rpn_msb = val; break;
    case 120: for (int i = 0; i < NVOICE; i++) if (g_v[i].ch == ch) g_v[i].on = 0; break;
    case 121: { int p = k->prog; *k = (chan){p, 100, 127, 64, 0, 127, 127, 2, 0}; break; }
    case 123: for (int i = 0; i < NVOICE; i++) if (g_v[i].on && g_v[i].ch == ch && g_v[i].rel != 1) g_v[i].rel = 1; break;
  }
}
static void midi_event(uint8_t st, uint8_t d1, uint8_t d2) {
  int ch = st & 15;
  switch (st & 0xf0) {
    case 0x80: note_off(ch, d1); break;
    case 0x90: note_on(ch, d1, d2); break;
    case 0xb0: control(ch, d1, d2); break;
    case 0xc0: g_ch[ch].prog = d1; break;
    case 0xe0: g_ch[ch].bend = (float)(((int)d2 << 7 | d1) - 8192) / 8192.0f * (float)g_ch[ch].bend_range; break;
  }
}

/* render one voice into a stereo float buffer; returns 0 when the voice ended */
static int render_voice(voice *v, float *buf, int n) {
  chan *k = &g_ch[v->ch];
  float dt = 1.0f / g_rate;
  float amp_ch = ((float)k->vol / 127.0f) * ((float)k->expr / 127.0f);
  amp_ch *= amp_ch;  /* MIDI volume is roughly a squared curve */
  float pan = (float)k->pan / 127.0f;
  float gl = sqrtf(1.0f - pan), gr = sqrtf(pan);
  if (v->drum) {
    float a0 = v->vel * v->vel * amp_ch * 0.5f;
    float hp = v->dk_hp, f0 = v->dk_f0, f1 = v->dk_f1;
    for (int i = 0; i < n; i++) {
      float s = 0;
      if (v->dk_tone > 0) {
        v->pc += (f1 + (f0 - f1) * v->sw) * dt;
        v->sw *= v->ksw;
        s += v->te * sn(v->pc);
        v->te *= v->kte;
      }
      if (v->dk_noise > 0) {
        float nz = frand(&v->rng);
        float d = nz - v->nprev;
        v->nprev = nz;
        s += v->ne * (nz * (1.0f - hp) + d * 0.6f * hp);
        v->ne *= v->kne;
      }
      s *= a0;
      buf[i * 2] += s * gl; buf[i * 2 + 1] += s * gr;
    }
    v->age += (float)n * dt;
    return v->te + v->ne > 0.0005f;
  }
  patch *p = &v->p;
  float a0 = (0.25f + 0.75f * v->vel * v->vel) * amp_ch * p->gain * 0.33f;
  /* pitch: bend and vibrato once per block */
  float vib = p->vib > 0 && v->age > 0.25f ? p->vib * sn(v->age * 5.5f) : 0;
  float f = v->freq * powf(2.0f, (k->bend + vib) / 12.0f);
  float incm = f * p->mr * dt, incc = f * p->cr * dt;
  float incc2 = p->detune ? incc * powf(2.0f, p->detune / 1200.0f) : 0;
  float idx = p->idx * (0.6f + 0.4f * v->vel), isus = p->idx_sus;
  int soft = p->a > 0.03f;
  for (int i = 0; i < n; i++) {
    float env;
    if (v->rel == 1) { v->env *= v->kr; env = v->env; }
    else if (v->stage == 0) {
      v->env += v->att_inc;
      if (v->env >= 1) { v->env = 1; v->stage = 1; }
      env = v->env;
    } else {
      v->dpart *= v->kd;
      env = v->env = p->perc ? v->dpart : p->s + (1.0f - p->s) * v->dpart;
    }
    v->mpart *= v->km;
    float mi = idx * (isus + (1.0f - isus) * v->mpart);
    if (soft && v->stage == 0) mi *= 0.5f + 0.5f * v->env;  /* softer brass/string onset */
    v->pm += incm;
    float m = sn(v->pm + p->fb * v->last_m * 0.159f);
    v->last_m = m;
    v->pc += incc;
    float s = sn(v->pc + mi * m * 0.159f);
    if (incc2 != 0) { v->pc2 += incc2; s = 0.6f * (s + sn(v->pc2 + mi * m * 0.159f)); }
    s *= env * a0;
    buf[i * 2] += s * gl; buf[i * 2 + 1] += s * gr;
  }
  /* keep phases small */
  v->pm -= floorf(v->pm); v->pc -= floorf(v->pc); v->pc2 -= floorf(v->pc2);
  v->age += (float)n * dt;
  if (v->env < 0.0003f && (v->rel == 1 || (p->perc && v->stage == 1))) { v->on = 0; return 0; }
  return 1;
}

/* ============================================================================================ MIDI files */
typedef struct { uint64_t us; uint8_t st, d1, d2; } mev;
typedef struct {
  int used, loaded;
  uint16_t id;
  mev *ev;
  int nev;
  uint64_t len_us;
  /* playback */
  int mode;            /* 525 stopped, 526 playing, 529 paused */
  uint64_t pos_us, to_us;
  int next;            /* next event index */
  uint16_t notify_hwnd;
  int notify;          /* pending notify on end */
  uint32_t timefmt;    /* 0 ms */
  char path[512];
} seqdev;
#define NSEQ 8
static seqdev g_seq[NSEQ];
static struct { char alias[32]; uint16_t id; } g_alias[NSEQ];   /* mciSendString aliases */
static volatile int g_post_hwnd[NSEQ], g_post_code[NSEQ];  /* end notifications from the audio thread */
static int g_cur = -1;   /* the sequence the synth is playing */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t rdvar(const uint8_t *p, const uint8_t *end, size_t *o) {
  uint32_t v = 0;
  while (p + *o < end) { uint8_t b = p[(*o)++]; v = v << 7 | (b & 0x7f); if (!(b & 0x80)) break; }
  return v;
}
typedef struct { uint32_t tick; int trk, ord; uint8_t st, d1, d2; uint32_t tempo; } rawev;
static int rawcmp(const void *a, const void *b) {
  const rawev *x = a, *y = b;
  if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
  /* tempo changes first, then by track and order */
  int xt = x->st == 0xff, yt = y->st == 0xff;
  if (xt != yt) return yt - xt;
  if (x->trk != y->trk) return x->trk - y->trk;
  return x->ord - y->ord;
}
static int smf_load(seqdev *s, const uint8_t *d, size_t n) {
  /* RIFF RMID wrapper */
  if (n > 20 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "RMID", 4)) {
    for (size_t i = 12; i + 8 < n;) {
      uint32_t cl = d[i + 4] | d[i + 5] << 8 | d[i + 6] << 16 | (uint32_t)d[i + 7] << 24;
      if (!memcmp(d + i, "data", 4)) { d += i + 8; n = cl < n - i - 8 ? cl : n - i - 8; break; }
      i += 8 + cl + (cl & 1);
    }
  }
  if (n < 14 || memcmp(d, "MThd", 4)) return 0;
  uint32_t hl = rd32(d + 4);
  int ntrk = d[10] << 8 | d[11];
  int div = d[12] << 8 | d[13];
  size_t o = 8 + hl;
  int cap = 4096, nraw = 0;
  rawev *raw = malloc(sizeof *raw * (size_t)cap);
  for (int t = 0; t < ntrk && o + 8 <= n; t++) {
    if (memcmp(d + o, "MTrk", 4)) { o += 8 + rd32(d + o + 4); t--; if (o >= n) break; continue; }
    uint32_t tl = rd32(d + o + 4);
    const uint8_t *p = d + o + 8, *end = p + tl;
    if (end > d + n) end = d + n;
    size_t q = 0;
    uint32_t tick = 0;
    uint8_t run = 0;
    int ord = 0;
    while (p + q < end) {
      tick += rdvar(p, end, &q);
      if (p + q >= end) break;
      uint8_t st = p[q];
      if (st & 0x80) q++;
      else st = run;
      rawev e = {tick, t, ord++, st, 0, 0, 0};
      if (st == 0xff) {
        if (p + q >= end) break;
        uint8_t type = p[q++];
        uint32_t ml = rdvar(p, end, &q);
        if (type == 0x51 && ml >= 3 && p + q + 3 <= end) e.tempo = (uint32_t)p[q] << 16 | p[q + 1] << 8 | p[q + 2];
        q += ml;
        if (type == 0x2f) break;
        if (type != 0x51) continue;
      } else if (st == 0xf0 || st == 0xf7) {
        q += rdvar(p, end, &q);
        continue;
      } else if (st & 0x80) {
        run = st;
        int nd = ((st & 0xe0) == 0xc0) ? 1 : 2;
        if (p + q + nd > end) break;
        e.d1 = p[q] & 0x7f;
        if (nd == 2) e.d2 = p[q + 1] & 0x7f;
        q += (size_t)nd;
      } else break;
      if (nraw == cap) { cap *= 2; raw = realloc(raw, sizeof *raw * (size_t)cap); }
      raw[nraw++] = e;
    }
    o += 8 + tl;
  }
  qsort(raw, (size_t)nraw, sizeof *raw, rawcmp);
  s->ev = malloc(sizeof(mev) * (size_t)(nraw + 1));
  s->nev = 0;
  double us = 0, us_per_tick;
  uint32_t last = 0;
  if (div & 0x8000) { int fps = -(int8_t)(div >> 8); int tpf = div & 0xff; us_per_tick = 1e6 / (fps * (tpf ? tpf : 1)); }
  else us_per_tick = 500000.0 / (div ? div : 96);
  for (int i = 0; i < nraw; i++) {
    us += (raw[i].tick - last) * us_per_tick;
    last = raw[i].tick;
    if (raw[i].st == 0xff) { if (!(div & 0x8000) && raw[i].tempo) us_per_tick = (double)raw[i].tempo / (div ? div : 96); continue; }
    s->ev[s->nev++] = (mev){(uint64_t)us, raw[i].st, raw[i].d1, raw[i].d2};
  }
  s->len_us = (uint64_t)us;
  free(raw);
  return 1;
}

/* audio thread: advance the playing sequence and render the synth, adding to out */
static float g_mixbuf[512 * 2];
void midi_mix(int16_t *out, int frames) {
  if (g_cur < 0) {
    /* let released voices ring out after a stop */
    int any = 0;
    for (int i = 0; i < NVOICE; i++) any |= g_v[i].on;
    if (!any) return;
  }
  g_rate = (float)lk_audio_out_rate;
  float ml = (float)(g_midivol & 0xffff) / 65535.0f, mr = (float)(g_midivol >> 16) / 65535.0f;
  for (int done = 0; done < frames;) {
    int n = frames - done;
    if (n > 64) n = 64;
    seqdev *s = g_cur >= 0 ? &g_seq[g_cur] : NULL;
    if (s && s->mode == 526) {
      uint64_t end_us = s->pos_us + (uint64_t)((double)n * 1e6 / g_rate);
      while (s->next < s->nev && s->ev[s->next].us <= end_us) { mev *e = &s->ev[s->next++]; midi_event(e->st, e->d1, e->d2); }
      s->pos_us = end_us;
      uint64_t stop = s->to_us && s->to_us < s->len_us ? s->to_us : s->len_us;
      if (s->pos_us >= stop) {
        s->pos_us = stop;
        s->mode = 525;
        synth_all_off(0);
        if (s->notify) { s->notify = 0; g_post_code[g_cur] = 1; g_post_hwnd[g_cur] = s->notify_hwnd ? s->notify_hwnd : 0xffff; }
        g_cur = -1;
      }
    }
    memset(g_mixbuf, 0, sizeof(float) * 2 * (size_t)n);
    for (int i = 0; i < NVOICE; i++) if (g_v[i].on && !render_voice(&g_v[i], g_mixbuf, n)) g_v[i].on = 0;
    for (int i = 0; i < n; i++) {
      for (int c = 0; c < 2; c++) {
        float x = g_mixbuf[i * 2 + c] * g_master * (c ? mr : ml);
        x = x / (1.0f + fabsf(x) * 0.5f);   /* soft limit */
        int v = out[(done + i) * 2 + c] + (int)(x * 29000.0f);
        out[(done + i) * 2 + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
      }
    }
    done += n;
  }
}

void midi_reset(void) {
  memset(g_alias, 0, sizeof g_alias);
  host_audio_lock();
  for (int i = 0; i < NSEQ; i++) { free(g_seq[i].ev); memset(&g_seq[i], 0, sizeof g_seq[i]); g_post_hwnd[i] = 0; }
  g_cur = -1;
  memset(g_v, 0, sizeof g_v);
  synth_reset_ch();
  g_midivol = 0xffffffffu;
  host_audio_unlock();
}

/* guest thread: deliver end-of-tune notifications */
void midi_pump(void) {
  for (int i = 0; i < NSEQ; i++) {
    if (!g_post_hwnd[i]) continue;
    host_audio_lock();
    int h = g_post_hwnd[i], code = g_post_code[i];
    g_post_hwnd[i] = 0;
    host_audio_unlock();
    if (h != 0xffff) win_post((uint16_t)h, 0x3b9 /*MM_MCINOTIFY*/, (uint16_t)code, g_seq[i].id);
  }
}

/* ============================================================================================ MCI */
static uint32_t gp(uint32_t p) {
  uint16_t s = (uint16_t)(p >> 16);
  if (s && sel_valid(s)) return far2flat(p);
  return p;
}
static const char *gs(uint32_t p) { return p ? (const char *)MEM + gp(p) : ""; }

static seqdev *seq_by_id(uint32_t id) {
  for (int i = 0; i < NSEQ; i++) if (g_seq[i].used && g_seq[i].id == id) return &g_seq[i];
  return NULL;
}
static uint32_t to_fmt(seqdev *s, uint64_t us) {
  (void)s;
  return (uint32_t)(us / 1000);   /* milliseconds (the only time format we offer) */
}
static uint64_t from_fmt(seqdev *s, uint32_t v) { (void)s; return (uint64_t)v * 1000; }

static void notify_now(uint32_t flags, uint32_t pp, int code, uint16_t id) {
  if (!(flags & 1) || !pp) return;
  uint16_t h = (uint16_t)M32(pp);
  if (h) win_post(h, 0x3b9, (uint16_t)code, id);
}
/* stop a sequence; a pending play notification becomes "aborted" (or "superseded") */
static void seq_halt(int i, int code) {
  seqdev *s = &g_seq[i];
  if (g_cur == i) { synth_all_off(0); g_cur = -1; }
  if (s->mode == 526 || s->mode == 529) s->mode = 525;
  if (s->notify) {
    s->notify = 0;
    if (s->notify_hwnd) { g_post_code[i] = code; g_post_hwnd[i] = s->notify_hwnd; }
  }
}
static void seq_seek(seqdev *s, uint64_t us) {
  /* replay controller/program state up to the new position (no notes) */
  synth_reset_ch();
  s->next = 0;
  while (s->next < s->nev && s->ev[s->next].us < us) {
    mev *e = &s->ev[s->next++];
    if ((e->st & 0xf0) != 0x90 && (e->st & 0xf0) != 0x80) midi_event(e->st, e->d1, e->d2);
  }
  s->pos_us = us;
}

static int g_mci_log;
uint32_t mci_send(uint32_t dev, uint32_t msg, uint32_t flags, uint32_t parm) {
  uint32_t pp = parm ? gp(parm) : 0;
  synth_init();
  if (msg != 0x814 && g_mci_log++ < 400) lk_log("mci dev %u msg %x flags %x", dev, msg, flags);
  switch (msg) {
    case 0x803: { /* MCI_OPEN */
      const char *type = "", *elem = "";
      char tbuf[16];
      if (flags & 0x1000) { snprintf(tbuf, sizeof tbuf, "#%u", M32(pp + 8) & 0xffff); type = tbuf; }
      else if (flags & 0x2000) type = gs(M32(pp + 8));
      if (flags & 0x200) elem = gs(M32(pp + 12));
      lk_log("MCI_OPEN type '%s' element '%s'", type, elem);
      if (*type && strcasecmp(type, "sequencer") && strcmp(type, "#523") && strcasecmp(type, "mciseq")) return 266; /* MCIERR_INVALID_DEVICE_NAME */
      int i;
      for (i = 0; i < NSEQ && g_seq[i].used; i++);
      if (i == NSEQ) return 263;  /* MCIERR_OUT_OF_MEMORY-ish */
      seqdev *s = &g_seq[i];
      memset(s, 0, sizeof *s);
      s->id = (uint16_t)(i + 1);
      s->mode = 525;
      if (*elem) {
        char hp[1024];
        dos_to_host(elem, hp, sizeof hp, 0);
        FILE *f = vfs_fopen(hp, "rb");
        if (!f) { lk_log("MCI_OPEN: cannot open %s", hp); return 275; } /* MCIERR_FILE_NOT_FOUND */
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *buf = malloc((size_t)(n > 0 ? n : 1));
        size_t got = fread(buf, 1, (size_t)(n > 0 ? n : 0), f);
        fclose(f);
        int ok = smf_load(s, buf, got);
        free(buf);
        if (!ok) { lk_log("MCI_OPEN: %s is not a MIDI file", hp); return 288; } /* MCIERR_INVALID_FILE */
        s->loaded = 1;
        snprintf(s->path, sizeof s->path, "%s", elem);
        lk_log("MCI_OPEN: %d events, %u ms", s->nev, (unsigned)(s->len_us / 1000));
      }
      s->used = 1;
      W16(pp + 4, s->id);
      notify_now(flags, pp, 1, s->id);
      return 0;
    }
  }
  seqdev *s = seq_by_id(dev);
  if (!s) {
    if (dev == 0xffff) { /* MCI_ALL_DEVICE_ID */
      host_audio_lock();
      for (int i = 0; i < NSEQ; i++) if (g_seq[i].used) seq_halt(i, 4);
      host_audio_unlock();
      return 0;
    }
    return 257; /* MCIERR_INVALID_DEVICE_ID */
  }
  int idx = (int)(s - g_seq);
  switch (msg) {
    case 0x804: /* MCI_CLOSE */
      host_audio_lock();
      seq_halt(idx, 4);
      free(s->ev);
      s->ev = NULL;
      s->used = 0;
      host_audio_unlock();
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    case 0x806: { /* MCI_PLAY */
      if (!s->loaded) return 0;
      host_audio_lock();
      if (g_cur >= 0 && g_cur != idx) seq_halt(g_cur, 4);
      if (s->notify) { s->notify = 0; if (s->notify_hwnd) win_post(s->notify_hwnd, 0x3b9, 2 /*SUPERSEDED*/, s->id); }
      if (flags & 4) seq_seek(s, from_fmt(s, M32(pp + 4)));
      else if (s->mode != 529) seq_seek(s, s->pos_us >= s->len_us ? 0 : s->pos_us);
      s->to_us = (flags & 8) ? from_fmt(s, M32(pp + 8)) : 0;
      if (flags & 1) { s->notify = 1; s->notify_hwnd = (uint16_t)M32(pp); }
      s->mode = 526;
      g_cur = idx;
      host_audio_unlock();
      if (flags & 2) lk_log("MCI_PLAY with MCI_WAIT: played asynchronously");
      return 0;
    }
    case 0x807: /* MCI_SEEK */
      host_audio_lock();
      seq_halt(idx, 4);
      if (flags & 0x100) seq_seek(s, 0);
      else if (flags & 0x200) seq_seek(s, s->len_us);
      else if (flags & 8) seq_seek(s, from_fmt(s, M32(pp + 4)));
      host_audio_unlock();
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    case 0x808: /* MCI_STOP */
      host_audio_lock();
      seq_halt(idx, 4);
      host_audio_unlock();
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    case 0x809: /* MCI_PAUSE */
      host_audio_lock();
      if (s->mode == 526) { s->mode = 529; if (g_cur == idx) { synth_all_off(0); g_cur = -1; } }
      host_audio_unlock();
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    case 0x855: /* MCI_RESUME */
      host_audio_lock();
      if (s->mode == 529) {
        if (g_cur >= 0 && g_cur != idx) seq_halt(g_cur, 4);
        seq_seek(s, s->pos_us);
        s->mode = 526;
        g_cur = idx;
      }
      host_audio_unlock();
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    case 0x814: { /* MCI_STATUS */
      uint32_t item = M32(pp + 8), r = 0;
      switch (item) {
        case 1: r = to_fmt(s, s->len_us); break;              /* LENGTH */
        case 2: r = to_fmt(s, s->pos_us); break;              /* POSITION */
        case 3: r = 1; break;                                 /* NUMBER_OF_TRACKS */
        case 4: r = s->loaded ? (uint32_t)s->mode : 525; break; /* MODE */
        case 5: r = s->loaded; break;                         /* MEDIA_PRESENT */
        case 6: r = s->timefmt; break;                        /* TIME_FORMAT */
        case 7: r = 1; break;                                 /* READY */
        case 8: r = 1; break;                                 /* CURRENT_TRACK */
        case 0x4002: r = 120; break;                          /* MCI_SEQ_STATUS_TEMPO */
        case 0x4003: r = 0xffff; break;                       /* PORT: MCI_SEQ_MAPPER */
        case 0x400a: r = 0; break;                            /* SLAVE */
        case 0x400b: r = 0; break;                            /* MASTER */
        case 0x400c: r = 0; break;                            /* OFFSET */
        case 0x400d: r = 0; break;                            /* DIVTYPE PPQN */
        default: lk_log("MCI_STATUS item %x", item); break;
      }
      W32(pp + 4, r);
      if (item != 4 && g_mci_log++ < 400) lk_log("MCI_STATUS item %x -> %u", item, r);
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    }
    case 0x80d: /* MCI_SET */
      if (flags & 0x400) {
        uint32_t tf = M32(pp + 4);
        if (tf != 0) lk_log("MCI_SET time format %x (only ms supported)", tf);
        s->timefmt = 0;
      }
      notify_now(flags, pp, 1, (uint16_t)dev);
      return 0;
    case 0x80b: /* MCI_GETDEVCAPS */
      W32(pp + 4, 0);
      switch (M32(pp + 8)) {
        case 2: case 3: case 5: case 7: W32(pp + 4, 1); break;   /* CAN_PLAY, HAS_AUDIO, USES_FILES, COMPOUND */
        case 4: W32(pp + 4, 523); break;                         /* DEVICE_TYPE: sequencer */
      }
      return 0;
    default:
      lk_log("mci: unhandled msg %x", msg);
      return 0;
  }
}

/* ============================================================================================ midiOut device */
/* mciSendString: the string commands used by the Paint program (open/play/stop/pause/resume/seek/close/status/set),
 * translated to mci_send with parameter blocks behind a 16:16 alias */
static uint32_t mci_string(const char *cmd, uint32_t ret, uint32_t retlen, uint16_t hwnd) {
  char buf[512], *tok[32];
  int n = 0;
  snprintf(buf, sizeof buf, "%s", cmd);
  for (char *t = strtok(buf, " \t"); t && n < 32; t = strtok(NULL, " \t")) tok[n++] = t;
  lk_log("mciSendString '%s'", cmd);
  if (ret && retlen) MEM[ret] = 0;
  if (n < 2) return 274; /* MCIERR_MISSING_PARAMETER */
  uint32_t blk = gmalloc(512);
  uint16_t sel = sel_alloc(blk, 511);
  uint32_t fp = (uint32_t)sel << 16, r = 0, flags = 0;
#define FAR(o) (fp + (o))
  W32(blk, hwnd);
  int has = 0;
  for (int i = 2; i < n; i++) if (!strcasecmp(tok[i], "notify")) { flags |= 1; has = 1; } else if (!strcasecmp(tok[i], "wait")) flags |= 2;
  (void)has;
  if (!strcasecmp(tok[0], "open")) {
    const char *alias = NULL, *type = NULL;
    for (int i = 2; i + 1 < n; i++) {
      if (!strcasecmp(tok[i], "alias")) alias = tok[i + 1];
      if (!strcasecmp(tok[i], "type")) type = tok[i + 1];
    }
    /* the installer copied PAINTER.WGM/.WSB (the chosen MIDI setup) as PAINTER.MID */
    char elem[300], hp[1024];
    snprintf(elem, sizeof elem, "%s", tok[1]);
    if (!dos_to_host(elem, hp, sizeof hp, 0)) {
      char *dot = strrchr(elem, '.');
      static const char *ext[] = {".WGM", ".WSB"};
      for (int k = 0; k < 2 && dot; k++) {
        strcpy(dot, ext[k]);
        if (dos_to_host(elem, hp, sizeof hp, 0)) break;
      }
    }
    snprintf((char *)MEM + blk + 256, 200, "%s", elem);
    W32(blk + 12, FAR(256));
    flags |= 0x200;
    if (type) { snprintf((char *)MEM + blk + 460, 40, "%s", type); W32(blk + 8, FAR(460)); flags |= 0x2000; }
    r = mci_send(0, 0x803, flags, fp);
    if (!r) {
      uint16_t id = (uint16_t)M16(blk + 4);
      for (int i = 0; i < NSEQ; i++)
        if (!g_alias[i].id) { snprintf(g_alias[i].alias, sizeof g_alias[i].alias, "%s", alias ? alias : tok[1]); g_alias[i].id = id; break; }
      if (ret && retlen > 1) snprintf((char *)MEM + ret, retlen, "%u", id);
    }
  } else {
    uint16_t id = 0;
    int ai = -1;
    if (!strcasecmp(tok[1], "all")) id = 0xffff;
    for (int i = 0; i < NSEQ && !id; i++) if (g_alias[i].id && !strcasecmp(g_alias[i].alias, tok[1])) { id = g_alias[i].id; ai = i; }
    if (!id) { r = 263; /* MCIERR_INVALID_DEVICE_NAME */ goto done; }
    if (!strcasecmp(tok[0], "close")) {
      r = mci_send(id, 0x804, flags, fp);
      if (ai >= 0) g_alias[ai].id = 0;
      if (id == 0xffff) memset(g_alias, 0, sizeof g_alias);
    } else if (!strcasecmp(tok[0], "play")) {
      for (int i = 2; i + 1 < n; i++) {
        if (!strcasecmp(tok[i], "from")) { flags |= 4; W32(blk + 4, (uint32_t)atoi(tok[i + 1])); }
        if (!strcasecmp(tok[i], "to")) { flags |= 8; W32(blk + 8, (uint32_t)atoi(tok[i + 1])); }
      }
      r = mci_send(id, 0x806, flags & ~2u, fp);
    } else if (!strcasecmp(tok[0], "stop")) r = mci_send(id, 0x808, flags, fp);
    else if (!strcasecmp(tok[0], "pause")) r = mci_send(id, 0x809, flags, fp);
    else if (!strcasecmp(tok[0], "resume")) r = mci_send(id, 0x855, flags, fp);
    else if (!strcasecmp(tok[0], "seek")) {
      if (n > 3 && !strcasecmp(tok[2], "to")) {
        if (!strcasecmp(tok[3], "start")) flags |= 0x100;
        else if (!strcasecmp(tok[3], "end")) flags |= 0x200;
        else { flags |= 8; W32(blk + 4, (uint32_t)atoi(tok[3])); }
      }
      r = mci_send(id, 0x807, flags, fp);
    } else if (!strcasecmp(tok[0], "status") && n > 2) {
      uint32_t item = !strcasecmp(tok[2], "length") ? 1 : !strcasecmp(tok[2], "position") ? 2 : !strcasecmp(tok[2], "mode") ? 4 : !strcasecmp(tok[2], "ready") ? 7 : 5;
      W32(blk + 8, item);
      r = mci_send(id, 0x814, 0x100 | (flags & 1), fp);
      if (!r && ret && retlen) {
        uint32_t v = M32(blk + 4);
        if (item == 4) snprintf((char *)MEM + ret, retlen, "%s", v == 526 ? "playing" : v == 529 ? "paused" : "stopped");
        else if (item == 5 || item == 7) snprintf((char *)MEM + ret, retlen, "%s", v ? "true" : "false");
        else snprintf((char *)MEM + ret, retlen, "%u", v);
      }
    } else if (!strcasecmp(tok[0], "set")) r = 0;
    else { lk_log("mciSendString: '%s' not supported", tok[0]); r = 274; }
  }
done:
#undef FAR
  sel_free(sel);
  gfree(blk);
  return r;
}

uint32_t midi_api(const char *name, const uint32_t *a, int *handled) {
  if (!strcmp(name, "mciSendString")) { *handled = 1; return mci_string(a[0] ? (const char *)MEM + a[0] : "", a[1], a[2] & 0xffff, (uint16_t)a[3]); }
  *handled = 1;
  if (!strcmp(name, "midiOutGetNumDevs")) return 1;
  if (!strcmp(name, "midiOutGetDevCaps")) {
    uint32_t p = gp(a[1]), sz = a[2] & 0xffff;
    uint8_t caps[52] = {0};
    caps[0] = 1; caps[2] = 2; caps[5] = 1;
    memcpy(caps + 6, "LexiKIDS FM Synth", 17);
    caps[38] = 4; caps[40] = 32; caps[42] = 32; caps[44] = 0xff; caps[45] = 0xff; /* MOD_FMSYNTH, voices, notes, channels */
    caps[46] = 1;                                                                /* MIDICAPS_VOLUME */
    memcpy(MEM + p, caps, sz < sizeof caps ? sz : sizeof caps);
    return 0;
  }
  if (!strcmp(name, "midiOutGetVolume")) { if (a[1]) W32(gp(a[1]), g_midivol); return 0; }
  if (!strcmp(name, "midiOutSetVolume")) { g_midivol = a[1]; return 0; }
  if (!strcmp(name, "mciSendCommand")) return mci_send(a[0] & 0xffff, a[1] & 0xffff, a[2], a[3]);
  *handled = 0;
  return 0;
}

/* test hook (Linux host, LK_MIDITEST=<host path>): play a MIDI file directly */
int midi_test_play(const char *hostpath) {
  synth_init();
  FILE *f = vfs_fopen(hostpath, "rb");
  if (!f) return 0;
  static uint8_t buf[1 << 20];
  size_t n = fread(buf, 1, sizeof buf, f);
  fclose(f);
  seqdev *s = &g_seq[0];
  memset(s, 0, sizeof *s);
  if (!smf_load(s, buf, n)) return 0;
  s->used = s->loaded = 1; s->id = 1;
  seq_seek(s, 0);
  s->mode = 526;
  g_cur = 0;
  return (int)(s->len_us / 1000);
}
