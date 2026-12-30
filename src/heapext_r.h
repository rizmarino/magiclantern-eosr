/* R: lend Canon's malloc heap memory from the AllocateMemory pool (heapext_r.c) */
#ifndef _heapext_r_h_
#define _heapext_r_h_
extern int heapext_size;            /* bytes lent (mem.c); 0 = none */
extern int heapext_err;             /* why nothing was lent; 0 = lent or not tried yet */
void heapext_init(void);
#endif
