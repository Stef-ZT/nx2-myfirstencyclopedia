/* LexiKIDS port: 16-bit x86 interpreter for the Win16 Paint program (lk_cpu16.c). */
#pragma once
#include "lk_cpu.h"
#include "lk_win.h"

typedef struct {
  uint32_t r[8];            /* eax ecx edx ebx esp ebp esi edi */
  uint16_t sreg[6];         /* es cs ss ds fs gs */
  uint32_t sbase[6];
  uint32_t ip;
  uint32_t flags;
} cpu16;
extern cpu16 C;

typedef struct {
  int (*farcall)(uint16_t sel, uint16_t off);   /* far call target: 1 = handled (an import thunk) */
  int (*intr)(int n);                            /* software interrupt: 1 = handled */
  uint16_t ret_sel;                              /* selector of the return sentinel of c16_call */
} c16_hooks;
extern c16_hooks C16H;

void c16_reset(void);
void c16_step(void);
void c16_setseg(int s, uint16_t sel);
void c16_push16(uint32_t v);
void c16_push32(uint32_t v);
uint32_t c16_pop16(void);
uint32_t c16_pop32(void);
/* call sel:off (the arguments are already pushed) with DS = AX = ds; returns DX:AX */
uint32_t c16_call(uint16_t sel, uint16_t off, uint16_t ds);
