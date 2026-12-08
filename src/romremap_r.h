/* EOS R shared ROM -> RAM remap (romremap_r.c) */
#ifndef ROMREMAP_R_H
#define ROMREMAP_R_H

#include <stdint.h>
#include <stddef.h>

#ifdef RR_P2
#define RR_NPAGES 18            /* v5.95: + 0xE0F61000 (EVF Fit; v5.96 every build); v5.84: + 0xE00D0000 (F1 memif width code) in every build; v5.74: + 0xE0F65000, 0xE1DB2000 (3:2 screen test); v5.53 + 0xE0F29000; v5.36 research (R_TESTS): + page 0xE06C2000 (FUN_e06c2842, ImageSequence DAF flag); v5.49 + 3 code pages */
#else
#define RR_NPAGES 17            /* v5.96: + 0xE0F61000 (EVF 3:2 Fit); v5.84: + 0xE00D0000 (F1 memif width code); v5.74: + 0xE0F65000, 0xE1DB2000 (3:2 screen test); v5.53: + 0xE0F29000 (defect geometry record); v5.49: + 0xE08F3000, 0xE08F4000, 0xE06E2000 (taller HFR code immediates) */
#endif

int romremap_init(void);                    /* 0, or a negative step number (sticky for this power-on) */
int romremap_on(void);
const char *romremap_stage(void);           /* last setup step, for error messages */
uint8_t *romremap_ram(uint32_t rom_addr);   /* RAM alias of a remapped ROM address, NULL if not remapped */
void romremap_flush(void *ram, size_t n);   /* after writing through romremap_ram() */
/* v4.64: also switch cpu1 (Canon RPC); reads probe_addr on cpu1 afterwards. 0 = cpu1 switched */
int romremap_cpu1(uint32_t probe_addr, int *cpu, uint32_t *val, int *calls);
int romremap_on_cpu1(void);
int romremap_diag(uint32_t va, uint32_t *o);  /* v5.83: 10 words, see romremap_r.c */
extern int romremap_probe_op;           /* v5.68: 0 clean+invalidate (default), 1 invalidate (v5.48-v5.67), 2 none */

#endif
