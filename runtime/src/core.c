/*
 * core.c - guest register file, machine lock, dispatch, diagnostics,
 * host->guest calls, handle table and the shared sync primitive.
 */
#define _GNU_SOURCE
#include "tmrt.h"
#ifdef AC_LAZY_JIT
#include "ac_jit.h"
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#include <errno.h>
#define __USE_GNU 1
#include <dlfcn.h>
#include <unistd.h>

/* ------------------------------------------------ guest machine state */
#ifdef RECOMP_CPU_STRUCT
/* One state object per thread (see recomp_types.h). With RECOMP_CPU_TLS_SLOT the
 * lifted code finds it through a word of the thread control block; that word is
 * set the first time a thread takes the machine lock (tm_cpu_bind). */
#ifdef RECOMP_CPU_TLS_SLOT
static __thread recomp_cpu_t t_cpu __attribute__((aligned(64))) = RECOMP_CPU_INIT;
static __thread char t_cpu_bound;
void tm_cpu_bind(void) {
    if (t_cpu_bound) return;
    if (recomp_cpu_get()) TM_WARN("thread control block slot %d already holds %p", RECOMP_CPU_TLS_SLOT, (void *)recomp_cpu_get());
    recomp_cpu_set(&t_cpu);
    t_cpu_bound = 1;
}
#else
RECOMP_TLS recomp_cpu_t g_cpu = RECOMP_CPU_INIT;
void tm_cpu_bind(void) {}
#endif
#define t_holds (*(intptr_t *)&RECOMP_CPU->c_host[1])
#else
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
RECOMP_TLS int      g_fp_top;
RECOMP_TLS uint16_t g_fpu_cw = 0x027F;
RECOMP_TLS uint32_t g_fs_base, g_gs_base;
RECOMP_TLS uint64_t g_mm[8];
RECOMP_TLS V128     g_xmm[8];
RECOMP_TLS uint32_t g_mxcsr = 0x1F80;
RECOMP_TLS uint32_t g_cur_func;
RECOMP_TLS uint32_t g_icall_trace[ICALL_TRACE_SIZE];
RECOMP_TLS uint32_t g_icall_from[ICALL_TRACE_SIZE];
RECOMP_TLS uint32_t g_icall_trace_idx;
RECOMP_TLS uint32_t g_icall_count;
static __thread int t_holds;
void tm_cpu_bind(void) {}
#endif
uint16_t g_seg_cs = 0x23, g_seg_ds = 0x2B, g_seg_es = 0x2B, g_seg_fs = 0x53, g_seg_gs = 0x2B, g_seg_ss = 0x2B;
ptrdiff_t g_mem_base;
#ifdef RECOMP_TRACE
RECOMP_TLS uint32_t g_enter_trace[RECOMP_ENTER_SIZE];
RECOMP_TLS uint32_t g_enter_idx;
void recomp_trace_enter(uint32_t va) { g_enter_trace[g_enter_idx++ & (RECOMP_ENTER_SIZE - 1)] = va; }
#endif

volatile int g_guest_exit_requested;
int g_guest_exit_code;
tm_platform_hooks g_platform;

/* ------------------------------------------------ logging */
int tm_log_level = TM_LOG_INFO;
void (*tm_log_sink)(int level, const char *line);
void (*tm_status_sink)(const char *line);
void (*tm_fatal_hook)(const char *why);
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;

void tm_log(int level, const char *fmt, ...) {
    if (level > tm_log_level) return;
    char buf[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
    if (tm_log_sink) tm_log_sink(level, buf);
    else { fprintf(stderr, "[tm:%c:%u] %s\n", "EWIT"[level & 3], tm_thread_id(), buf); fflush(stderr); }
    pthread_mutex_unlock(&g_log_mu);
}

void tm_status(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    tm_log(TM_LOG_INFO, "STATUS %s", buf);
    if (tm_status_sink) tm_status_sink(buf);
}

void tm_dump_state(const char *why) {
    if (!tm_cpu_bound()) { TM_ERR("==== %s on a host thread without guest state ====", why); return; }
    TM_ERR("==== guest state (%s) thread %u ====", why, tm_thread_id());
    TM_ERR("eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X fs=%08X",
           g_eax, g_ebx, g_ecx, g_edx, g_esi, g_edi, g_ebp, g_esp, g_fs_base);
    TM_ERR("current function %08X, icalls %u", g_cur_func, g_icall_count);
    char line[1024]; int n = 0;
    uint32_t idx = g_icall_trace_idx;
    int shown = 0;
    for (int i = 1; i <= 24 && i <= (int)idx; i++) {
        uint32_t k = (idx - i) & (ICALL_TRACE_SIZE - 1);
        const char *nm = tm_import_name(g_icall_trace[k]);
        n += snprintf(line + n, sizeof line - n, " %08X<-%08X%s%s", g_icall_trace[k], g_icall_from[k], nm ? ":" : "", nm ? nm : "");
        if (++shown % 4 == 0 || n > 700) { TM_ERR("icall ring:%s", line); n = 0; line[0] = 0; }
    }
    if (n) TM_ERR("icall ring:%s", line);
    if (g_esp) {
        n = 0;
        for (int i = 0; i < 16; i++) {
            uint32_t va = g_esp + 4u * (uint32_t)i;
            if (tm_mem_readable(va, 4)) n += snprintf(line + n, sizeof line - n, " %08X", rd32(va));
            else n += snprintf(line + n, sizeof line - n, " ????????");
        }
        TM_ERR("stack:%s", line);
    }
    /* Dump the object each pointer register points at (first 20 dwords), to see
     * corrupted this/arrays at a crash. Guard every read with tm_mem_readable()
     * so unmapped guard pages (e.g. base - 16 at stack start) never SIGSEGV. */
    struct { const char *nm; uint32_t v; } ptrs[] = {{"ebx", g_ebx}, {"esi", g_esi}, {"edi", g_edi}, {"ecx", g_ecx}};
    for (unsigned p = 0; p < 4; p++) {
        uint32_t base = ptrs[p].v;
        if (base < 0x10000u || base >= 0xF0000000u || !tm_mem_readable(base, 4)) continue;
        n = 0;
        for (int i = 0; i < 20; i++) {
            uint32_t va = base + 4u * (uint32_t)i;
            if (tm_mem_readable(va, 4)) n += snprintf(line + n, sizeof line - n, " %08X", rd32(va));
            else n += snprintf(line + n, sizeof line - n, " ????????");
        }
        uint32_t h_sz  = (base >= 16u && tm_mem_readable(base - 16u, 4)) ? rd32(base - 16u) : 0;
        uint32_t h_cls = (base >= 12u && tm_mem_readable(base - 12u, 4)) ? rd32(base - 12u) : 0;
        uint32_t h_mg  = (base >= 8u  && tm_mem_readable(base - 8u,  4)) ? rd32(base - 8u)  : 0;
        TM_ERR("[%s=%08X] hdr{sz=%08X cls=%08X mg=%08X}:%s", ptrs[p].nm, base, h_sz, h_cls, h_mg, line);
    }
#ifdef RECOMP_TRACE
    n = 0;
    for (int i = 1; i <= 32; i++) n += snprintf(line + n, sizeof line - n, " %08X", g_enter_trace[(g_enter_idx - i) & (RECOMP_ENTER_SIZE - 1)]);
    TM_ERR("enter ring:%s", line);
#endif
}

void tm_fatal(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    TM_ERR("FATAL: %s", buf);
    tm_status("Stopped: %s", buf);
    tm_dump_state(buf);
    fflush(stderr);
    /* The platform layer may keep the process alive to show the stop. */
    if (tm_fatal_hook) tm_fatal_hook(buf);
    _exit(70);
}

void recomp_unimpl(uint32_t va, const char *what) {
    tm_fatal("unimplemented x86 instruction at %08X: %s", va, what);
}

/* Collect mode (TM_ICALL_COLLECT=<path>): log every unresolved indirect target
 * to a file and continue (eax=0) instead of stopping, so one run surfaces all
 * functions the disassembler missed. They are then added to the catalog and the
 * code re-lifted once. Default (strict) stops with a diagnostic. */
void recomp_unresolved(const char *kind, uint32_t va, uint32_t from) {
    static FILE *collect; static pthread_mutex_t cmu = PTHREAD_MUTEX_INITIALIZER;
    static int checked;
    if (!checked) {
        pthread_mutex_lock(&cmu);
        if (!checked) { const char *p = getenv("TM_ICALL_COLLECT"); if (p) collect = fopen(p, "a"); checked = 1; }
        pthread_mutex_unlock(&cmu);
    }
    if (collect) {
        pthread_mutex_lock(&cmu);
        fprintf(collect, "%08X %08X %s\n", va, from, kind); fflush(collect);
        pthread_mutex_unlock(&cmu);
        g_eax = 0;
        return;
    }
    tm_fatal("%s to unresolved guest VA %08X from function %08X", kind, va, from);
}

/* Hook sites (config/hooks.txt -> RECOMP_HOOK(va) before that instruction, registers
   synced): handlers registered by the runtime (tm_hook_register); they may read and change
   the guest registers. */
#define MAX_HOOKS 128
static struct { uint32_t va; void (*fn)(uint32_t); } g_hooks[MAX_HOOKS];
static int g_nhooks;
void tm_hook_register(uint32_t va, void (*fn)(uint32_t)) {
    if (g_nhooks < MAX_HOOKS) { g_hooks[g_nhooks].va = va; g_hooks[g_nhooks].fn = fn; g_nhooks++; }
}
void recomp_hook(uint32_t va) {
    for (int i = 0; i < g_nhooks; i++) if (g_hooks[i].va == va) g_hooks[i].fn(va);
}
void recomp_dump_trace(const char *why) { tm_dump_state(why); }

/* ------------------------------------------------ dispatch */
#ifdef AC_LAZY_JIT
/* Lazy JIT mode: no AOT generated C tables are linked. */
const recomp_dispatch_entry_t recomp_dispatch_table[] = { { 0, NULL } };
const uint32_t recomp_dispatch_count = 0;
#endif
/* Extra dispatch table for functions added after the main catalog (indirect-only
 * targets the disassembler missed). Weak so a build without extras links. */
__attribute__((weak)) extern const recomp_dispatch_entry_t extra_recomp_dispatch_table[];
__attribute__((weak)) extern const uint32_t extra_recomp_dispatch_count;
static recomp_func_t lookup_table(const recomp_dispatch_entry_t *t, uint32_t n, uint32_t va) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) { uint32_t mid = (lo + hi) >> 1; uint32_t a = t[mid].address;
        if (a == va) return t[mid].func; if (a < va) lo = mid + 1; else hi = mid; }
    return NULL;
}
/* Lifted bundled DLLs. Weak: a build without a module still links, and the
 * main image's imports of that DLL then stop with "unimplemented import". */
#define TM_WEAK_MODULE(pfx) \
    __attribute__((weak)) extern const recomp_dispatch_entry_t pfx##_recomp_dispatch_table[]; \
    __attribute__((weak)) extern const uint32_t pfx##_recomp_dispatch_count;
/* binkw32.dll (Bink video, the game's own copy) is lifted at its preferred base; its exports
 * replace the stubs of runtime/src/ac_bink.c when the module is linked in. */
TM_WEAK_MODULE(bk)
const tm_lifted_module tm_lifted_modules[] = {
    { "binkw32.dll", 0x18000000u, bk_recomp_dispatch_table, &bk_recomp_dispatch_count },
    { NULL, 0, NULL, NULL }
};

static recomp_func_t lookup_slow(uint32_t va) {
    recomp_func_t f = lookup_table(recomp_dispatch_table, recomp_dispatch_count, va);
    if (f) return f;
    if (&extra_recomp_dispatch_count && extra_recomp_dispatch_table) {
        f = lookup_table(extra_recomp_dispatch_table, extra_recomp_dispatch_count, va);
        if (f) return f;
    }
    for (const tm_lifted_module *m = tm_lifted_modules; m->dll; m++)
        if (m->count && m->table && va >= m->base && va - m->base < 0x00100000u)
            return lookup_table(m->table, *m->count, va);
    return NULL;
}

/* Indirect calls are frequent (every virtual call, every import), and a binary
 * search over ~200k entries misses the cache at most of its 18 steps. One open-
 * addressing hash table over all dispatch tables answers in one or two probes.
 * Main-table entries are inserted first, so on a duplicate VA they win, as in
 * the search order above. */
static recomp_dispatch_entry_t *g_disp_hash;
static uint32_t g_disp_mask;
static pthread_once_t g_disp_once = PTHREAD_ONCE_INIT;
static inline uint32_t disp_slot(uint32_t va) { return (va * 0x9E3779B1u) >> 12; }
static void disp_insert(const recomp_dispatch_entry_t *t, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (!t[i].func || !t[i].address) continue;
        uint32_t h = disp_slot(t[i].address) & g_disp_mask;
        while (g_disp_hash[h].func && g_disp_hash[h].address != t[i].address) h = (h + 1) & g_disp_mask;
        if (!g_disp_hash[h].func) g_disp_hash[h] = t[i];
    }
}
static void disp_build(void) {
    uint32_t n = recomp_dispatch_count;
    if (&extra_recomp_dispatch_count && extra_recomp_dispatch_table) n += extra_recomp_dispatch_count;
    for (const tm_lifted_module *m = tm_lifted_modules; m->dll; m++) if (m->count && m->table) n += *m->count;
    uint32_t cap = 1024;
    while (cap < n * 2u + 16u) cap <<= 1;
    recomp_dispatch_entry_t *h = calloc(cap, sizeof *h);
    if (!h) return;                               /* lookups stay on the binary search */
    g_disp_hash = h; g_disp_mask = cap - 1;
    disp_insert(recomp_dispatch_table, recomp_dispatch_count);
    if (&extra_recomp_dispatch_count && extra_recomp_dispatch_table) disp_insert(extra_recomp_dispatch_table, extra_recomp_dispatch_count);
    for (const tm_lifted_module *m = tm_lifted_modules; m->dll; m++) if (m->count && m->table) disp_insert(m->table, *m->count);
}

recomp_func_t recomp_lookup(uint32_t va) {
    if (__builtin_expect(!g_disp_hash, 0)) {
        pthread_once(&g_disp_once, disp_build);
        if (!g_disp_hash) return lookup_slow(va);
    }
    uint32_t h = disp_slot(va) & g_disp_mask;
    for (;;) {
        const recomp_dispatch_entry_t *e = &g_disp_hash[h];
        if (e->address == va && e->func) return e->func;
        if (!e->func) return NULL;
        h = (h + 1) & g_disp_mask;
    }
}

/* Manual overrides: host replacements for specific guest functions (native shims). */
#define TM_MAX_OVERRIDES 256
static struct { uint32_t va; tm_shim_fn fn; } g_overrides[TM_MAX_OVERRIDES];
static int g_override_count;
/* Every indirect call asks whether its target is overridden; a 4096-bit filter over the
   override addresses answers "no" without scanning the list (2-3 % of the main thread). */
static uint64_t g_override_bloom[64];
#define OVR_BIT(va) (((va) >> 2) & 4095u)
void tm_add_override(uint32_t va, tm_shim_fn fn) {
    if (g_override_count < TM_MAX_OVERRIDES) {
        g_overrides[g_override_count].va = va; g_overrides[g_override_count].fn = fn; g_override_count++;
        g_override_bloom[OVR_BIT(va) >> 6] |= 1ull << (OVR_BIT(va) & 63);
        extern void ac_ic_cache_clear(void);
        ac_ic_cache_clear();
    }
}
recomp_shim_t recomp_lookup_manual(uint32_t va) {
    for (int i = 0; i < g_override_count; i++) if (g_overrides[i].va == va) return g_overrides[i].fn;
    return NULL;
}

/* The single resolver behind RECOMP_FAST_DISPATCH. Import bridges live in their
 * own address range, so they are recognised without touching the tables. */
/* An import called from a free region (see tm_free_region): the shim runs under
 * the machine lock like every other shim. */
#ifdef RECOMP_CPU_STRUCT
#define t_pending_shim (*(tm_shim_fn *)&RECOMP_CPU->c_host[2])
#else
static __thread tm_shim_fn t_pending_shim;
#endif
static void shim_relocked(void) {
    tm_shim_fn f = t_pending_shim;
    tm_machine_lock();
    f();
    tm_machine_unlock();
}
#ifdef RECOMP_REG_ABI
static inline uintptr_t shim_for_caller_tagged(uintptr_t t) {
    if ((t & 1u) && __builtin_expect(!t_holds, 0)) {
        t_pending_shim = (tm_shim_fn)(t & ~(uintptr_t)1);
        return (uintptr_t)shim_relocked | 1u;
    }
    return t;
}
#else
static inline recomp_func_t import_for_caller(recomp_func_t f) {
    if (f && __builtin_expect(!t_holds, 0)) { t_pending_shim = f; return shim_relocked; }
    return f;
}
#endif
/* Direct-mapped L1 cache for indirect targets (2048 entries = 32 KB, fits L1d;
 * g_disp_hash is 4 MB and misses L1/L2 on random virtual calls). Hidden visibility
 * allows lifted code (RECOMP_FAST_CALLS) to probe it inline via adrp+add without GOT. */
#define IC_CACHE_BITS 11
#define IC_CACHE_SIZE (1u << IC_CACHE_BITS)
#ifdef RECOMP_REG_ABI
typedef struct { uint32_t va; uintptr_t tagged; } ac_ic_entry_t;
#else
typedef struct { uint32_t va; recomp_func_t fn; } ac_ic_entry_t;
#endif
__attribute__((visibility("hidden"))) ac_ic_entry_t ac_ic_cache[IC_CACHE_SIZE];
void ac_ic_cache_clear(void) { memset(ac_ic_cache, 0, sizeof ac_ic_cache); }
static inline uint32_t ic_slot(uint32_t va) { return ((va >> 4) ^ (va >> 13)) & (IC_CACHE_SIZE - 1u); }

#if defined(RECOMP_X87_WINDOW) && defined(RECOMP_CPU_STRUCT)
/* Out-of-line cold x87 window recentre (keeps sp & 7 unchanged so _fp_top = 128 - c_fp_sp). */
#if defined(__aarch64__) && defined(__clang__)
__attribute__((visibility("hidden"), cold, noinline, preserve_most))
#else
__attribute__((visibility("hidden"), cold, noinline))
#endif
void ac_fp_recentre(recomp_cpu_t *c) {
    int to = ((RECOMP_X87_SLOTS / 2 - 4) & ~7) | (c->c_fp_sp & 7);
    memmove(&c->c_st_win[to], &c->c_st_win[c->c_fp_sp], 8 * sizeof(double));
    memmove(&c->c_st_i64_win[to], &c->c_st_i64_win[c->c_fp_sp], 8 * sizeof(int64_t));
    c->c_fp_sp = to;
}
#endif

#ifdef RECOMP_CPU_STRUCT
#if defined(__aarch64__) && defined(RECOMP_FIXED_BASE) && defined(RECOMP_REG_ABI)
_Static_assert(offsetof(recomp_cpu_t, c_eax) == 0 && offsetof(recomp_cpu_t, c_ecx) == 4 &&
               offsetof(recomp_cpu_t, c_edx) == 8 && offsetof(recomp_cpu_t, c_esp) == 12 &&
               offsetof(recomp_cpu_t, c_ebx) == 16 && offsetof(recomp_cpu_t, c_esi) == 20 &&
               offsetof(recomp_cpu_t, c_edi) == 24 && offsetof(recomp_cpu_t, c_ebp) == 28,
               "recomp_cpu_t GPR layout must match RECOMP_REG_ABI");
__attribute__((naked)) void ac_call_lifted(recomp_func_t fn, recomp_cpu_t *cpu, uintptr_t mb) {
    __asm__ volatile(
        "stp x29, x30, [sp, #-32]!\n\t"
        "stp x27, x28, [sp, #16]\n\t"
        "mov x29, sp\n\t"
        "mov x9, x0\n\t"
        "mov x28, x1\n\t"
        "mov x27, x2\n\t"
        "ldp w0, w1, [x28, #0]\n\t"
        "ldp w2, w3, [x28, #8]\n\t"
        "ldp w4, w5, [x28, #16]\n\t"
        "ldp w6, w7, [x28, #24]\n\t"
        "blr x9\n\t"
        "stp q0, q1, [x28, #0]\n\t"
        "ldp x27, x28, [sp, #16]\n\t"
        "ldp x29, x30, [sp], #32\n\t"
        "ret\n\t"
    );
}
#elif defined(__aarch64__) && defined(RECOMP_FIXED_BASE)
__attribute__((naked)) void ac_call_lifted(recomp_func_t fn, recomp_cpu_t *cpu, uintptr_t mb) {
    __asm__ volatile(
        "stp x29, x30, [sp, #-32]!\n\t"
        "stp x27, x28, [sp, #16]\n\t"
        "mov x29, sp\n\t"
        "mov x28, x1\n\t"
        "mov x27, x2\n\t"
        "blr x0\n\t"
        "ldp x27, x28, [sp, #16]\n\t"
        "ldp x29, x30, [sp], #32\n\t"
        "ret\n\t"
    );
}
#elif defined(RECOMP_REG_ABI)
void ac_call_lifted(recomp_func_t fn, recomp_cpu_t *cpu, uintptr_t mb) {
    (void)mb;
    recomp_regs_t r = fn(cpu->c_eax, cpu->c_ecx, cpu->c_edx, cpu->c_esp,
                         cpu->c_ebx, cpu->c_esi, cpu->c_edi, cpu->c_ebp);
    cpu->c_eax = r.lo[0]; cpu->c_ecx = r.lo[1]; cpu->c_edx = r.lo[2]; cpu->c_esp = r.lo[3];
    cpu->c_ebx = r.hi[0]; cpu->c_esi = r.hi[1]; cpu->c_edi = r.hi[2]; cpu->c_ebp = r.hi[3];
}
#else
void ac_call_lifted(recomp_func_t fn, recomp_cpu_t *cpu, uintptr_t mb) { (void)cpu; (void)mb; fn(); }
#endif
#endif

#ifdef RECOMP_REG_ABI
/* Out-of-line bridge from RECOMP_REG_ABI lifted code to a native void(void) host shim.
 * Hidden visibility eliminates @plt indirection; on ARM64+RECOMP_FIXED_BASE the naked
 * trampoline uses x28 directly (no mrs TPIDR_EL0) and returns v0,v1 via a single ldp q0,q1. */
#if defined(__aarch64__) && defined(RECOMP_FIXED_BASE)
__attribute__((visibility("hidden"), naked))
recomp_regs_t ac_call_shim_reg(uint32_t a, uint32_t c, uint32_t d, uint32_t sp,
                               uint32_t b, uint32_t si, uint32_t di, uint32_t bp,
                               recomp_shim_t fn) {
    __asm__ volatile(
        "ldr x9, [sp]\n\t"
        "stp x29, x30, [sp, #-16]!\n\t"
        "mov x29, sp\n\t"
        "stp w0, w1, [x28, #0]\n\t"
        "stp w2, w3, [x28, #8]\n\t"
        "stp w4, w5, [x28, #16]\n\t"
        "stp w6, w7, [x28, #24]\n\t"
        "blr x9\n\t"
        "ldp q0, q1, [x28, #0]\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "ret\n\t"
    );
}
#else
__attribute__((visibility("hidden")))
recomp_regs_t ac_call_shim_reg(uint32_t a, uint32_t c, uint32_t d, uint32_t sp,
                               uint32_t b, uint32_t si, uint32_t di, uint32_t bp,
                               recomp_shim_t fn) {
    recomp_cpu_t *cpu = RECOMP_CPU_GLOBAL;
    cpu->c_eax = a; cpu->c_ecx = c; cpu->c_edx = d; cpu->c_esp = sp;
    cpu->c_ebx = b; cpu->c_esi = si; cpu->c_edi = di; cpu->c_ebp = bp;
    fn();
    recomp_regs_t r;
    r.lo = (recomp_v4u32){ cpu->c_eax, cpu->c_ecx, cpu->c_edx, cpu->c_esp };
    r.hi = (recomp_v4u32){ cpu->c_ebx, cpu->c_esi, cpu->c_edi, cpu->c_ebp };
    return r;
}
#endif

__attribute__((visibility("hidden"))) uintptr_t ac_resolve_tagged(uint32_t va) {
    uintptr_t t;
    uint32_t slot = ic_slot(va);
    if (__builtin_expect(g_override_count != 0, 0) &&
        (g_override_bloom[OVR_BIT(va) >> 6] >> (OVR_BIT(va) & 63) & 1)) {
        tm_shim_fn m = recomp_lookup_manual(va);
        if (m) {
            t = (uintptr_t)m | 1u;
            if (t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].tagged = t; }
            return shim_for_caller_tagged(t);
        }
    }
    if (__builtin_expect(t_holds && ac_ic_cache[slot].va == va, 1)) return ac_ic_cache[slot].tagged;
    if (va >= TM_SHIM_BASE) {
        t = tm_lookup_import_tagged(va);
        if (t && t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].tagged = t; }
        return shim_for_caller_tagged(t);
    }
    recomp_func_t f = recomp_lookup(va);
    if (f) {
        t = (uintptr_t)f;
        if (t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].tagged = t; }
        return t;
    }
    t = tm_lookup_import_tagged(va);
    if (t && t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].tagged = t; }
    return shim_for_caller_tagged(t);
}
#else
recomp_func_t recomp_resolve(uint32_t va) {
    recomp_func_t f;
    uint32_t slot = ic_slot(va);
    if (__builtin_expect(g_override_count != 0, 0) &&
        (g_override_bloom[OVR_BIT(va) >> 6] >> (OVR_BIT(va) & 63) & 1) &&
        (f = recomp_lookup_manual(va)) != NULL) {
        if (t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].fn = f; }
        return f;
    }
    if (__builtin_expect(t_holds && ac_ic_cache[slot].va == va, 1)) return ac_ic_cache[slot].fn;
    if (va >= TM_SHIM_BASE) {
        f = recomp_lookup_import(va);
        if (f && t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].fn = f; }
        return import_for_caller(f);
    }
    if ((f = recomp_lookup(va)) != NULL) {
        if (t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].fn = f; }
        return f;
    }
    f = recomp_lookup_import(va);
    if (f && t_holds) { ac_ic_cache[slot].va = va; ac_ic_cache[slot].fn = f; }
    return import_for_caller(f);
}
#endif

/* Run a lifted function outside the machine lock: self-contained computation
 * that the original program runs on another core (parallel.c lists them and
 * says why that is sound). Nested use and callers that do not hold the lock
 * simply call through. */
void tm_free_region(recomp_func_t fn) {
    if (!t_holds) { ac_call_lifted(fn, RECOMP_CPU_GLOBAL, (uintptr_t)g_mem_base); return; }
    tm_machine_unlock();
    ac_call_lifted(fn, RECOMP_CPU_GLOBAL, (uintptr_t)g_mem_base);
    tm_machine_lock();
}

/* ------------------------------------------------ x87 integer stores out of range
 * The lifted fist/fistp calls this when the value does not fit (or is NaN). The
 * x86 answer is the "integer indefinite" (0x80000000 / 0x8000000000000000).
 * TM_FIST_SATURATE=1 gives the saturating arm64 conversion instead (NaN -> 0),
 * which is what the port did before the conversion was made exact; TM_FIST_LOG=1
 * names the guest functions that convert such values. */
int64_t recomp_fist_oor(double r, int bits) {
    static int mode = -1, logging;
    if (mode < 0) {
        const char *e = getenv("TM_FIST_SATURATE"), *l = getenv("TM_FIST_LOG");
        logging = l && *l && *l != '0';
        mode = e && *e && *e != '0';
    }
    if (logging) {
        /* One line per distinct host call chain (the lifted callers; symbolise the
         * offsets with llvm-symbolizer on the unstripped libacrecomp.so), then its
         * count at every power of two. */
        static struct { uint64_t key; uint32_t n; } seen[64];
        static int nseen;
        uintptr_t ra[10]; int nra = 0;
#if defined(__aarch64__) || defined(__x86_64__)
        uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);
        uintptr_t lo = (uintptr_t)&fp, hi = lo + (8u << 20);
        while (nra < 10 && (uintptr_t)fp > lo && (uintptr_t)fp < hi && !((uintptr_t)fp & 7)) {
            ra[nra++] = fp[1];
            uintptr_t *next = (uintptr_t *)fp[0];
            if (next <= fp) break;
            fp = next;
        }
#endif
        uint64_t key = 1469598103934665603ull;
        for (int i = 0; i < nra && i < 6; i++) key = (key ^ ra[i]) * 1099511628211ull;
        int i;
        for (i = 0; i < nseen && seen[i].key != key; i++) { }
        if (i == nseen && nseen < 64) { seen[nseen].key = key; seen[nseen].n = 0; nseen++; }
        if (i < 64) {
            uint32_t n = ++seen[i].n;
            if (n == 1 || (n >= 256 && (n & (n - 1)) == 0)) {
                Dl_info di; uintptr_t base = dladdr((void *)recomp_fist_oor, &di) ? (uintptr_t)di.dli_fbase : 0;
                char line[400]; int k = 0;
                for (int j = 0; j < nra; j++) k += snprintf(line + k, sizeof line - k, " %lx", (unsigned long)(ra[j] - base));
                TM_INFO("x87 integer store out of range: %g -> int%d in guest function %08X (%u times), host chain:%s",
                        r, bits, tm_cpu_bound() ? g_cur_func : 0, n, line);
            }
        }
    }
    if (mode) {
        if (r != r) return 0;
        if (bits == 32) return r > 0 ? INT32_MAX : INT32_MIN;
        return r > 0 ? INT64_MAX : INT64_MIN;
    }
    return bits == 32 ? (int64_t)INT32_MIN : INT64_MIN;
}

/* ------------------------------------------------ machine lock (FIFO hand-over)
 * One guest thread runs at a time. Waiters queue in arrival order, each on its
 * own condition variable, and an unlock hands the machine to the first of them
 * with exactly one wake-up (a shared condition variable woke every waiter at
 * every release just to send all but one back to sleep). */
typedef struct tm_waiter {
    pthread_cond_t cv;
    struct tm_waiter *next;
    const void *const *keys;      /* sync waits: what the thread waits for; none = any wake */
    int nkeys;
    int granted;                  /* machine lock: ownership was handed to this waiter */
    int priority;                 /* Win32 thread priority (higher runs first, e.g. DARE audio) */
    uint64_t enqueue_grant;       /* g_mach_grants when queued (anti-starvation aging) */
} tm_waiter;
static __thread tm_waiter t_waiter;
static __thread char t_waiter_init;
static tm_waiter *waiter_self(void) {
    if (!t_waiter_init) {
        pthread_condattr_t a; pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&t_waiter.cv, &a);
        t_waiter_init = 1;
    }
    return &t_waiter;
}

static pthread_mutex_t g_mach_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_mach_held;
static tm_waiter *g_mach_head, *g_mach_tail;
static atomic_int g_mach_waiters;
static uint64_t g_mach_grants;

/* Diagnostics (TM_FRAME_LOG, see sc_Present in the bridge): per thread, the time it spent
 * waiting for the machine (kind 0) and inside host file reads (kind 1). */
static __thread uint64_t t_diag_ns[4];
static __thread int g_diag = -1;
static __thread int t_measure_wait;
static __thread uint64_t t_machine_hold_start;
static _Atomic int g_measure_all_machine_locks;
static _Atomic uint64_t g_machine_wait_ns, g_machine_hold_ns;
static _Atomic uint32_t g_machine_waits, g_machine_holds;
void tm_measure_machine_wait(void) {
    t_measure_wait = 1;
    t_diag_ns[0] = 0;
    atomic_store_explicit(&g_measure_all_machine_locks, 1, memory_order_release);
}
void tm_machine_stats_take(uint64_t *wait_ns, uint64_t *hold_ns, uint32_t *waits, uint32_t *holds) {
    if (wait_ns) *wait_ns = atomic_exchange_explicit(&g_machine_wait_ns, 0, memory_order_acq_rel);
    if (hold_ns) *hold_ns = atomic_exchange_explicit(&g_machine_hold_ns, 0, memory_order_acq_rel);
    if (waits) *waits = atomic_exchange_explicit(&g_machine_waits, 0, memory_order_acq_rel);
    if (holds) *holds = atomic_exchange_explicit(&g_machine_holds, 0, memory_order_acq_rel);
}
int tm_diag_on(void) {
    if (g_diag < 0) { const char *e = getenv("TM_FRAME_LOG"); g_diag = e && *e && atoi(e) > 0 ? atoi(e) : 0; }
    return g_diag;
}
void tm_diag_add(int kind, uint64_t ns) { t_diag_ns[kind & 3] += ns; }
uint64_t tm_diag_take(int kind) { uint64_t v = t_diag_ns[kind & 3]; t_diag_ns[kind & 3] = 0; return v; }

extern int tm_thread_priority(void);
int tm_machine_held(void) { return t_holds != 0; }
void tm_machine_lock(void) {
    if (!tm_cpu_bound()) tm_cpu_bind();           /* first guest activity of this host thread */
    if (t_holds) tm_fatal("machine lock re-entered");
    int measure_lock = atomic_load_explicit(&g_measure_all_machine_locks, memory_order_acquire) || g_diag > 0 || t_measure_wait;
    pthread_mutex_lock(&g_mach_mu);
    if (!g_mach_held) g_mach_held = 1;
    else {
        tm_waiter *w = waiter_self();
        w->granted = 0; w->next = NULL; w->priority = tm_thread_priority();
        w->enqueue_grant = g_mach_grants;
        /* Priority-ordered FIFO: high-priority threads (e.g. DARE audio streaming)
         * jump ahead of normal/low-priority waiters so audio buffers never starve
         * during heavy frames, while equal-priority threads stay strictly FIFO.
         * Anti-starvation aging in tm_machine_unlock() ensures lower-priority
         * threads (e.g. Loading reading DataPC.forge) are never starved (#13, #14). */
        if (!g_mach_head) {
            g_mach_head = g_mach_tail = w;
        } else if (w->priority > g_mach_head->priority) {
            w->next = g_mach_head;
            g_mach_head = w;
        } else {
            tm_waiter *p = g_mach_head;
            while (p->next && p->next->priority >= w->priority) p = p->next;
            w->next = p->next;
            p->next = w;
            if (!w->next) g_mach_tail = w;
        }
        atomic_fetch_add_explicit(&g_mach_waiters, 1, memory_order_release);
        uint64_t t0 = measure_lock ? tm_now_ns() : 0;
        while (!w->granted) pthread_cond_wait(&w->cv, &g_mach_mu);
        if (t0) {
            uint64_t elapsed = tm_now_ns() - t0;
            t_diag_ns[0] += elapsed;
            atomic_fetch_add_explicit(&g_machine_wait_ns, elapsed, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_machine_waits, 1, memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&g_mach_mu);
    t_holds = 1;
    t_machine_hold_start = measure_lock ? tm_now_ns() : 0;
}

void tm_machine_unlock(void) {
    if (!t_holds) tm_fatal("machine lock released without being held");
    if (t_machine_hold_start) {
        uint64_t held = tm_now_ns() - t_machine_hold_start;
        atomic_fetch_add_explicit(&g_machine_hold_ns, held, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_machine_holds, 1, memory_order_relaxed);
        t_machine_hold_start = 0;
    }
    t_holds = 0;
    pthread_mutex_lock(&g_mach_mu);
    tm_waiter *w = g_mach_head;
    if (w) {                                      /* stays held: it now belongs to w */
        /* Anti-starvation aging: if a queued lower-priority waiter (such as the
         * Loading thread streaming 32 KB DataPC.forge chunks) has been bypassed
         * by >= 4 grants, promote the oldest waiting thread ahead of g_mach_head,
         * EXCEPT never preempt a TIME_CRITICAL audio thread (priority >= 15). */
        tm_waiter *pick = w, *pick_prev = NULL;
        if (w->priority < 15) {
            tm_waiter *prev = w, *cur = w->next;
            while (cur) {
                if ((g_mach_grants - cur->enqueue_grant) >= 4u && cur->enqueue_grant < pick->enqueue_grant) {
                    pick = cur;
                    pick_prev = prev;
                }
                prev = cur;
                cur = cur->next;
            }
        }
        if (pick_prev) {
            pick_prev->next = pick->next;
            if (!pick->next) g_mach_tail = pick_prev;
        } else {
            g_mach_head = pick->next;
            if (!g_mach_head) g_mach_tail = NULL;
        }
        pick->next = NULL;
        atomic_fetch_sub_explicit(&g_mach_waiters, 1, memory_order_relaxed);
        g_mach_grants++;
        pick->granted = 1;
        pthread_cond_signal(&pick->cv);
    } else g_mach_held = 0;
    pthread_mutex_unlock(&g_mach_mu);
}

int tm_machine_yield(void) {
    /* Only hand over when another guest thread is actually queued for the machine lock.
     * Acquire load on atomic g_mach_waiters guarantees ARM64 visibility with zero lock
     * overhead when uncontended; tm_machine_unlock() atomically hands ownership to the
     * next waiter so tm_machine_lock() blocks cleanly until it yields or blocks. */
    if (!t_holds || atomic_load_explicit(&g_mach_waiters, memory_order_acquire) <= 0) return 0;
    tm_machine_unlock();
    tm_machine_lock();
    return 1;
}

static void tm_yield_hook(void) {
    tm_machine_yield();
}

__attribute__((constructor)) static void tm_core_ctor(void) { recomp_yield_hook = tm_yield_hook; }

/* ------------------------------------------------ host -> guest calls */
#ifdef AC_LAZY_JIT
#define AC_CT_SYNC_PAD_VA 0xFFFFF010u
static uint32_t g_ct_btn_vas[16];
static int g_ct_btn_count;

void ac_ct_init_pad_sync(void) {
    g_ct_btn_count = ac_ct_get_button_vas(g_ct_btn_vas);
    if (g_ct_btn_count > 0) {
        TM_INFO("ac_ct: live XInput pad sync active (%d/16 button symbols)", g_ct_btn_count);
    }
}

static void ac_ct_sync_pad_buttons(void) {
    if (g_ct_btn_count <= 0) return;
    extern int tm_input_pad_get_slot(int i, uint8_t *p);
    uint8_t x[16];
    memset(x, 0, sizeof x);
    int ok = tm_input_pad_get_slot(0, x);
    uint16_t btns = 0;
    uint8_t lt = 0, rt = 0;
    if (ok) {
        memcpy(&btns, x + 4, 2);
        lt = x[6];
        rt = x[7];
    }
    /* Order matches BUTTON_SYMBOL_NAMES in jit/src/ce_table.rs:
     * 0:A, 1:X, 2:Y, 3:B, 4:DPadDown, 5:DPadLeft, 6:DPadUp, 7:DPadRight,
     * 8:Back, 9:Start, 10:LT, 11:LB, 12:RT, 13:RB, 14:LS, 15:RS */
    const uint8_t vals[16] = {
        (uint8_t)((btns & 0x1000u) != 0),
        (uint8_t)((btns & 0x4000u) != 0),
        (uint8_t)((btns & 0x8000u) != 0),
        (uint8_t)((btns & 0x2000u) != 0),
        (uint8_t)((btns & 0x0002u) != 0),
        (uint8_t)((btns & 0x0004u) != 0),
        (uint8_t)((btns & 0x0001u) != 0),
        (uint8_t)((btns & 0x0008u) != 0),
        (uint8_t)((btns & 0x0020u) != 0),
        (uint8_t)((btns & 0x0010u) != 0),
        (uint8_t)(lt > 30u),
        (uint8_t)((btns & 0x0100u) != 0),
        (uint8_t)(rt > 30u),
        (uint8_t)((btns & 0x0200u) != 0),
        (uint8_t)((btns & 0x0040u) != 0),
        (uint8_t)((btns & 0x0080u) != 0),
    };
    for (int i = 0; i < 16; i++) {
        if (g_ct_btn_vas[i]) wr8(g_ct_btn_vas[i], vals[i]);
    }
}

int ac_jit_try_host(uint32_t va, uint32_t expected_ret, uint32_t *next_va) {
    /* 0. Clean-room CT mod live pad button sync callback (preserves all guest regs) */
    if (__builtin_expect(va == AC_CT_SYNC_PAD_VA, 0)) {
        ac_ct_sync_pad_buttons();
        uint32_t ret_va = rd32(g_esp);
        g_esp += 4;
        *next_va = ret_va;
        return 1;
    }
    /* 1. Manual host overrides */
    if (__builtin_expect(g_override_count != 0, 0) &&
        (g_override_bloom[OVR_BIT(va) >> 6] >> (OVR_BIT(va) & 63) & 1)) {
        tm_shim_fn m = recomp_lookup_manual(va);
        if (m) {
            uint32_t ret_va = rd32(g_esp);
            if (__builtin_expect(!t_holds, 0)) { tm_machine_lock(); m(); tm_machine_unlock(); }
            else m();
            *next_va = ret_va;
            return 1;
        }
    }
    /* 2. Synthetic imports (TM_SHIM_BASE) or IAT slots */
    if (va >= TM_SHIM_BASE || (va >= g_image.iat_lo && va < g_image.iat_hi)) {
        extern int tm_lookup_import_jit(uint32_t va, tm_shim_fn *out_shim, uint32_t *out_export_va);
        tm_shim_fn fn = NULL;
        uint32_t exp_va = 0;
        int kind = tm_lookup_import_jit(va, &fn, &exp_va);
        if (kind == 1 && fn) {
            uint32_t ret_va = rd32(g_esp);
            if (__builtin_expect(!t_holds, 0)) { tm_machine_lock(); fn(); tm_machine_unlock(); }
            else fn();
            *next_va = ret_va;
            return 1;
        } else if (kind == 2 && exp_va) {
            *next_va = exp_va;
            return 1;
        }
    }
    /* 3. C++ EH-wrapped functions (eh_table.inc) */
    if (ac_jit_is_eh_va(va)) {
        tm_eh_wrap_jit(va, expected_ret);
        *next_va = expected_ret;
        return 1;
    }
    return 0;
}

void ac_jit_fatal_unresolved(uint32_t va, uint32_t from) {
    tm_fatal("JIT: unresolved guest VA %08X from function %08X", va, from);
}

void ac_jit_fatal_unimpl(uint32_t va, const char *desc) {
    tm_fatal("JIT at %08X: %s", va, desc ? desc : "unimplemented instruction");
}

uint32_t tm_call_guest_v(uint32_t va, int nargs, const uint32_t *args) {
    uint32_t saved_esp = g_esp, saved_ebp = g_ebp, saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_func = g_cur_func;
    for (int i = nargs - 1; i >= 0; i--) { g_esp -= 4; wr32(g_esp, args[i]); }
    g_esp -= 4; wr32(g_esp, RECOMP_RETADDR);
    ac_jit_call(RECOMP_CPU_GLOBAL, (uintptr_t)g_mem_base, va, RECOMP_RETADDR);
    uint32_t r = g_eax;
    g_esp = saved_esp; g_ebp = saved_ebp; g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
    g_cur_func = saved_func;
    return r;
}
#else
uint32_t tm_call_guest_v(uint32_t va, int nargs, const uint32_t *args) {
    recomp_func_t lifted = NULL;
    tm_shim_fn shim = recomp_lookup_manual(va);
    if (!shim) lifted = recomp_lookup(va);
    if (!shim && !lifted) {
#ifdef RECOMP_REG_ABI
        uintptr_t t = tm_lookup_import_tagged(va);
        if (t & 1u) shim = (tm_shim_fn)(t & ~(uintptr_t)1);
        else lifted = (recomp_func_t)t;
#else
        lifted = recomp_lookup_import(va);
#endif
    }
    if (!shim && !lifted) tm_fatal("host->guest call to unknown VA %08X", va);
    uint32_t saved_esp = g_esp, saved_ebp = g_ebp, saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_func = g_cur_func;
    for (int i = nargs - 1; i >= 0; i--) { g_esp -= 4; wr32(g_esp, args[i]); }
    g_esp -= 4; wr32(g_esp, RECOMP_RETADDR);
    if (shim) shim();
    else ac_call_lifted(lifted, RECOMP_CPU_GLOBAL, (uintptr_t)g_mem_base);
    uint32_t r = g_eax;
    g_esp = saved_esp; g_ebp = saved_ebp; g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
    g_cur_func = saved_func;
    return r;
}
#endif

uint32_t tm_call_guest(uint32_t va, int nargs, ...) {
    uint32_t a[16];
    if (nargs > 16) tm_fatal("too many guest call args");
    va_list ap; va_start(ap, nargs);
    for (int i = 0; i < nargs; i++) a[i] = va_arg(ap, uint32_t);
    va_end(ap);
    return tm_call_guest_v(va, nargs, a);
}

uint32_t tm_call_guest_this(uint32_t va, uint32_t self, int nargs, ...) {
    uint32_t a[16];
    if (nargs > 16) tm_fatal("too many guest call args");
    va_list ap; va_start(ap, nargs);
    for (int i = 0; i < nargs; i++) a[i] = va_arg(ap, uint32_t);
    va_end(ap);
    uint32_t saved_ecx = g_ecx;
    g_ecx = self;
    uint32_t r = tm_call_guest_v(va, nargs, a);
    g_ecx = saved_ecx;
    return r;
}

/* ------------------------------------------------ sync */
static pthread_mutex_t g_sync_mu = PTHREAD_MUTEX_INITIALIZER;
static tm_waiter *g_sync_waiters;     /* threads blocked in tm_sync_wait*, under g_sync_mu */

uint64_t tm_now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void tm_sync_lock(void) { pthread_mutex_lock(&g_sync_mu); }
void tm_sync_unlock(void) { pthread_mutex_unlock(&g_sync_mu); }

/* Wake the threads waiting for `key` (an object, a critical section, a condition
 * variable); NULL wakes every waiter. Waiters that named no key take any wake.
 * Caller holds the sync mutex. Before this every SetEvent, ReleaseSemaphore and
 * LeaveCriticalSection woke all blocked guest threads (about ten of them, some
 * 2000 times a second each in a race) only for them to go back to sleep. */
int tm_sync_legacy = -1;          /* TM_SYNC_LEGACY=1 (diagnostics): every wake reaches every waiter, as before */
void tm_sync_wake(const void *key) {
    if (tm_sync_legacy < 0) { const char *e = getenv("TM_SYNC_LEGACY"); tm_sync_legacy = e && *e == '1'; }
    if (tm_sync_legacy) key = NULL;
    for (tm_waiter *w = g_sync_waiters; w; w = w->next) {
        int hit = !key || w->nkeys == 0;
        for (int i = 0; !hit && i < w->nkeys; i++) hit = w->keys[i] == key;
        if (hit) pthread_cond_signal(&w->cv);
    }
}
void tm_sync_broadcast(void) { tm_sync_wake(NULL); }

/* Caller holds the sync mutex. Returns 0 when the timeout expired. Spurious
 * returns are allowed; callers re-check their condition. */
int tm_sync_wait_keys(const void *const *keys, int nkeys, uint32_t ms, uint64_t start_ns) {
    struct timespec ts; uint64_t deadline = 0;
    int timed = ms != 0xFFFFFFFFu;
    if (timed) {
        deadline = start_ns + (uint64_t)ms * 1000000ull;
        uint64_t now = tm_now_ns();
        if (now >= deadline) return 0;
        ts.tv_sec = deadline / 1000000000ull; ts.tv_nsec = deadline % 1000000000ull;   /* tm_now_ns is CLOCK_MONOTONIC too */
    }
    tm_waiter *w = waiter_self();
    w->keys = keys; w->nkeys = nkeys;
    w->next = g_sync_waiters; g_sync_waiters = w;
    int r = timed ? pthread_cond_timedwait(&w->cv, &g_sync_mu, &ts) : pthread_cond_wait(&w->cv, &g_sync_mu);
    for (tm_waiter **pp = &g_sync_waiters; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; break; }
    return timed && r == ETIMEDOUT ? (tm_now_ns() < deadline) : 1;
}
int tm_sync_wait(uint32_t ms, uint64_t start_ns) { return tm_sync_wait_keys(NULL, 0, ms, start_ns); }

/* ------------------------------------------------ handle table */
#define TM_MAX_HANDLES 65536
static tm_object *g_handles[TM_MAX_HANDLES];
static uint32_t g_handle_hint = 1;
static pthread_mutex_t g_handle_mu = PTHREAD_MUTEX_INITIALIZER;
/* Handles are 4-aligned small values like on Windows: (index << 2) + 0x100 */
#define H2I(h) ((((h) - 0x100u) >> 2))
#define I2H(i) (((uint32_t)(i) << 2) + 0x100u)

uint32_t tm_handle_new(tm_object *o) {
    pthread_mutex_lock(&g_handle_mu);
    for (uint32_t n = 0; n < TM_MAX_HANDLES - 1; n++) {
        uint32_t i = 1 + (g_handle_hint + n) % (TM_MAX_HANDLES - 1);
        if (!g_handles[i]) {
            g_handles[i] = o; o->refs++;
            g_handle_hint = i;
            pthread_mutex_unlock(&g_handle_mu);
            return I2H(i);
        }
    }
    pthread_mutex_unlock(&g_handle_mu);
    tm_fatal("handle table full");
}

tm_object *tm_handle_get(uint32_t h, int kind) {
    if (h < 0x100u || (h & 3)) return NULL;
    uint32_t i = H2I(h);
    if (i >= TM_MAX_HANDLES) return NULL;
    pthread_mutex_lock(&g_handle_mu);
    tm_object *o = g_handles[i];
    pthread_mutex_unlock(&g_handle_mu);
    if (!o || (kind && o->kind != kind)) return NULL;
    return o;
}

static void tm_obj_release(tm_object *o) {
    if (--o->refs == 0) {
        if (o->destroy) o->destroy(o);
        else free(o);
    }
}

int tm_handle_close(uint32_t h) {
    if (h < 0x100u || (h & 3)) return 0;
    uint32_t i = H2I(h);
    if (i >= TM_MAX_HANDLES) return 0;
    pthread_mutex_lock(&g_handle_mu);
    tm_object *o = g_handles[i];
    g_handles[i] = NULL;
    pthread_mutex_unlock(&g_handle_mu);
    if (!o) return 0;
    tm_sync_lock();
    tm_obj_release(o);
    tm_sync_unlock();
    return 1;
}

uint32_t tm_handle_dup(uint32_t h) {
    tm_object *o = tm_handle_get(h, 0);
    if (!o) return 0;
    return tm_handle_new(o);
}

/* ------------------------------------------------ strings */
size_t tm_wcslen(uint32_t wva) {
    size_t n = 0;
    if (!wva) return 0;
    while (rd16(wva + 2 * n)) n++;
    return n;
}

static int put_utf8(uint32_t cp, char *out, size_t cap, size_t *pos) {
    char tmp[4]; int k;
    if (cp < 0x80) { tmp[0] = (char)cp; k = 1; }
    else if (cp < 0x800) { tmp[0] = (char)(0xC0 | (cp >> 6)); tmp[1] = (char)(0x80 | (cp & 0x3F)); k = 2; }
    else if (cp < 0x10000) { tmp[0] = (char)(0xE0 | (cp >> 12)); tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); tmp[2] = (char)(0x80 | (cp & 0x3F)); k = 3; }
    else { tmp[0] = (char)(0xF0 | (cp >> 18)); tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); tmp[3] = (char)(0x80 | (cp & 0x3F)); k = 4; }
    if (*pos + k + 1 > cap) return 0;
    memcpy(out + *pos, tmp, k); *pos += k;
    return 1;
}

char *tm_w2u_n(uint32_t wva, int nchars, char *out, size_t cap) {
    size_t pos = 0;
    if (!cap) return out;
    if (!wva) { out[0] = 0; return out; }
    for (int i = 0; nchars < 0 || i < nchars; i++) {
        uint32_t c = rd16(wva + 2 * i);
        if (nchars < 0 && !c) break;
        if (c >= 0xD800 && c < 0xDC00) {
            uint32_t d = rd16(wva + 2 * (i + 1));
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
        }
        if (!put_utf8(c, out, cap, &pos)) break;
    }
    out[pos] = 0;
    return out;
}

char *tm_w2u(uint32_t wva, char *out, size_t cap) { return tm_w2u_n(wva, -1, out, cap); }

int tm_utf8_to_utf16(const char *s, uint16_t *out, int cap) {
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t c = *p++;
        if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
        else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 0x3F); p += 1; }
        if (c >= 0x10000) {
            if (n + 2 >= cap) break;
            c -= 0x10000;
            out[n++] = (uint16_t)(0xD800 + (c >> 10)); out[n++] = (uint16_t)(0xDC00 + (c & 0x3FF));
        } else {
            if (n + 1 >= cap) break;
            out[n++] = (uint16_t)c;
        }
    }
    if (cap) out[n] = 0;
    return n;
}

int tm_u2w(const char *s, uint32_t wva, int cap_chars) {
    uint16_t tmp[4096];
    int n = tm_utf8_to_utf16(s, tmp, cap_chars < 4096 ? cap_chars : 4096);
    memcpy(G2H(wva), tmp, (size_t)(n + 1) * 2);
    return n;
}

/* PulseEvent: release the current waiters, then leave the event non-signaled. Waiters
 * re-check after waking, so an auto-reset event lets one through and a manual-reset
 * event lets through whoever runs before the reset - the documented (unreliable)
 * semantics of PulseEvent. */
int tm_event_pulse(uint32_t h) {
    tm_object *o = tm_handle_get(h, TMO_EVENT);
    if (!o) { tm_set_last_error(6); return 0; }
    tm_sync_lock(); o->signaled = 1; tm_sync_wake(o); tm_sync_unlock();
    sched_yield();
    tm_sync_lock(); o->signaled = 0; tm_sync_unlock();
    return 1;
}
