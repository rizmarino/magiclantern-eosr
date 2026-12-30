/* Text of the R's log messages, kept out of ML's memory block (every KB of it is a KB less of Canon's malloc heap; a full
 * RAW burst needs that heap). LT("...") puts a printf format into the link section .logtext, which has made-up addresses
 * (LT_BASE) and is written to ML/data/logtext.bin instead of autoexec.bin. lt_get() turns such an address into the copy
 * loaded at boot (AllocateMemory). Only for formats that go through lt_get(): anything else would read a bad address. */
#ifndef _logtext_h_
#define _logtext_h_
#define LT(s) ({ static const char lt_s[] __attribute__((section(".logtext"))) = s; (const char *)lt_s; })
const char *lt_get(const char *fmt);
int lt_ready(void);                 /* 1 = loading is over (a log line sent earlier from another task has no text) */
#endif
