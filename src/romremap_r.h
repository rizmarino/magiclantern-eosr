/* EOS R shared ROM -> RAM remap (romremap_r.c) */
#ifndef ROMREMAP_R_H
#define ROMREMAP_R_H

#include <stdint.h>
#include <stddef.h>

#define RR_NPAGES 20            /* v5.151: + page 0xE1187000 (release scenario pointers, silentlv_r.c) */

int romremap_init(void);                    /* 0, or a negative step number (sticky for this power-on) */
int romremap_on(void);
/* v5.153: Canon's settings code loads Canon's own page tables again after it has used the ROM; every remapped page is ROM then */
int romremap_lost(void);                    /* cpu0: 1 = Canon's tables are in use and Canon is done with the ROM */
int romremap_again(void);                   /* cpu0: load ours again if lost; 1 = done. cpu1: at the next romremap_cpu1() */
int romremap_backs(int cpu);                /* times loaded again since power-on */
#ifdef R_REMAPTEST
int romremap_drop(void);                    /* TEST: lose them on purpose, with Canon's own function, on the cores that have them */
#endif
const char *romremap_stage(void);           /* last setup step, for error messages */
uint8_t *romremap_ram(uint32_t rom_addr);   /* RAM alias of a remapped ROM address, NULL if not remapped */
void romremap_flush(void *ram, size_t n);   /* after writing through romremap_ram() */
/* v4.64: also switch cpu1 (Canon RPC); reads probe_addr on cpu1 afterwards. 0 = cpu1 switched */
int romremap_cpu1(uint32_t probe_addr, int *cpu, uint32_t *val, int *calls);
int romremap_on_cpu1(void);
int romremap_diag(uint32_t va, uint32_t *o);  /* v5.83: 10 words, see romremap_r.c */
extern int romremap_probe_op;           /* v5.68: 0 clean+invalidate (default), 1 invalidate (v5.48-v5.67), 2 none */

#endif
