/* pthread attribute width translator, scoped via DT_NEEDED to the musl-built
 * .node modules (runtime.node AND cli-native.node).
 *
 * ROOT CAUSE of the 1.0.61+ "unfixable" Termux crash:
 *
 *   musl   pthread_mutexattr_t = unsigned  (4 bytes)
 *   bionic pthread_mutexattr_t = long      (8 bytes)   <-- twice as wide
 *
 * runtime.node is musl-built, so it reserves only 4 bytes for a
 * pthread_mutexattr_t. In the faulting singleton-init the attr lives on the
 * stack at sp+0xc, IMMEDIATELY BELOW the callee-saved spill slot written by
 * `stp x20, x19, [sp, #0x10]`.
 *
 * Bionic then writes 8 bytes through that pointer:
 *   pthread_mutexattr_init()    -> *attr = 0        (zeroes 8 bytes)
 *   pthread_mutexattr_destroy() -> *attr = -1       (writes 8x 0xFF)
 *
 * The upper 4 bytes land on the saved x19/x20, producing the observed
 * corruption: a callee-saved register returning as 0x..ffffffff. Which
 * register gets hit varies with the frame layout of the caller, which is
 * exactly the run-to-run variation seen under ptrace.
 *
 * Fix: keep a real 8-byte bionic attr in a local, and only ever read/write the
 * low 4 bytes at the musl-sized address the caller gave us. Bionic only uses
 * low bits (type mask 0xf, pshared, protocol), so 32 bits round-trips safely.
 *
 * pthread_condattr_t has the IDENTICAL hazard (bionic 8 / musl 4) and IS
 * imported by cli-native.node (the TUI renderer), which is why the interactive
 * path still segfaulted after runtime.node alone was patched. Same treatment.
 *
 * As with libgai_xlate.so we do NOT export these via LD_PRELOAD. This .so is
 * add-needed ONLY to the musl .node modules (ordered before libc.so) and their
 * .dynstr import names are renamed in place to the capitalised spellings, so
 * ONLY those modules are affected. node's own libuv pthread calls stay bound to
 * bionic, untouched.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

typedef int (*mai_fn)(pthread_mutexattr_t *);
typedef int (*mas_fn)(pthread_mutexattr_t *, int);
typedef int (*mad_fn)(pthread_mutexattr_t *);
typedef int (*mi_fn)(pthread_mutex_t *, const pthread_mutexattr_t *);

static mai_fn real_init;
static mas_fn real_settype;
static mad_fn real_destroy;
static mi_fn  real_mutex_init;

static void resolve_real(void) {
    if (real_init && real_settype && real_destroy && real_mutex_init) return;
    void *libc = dlopen("libc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libc) libc = RTLD_DEFAULT;
    real_init        = (mai_fn)dlsym(libc, "pthread_mutexattr_init");
    real_settype     = (mas_fn)dlsym(libc, "pthread_mutexattr_settype");
    real_destroy     = (mad_fn)dlsym(libc, "pthread_mutexattr_destroy");
    real_mutex_init  = (mi_fn) dlsym(libc, "pthread_mutex_init");
}

/* musl-side attr is exactly 4 bytes. Never touch a 5th. */
static inline pthread_mutexattr_t widen(const void *musl4) {
    uint32_t lo;
    memcpy(&lo, musl4, 4);
    return (pthread_mutexattr_t)(long)(int32_t)lo;
}
static inline void narrow(void *musl4, pthread_mutexattr_t wide) {
    uint32_t lo = (uint32_t)(long)wide;
    memcpy(musl4, &lo, 4);
}

int Pthread_mutexattr_init(void *musl_attr) {
    resolve_real();
    if (!real_init) return 38; /* ENOSYS */
    pthread_mutexattr_t wide = 0;
    int rc = real_init(&wide);
    if (musl_attr) narrow(musl_attr, wide);
    return rc;
}

int Pthread_mutexattr_settype(void *musl_attr, int type) {
    resolve_real();
    if (!real_settype) return 38;
    if (!musl_attr) return 22; /* EINVAL */
    pthread_mutexattr_t wide = widen(musl_attr);
    int rc = real_settype(&wide, type);
    narrow(musl_attr, wide);
    return rc;
}

int Pthread_mutexattr_destroy(void *musl_attr) {
    resolve_real();
    if (!real_destroy) return 38;
    if (!musl_attr) return 22;
    pthread_mutexattr_t wide = widen(musl_attr);
    int rc = real_destroy(&wide);
    /* bionic sets wide = -1 here; write back only the low 4 bytes so the
     * adjacent saved x19/x20 on the caller's stack survive. */
    narrow(musl_attr, wide);
    return rc;
}

/* pthread_mutex_t itself is 40 bytes on BOTH libcs, so the mutex is fine; only
 * the attr pointer needs widening before bionic reads 8 bytes from it. */
int Pthread_mutex_init(pthread_mutex_t *m, const void *musl_attr) {
    resolve_real();
    if (!real_mutex_init) return 38;
    if (!musl_attr) return real_mutex_init(m, NULL);
    pthread_mutexattr_t wide = widen(musl_attr);
    return real_mutex_init(m, &wide);
}

/* ------------------------------------------------------------------------ *
 * pthread_condattr_t - same 8-vs-4 story, imported by cli-native.node.
 *
 *   musl   pthread_condattr_t = unsigned  (4 bytes)
 *   bionic pthread_condattr_t = long      (8 bytes)
 *
 * bionic uses only the low bits (clock id in bits 0..1, pshared bit), so a
 * 32-bit round trip is lossless, exactly as for the mutex attr.
 * ------------------------------------------------------------------------ */

typedef int (*cai_fn)(pthread_condattr_t *);
typedef int (*cad_fn)(pthread_condattr_t *);
typedef int (*cas_fn)(pthread_condattr_t *, int);
typedef int (*cag_fn)(const pthread_condattr_t *, int *);
typedef int (*ci_fn)(pthread_cond_t *, const pthread_condattr_t *);

static cai_fn real_cond_attr_init;
static cad_fn real_cond_attr_destroy;
static cas_fn real_cond_attr_setclock;
static cas_fn real_cond_attr_setpshared;
static cag_fn real_cond_attr_getclock;
static cag_fn real_cond_attr_getpshared;
static ci_fn  real_cond_init;

static void resolve_cond(void) {
    if (real_cond_attr_init && real_cond_attr_destroy) return;
    void *libc = dlopen("libc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libc) libc = RTLD_DEFAULT;
    real_cond_attr_init      = (cai_fn)dlsym(libc, "pthread_condattr_init");
    real_cond_attr_destroy   = (cad_fn)dlsym(libc, "pthread_condattr_destroy");
    real_cond_attr_setclock  = (cas_fn)dlsym(libc, "pthread_condattr_setclock");
    real_cond_attr_setpshared= (cas_fn)dlsym(libc, "pthread_condattr_setpshared");
    real_cond_attr_getclock  = (cag_fn)dlsym(libc, "pthread_condattr_getclock");
    real_cond_attr_getpshared= (cag_fn)dlsym(libc, "pthread_condattr_getpshared");
    real_cond_init           = (ci_fn) dlsym(libc, "pthread_cond_init");
}

static inline pthread_condattr_t cwiden(const void *musl4) {
    uint32_t lo;
    memcpy(&lo, musl4, 4);
    return (pthread_condattr_t)(long)(int32_t)lo;
}
static inline void cnarrow(void *musl4, pthread_condattr_t wide) {
    uint32_t lo = (uint32_t)(long)wide;
    memcpy(musl4, &lo, 4);
}

int Pthread_condattr_init(void *musl_attr) {
    resolve_cond();
    if (!real_cond_attr_init) return 38;
    pthread_condattr_t wide = 0;
    int rc = real_cond_attr_init(&wide);
    if (musl_attr) cnarrow(musl_attr, wide);
    return rc;
}

int Pthread_condattr_destroy(void *musl_attr) {
    resolve_cond();
    if (!real_cond_attr_destroy) return 38;
    if (!musl_attr) return 22;
    pthread_condattr_t wide = cwiden(musl_attr);
    int rc = real_cond_attr_destroy(&wide);
    cnarrow(musl_attr, wide);   /* low 4 bytes only - never a 5th */
    return rc;
}

int Pthread_condattr_setclock(void *musl_attr, int clk) {
    resolve_cond();
    if (!real_cond_attr_setclock) return 38;
    if (!musl_attr) return 22;
    pthread_condattr_t wide = cwiden(musl_attr);
    int rc = real_cond_attr_setclock(&wide, clk);
    cnarrow(musl_attr, wide);
    return rc;
}

int Pthread_condattr_setpshared(void *musl_attr, int ps) {
    resolve_cond();
    if (!real_cond_attr_setpshared) return 38;
    if (!musl_attr) return 22;
    pthread_condattr_t wide = cwiden(musl_attr);
    int rc = real_cond_attr_setpshared(&wide, ps);
    cnarrow(musl_attr, wide);
    return rc;
}

/* Getters must never see the raw 4-byte pointer either: bionic reads 8 bytes. */
int Pthread_condattr_getclock(const void *musl_attr, int *out) {
    resolve_cond();
    if (!real_cond_attr_getclock) return 38;
    if (!musl_attr) return 22;
    pthread_condattr_t wide = cwiden(musl_attr);
    return real_cond_attr_getclock(&wide, out);
}

int Pthread_condattr_getpshared(const void *musl_attr, int *out) {
    resolve_cond();
    if (!real_cond_attr_getpshared) return 38;
    if (!musl_attr) return 22;
    pthread_condattr_t wide = cwiden(musl_attr);
    return real_cond_attr_getpshared(&wide, out);
}

/* pthread_cond_t is 48 bytes on both libcs; only the attr needs widening. */
int Pthread_cond_init(pthread_cond_t *c, const void *musl_attr) {
    resolve_cond();
    if (!real_cond_init) return 38;
    if (!musl_attr) return real_cond_init(c, NULL);
    pthread_condattr_t wide = cwiden(musl_attr);
    return real_cond_init(c, &wide);
}

/* Same for the mutex attr getters - added for completeness so no bionic entry
 * point can ever receive the 4-byte pointer directly. */
int Pthread_mutexattr_gettype(const void *musl_attr, int *out) {
    void *libc = dlopen("libc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libc) libc = RTLD_DEFAULT;
    int (*f)(const pthread_mutexattr_t *, int *) =
        (int (*)(const pthread_mutexattr_t *, int *))dlsym(libc, "pthread_mutexattr_gettype");
    if (!f) return 38;
    if (!musl_attr) return 22;
    pthread_mutexattr_t wide = widen(musl_attr);
    return f(&wide, out);
}

int Pthread_mutexattr_setpshared(void *musl_attr, int ps) {
    void *libc = dlopen("libc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libc) libc = RTLD_DEFAULT;
    int (*f)(pthread_mutexattr_t *, int) =
        (int (*)(pthread_mutexattr_t *, int))dlsym(libc, "pthread_mutexattr_setpshared");
    if (!f) return 38;
    if (!musl_attr) return 22;
    pthread_mutexattr_t wide = widen(musl_attr);
    int rc = f(&wide, ps);
    narrow(musl_attr, wide);
    return rc;
}

int Pthread_mutexattr_getpshared(const void *musl_attr, int *out) {
    void *libc = dlopen("libc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libc) libc = RTLD_DEFAULT;
    int (*f)(const pthread_mutexattr_t *, int *) =
        (int (*)(const pthread_mutexattr_t *, int *))dlsym(libc, "pthread_mutexattr_getpshared");
    if (!f) return 38;
    if (!musl_attr) return 22;
    pthread_mutexattr_t wide = widen(musl_attr);
    return f(&wide, out);
}

/* ---------------------------------------------------------------------------
 * Atexit: not a width problem, an AVAILABILITY problem.
 *
 * bionic implements atexit() in the static CRT (crtbegin_so.o), so
 * /system/lib64/libc.so does not export it at all, and the copy linked into
 * every shared object is LOCAL HIDDEN:
 *     readelf -s libbionic_shim.so | awk '$8=="atexit"'
 *     19: ... FUNC LOCAL HIDDEN ... atexit
 * That hidden copy is why LD_PRELOAD cannot supply it - the preload exports
 * nothing by that name - and why the shim cannot define it either: the link
 * fails with "duplicate symbol: atexit ... defined at crtbegin_so.c".
 *
 * musl and glibc both export atexit, and from 1.0.85 runtime.node imports it,
 * so on bionic the dlopen fails with:
 *     cannot locate symbol "atexit" referenced by "runtime.node"
 *
 * The .dynstr rename is the only mechanism that works here, and atexit ->
 * Atexit is the same length, which the rename requires. Forward to
 * __cxa_atexit, which bionic DOES export. The callback signatures differ
 * (void(*)(void) vs void(*)(void*)), so carry the original function pointer as
 * the argument and unpack it in a trampoline. A NULL dso handle registers
 * against the main program, which is what a process-wide atexit means.
 * --------------------------------------------------------------------------- */
extern int __cxa_atexit(void (*func)(void *), void *arg, void *dso);

static void atexit_trampoline(void *fn) {
    ((void (*)(void))fn)();
}

int Atexit(void (*func)(void)) {
    if (!func) return -1;
    return __cxa_atexit(atexit_trampoline, (void *)func, NULL);
}

/* ---------------------------------------------------------------------------
 * Sigaction: struct sigaction has a DIFFERENT FIELD ORDER on bionic LP64.
 *
 *   musl (aarch64)                       bionic (LP64, __SIGACTION_BODY)
 *   0x00 handler                         0x00 int sa_flags
 *   0x08 sigset_t sa_mask  (128 bytes)   0x08 handler
 *   0x88 int sa_flags                    0x10 sigset_t sa_mask  (8 bytes)
 *   0x90 sa_restorer                     0x18 sa_restorer
 *
 * A musl-built module passing its struct straight to bionic's sigaction() gets
 * its handler read from musl's sa_mask, and its flags from the low half of the
 * handler pointer. From 1.0.91 runtime.node installs a SIGILL handler at load
 * (a CPU feature probe, recovered with sigsetjmp/siglongjmp), so strace shows:
 *
 *   rt_sigaction(SIGILL, {sa_handler=0xfffffffffffffb27, ...
 *
 * 0xfffffffffffffb27 is not random: it is sigfillset() minus SIGILL, SIGTRAP,
 * SIGBUS, SIGFPE and SIGSEGV - the probe's mask, read as a code address. The
 * first SIGILL then jumps there and the process dies with SIGBUS.
 *
 * Translate both directions. Signal numbers, flag bits, siginfo_t and the
 * ucontext passed to the handler are all kernel-defined and identical, so only
 * the struct layout needs converting. bionic sets up its own restorer, so drop
 * SA_RESTORER and never pass musl's restorer through. bionic's sigset_t holds
 * signals 1-64, which covers every signal Linux delivers, so copying the low 8
 * bytes of musl's 128-byte mask loses nothing.
 * --------------------------------------------------------------------------- */
#include <signal.h>
#include <string.h>

struct musl_sigaction {
    void *handler;
    unsigned long mask[128 / sizeof(unsigned long)];
    int flags;
    void (*restorer)(void);
};

#ifndef SA_RESTORER
#define SA_RESTORER 0x04000000
#endif

int Sigaction(int sig, const struct musl_sigaction *act, struct musl_sigaction *old) {
    struct sigaction b, ob;
    struct sigaction *bp = NULL;
    if (act) {
        memset(&b, 0, sizeof b);
        b.sa_handler = (void (*)(int))act->handler;
        memcpy(&b.sa_mask, act->mask, sizeof b.sa_mask);
        b.sa_flags = act->flags & ~SA_RESTORER;
        bp = &b;
    }
    memset(&ob, 0, sizeof ob);
    int rc = sigaction(sig, bp, old ? &ob : NULL);
    if (rc == 0 && old) {
        memset(old, 0, sizeof *old);
        old->handler = (void *)ob.sa_handler;
        memcpy(old->mask, &ob.sa_mask, sizeof ob.sa_mask);
        old->flags = ob.sa_flags;
        old->restorer = NULL;
    }
    return rc;
}

/* ---------------------------------------------------------------------------
 * Dlinfo: bionic has no dlinfo() at all (checked libdl.so and the headers).
 *
 * By 1.0.129 runtime.node imports it as a GLOBAL (not weak) symbol, so dlopen
 * fails without it. There is one call site, and it asks for RTLD_DI_LINKMAP: it
 * reads l_addr and l_ld from the result, then finds the same module with
 * dl_iterate_phdr.
 *
 * bionic handles are opaque, so they cannot be cast to a link_map the way musl
 * and glibc allow. Instead walk the loaded modules and find the one whose
 * dlopen(RTLD_NOLOAD) handle equals the one we were given: bionic returns the
 * same handle value for the same library. l_addr is dlpi_addr, exactly what the
 * caller compares against, and l_ld comes from PT_DYNAMIC.
 *
 * The entries are synthetic: l_next/l_prev are NULL, so this supports looking up
 * one module, not walking the list. They are cached per handle and never freed,
 * because callers expect the pointer to outlive the call. Any other request
 * fails with -1, as the real function does for requests it does not support.
 * --------------------------------------------------------------------------- */
#include <link.h>
#include <stdlib.h>

#define XLATE_RTLD_DI_LINKMAP 2
#define XLATE_MAX_MODULES 1024

struct dlinfo_mod { ElfW(Addr) addr; ElfW(Dyn) *dyn; char *name; };
struct dlinfo_list { struct dlinfo_mod *m; int n; };
struct dlinfo_cache { void *handle; struct link_map map; struct dlinfo_cache *next; };

static pthread_mutex_t dlinfo_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dlinfo_cache *dlinfo_head;

static int dlinfo_collect(struct dl_phdr_info *info, size_t size, void *arg) {
    struct dlinfo_list *l = arg;
    (void)size;
    if (l->n >= XLATE_MAX_MODULES) return 1;
    struct dlinfo_mod *m = &l->m[l->n];
    m->addr = info->dlpi_addr;
    m->dyn = NULL;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
            m->dyn = (ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    m->name = strdup(info->dlpi_name ? info->dlpi_name : "");
    if (m->name) l->n++;
    return 0;
}

static int dlinfo_same(const char *path, void *handle) {
    void *h = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
    if (!h) return 0;
    int same = (h == handle);
    dlclose(h);
    return same;
}

int Dlinfo(void *handle, int request, void *out) {
    if (request != XLATE_RTLD_DI_LINKMAP || !handle || !out) return -1;

    pthread_mutex_lock(&dlinfo_lock);
    struct dlinfo_cache *c;
    for (c = dlinfo_head; c; c = c->next) if (c->handle == handle) break;
    pthread_mutex_unlock(&dlinfo_lock);
    if (c) { *(struct link_map **)out = &c->map; return 0; }

    struct dlinfo_list l = { calloc(XLATE_MAX_MODULES, sizeof(struct dlinfo_mod)), 0 };
    if (!l.m) return -1;
    dl_iterate_phdr(dlinfo_collect, &l);

    /* Collected first, probed after: no dlopen from inside the callback. The
     * main program is entry 0 and only answers to dlopen(NULL). */
    int hit = -1;
    if (l.n > 0 && dlinfo_same(NULL, handle)) hit = 0;
    for (int i = 0; hit < 0 && i < l.n; i++)
        if (l.m[i].name[0] && dlinfo_same(l.m[i].name, handle)) hit = i;

    int rc = -1;
    if (hit >= 0 && l.m[hit].dyn && (c = calloc(1, sizeof *c))) {
        c->handle = handle;
        c->map.l_addr = l.m[hit].addr;
        c->map.l_ld = l.m[hit].dyn;
        c->map.l_name = l.m[hit].name;
        l.m[hit].name = NULL;               /* owned by the cache now */
        pthread_mutex_lock(&dlinfo_lock);
        c->next = dlinfo_head;
        dlinfo_head = c;
        pthread_mutex_unlock(&dlinfo_lock);
        *(struct link_map **)out = &c->map;
        rc = 0;
    }
    for (int i = 0; i < l.n; i++) free(l.m[i].name);
    free(l.m);
    return rc;
}
