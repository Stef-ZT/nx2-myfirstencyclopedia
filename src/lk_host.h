/* LexiKIDS port: host platform interface (Linux test host, Switch 2 host). */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

const char *host_base_dir(void);          /* folder holding TREE, PAINT/, SUPPORT/ ... */
void *host_alloc_guest(uint32_t size);
uint32_t host_ticks_ms(void);
void host_sleep_ms(uint32_t ms);
_Noreturn void host_exit(int code);
void host_fatal(const char *msg);

/* display: 8-bit indexed frame + palette (0x00BBGGRR) */
void host_present(const uint8_t *pix, int pitch, int w, int h, const uint32_t *pal);

/* input */
enum { HEV_NONE, HEV_MOUSEMOVE, HEV_LDOWN, HEV_LUP, HEV_RDOWN, HEV_RUP, HEV_KEYDOWN, HEV_KEYUP, HEV_CHAR, HEV_QUIT };
typedef struct { int type; int x, y; int key; } host_event;
int host_poll_event(host_event *ev);      /* 1 if an event was returned; x,y in 640x480 screen coordinates */

/* audio: the host pulls mixed stereo s16 frames at 22050 Hz from lk_audio_mix (called on the host's audio thread) */
void host_audio_start(void);
void host_audio_lock(void);
void host_audio_unlock(void);
void lk_audio_mix(int16_t *out, int frames);   /* implemented by the sound layer */
#define LK_AUDIO_RATE 22050
extern int lk_audio_out_rate;                  /* output rate of lk_audio_mix (host sets it before host_audio_start) */

#ifdef __cplusplus
}
#endif
