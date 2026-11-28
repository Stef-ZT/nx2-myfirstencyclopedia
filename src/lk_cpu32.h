/* LexiKIDS port: 32-bit interpreter (lk_cpu32.c) and ACER.EXE loader (lk_acer.c). */
#pragma once
#include <stdint.h>
#include <stddef.h>

void cpu32_reset_specials(void);
void cpu32_flush(void);   /* drop all decoded instructions (after code is replaced by host code) */
void cpu32_add_cover(uint32_t addr, uint32_t hi, uint32_t lo, int ret, int conv);
void cpu32_add_hle(uint32_t addr, int (*fn)(void));
void cpu32_set_exit_sites(uint32_t a, uint32_t b);
extern uint64_t cpu32_icount __attribute__((weak));   /* weak: absent in the generated (non-interpreter) build */

void lk_program_exit(int code);
int lk_acer_load(const uint8_t *exe, size_t len, uint8_t **img, uint32_t *imglen);
int lk_acer_load_file(uint8_t **img, uint32_t *imglen);
