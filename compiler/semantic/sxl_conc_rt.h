/*
 * SXL - Concurrency platform layer (v1.28.0).
 *
 * Primitive, SXL-agnostic building blocks used by the threading module
 * and the asyncio event loop:
 *
 *   - fibers: stackful coroutine context switching (ucontext on POSIX,
 *     Win32 fibers on Windows);
 *   - sync:   mutex + condition variable + OS threads (pthreads on POSIX,
 *     CRITICAL_SECTION/CONDITION_VARIABLE/CreateThread on Windows);
 *   - time:   monotonic clock (seconds, double) and a blocking sleep.
 *
 * Nothing here touches SxlValue - the value-level machinery lives in
 * eval.c so it can use the evaluator's statics (refcounting, scopes).
 * The GIL lives here too: one process-wide lock that SXL threads hold
 * while running interpreter code and release at blocking points, so the
 * evaluator, VM and JIT stay single-threaded-safe exactly like CPython.
 */
#ifndef SXL_CONC_RT_H
#define SXL_CONC_RT_H

#include <stddef.h>

/* ---- fibers ---- */

typedef struct sxl_fiber sxl_fiber;

/* Mark the calling thread's current stack as the root fiber (idempotent
 * per thread). Returns the root fiber handle, NULL on failure. */
sxl_fiber *sxl_fiber_root(void);

/* Create a new fiber running entry(arg) on its own stack. The fiber does
 * NOT start until switched to for the first time. */
sxl_fiber *sxl_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg);

/* Save the current context into the running fiber's storage and activate
 * `to`. When `to` later switches away, control resumes here. */
void sxl_fiber_switch(sxl_fiber *to);

/* Free a fiber's stack/handle. Never call this on the RUNNING fiber. */
void sxl_fiber_destroy(sxl_fiber *f);

/* Non-NULL when the calling thread has a root fiber (i.e. it is inside a
 * fiber-capable context). */
sxl_fiber *sxl_fiber_current(void);

/* ---- sync primitives ---- */

typedef struct sxl_smutex sxl_smutex;
typedef struct sxl_scond  sxl_scond;

sxl_smutex *sxl_smutex_new(void);
void        sxl_smutex_lock(sxl_smutex *m);
int         sxl_smutex_trylock(sxl_smutex *m);   /* 1 on success */
void        sxl_smutex_unlock(sxl_smutex *m);
void        sxl_smutex_free(sxl_smutex *m);

sxl_scond  *sxl_scond_new(void);
void        sxl_scond_wait(sxl_scond *c, sxl_smutex *m);
void        sxl_scond_signal(sxl_scond *c);
void        sxl_scond_broadcast(sxl_scond *c);
void        sxl_scond_free(sxl_scond *c);

/* ---- OS threads ---- */

typedef struct sxl_sthread sxl_sthread;

/* Start fn(arg) on a new OS thread. Returns a handle or NULL on failure. */
sxl_sthread *sxl_sthread_spawn(void (*fn)(void *), void *arg);

/* Is the calling thread the one behind this handle? */
int sxl_sthread_is_current(sxl_sthread *h);

/* ---- time + GIL ---- */

/* Monotonic seconds since an arbitrary fixed point (process lifetime). */
double sxl_conc_now(void);

/* Blocking sleep; releases the GIL for the duration when it is held. */
void sxl_conc_sleep(double seconds);

/* The global interpreter lock. With zero non-main threads the GIL calls
 * are no-ops, so single-threaded programs pay nothing. */
void sxl_gil_acquire(void);
void sxl_gil_release(void);
void sxl_gil_hold(void);   /* acquire unless this thread already holds it */

/* Force the GIL on (a thread is about to exist) and off (all threads
 * gone). Thread records call these; user code goes through acquire/release. */
void sxl_gil_activate(void);
void sxl_gil_deactivate(void);

#endif /* SXL_CONC_RT_H */
