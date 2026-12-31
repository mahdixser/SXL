#ifndef SXL_CONC_RT_H
#define SXL_CONC_RT_H

#include <stddef.h>


typedef struct sxl_fiber sxl_fiber;

sxl_fiber *sxl_fiber_root(void);

sxl_fiber *sxl_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg);

void sxl_fiber_switch(sxl_fiber *to);

void sxl_fiber_destroy(sxl_fiber *f);

sxl_fiber *sxl_fiber_current(void);


typedef struct sxl_smutex sxl_smutex;
typedef struct sxl_scond  sxl_scond;

sxl_smutex *sxl_smutex_new(void);
void        sxl_smutex_lock(sxl_smutex *m);
int         sxl_smutex_trylock(sxl_smutex *m);
void        sxl_smutex_unlock(sxl_smutex *m);
void        sxl_smutex_free(sxl_smutex *m);

sxl_scond  *sxl_scond_new(void);
void        sxl_scond_wait(sxl_scond *c, sxl_smutex *m);
void        sxl_scond_signal(sxl_scond *c);
void        sxl_scond_broadcast(sxl_scond *c);
void        sxl_scond_free(sxl_scond *c);


typedef struct sxl_sthread sxl_sthread;

sxl_sthread *sxl_sthread_spawn(void (*fn)(void *), void *arg);

int sxl_sthread_is_current(sxl_sthread *h);


double sxl_conc_now(void);

void sxl_conc_sleep(double seconds);

void sxl_gil_acquire(void);
void sxl_gil_release(void);
void sxl_gil_hold(void);

void sxl_gil_activate(void);
void sxl_gil_deactivate(void);

#endif
