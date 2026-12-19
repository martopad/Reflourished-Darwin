/* Linux: the cache maintenance the runtime asks of Darwin's libkern. x86-64 has no dirty
 * instruction cache to flush; the compiler's barrier is what keeps freshly written code and
 * the memory it was written from in step. */
#pragma once
#define sys_icache_invalidate(a, l) __builtin___clear_cache((char *)(a), (char *)(a) + (l))