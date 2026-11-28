/* LexiKIDS port: Win16 HLE layer interface. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define WIN_HINSTANCE 0x0f00
#define SCREEN_W 640
#define SCREEN_H 480

void lk_log(const char *fmt, ...);
_Noreturn void lk_fatal(const char *fmt, ...);

/* guest memory helpers (lk_rt.c) */
uint32_t gmalloc(uint32_t n);
void gfree(uint32_t p);
uint32_t gsize(uint32_t p);
uint32_t gstrdup(const char *s);
uint32_t sel_base(uint16_t sel);
uint32_t sel_limit(uint16_t sel);
uint16_t sel_alloc(uint32_t base, uint32_t limit);
uint16_t sel_alloc_n(uint32_t base, uint32_t size);
void sel_free(uint16_t sel);
void dos_set_cwd(const char *p);
int dos_to_host(const char *dos, char *out, size_t outn, int create);
void dos_int21(void);
int sel_valid(uint16_t sel);
void sel_set(uint16_t sel, uint32_t base, uint32_t limit);
void sel_free(uint16_t sel);
uint32_t far2flat(uint32_t fp);
int dos_to_host(const char *dos, char *out, size_t outn, int create);
uint32_t lk_guest_call(uint32_t fn, int n, const uint32_t *args);
uint32_t lk_guest_call_far(uint32_t fn, int n, const uint32_t *args);
uint32_t lk_guest_call_reg(uint32_t fn, uint32_t a, uint32_t d, uint32_t b, uint32_t c);
extern uint16_t g_flat_sel, g_code_sel;

void win_init(void);
void win_api_gate(uint32_t slot, uint32_t lastarg);
void win_call16(uint32_t argp);

/* sound layer (lk_snd.c) */
uint32_t snd_api(const char *name, const uint32_t *a, int n, int *handled);
void snd_pump(void);

int lk_start(const uint8_t *img, uint32_t imglen, const char *cmdline);
int lk_main(const uint8_t *img, uint32_t imglen, const char *cmdline);   /* lk_start inside the KALOAD loop */
