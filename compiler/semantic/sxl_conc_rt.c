/*
 * SXL - Concurrency platform layer (v1.28.0). See sxl_conc_rt.h.
 *
 * POSIX side: ucontext fibers, pthreads sync + threads.
 * Windows side: Win32 fibers, CRITICAL_SECTION / CONDITION_VARIABLE /
 * CreateThread. Both sides are compiled from this one file; the Windows
 * build (llvm-mingw cross) picks the _WIN32 branches and needs no extra
 * link libraries beyond kernel32 (implicit).
 */
#include "sxl_conc_rt.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <ucontext.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#endif

/* =================== fibers =================== */

#ifdef _WIN32

typedef struct sxl_fiber {
    void *handle;              /* Win32 fiber handle */
    void (*entry)(void *);
    void *arg;
    int   is_root;
} sxl_fiber;

static void CALLBACK sxl_fiber_trampoline(void *lpParameter) {
    sxl_fiber *f = (sxl_fiber *)lpParameter;
    f->entry(f->arg);
    /* entry() must switch away before returning; if it returns anyway,
     * park on this fiber forever so a bug surfaces as a hang, not a crash
     * on a freed fiber. */
    for (;;) Sleep(1000);
}

static __thread sxl_fiber *t_root;
static __thread sxl_fiber *t_cur;

sxl_fiber *sxl_fiber_root(void) {
    /* ConvertThreadToFiber returns NULL if this thread is already a
     * fiber; re-use the stored handle in that case. */
    if (t_root) return t_root;
    void *h = ConvertThreadToFiber(NULL);
    if (!h) return NULL;
    t_root = (sxl_fiber *)calloc(1, sizeof(sxl_fiber));
    if (!t_root) return NULL;
    t_root->handle = h;
    t_root->is_root = 1;
    return t_root;
}

sxl_fiber *sxl_fiber_current(void) { return t_cur; }

sxl_fiber *sxl_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg) {
    sxl_fiber *f = (sxl_fiber *)calloc(1, sizeof(sxl_fiber));
    if (!f) return NULL;
    f->entry = entry;
    f->arg = arg;
    f->handle = CreateFiber(stack_bytes, sxl_fiber_trampoline, f);
    if (!f->handle) { free(f); return NULL; }
    return f;
}

void sxl_fiber_switch(sxl_fiber *to) {
    t_cur = to;
    SwitchToFiber(to->handle);
}

void sxl_fiber_destroy(sxl_fiber *f) {
    if (!f) return;
    if (f->is_root) { free(f); return; }   /* root fiber is the thread itself */
    DeleteFiber(f->handle);
    free(f);
}

#else /* POSIX */

typedef struct sxl_fiber {
    ucontext_t ctx;
    void      *stack;              /* NULL for the root fiber */
    size_t     stack_bytes;
    void     (*entry)(void *);
    void      *arg;
} sxl_fiber;

static __thread sxl_fiber *t_root;
static __thread sxl_fiber *t_cur;

static void sxl_fiber_trampoline(unsigned int hi, unsigned int lo) {
    /* 32-bit split of the FIBER pointer for makecontext's vararg
     * portability; the user arg travels inside the fiber struct. */
    sxl_fiber *f = (sxl_fiber *)(((uintptr_t)hi << 32) | (uintptr_t)lo);
    f->entry(f->arg);
    /* Same parking contract as the Windows side. */
    sxl_fiber *root = t_root;
    for (;;) {
        if (root) swapcontext(&f->ctx, &root->ctx);
        else { sleep(1); }
    }
}

sxl_fiber *sxl_fiber_root(void) {
    if (t_root) return t_root;
    sxl_fiber *f = (sxl_fiber *)calloc(1, sizeof(sxl_fiber));
    if (!f) return NULL;
    if (getcontext(&f->ctx) != 0) { free(f); return NULL; }
    t_root = f;
    t_cur = f;
    return f;
}

sxl_fiber *sxl_fiber_current(void) { return t_cur; }

sxl_fiber *sxl_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg) {
    sxl_fiber *f = (sxl_fiber *)calloc(1, sizeof(sxl_fiber));
    if (!f) return NULL;
    f->stack = malloc(stack_bytes);
    if (!f->stack) { free(f); return NULL; }
    f->stack_bytes = stack_bytes;
    f->entry = entry;
    f->arg = arg;
    if (getcontext(&f->ctx) != 0) { free(f->stack); free(f); return NULL; }
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = stack_bytes;
    f->ctx.uc_link = NULL;
    uintptr_t fp = (uintptr_t)f;   /* trampoline gets the fiber, not the arg */
    makecontext(&f->ctx, (void (*)(void))sxl_fiber_trampoline, 2,
                (unsigned int)(fp >> 32), (unsigned int)(fp & 0xffffffffu));
    return f;
}

void sxl_fiber_switch(sxl_fiber *to) {
    sxl_fiber *from = t_cur;
    t_cur = to;
    swapcontext(&from->ctx, &to->ctx);
    /* resumed */
}

void sxl_fiber_destroy(sxl_fiber *f) {
    if (!f) return;
    if (f->stack) free(f->stack);
    free(f);
}

#endif

/* =================== sync primitives =================== */

#ifdef _WIN32

struct sxl_smutex {
    CRITICAL_SECTION cs;
};
sxl_smutex *sxl_smutex_new(void) {
    sxl_smutex *m = (sxl_smutex *)malloc(sizeof(sxl_smutex));
    if (!m) return NULL;
    InitializeCriticalSection(&m->cs);
    return m;
}
void sxl_smutex_lock(sxl_smutex *m)   { EnterCriticalSection(&m->cs); }
int sxl_smutex_trylock(sxl_smutex *m) { return TryEnterCriticalSection(&m->cs) ? 1 : 0; }
void sxl_smutex_unlock(sxl_smutex *m) { LeaveCriticalSection(&m->cs); }
void sxl_smutex_free(sxl_smutex *m)   { DeleteCriticalSection(&m->cs); free(m); }

struct sxl_scond {
    CONDITION_VARIABLE cv;
};
sxl_scond *sxl_scond_new(void) {
    sxl_scond *c = (sxl_scond *)malloc(sizeof(sxl_scond));
    if (!c) return NULL;
    InitializeConditionVariable(&c->cv);
    return c;
}
void sxl_scond_wait(sxl_scond *c, sxl_smutex *m)    { SleepConditionVariableCS(&c->cv, &m->cs, INFINITE); }
void sxl_scond_signal(sxl_scond *c)                 { WakeConditionVariable(&c->cv); }
void sxl_scond_broadcast(sxl_scond *c)              { WakeAllConditionVariable(&c->cv); }
void sxl_scond_free(sxl_scond *c)                   { free(c); }

#else

struct sxl_smutex { pthread_mutex_t m; };
sxl_smutex *sxl_smutex_new(void) {
    sxl_smutex *m = (sxl_smutex *)malloc(sizeof(sxl_smutex));
    if (!m) return NULL;
    if (pthread_mutex_init(&m->m, NULL) != 0) { free(m); return NULL; }
    return m;
}
void sxl_smutex_lock(sxl_smutex *m)   { pthread_mutex_lock(&m->m); }
int sxl_smutex_trylock(sxl_smutex *m) { return pthread_mutex_trylock(&m->m) == 0 ? 1 : 0; }
void sxl_smutex_unlock(sxl_smutex *m) { pthread_mutex_unlock(&m->m); }
void sxl_smutex_free(sxl_smutex *m)   { pthread_mutex_destroy(&m->m); free(m); }

struct sxl_scond { pthread_cond_t c; };
sxl_scond *sxl_scond_new(void) {
    sxl_scond *c = (sxl_scond *)malloc(sizeof(sxl_scond));
    if (!c) return NULL;
    if (pthread_cond_init(&c->c, NULL) != 0) { free(c); return NULL; }
    return c;
}
void sxl_scond_wait(sxl_scond *c, sxl_smutex *m) { pthread_cond_wait(&c->c, &m->m); }
void sxl_scond_signal(sxl_scond *c)              { pthread_cond_signal(&c->c); }
void sxl_scond_broadcast(sxl_scond *c)           { pthread_cond_broadcast(&c->c); }
void sxl_scond_free(sxl_scond *c)                { pthread_cond_destroy(&c->c); free(c); }

#endif

/* =================== OS threads =================== */

#ifdef _WIN32

struct sxl_sthread { HANDLE h; };

static DWORD WINAPI sxl_thread_trampoline(LPVOID p) {
    void **pair = (void **)p;
    void (*fn)(void *) = (void (*)(void *))pair[0];
    void *arg = pair[1];
    free(pair);
    fn(arg);
    return 0;
}

sxl_sthread *sxl_sthread_spawn(void (*fn)(void *), void *arg) {
    void **pair = (void **)malloc(sizeof(void *) * 2);
    if (!pair) return NULL;
    pair[0] = (void *)fn;
    pair[1] = arg;
    sxl_sthread *t = (sxl_sthread *)malloc(sizeof(sxl_sthread));
    if (!t) { free(pair); return NULL; }
    t->h = CreateThread(NULL, 0, sxl_thread_trampoline, pair, 0, NULL);
    if (!t->h) { free(pair); free(t); return NULL; }
    return t;
}

int sxl_sthread_is_current(sxl_sthread *h) {
    return h && GetCurrentThreadId() == GetThreadId(h->h);
}

#else

struct sxl_sthread { pthread_t id; int alive; };

static void *sxl_thread_trampoline(void *p) {
    void **pair = (void **)p;
    void (*fn)(void *) = (void (*)(void *))pair[0];
    void *arg = pair[1];
    free(pair);
    fn(arg);
    return NULL;
}

sxl_sthread *sxl_sthread_spawn(void (*fn)(void *), void *arg) {
    void **pair = (void **)malloc(sizeof(void *) * 2);
    if (!pair) return NULL;
    pair[0] = (void *)fn;
    pair[1] = arg;
    sxl_sthread *t = (sxl_sthread *)malloc(sizeof(sxl_sthread));
    if (!t) { free(pair); return NULL; }
    if (pthread_create(&t->id, NULL, sxl_thread_trampoline, pair) != 0) {
        free(pair); free(t);
        return NULL;
    }
    t->alive = 1;
    return t;
}

int sxl_sthread_is_current(sxl_sthread *h) {
    return h && pthread_equal(pthread_self(), h->id);
}

#endif

/* =================== time + GIL =================== */

#ifdef _WIN32

double sxl_conc_now(void) {
    static LARGE_INTEGER freq;   /* thread-safe: written once, same value */
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
}

void sxl_conc_sleep(double seconds) {
    if (seconds <= 0) return;
    Sleep((DWORD)(seconds * 1000.0));
}

static CRITICAL_SECTION g_gil_cs;
static int g_gil_active = 0;
static int g_gil_cs_ready = 0;
static __thread int t_gil_depth = 0;   /* how many times THIS thread holds it */

void sxl_gil_activate(void) {
    /* Called on the main thread BEFORE any worker thread exists, so the
     * one-time critical-section init here is race-free. */
    if (!g_gil_cs_ready) {
        InitializeCriticalSection(&g_gil_cs);
        g_gil_cs_ready = 1;
    }
    EnterCriticalSection(&g_gil_cs);
    g_gil_active = 1;
    LeaveCriticalSection(&g_gil_cs);
}

void sxl_gil_deactivate(void) {
    if (!g_gil_cs_ready) return;
    EnterCriticalSection(&g_gil_cs);
    g_gil_active = 0;
    LeaveCriticalSection(&g_gil_cs);
}

void sxl_gil_acquire(void) {
    if (!g_gil_cs_ready || !g_gil_active) return;
    EnterCriticalSection(&g_gil_cs);
    t_gil_depth++;
}

void sxl_gil_release(void) {
    if (!g_gil_cs_ready || !g_gil_active || t_gil_depth <= 0) return;
    t_gil_depth--;
    LeaveCriticalSection(&g_gil_cs);
}

/* Acquire unless this thread already holds the GIL - used by spawn: the
 * FIRST spawn takes the GIL for the main thread's session, later spawns
 * must not nest another hold (it would never be released). CRITICAL_SECTION
 * is recursive natively; the depth counter keeps acquire/release balanced. */
void sxl_gil_hold(void) {
    if (t_gil_depth > 0) return;
    sxl_gil_acquire();
}

#else

double sxl_conc_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void sxl_conc_sleep(double seconds) {
    if (seconds <= 0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)(time_t)seconds) * 1e9);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { /* resume */ }
}

static pthread_mutex_t g_gil;
static int g_gil_active = 0;
static int g_gil_init = 0;
static __thread int t_gil_depth = 0;   /* how many times THIS thread holds it */

/* The GIL is RECURSIVE: the same OS thread re-entering it (main thread
 * spawning a second worker, nested blocking points) must not deadlock
 * with itself. Windows uses CRITICAL_SECTION, which is recursive natively. */
static void sxl_gil_init_mutex(void) {
    if (g_gil_init) return;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_gil, &a);
    pthread_mutexattr_destroy(&a);
    g_gil_init = 1;
}

void sxl_gil_activate(void)   { sxl_gil_init_mutex(); pthread_mutex_lock(&g_gil); g_gil_active = 1; pthread_mutex_unlock(&g_gil); }
void sxl_gil_deactivate(void) { sxl_gil_init_mutex(); pthread_mutex_lock(&g_gil); g_gil_active = 0; pthread_mutex_unlock(&g_gil); }
void sxl_gil_acquire(void)    { if (g_gil_active) { sxl_gil_init_mutex(); pthread_mutex_lock(&g_gil); t_gil_depth++; } }
void sxl_gil_release(void)    { if (g_gil_active && t_gil_depth > 0) { t_gil_depth--; pthread_mutex_unlock(&g_gil); } }

/* Acquire unless this thread already holds the GIL - used by spawn: the
 * FIRST spawn takes the GIL for the main thread's session, later spawns
 * must not nest another hold (it would never be released). */
void sxl_gil_hold(void) {
    if (t_gil_depth > 0) return;
    sxl_gil_acquire();
}

#endif
