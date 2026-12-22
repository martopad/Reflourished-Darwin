/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The guest on Linux x86-64, a port of runtime/win/x64/husk-tl-x64.c: ScarletNX's translation of the game's ARM64
 * code, and the calls across. The design is the same -- guest to host through `svc #n; ret` stubs whose handler
 * moves the arguments by the function's signature, host to guest through tl_guest_callv on this thread's CPU, guest
 * callbacks wrapped in a few bytes of host code -- and what differs is the host calling convention, in counts as
 * much as names:
 *
 *   - SysV AMD64 passes SIX integers (rdi rsi rdx rcx r8 r9) and EIGHT vector ones (xmm0-7), where Windows x64
 *     passes four of each, and the two classes count independently: tl_x64_invoke therefore reads the GP-class
 *     arguments and the FP-class arguments from SEPARATE slot regions (gather lays them out that way), not from one
 *     array read as both -- the dual-load trick the Windows port still uses conflates the classes, and a signature
 *     whose first argument is a float then passes the float's bits where the callee's first pointer belongs (the
 *     sincosf crash on the Deck). The stack arguments start at [rsp], with no 32-byte home area. Its contract
 *     widens with the counts: `slots` must have at least SIXTEEN readable entries for the two register regions
 *     (gather pads both; call_va passes a padded frame), or the register loads read past the array.
 *   - the 32-byte guest-callback thunks carry the context in r10, as on Windows: r10 and r11 are the scratch
 *     registers of both conventions, and the host's own rdi is a guest argument that must survive. tl_x64_reverse
 *     spills SIX GP and EIGHT FP registers -- spilling only 4+4, the Windows counts, would silently drop arguments
 *     5-6 and FP 5-8 -- and reverse_dispatch indexes them by argument class, because the stack arguments follow
 *     the class overflow in argument order.
 *
 * The platform calls port directly: VirtualAlloc is mmap (MAP_ANONYMOUS; the thunk pages are RWX like the Windows
 * ones), FlushInstructionCache is a no-op -- the x86-64 instruction cache is coherent with the data cache, unlike
 * Apple Silicon -- SRWLOCK is a pthread rwlock, INIT_ONCE a pthread_once, %TEMP% $TMPDIR. The Windows sampler and
 * hot-profiler threads (TL_X64_SAMPLE/TL_X64_HOT) are not ported: they read other threads through the Windows APIs
 * (OpenThread/GetThreadContext/QueryThreadCycleTime); Linux has perf and gdb for the same ground.
 */
#include "husk-tl-x64.h"

#include <xmmintrin.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <glob.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <assert.h>   /* ScarletNX's cpu.h is C23: static_assert and alignof under gnu11 */
#include <stdalign.h>
#include "common/cpu/recompiler/snx_recompiler.h"
#include "common/utilities/common.h"
#include "husk-tl-ld.h"
#include "husk-tl-va.h"
#include "husk-tl-xmem.h"

void tl_log_line(const char *fmt, ...);

/* The loader's per-thread virtual-x18 slot (husk-tl-ld.c): the guest's x18 register holds its address, and the
 * rewritten instructions read and write the slot through it. NULL before the loader has initialised the slot. */
uint64_t *tl_vx18_slot(void);

/* ------------------------------------------------------------------ state */

typedef enum { K_FREE, K_SIG, K_VA, K_RAW } kind;
typedef struct {
    kind k;
    const char *name;
    void *fn;            /* the host function (K_SIG), the variadic implementation (K_VA) */
    const char *sig;
    tl_x64_raw raw;      /* K_RAW */
    void *user;
    bool trace;          /* TL_X64_TRACE names it */
} entry;
static int g_trace_left = 400;   /* the first calls of traced functions, for TL_X64_TRACE */

static entry g_ent[TL_X64_STUBS];
static atomic_ullong g_svc_calls;                /* every guest call into the host */
static unsigned g_svc_count[TL_X64_STUBS];      /* per stub (racy increments: an estimate, for the logs) */
static uint8_t *g_stubs;                         /* the page: TL_X64_STUBS x 8 bytes, then the guest's setjmp and longjmp */
#define STUB_ADDR(i) ((uint64_t)(uintptr_t)(g_stubs + (size_t)(i) * 8))
static uint32_t g_next = 1;                      /* stub 0 is never handed out */
static uint64_t g_stop;                          /* the last stub's address: a run ends when pc gets there */
static pthread_rwlock_t g_lock = PTHREAD_RWLOCK_INITIALIZER;
static struct snx_recompiler *g_rec;
static struct snx_recompiled *g_mod;
static RtAPI g_rt;
static uint64_t g_tp;                            /* the guest's thread pointer (the loader's fake thread block) */

/* ---------------------------------------------------- the SysV AMD64 call */

/*
 * uint64_t tl_x64_invoke(void *fn, const uint64_t *slots, uint64_t nstack, void *xmm0_out)
 * Calls fn: the GP-class arguments from slots[0..5] into rdi, rsi, rdx, rcx, r8 and r9, the FP-class arguments
 * from slots[8..15] into xmm0..xmm7, and the nstack overflow arguments (of either class, in declaration order,
 * from slots[16..]) on the stack from [rsp] -- no home area on SysV -- returning rax with xmm0 at xmm0_out.
 * The two argument regions are separate on purpose: one array read as both (the dual load this replaces) put a
 * float argument in a GP register as well, so a signature whose first argument is a float passed its bits where
 * the callee's first pointer argument belonged -- the sincosf crash on the Deck's first cutscene.
 * `slots` has at least sixteen readable entries for the two register regions.
 */
uint64_t tl_x64_invoke(void *fn, const uint64_t *slots, uint64_t n, void *xmm0_out);
__asm__(
    ".text\n.p2align 4\n.globl tl_x64_invoke\ntl_x64_invoke:\n"
    ".intel_syntax noprefix\n"
    "  push rbp\n  mov rbp, rsp\n"
    "  push rbx\n  push rsi\n  push rdi\n  push r12\n  push r13\n"   /* fn, slots, out: six pushes, so the area below is 8-mod-16 and the call lands aligned */
    "  mov rbx, rdi\n  mov r12, rsi\n  mov r13, rcx\n"               /* fn, slots, out */
    "  mov rax, rdx\n"                                               /* rax = nstack: the arguments that overflowed the registers */
    "  lea rcx, [rax*8 + 15]\n  and rcx, -16\n  or rcx, 8\n  sub rsp, rcx\n"   /* the stack arguments, 16-aligned with the 8 for the call's own alignment */
    "  xor ecx, ecx\n"
    "2:\n  cmp rcx, rax\n  jge 3f\n  mov r8, [r12 + rcx*8 + 128]\n  mov [rsp + rcx*8], r8\n"   /* slot 16+i at 128+8i; no home area on SysV: the arguments start at [rsp] */
    "  inc rcx\n  jmp 2b\n"
    "3:\n  mov rdi, [r12]\n  mov rsi, [r12+8]\n  mov rdx, [r12+16]\n"
    "  mov rcx, [r12+24]\n  mov r8, [r12+32]\n  mov r9, [r12+40]\n"
    "  movq xmm0, [r12+64]\n  movq xmm1, [r12+72]\n  movq xmm2, [r12+80]\n  movq xmm3, [r12+88]\n"
    "  movq xmm4, [r12+96]\n  movq xmm5, [r12+104]\n"
    "  movq xmm6, [r12+112]\n  movq xmm7, [r12+120]\n"               /* the FP-class arguments, their own region */
    "  call rbx\n"
    "  movdqu [r13], xmm0\n"
    "  lea rsp, [rbp - 40]\n  pop r13\n  pop r12\n  pop rdi\n  pop rsi\n  pop rbx\n  pop rbp\n  ret\n"
    ".att_syntax prefix\n");

/* ------------------------------------------------------ arguments, AAPCS64 */

static uint64_t narrow(char t, uint64_t v)
{
    switch (t) {
    case 'c': return (uint64_t)(int64_t)(int8_t)v;
    case 'C': return (uint8_t)v;
    case 's': return (uint64_t)(int64_t)(int16_t)v;
    case 'S': return (uint16_t)v;
    case 'i': return (uint64_t)(int64_t)(int32_t)v;
    case 'I': return (uint32_t)v;
    default:  return v;
    }
}

static bool is_fp(char t) { return t == 'f' || t == 'd'; }

void *tl_x64_host_fn(uint64_t pc, const char *sig);

/* "F{ill}" at p: the inner signature, interned (the host function made for a guest one keeps a pointer to it) */
static const char *inner_sig(const char *p, const char **after)
{
    const char *open = p + 1, *close = strchr(open, '}');
    *after = close;
    static struct { char s[24]; } pool[256];
    static int n;
    size_t len = (size_t)(close - open - 1);
    pthread_rwlock_wrlock(&g_lock);
    const char *r = NULL;
    for (int i = 0; i < n; i++) if (strlen(pool[i].s) == len && !memcmp(pool[i].s, open + 1, len)) { r = pool[i].s; break; }
    if (!r && n < 256 && len < sizeof(pool[0].s)) { memcpy(pool[n].s, open + 1, len); pool[n].s[len] = 0; r = pool[n++].s; }
    pthread_rwlock_unlock(&g_lock);
    return r ? r : "v";
}

/* The arguments of a guest-to-host call, from the CPU by `sig` (past its return letter), in the two regions
 * tl_x64_invoke reads: GP-class arguments in order at slots[0..] (the guest's x0..x7), FP-class in order at
 * slots[8..] (the guest's v0..v7), and whatever overflows the six GP or eight FP host registers at slots[16..]
 * in declaration order. Returns the stack-argument count. The classes keep their own counters because the host
 * conventions do: SysV passes them in independent register files, and one shared index conflates them. */
static int gather(const CPU *c, const char *sig, uint64_t *slots, int cap)
{
    int ngr = 0, nfr = 0, nstk = 0;
    const uint64_t *stk = (const uint64_t *)(uintptr_t)c->x[31];
    for (const char *p = sig; *p; p++) {
        uint64_t v;
        bool fp = (*p == 'f' || *p == 'd');
        if (*p == 'f') v = nfr < 8 ? (uint64_t)c->v[nfr].s[0] : (uint64_t)(uint32_t)*stk++;
        else if (*p == 'd') v = nfr < 8 ? c->v[nfr].d[0] : *stk++;
        else if (*p == 'F') {
            uint64_t g = ngr < 8 ? c->x[ngr] : *stk++;
            const char *in = inner_sig(p, &p);
            v = (uint64_t)(uintptr_t)tl_x64_host_fn(g, in);
        }
        else v = narrow(*p, ngr < 8 ? c->x[ngr] : *stk++);
        if (fp) { if (nfr < 8) slots[8 + nfr] = v; else if (16 + nstk < cap) slots[16 + nstk++] = v; }
        else { if (ngr < 6) slots[ngr] = v; else if (16 + nstk < cap) slots[16 + nstk++] = v; }
        if (fp) nfr++; else ngr++;
    }
    /* invoke reads six GP and eight FP slots whatever the signature: pad both regions to the counts. */
    for (int i = ngr < 6 ? ngr : 6; i < 6; i++) slots[i] = 0;
    for (int i = nfr < 8 ? nfr : 8; i < 8; i++) slots[8 + i] = 0;
    return nstk;
}

/* the guest's vector register holds the raw bits: copy through V128.d (u64), never V128.df (double),
 * which would turn an integer assignment into a numeric double conversion and corrupt the returned value. */
static void put_result(CPU *c, char t, uint64_t rax, const uint64_t xmm[2])
{
    switch (t) {
    case 'v': break;
    case 'f': memset(&c->v[0], 0, 16); c->v[0].s[0] = (uint32_t)xmm[0]; break;
    case 'd': memset(&c->v[0], 0, 16); c->v[0].d[0] = xmm[0]; break;
    case 'q': c->v[0].d[0] = xmm[0]; c->v[0].d[1] = xmm[1]; break;
    default:  c->x[0] = narrow(t, rax); break;
    }
}

/* ------------------------------------------------------------- the SVCs */

static void call_va(CPU *c, const entry *e)
{
    tl_va_frame f;
    for (int i = 0; i < 8; i++) { f.gp[i] = c->x[i]; memcpy(&f.fp[i], &c->v[i], 16); }
    f.stack = (void *)(uintptr_t)c->x[31];
    uint64_t slots[16] = { (uint64_t)(uintptr_t)&f }, xmm[2];   /* one GP argument, no FP ones, no stack ones */
    uint64_t rax = tl_x64_invoke(e->fn, slots, 0, xmm);
    /* the implementation returns an integer or a double: both go back, the guest reads the one it expects */
    c->x[0] = rax;
    memset(&c->v[0], 0, 16); c->v[0].d[0] = xmm[0];
}

static void on_svc(CPU *c, uint32_t imm)
{
    atomic_fetch_add_explicit(&g_svc_calls, 1, memory_order_relaxed);
    if (imm < TL_X64_STUBS) g_svc_count[imm]++;
    const entry *e = imm < TL_X64_STUBS ? &g_ent[imm] : NULL;
    if (!e || e->k == K_FREE) {
        tl_log_line("x64: the guest called stub %u, which is not in use (from %#llx)", imm, (unsigned long long)c->x[30]);
        c->x[0] = 0;
        return;
    }
    if (e->k == K_RAW) { e->raw(c, e->user); return; }
    if (e->k == K_VA) { call_va(c, e); return; }
    if (!e->sig) {   /* a signature-less entry reached the argument gather: name it, answer 0, and carry on */
        tl_log_line("x64: stub %u (%s) has no signature; the guest gets 0", imm, e->name ? e->name : "?");
        c->x[0] = 0;
        return;
    }
    uint64_t slots[32], xmm[2];
    int n = gather(c, e->sig + 1, slots, 32);
    if (e->trace && g_trace_left > 0 && !strncmp(e->name, "inflate", 7) && slots[0]) {
        /* z_stream as the guest lays it out: next_in, avail_in, total_in, next_out, avail_out */
        const uint8_t *zs = (const uint8_t *)(uintptr_t)slots[0];
        uint64_t in, out; uint32_t ain, aout; memcpy(&in, zs, 8); memcpy(&ain, zs + 8, 4); memcpy(&out, zs + 24, 8); memcpy(&aout, zs + 32, 4);
        const uint8_t *b = (const uint8_t *)(uintptr_t)in;
        tl_log_line("x64 trace: %s stream: next_in %llx avail_in %u [%02x %02x %02x %02x %02x %02x %02x %02x] next_out %llx avail_out %u", e->name,
                    (unsigned long long)in, ain, b && ain ? b[0] : 0, b && ain > 1 ? b[1] : 0, b && ain > 2 ? b[2] : 0, b && ain > 3 ? b[3] : 0,
                    b && ain > 4 ? b[4] : 0, b && ain > 5 ? b[5] : 0, b && ain > 6 ? b[6] : 0, b && ain > 7 ? b[7] : 0, (unsigned long long)out, aout);
    }
    uint64_t rax = tl_x64_invoke(e->fn, slots, (uint64_t)n, xmm);
    put_result(c, e->sig[0], rax, xmm);
    if (e->trace && g_trace_left > 0) {
        g_trace_left--;
        tl_log_line("x64 trace: %s(%llx, %llx, %llx, %llx) -> %llx [%s] from %#llx", e->name, (unsigned long long)slots[0], (unsigned long long)slots[1],
                    (unsigned long long)slots[2], (unsigned long long)slots[3], (unsigned long long)rax, e->sig, (unsigned long long)c->x[30]);
    }
}

static void on_undef(CPU *c, uint64_t pc, uint32_t word)
{
    const char *lib = NULL; const void *sa = NULL;
    const char *sym = tl_ld_symbol_at((const void *)(uintptr_t)pc, &lib, &sa);
    tl_log_line("x64: undefined instruction %08x at %#llx (%s %s), lr %#llx", word, (unsigned long long)pc,
                lib ? lib : "?", sym ? sym : "?", (unsigned long long)c->x[30]);
    /* the bytes around it: a zero word in a VTT or padding (data the guest's own control flow reached)
     * classifies as a guest-side artifact, a non-zero word as a translation gap worth chasing. The guest
     * address is the host address (the single RWX view), so this reads guest memory directly. A pc below
     * the first readable page (0, a call through a NULL pointer) has nothing to read, and reading it
     * would fault the diagnostic itself. */
    uint8_t b[32] = {0};
    if (pc >= 8) memcpy(b, (const void *)(uintptr_t)(pc - 8), 32);
    tl_log_line("x64:   bytes at %#llx-8: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ... %02x %02x %02x %02x",
                (unsigned long long)(pc - 8), b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15], b[28], b[29], b[30], b[31]);
    /* the full guest register state at the first fault: the call that got here and the values it used are the
     * evidence for what corrupted control flow */
    static int undef_dumped;
    if (!undef_dumped++) {
        tl_log_line("x64:   regs x0-7:  %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx",
                    (unsigned)c->x[0], (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                    (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[5], (unsigned long long)c->x[6], (unsigned long long)c->x[7]);
        tl_log_line("x64:   regs x8-15: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx",
                    (unsigned long long)c->x[8], (unsigned long long)c->x[9], (unsigned long long)c->x[10], (unsigned long long)c->x[11],
                    (unsigned long long)c->x[12], (unsigned long long)c->x[13], (unsigned long long)c->x[14], (unsigned long long)c->x[15]);
        tl_log_line("x64:   regs x16-23: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx",
                    (unsigned long long)c->x[16], (unsigned long long)c->x[17], (unsigned long long)c->x[18], (unsigned long long)c->x[19],
                    (unsigned long long)c->x[20], (unsigned long long)c->x[21], (unsigned long long)c->x[22], (unsigned long long)c->x[23]);
        tl_log_line("x64:   regs x24-31: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx",
                    (unsigned long long)c->x[24], (unsigned long long)c->x[25], (unsigned long long)c->x[26], (unsigned long long)c->x[27],
                    (unsigned long long)c->x[28], (unsigned long long)c->x[29], (unsigned long long)c->x[30], (unsigned long long)c->x[31]);
    }
    c->pc = g_stop;
}

/* IC IVAU: the guest wrote code in the 64-byte line at `addr` (libRFLib installing a hook): what was translated from it
 * goes, and the next call compiles the line as it is now */
static atomic_ulong g_code_changes;
static void on_code_changed(CPU *c, uint64_t addr)
{
    (void)c;
    if (!g_mod) return;
    size_t n = snx_recompiled_invalidate(g_mod, addr & ~(uint64_t)63, 64, NULL, NULL);
    unsigned long k = atomic_fetch_add(&g_code_changes, 1);
    if (k < 8 || getenv("TL_X64_CODE_TRACE"))
        tl_log_line("x64: code changed at %#llx, %zu translated function(s) retired", (unsigned long long)addr, n);
}

static void on_brk(CPU *c, uint64_t pc, uint32_t imm)
{
    tl_log_line("x64: brk #%u at %#llx, lr %#llx", imm, (unsigned long long)pc, (unsigned long long)c->x[30]);
    c->pc = g_stop;
}

/* ---------------------------------------------------------------- stubs */

/*
 * setjmp and longjmp are guest code: they save and restore the guest's own registers, and longjmp's return lands
 * wherever setjmp's did, which only the translated code can follow. The buffer holds x19-x30, sp, then d8-d15.
 */
static const uint32_t k_setjmp[] = {
    0x910003f0u, 0xa9005013u, 0xa9015815u, 0xa9026017u, 0xa9036819u, 0xa904701bu, 0xa905781du, 0xf9003010u,
    0x6d06a408u, 0x6d07ac0au, 0x6d08b40cu, 0x6d09bc0eu, 0xd2800000u /* mov x0, #0 */, 0xd65f03c0u /* ret */,
};
static const uint32_t k_longjmp[] = {
    0xa9405013u, 0xa9415815u, 0xa9426017u, 0xa9436819u, 0xa944701bu, 0xa945781du, 0xf9403010u, 0x6d46a408u,
    0x6d47ac0au, 0x6d48b40cu, 0x6d49bc0eu, 0x9100021fu /* mov sp, x16 */, 0x7100003fu /* cmp w1, #0 */,
    0x1a9f1420u /* csinc w0, w1, wzr, ne */, 0xd65f03c0u /* ret */,
};
#define HELPER_SETJMP  ((size_t)TL_X64_STUBS * 8)
#define HELPER_LONGJMP (HELPER_SETJMP + 64)
#define STUB_PAGE      (HELPER_SETJMP + 4096)

uint64_t tl_x64_guest_setjmp(void) { return (uint64_t)(uintptr_t)(g_stubs + HELPER_SETJMP); }
uint64_t tl_x64_guest_longjmp(void) { return (uint64_t)(uintptr_t)(g_stubs + HELPER_LONGJMP); }

bool tl_x64_open(char *err, size_t errlen)
{
    if (g_stubs) return true;
    uint8_t *rx, *rw;
    if (!tl_xmem_alloc(STUB_PAGE, &rx, &rw)) { snprintf(err, errlen, "no room for the stub page"); return false; }
    uint32_t *w = (uint32_t *)rw;
    for (uint32_t i = 0; i < TL_X64_STUBS; i++) {
        w[2 * i] = 0xD4000001u | (i << 5);   /* svc #i */
        w[2 * i + 1] = 0xD65F03C0u;          /* ret */
    }
    memcpy(rw + HELPER_SETJMP, k_setjmp, sizeof(k_setjmp));
    memcpy(rw + HELPER_LONGJMP, k_longjmp, sizeof(k_longjmp));
    g_stubs = rx;
    g_stop = STUB_ADDR(TL_X64_STUBS - 1);
    snx_runtime_defaults(&g_rt);
    g_rt.svc = on_svc;
    g_rt.undef = on_undef;
    g_rt.brk = on_brk;
    g_rt.code_changed = on_code_changed;
    return true;
}

static uint64_t add_entry(entry e)
{
    /* The stub page must exist before the first import binds: binding happens while the loader
     * relocates the game's libraries, and a host that forgets tl_x64_open (the Linux driver at
     * first did) would get STUB_ADDR(i) = NULL + i*8 -- a near-NULL pointer written into the
     * guest's GOT, which the guest then branches to. Opening here covers every path and is
     * idempotent; the RWX region the page comes from is up before any library loads. */
    if (!g_stubs) {
        char oerr[256] = "";
        if (!tl_x64_open(oerr, sizeof(oerr))) { tl_log_line("x64: the stub page could not be opened before an import binds: %s", oerr); return 0; }
    }
    pthread_rwlock_wrlock(&g_lock);
    uint64_t at = 0;
    for (uint32_t i = 1; i < g_next; i++) {
        const entry *o = &g_ent[i];
        if (o->k == e.k && o->fn == e.fn && o->raw == e.raw && o->user == e.user && (o->sig == e.sig || (o->sig && e.sig && !strcmp(o->sig, e.sig)))) { at = STUB_ADDR(i); break; }
    }
    if (!at && g_next < TL_X64_STUBS - 1) {
        /* TL_X64_TRACE=name,name: log their first calls with arguments and result */
        const char *tr = getenv("TL_X64_TRACE");
        if (tr && e.name) {
            size_t l = strlen(e.name);
            for (const char *p = tr; (p = strstr(p, e.name)); p += l)
                if ((p == tr || p[-1] == ',') && (p[l] == ',' || !p[l])) { e.trace = true; break; }
        }
        g_ent[g_next] = e; at = STUB_ADDR(g_next); g_next++;
    }
    pthread_rwlock_unlock(&g_lock);
    if (!at) tl_log_line("x64: the stub page is full (%s)", e.name ? e.name : "?");
    return at;
}

uint64_t tl_x64_export(const char *name, void *fn, const char *sig)
{
    return add_entry((entry){ .k = K_SIG, .name = name, .fn = fn, .sig = sig });
}

uint64_t tl_x64_export_raw(const char *name, tl_x64_raw fn, void *user)
{
    return add_entry((entry){ .k = K_RAW, .name = name, .raw = fn, .user = user });
}

/* TL_VA_STUB on x86-64 (husk-tl-va.h) leaves `ud2`, the bytes "TLVAX6", then the implementation's address. */
static void *va_impl(const void *fn)
{
    static const uint8_t mark[8] = { 0x0F, 0x0B, 'T', 'L', 'V', 'A', 'X', '6' };
    if (!fn || memcmp(fn, mark, 8)) return NULL;
    void *impl; memcpy(&impl, (const uint8_t *)fn + 8, 8);
    return impl;
}

/* ------------------------------------------------------------- signatures */

typedef struct { const char *name, *sig; } sigent;
static sigent k_sigs[] = {
#include "sigs-tables.inc"
#include "sigs-gl.inc"
#include "sigs-jni.inc"
};
static int sig_cmp(const void *a, const void *b) { return strcmp(((const sigent *)a)->name, ((const sigent *)b)->name); }
static pthread_once_t g_sig_once = PTHREAD_ONCE_INIT;
static void sort_sigs(void)
{
    qsort(k_sigs, sizeof(k_sigs) / sizeof(k_sigs[0]), sizeof(k_sigs[0]), sig_cmp);
}

const char *tl_x64_sig_of(const char *name)
{
    pthread_once(&g_sig_once, sort_sigs);
    sigent key = { name, NULL };
    const sigent *s = bsearch(&key, k_sigs, sizeof(k_sigs) / sizeof(k_sigs[0]), sizeof(k_sigs[0]), sig_cmp);
    return s ? s->sig : NULL;
}

static void *tl_x64_import_inner(const char *name, void *host)
{
    if (!host) return NULL;
    if (!strcmp(name, "setjmp") || !strcmp(name, "_setjmp") || !strcmp(name, "sigsetjmp")) return (void *)(uintptr_t)tl_x64_guest_setjmp();
    if (!strcmp(name, "longjmp") || !strcmp(name, "_longjmp") || !strcmp(name, "siglongjmp")) return (void *)(uintptr_t)tl_x64_guest_longjmp();
    void *impl = va_impl(host);
    if (impl) return (void *)(uintptr_t)add_entry((entry){ .k = K_VA, .name = name, .fn = impl });
    const char *sig = tl_x64_sig_of(name);
    if (!sig) {
        tl_log_line("x64: %s has no signature: the guest gets a stub that answers 0", name);
        return (void *)(uintptr_t)tl_x64_export(name, NULL, NULL);
    }
    if (sig[0] == '*') return host;                       /* data: the guest reads it where it is */
    if (sig[0] == '!') {
        tl_log_line("x64: %s needs a handler of its own (%s): the guest gets a stub that answers 0", name, sig);
        return (void *)(uintptr_t)tl_x64_export(name, NULL, NULL);
    }
    return (void *)(uintptr_t)tl_x64_export(name, host, sig);
}

void *tl_x64_import(const char *name, void *host)
{
    void *r = tl_x64_import_inner(name, host);
    /* The VM table's five imports decide whether the guest's JNI_OnLoad can reach GetEnv at all; log what
     * each bound to, 0 when the stub page was not there yet (the driver's tables ran before the region). */
    if (name && !strncmp(name, "jvm#", 4)) tl_log_line("x64: import %s -> %p", name, r);
    return r;
}

/* ------------------------------------------------------------ guest calls */

typedef struct {
    CPU cpu;
    uint8_t *stack_lo, *stack_hi;
    int depth;
    uint64_t tid;          /* the host thread, for the logs */
} tl_thread;
static __thread tl_thread *t_th;

#define GUEST_STACK (8u << 20)

struct CPU *tl_x64_cpu(void)
{
    if (t_th) return &t_th->cpu;
    tl_thread *t = calloc(1, sizeof(*t));
    if (!t) { tl_log_line("x64: no memory for a thread's guest state"); abort(); }
    t->stack_lo = mmap(NULL, GUEST_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t->stack_lo == MAP_FAILED) { tl_log_line("x64: no guest stack for this thread"); abort(); }
    t->stack_hi = t->stack_lo + GUEST_STACK;
    t->cpu.x[31] = (uint64_t)(uintptr_t)t->stack_hi - 64;
    t->cpu.x[18] = (uint64_t)(uintptr_t)tl_vx18_slot();   /* the virtual x18: the stub reads the slot through it */
    t->cpu.mem = NULL;
    t->cpu.rt = &g_rt;
    t->cpu.tpidr = g_tp;
    t->cpu.thread = t;
    t->tid = (uint64_t)(uintptr_t)pthread_self();
    if (g_mod && snx_recompiled_bind(g_mod, &t->cpu) != 0) tl_log_line("x64: cannot bind this thread's CPU");
    t_th = t;
    return &t->cpu;
}

void tl_x64_set_tpidr(uint64_t tp)
{
    g_tp = tp;
    if (t_th) t_th->cpu.tpidr = tp;
}

/* The run itself: x0-x7 and v0-v7 (their low 64 bits) from the arrays, `nstk` stack slots, then the translated code
 * until it returns. x0 comes back, and v0's low 64 bits in *fpret. */
uint64_t tl_guest_call_regs8(uint64_t pc, const uint64_t gp[8], const uint64_t fp[8], const uint64_t *stk, size_t nstk, uint64_t x8, uint64_t *fpret);
uint64_t tl_guest_call_regs(uint64_t pc, const uint64_t gp[8], const uint64_t fp[8], const uint64_t *stk, size_t nstk, uint64_t *fpret)
{
    return tl_guest_call_regs8(pc, gp, fp, stk, nstk, 0, fpret);
}

uint64_t tl_guest_call_regs8(uint64_t pc, const uint64_t gp[8], const uint64_t fp[8], const uint64_t *stk, size_t nstk, uint64_t x8, uint64_t *fpret)
{
    CPU *c = tl_x64_cpu();
    tl_thread *t = t_th;
    if (!g_mod) { tl_log_line("x64: a guest call (%#llx) before the code is translated", (unsigned long long)pc); return 0; }
    CPU saved;
    if (t->depth) saved = *c;
    t->depth++;
    for (int i = 0; i < 8; i++) { c->x[i] = gp[i]; memset(&c->v[i], 0, 16); c->v[i].d[0] = fp[i]; }
    uint64_t sp = (c->x[31] - 256 - (uint64_t)nstk * 8) & ~(uint64_t)15;   /* below whatever the guest has in flight */
    if (nstk) memcpy((void *)(uintptr_t)sp, stk, nstk * 8);
    c->x[31] = sp;
    c->x[8] = x8;
    c->x[30] = g_stop;
    c->pc = pc;
    /* The translated code assumes MXCSR's default word (round to nearest, no flush to zero, every exception masked).
     * Windows x64 keeps those bits callee-saved and its build drops the per-entry check (scarletnx.patch); SysV does
     * not, so the Linux build keeps ScarletNX's per-entry STMXCSR (the patch guards it with _WIN32) and setting the
     * word here, where every run of translated code starts, covers what the code calls. */
    if ((_mm_getcsr() & 0xFFC0u) != 0x1F80u) _mm_setcsr(0x1F80u);
    snx_recompiled_run(g_mod, c, pc, g_stop);
    uint64_t r = c->x[0];
    if (fpret) *fpret = c->v[0].d[0];
    t->depth--;
    if (t->depth) *c = saved;
    else c->x[31] = (uint64_t)(uintptr_t)t->stack_hi - 64;
    return r;
}

uint64_t tl_guest_callv(uint64_t pc, const char *sig, const uint64_t *args)
{
    /* AAPCS64: integers to x0-x7, floating point to v0-v7, the rest to the stack in order, 8 bytes each */
    uint64_t gp[8] = { 0 }, fp[8] = { 0 }, stk[32];
    int nstk = 0, ngr = 0, nfr = 0, i = 0;
    for (const char *p = sig + 1; *p; p++, i++) {
        uint64_t v = args ? args[i] : 0;
        if (is_fp(*p)) {
            if (*p == 'f') v = (uint32_t)v;
            if (nfr < 8) fp[nfr++] = v; else if (nstk < 32) stk[nstk++] = v;
        } else {
            v = narrow(*p, v);
            if (ngr < 8) gp[ngr++] = v; else if (nstk < 32) stk[nstk++] = v;
        }
    }
    uint64_t fr = 0;
    uint64_t r = tl_guest_call_regs(pc, gp, fp, stk, (size_t)nstk, &fr);
    if (sig[0] == 'f') return (uint32_t)fr;
    if (sig[0] == 'd') return fr;
    return r;
}

/* --------------------------------------------------- host functions for guest ones */

/*
 * A host function that calls guest function `pc` with signature `sig`: 32 bytes of x64,
 *     mov r10, <ctx>; mov rax, <tl_x64_reverse>; jmp rax
 * and tl_x64_reverse spills the six GP and eight FP register arguments and calls reverse_dispatch with them and the
 * caller's stack arguments.
 */
typedef struct { uint64_t pc; const char *sig; } rev_ctx;

__attribute__((used)) static uint64_t reverse_dispatch(const rev_ctx *ctx, const uint64_t *gpr, const uint64_t xmm[8][2], const uint64_t *stack, uint64_t *xmm0_out)
{
    /* The spill arrays are indexed by argument class, not position: a signature's arguments fill the GP registers
     * and the FP registers in their own order, and the ones past the registers arrive on the stack in argument
     * order, whichever class they are. Spilling only 4+4 (the Windows counts) would drop arguments 5-6 and FP 5-8. */
    uint64_t args[16];
    int i = 0, gi = 0, fi = 0, si = 0;
    for (const char *p = ctx->sig + 1; *p && i < 16; p++, i++) {
        if (is_fp(*p)) args[i] = fi < 8 ? xmm[fi][0] : stack[si++];
        else args[i] = gi < 6 ? gpr[gi] : stack[si++];
        if (is_fp(*p)) fi++; else gi++;
    }
    uint64_t r = tl_guest_callv(ctx->pc, ctx->sig, args);
    xmm0_out[0] = r; xmm0_out[1] = 0;
    return r;
}

void tl_x64_reverse(void);
__asm__(
    ".text\n.p2align 4\n.globl tl_x64_reverse\ntl_x64_reverse:\n"
    ".intel_syntax noprefix\n"
    /* on entry: r10 = ctx, rdi rsi rdx rcx r8 r9 the six GP arguments, xmm0-7 the eight FP ones, [rsp+8..] the
     * stack ones (no home area on SysV, so they start right above the return address) */
    "  push rbp\n  mov rbp, rsp\n"
    "  sub rsp, 208\n"                                    /* gpr[6] at +0, xmm[8] (16 each) at +48, out at +176; the 208 leaves rsp 16-byte aligned for the call, which SysV requires */
    "  mov [rsp + 0], rdi\n  mov [rsp + 8], rsi\n  mov [rsp + 16], rdx\n"
    "  mov [rsp + 24], rcx\n  mov [rsp + 32], r8\n  mov [rsp + 40], r9\n"
    "  movdqu [rsp + 48], xmm0\n  movdqu [rsp + 64], xmm1\n  movdqu [rsp + 80], xmm2\n  movdqu [rsp + 96], xmm3\n"
    "  movdqu [rsp + 112], xmm4\n  movdqu [rsp + 128], xmm5\n  movdqu [rsp + 144], xmm6\n  movdqu [rsp + 160], xmm7\n"
    "  mov rdi, r10\n  lea rsi, [rsp]\n  lea rdx, [rsp + 48]\n"
    "  lea rcx, [rbp + 16]\n  lea r8, [rsp + 176]\n"      /* the caller's stack arguments, above the return address */
    "  call reverse_dispatch\n"
    "  movdqu xmm0, [rsp + 176]\n  mov rax, [rsp + 176]\n"
    "  mov rsp, rbp\n  pop rbp\n  ret\n"
    ".att_syntax prefix\n");

/* A guest function wrapped for the host. `pc` must be a guest address: a value that is already one of
 * these host thunks is a double wrap (GUEST_FN over tl_jni_native's host form, say), and wrapping it
 * again would ask the translator to run host code as guest code. Such a call is refused loudly. */
#define THUNK_PAGE (1u << 16)
static uint8_t *g_thunk_pages[64];
static int g_thunk_page_count;

void *tl_x64_host_fn(uint64_t pc, const char *sig)
{
    if (!pc) return NULL;
    /* The first host->guest entries, named: the depth-1 call that starts the game running is the
     * entry point to audit when the run goes wrong right after translation. */
    {
        static int logged;
        if (logged < 24) {
            logged++;
            const char *lib = NULL; const void *sa = NULL;
            const char *sym = tl_ld_symbol_at((const void *)(uintptr_t)pc, &lib, &sa);
            tl_log_line("x64: host entry #%d: pc %#llx sig %s (%s %s)", logged, (unsigned long long)pc, sig ? sig : "?",
                        lib ? lib : "?", sym ? sym : "?");
        }
    }
    static struct { uint64_t pc; const char *sig; void *fn; } cache[4096];
    static int n;
    static uint8_t *page; static size_t used = THUNK_PAGE;
    pthread_rwlock_wrlock(&g_lock);
    for (int i = 0; i < g_thunk_page_count; i++)
        if ((uint8_t *)(uintptr_t)pc >= g_thunk_pages[i] && (uint8_t *)(uintptr_t)pc < g_thunk_pages[i] + THUNK_PAGE) {
            tl_log_line("x64: %#llx is already a host thunk, not guest code: not wrapping it again",
                        (unsigned long long)pc);
            pthread_rwlock_unlock(&g_lock);
            return NULL;
        }
    void *fn = NULL;
    for (int i = 0; i < n; i++) if (cache[i].pc == pc && !strcmp(cache[i].sig, sig)) { fn = cache[i].fn; break; }
    if (!fn && n < 4096) {
        if (used + 48 > THUNK_PAGE) {
            page = mmap(NULL, THUNK_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            used = 0;
            if (page == MAP_FAILED) page = NULL;
            else if (g_thunk_page_count < 64) g_thunk_pages[g_thunk_page_count++] = page;
        }
        if (page) {
            rev_ctx *ctx = malloc(sizeof(*ctx));
            ctx->pc = pc; ctx->sig = sig;
            uint8_t *t = page + used; used += 48;
            uint64_t c64 = (uint64_t)(uintptr_t)ctx, r64 = (uint64_t)(uintptr_t)tl_x64_reverse;
            t[0] = 0x49; t[1] = 0xBA; memcpy(t + 2, &c64, 8);          /* mov r10, imm64 */
            t[10] = 0x48; t[11] = 0xB8; memcpy(t + 12, &r64, 8);       /* mov rax, imm64 */
            t[20] = 0xFF; t[21] = 0xE0;                                 /* jmp rax */
            /* No flush: the x86-64 instruction cache is coherent with the data cache, so the code written here is
             * the code executed. */
            fn = t;
            cache[n].pc = pc; cache[n].sig = sig; cache[n].fn = fn; n++;
        }
    }
    pthread_rwlock_unlock(&g_lock);
    return fn;
}

/* ------------------------------------------------------------ translation */

typedef struct { struct snx_code_range r[32]; size_t n; uint64_t *hints; size_t nh, caph; } ranges;

static int add_lib(uintptr_t bias, const char *name, const void *phdr, unsigned phnum, void *user)
{
    ranges *R = user;
    tl_lib *L = tl_ld_find_lib(name);
    (void)L;
    const uint8_t *ph = phdr;
    for (unsigned i = 0; i < phnum && R->n < 31; i++, ph += 56) {
        uint32_t type, flags; uint64_t vaddr, memsz;
        memcpy(&type, ph, 4); memcpy(&flags, ph + 4, 4); memcpy(&vaddr, ph + 16, 8); memcpy(&memsz, ph + 40, 8);
        /* the executable segments; libRFLib's writable ones too, where A64HookFunction builds its trampolines (code the
         * game reaches after the hooks are in) */
        if (type != 1 /* PT_LOAD */ || (!(flags & 1) /* PF_X */ && strcmp(name, "libRFLib.so"))) continue;
        uint64_t a = (bias + vaddr) & ~(uint64_t)3, sz = (memsz + 3) & ~(uint64_t)3;
        R->r[R->n++] = (struct snx_code_range){ .address = a, .code = (const void *)(uintptr_t)a, .size = (size_t)sz };
        tl_log_line("x64: code of %s: %#llx, %zu KiB", name, (unsigned long long)a, (size_t)(sz >> 10));
    }
    return 0;
}

/* Every function the unwind tables and the dynamic symbols know of is a hint (husk-tl-ld.c). */
size_t tl_ld_function_starts(uint64_t **out);

static void monotonic_ms(uint64_t *out)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    *out = (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* ScarletNX loads a module through a copy in $TMPDIR (".snx-<pid>-..."), removed when the module is freed. A game that
 * ends (or is ended) without freeing it leaves the copy, 200 MB each time: those of processes no longer running go. */
static void remove_tree(const char *dir)
{
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char p[4096]; snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
            struct stat st;
            if (!stat(p, &st) && S_ISDIR(st.st_mode)) remove_tree(p); else unlink(p);
        }
        closedir(d);
    }
    rmdir(dir);
}

static void remove_stale_copies(void)
{
    const char *tmp = getenv("TMPDIR");
    if (!tmp) tmp = "/tmp";
    char pat[4096]; snprintf(pat, sizeof(pat), "%s/.snx-*", tmp);
    glob_t g;
    if (glob(pat, 0, NULL, &g)) return;
    int removed = 0;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        const char *base = strrchr(g.gl_pathv[i], '/');
        base = base ? base + 1 : g.gl_pathv[i];
        if (strncmp(base, ".snx-", 5)) continue;
        unsigned long pid = strtoul(base + 5, NULL, 10);
        if (!pid || (unsigned long)getpid() == pid) continue;
        char alive[64]; snprintf(alive, sizeof(alive), "/proc/%lu", pid);
        if (!access(alive, F_OK)) continue;   /* still running: its copy is in use */
        struct stat st;
        if (!stat(g.gl_pathv[i], &st) && S_ISDIR(st.st_mode)) remove_tree(g.gl_pathv[i]); else unlink(g.gl_pathv[i]);
        removed++;
    }
    globfree(&g);
    if (removed) tl_log_line("x64: removed %d translation copies earlier runs left in %s", removed, tmp);
}

/* ScarletNX's lines go to the driver's log when asked for: the invalidator's (TL_X64_CODE_TRACE) say which
 * translated functions a code change retired and which dispatch slots it cleared, the difference between a hook
 * running and a stale function still being reached; a hooking game changes code many times, so those are off by
 * default. The profile lines (TL_X64_PROFILE) time the translation's phases. */
static void snx_log(const char *text)
{
    static int trace = -1, profile = -1;
    if (trace < 0) trace = getenv("TL_X64_CODE_TRACE") ? 1 : 0;
    if (profile < 0) profile = getenv("TL_X64_PROFILE") ? 1 : 0;
    if ((profile && !strncmp(text, "profile:", 8)) || (trace && strncmp(text, "profile:", 8)))
        tl_log_line("%s", text);
}

/* ScarletNX's warnings and errors (snx_error) go to stderr unless a program takes them. */
static void snx_error_line(const char *line)
{
    tl_log_line("scarletnx: %s", line);
}

/* The cold translation's progress, for the preparing window: the workers report each finished unit's weight, and the
 * UI thread reads the last values. The weight is what the units were sized by, so the bar follows the work. */
static atomic_ullong g_progress_weight, g_progress_weight_total;
static atomic_ullong g_progress_functions, g_progress_functions_total;
static atomic_int g_progress_running;

static void x64_progress(void *user, unsigned long long weight_done, unsigned long long weight_total,
                         unsigned long long functions_done, unsigned long long functions_total)
{
    (void)user;
    atomic_store_explicit(&g_progress_weight, weight_done, memory_order_relaxed);
    atomic_store_explicit(&g_progress_weight_total, weight_total, memory_order_relaxed);
    atomic_store_explicit(&g_progress_functions, functions_done, memory_order_relaxed);
    atomic_store_explicit(&g_progress_functions_total, functions_total, memory_order_relaxed);
}

void tl_x64_progress(unsigned long long *weight_done, unsigned long long *weight_total,
                     unsigned long long *functions_done, unsigned long long *functions_total, int *running)
{
    if (weight_done) *weight_done = atomic_load_explicit(&g_progress_weight, memory_order_relaxed);
    if (weight_total) *weight_total = atomic_load_explicit(&g_progress_weight_total, memory_order_relaxed);
    if (functions_done) *functions_done = atomic_load_explicit(&g_progress_functions, memory_order_relaxed);
    if (functions_total) *functions_total = atomic_load_explicit(&g_progress_functions_total, memory_order_relaxed);
    if (running) *running = atomic_load_explicit(&g_progress_running, memory_order_relaxed);
}

bool tl_x64_translate(const char *cache_dir, char *err, size_t errlen)
{
    atomic_store(&g_progress_weight, 0);
    atomic_store(&g_progress_weight_total, 0);
    atomic_store(&g_progress_functions, 0);
    atomic_store(&g_progress_functions_total, 0);
    atomic_store(&g_progress_running, 1);
    remove_stale_copies();
    ranges R = { 0 };
    tl_ld_iterate(add_lib, &R);
    R.r[R.n++] = (struct snx_code_range){ .address = STUB_ADDR(0), .code = g_stubs, .size = STUB_PAGE };
    uint64_t *hints = NULL;
    size_t nh = tl_ld_function_starts(&hints);
    if (!g_rec) {
        g_rec = snx_recompiler_new(SNX_RECOMPILER_FLAG_NATIVE);
        if (!g_rec) { snprintf(err, errlen, "the recompiler cannot target this computer"); return false; }
        snx_recompiler_set_log(snx_log);
        snx_error_sink(snx_error_line);
        snx_recompiler_set_progress(g_rec, x64_progress, NULL);
        /* the default target, an Armv8.0 CPU: pointer authentication and BTI (libRFLib's PACIASP) are hints there and run
         * as no-ops; the MAX target decodes them as the real instructions, which the backend has no code for */
        snx_recompiler_set_a64_target(g_rec, SNX_RECOMPILER_A64_SWITCH);
        snx_recompiler_set_verbose(g_rec, getenv("TL_X64_VERBOSE") ? 1 : 0);
        /* libRFLib patches the game's code after it is translated (its hooks): the JIT reads the code where it is, each
         * translated function checks whether its code changed, and IC IVAU reports the change (on_code_changed) */
        snx_recompiler_set_live_code(g_rec, 1);
        snx_recompiler_set_hook_direct_calls(g_rec, 1);
        const char *jobs = getenv("TL_X64_JOBS");
        if (jobs) snx_recompiler_set_jobs(g_rec, (unsigned)strtoul(jobs, NULL, 10));
        const char *opt = getenv("TL_X64_OPT");
        if (opt && opt[0] >= '0' && opt[0] <= '3') snx_recompiler_set_optimization(g_rec, opt[0]);
        if (cache_dir) snx_recompiler_set_cache(g_rec, cache_dir);
    }
    tl_log_line("x64: translating %zu code ranges with %zu function starts", R.n, nh);
    uint64_t t0, t1;
    monotonic_ms(&t0);
    g_mod = snx_recompile_ranges(g_rec, R.r, R.n, hints, nh);
    free(hints);
    if (!g_mod) {
        atomic_store(&g_progress_running, 0);
        snprintf(err, errlen, "%s", snx_recompiler_error(g_rec));
        return false;
    }
    /* The units are all in the module, descriptor, link and load included: what is left is the guest's start. */
    unsigned long long total = atomic_load(&g_progress_weight_total);
    if (total) atomic_store(&g_progress_weight, total);
    total = atomic_load(&g_progress_functions_total);
    if (total) atomic_store(&g_progress_functions, total);
    atomic_store(&g_progress_running, 0);
    monotonic_ms(&t1);
    tl_log_line("x64: %zu functions translated in %.1f s", snx_recompiled_functions(g_mod), (double)(t1 - t0) / 1000.0);
    if (t_th) snx_recompiled_bind(g_mod, &t_th->cpu);
    return true;
}

/* For the crash report: where this thread's guest was, when it faults inside translated code. */
void tl_x64_crash_note(void)
{
    if (!t_th) return;
    const CPU *c = &t_th->cpu;
    const char *lib = NULL; const void *sa = NULL;
    const char *sym = tl_ld_symbol_at((const void *)(uintptr_t)c->pc, &lib, &sa);
    tl_log_line("CRASH: guest pc %#llx (%s %s), lr %#llx, sp %#llx, depth %d", (unsigned long long)c->pc, lib ? lib : "?", sym ? sym : "?",
                (unsigned long long)c->x[30], (unsigned long long)c->x[31], t_th->depth);
    for (int i = 0; i < 30; i += 6)
        tl_log_line("CRASH: guest x%-2d %llx %llx %llx %llx %llx %llx", i, (unsigned long long)c->x[i], (unsigned long long)c->x[i + 1],
                    (unsigned long long)c->x[i + 2], (unsigned long long)c->x[i + 3],
                    (unsigned long long)c->x[i + 4], (unsigned long long)c->x[i + 5]);
}

/* The guest function whose translated code faulted at host_rip (inside the recompiler's arena): the pc the CPU
 * recorded is the last block boundary, which can be a caller -- the faulting instruction belongs to a deeper
 * function, and naming it is what says which guest code dereferenced the NULL. */
void tl_x64_crash_fn(uint64_t host_rip)
{
    if (!g_mod) return;
    uint64_t gs = 0, ge = 0, off = 0;
    if (snx_recompiled_host_function(g_mod, host_rip, &gs, &ge, &off)) {
        const char *fl = NULL; const void *fsa = NULL;
        const char *fsym = tl_ld_symbol_at((const void *)(uintptr_t)gs, &fl, &fsa);
        tl_log_line("CRASH: faulting guest fn %#llx-%#llx, host code +0x%llx (%s %s)", (unsigned long long)gs,
                    (unsigned long long)ge, (unsigned long long)off, fl ? fl : "?", fsym ? fsym : "?");
    } else
        tl_log_line("CRASH: faulting code is not a function's (JIT/wrapper), host rip %#llx", (unsigned long long)host_rip);
}

/* The fault guard's snapshot (husk-tl-pvz2.c): a fault inside translated code longjmps past tl_guest_call_regs8, so the
 * guard puts the CPU and the nesting depth back as they were when it went up. */
typedef struct { CPU cpu; int depth; int has; } x64_mark;
_Static_assert(sizeof(x64_mark) <= TL_X64_MARK_BYTES, "TL_X64_MARK_BYTES");
void tl_x64_mark(void *buf)
{
    x64_mark *m = buf;
    m->has = t_th != NULL;
    if (t_th) { m->cpu = t_th->cpu; m->depth = t_th->depth; }
}
void tl_x64_recover(const void *buf)
{
    const x64_mark *m = buf;
    if (!m->has || !t_th) return;
    t_th->cpu = m->cpu;
    t_th->depth = m->depth;
}