/* POSIX threads subset for MOS (implemented on MOS kernel threads + futexes). */
#ifndef _PTHREAD_H
#define _PTHREAD_H
#include <stdint.h>
#include <time.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct __mos_thread* pthread_t;
typedef struct { int detached; unsigned long stack_size; } pthread_attr_t;
typedef struct { volatile int state; int type; volatile int owner; int count; } pthread_mutex_t;
typedef struct { int type; } pthread_mutexattr_t;
typedef struct { volatile int seq; } pthread_cond_t;
typedef struct { int unused; } pthread_condattr_t;
typedef struct { volatile int done; } pthread_once_t;
typedef unsigned pthread_key_t;
/* readers-writer lock: state > 0 readers, -1 a writer; writers waiting block new readers */
typedef struct { pthread_mutex_t lock; pthread_cond_t cond; int state, writers_waiting; } pthread_rwlock_t;
typedef struct { int unused; } pthread_rwlockattr_t;
#define PTHREAD_RWLOCK_INITIALIZER {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0}

#define PTHREAD_MUTEX_INITIALIZER {0, 0, 0, 0}
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER {0, 1, 0, 0}
#define PTHREAD_COND_INITIALIZER {0}
#define PTHREAD_ONCE_INIT {0}
#define PTHREAD_MUTEX_NORMAL 0
#define PTHREAD_MUTEX_RECURSIVE 1
#define PTHREAD_MUTEX_DEFAULT 0
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1

int pthread_create(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg);
int pthread_join(pthread_t t, void** ret);
int pthread_detach(pthread_t t);
pthread_t pthread_self(void);
int pthread_equal(pthread_t a, pthread_t b);
void pthread_exit(void* ret) __attribute__((noreturn));
int pthread_attr_init(pthread_attr_t* a);
int pthread_attr_destroy(pthread_attr_t* a);
int pthread_attr_setdetachstate(pthread_attr_t* a, int s);
int pthread_attr_setstacksize(pthread_attr_t* a, unsigned long s);

int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a);
int pthread_mutex_destroy(pthread_mutex_t* m);
int pthread_mutex_lock(pthread_mutex_t* m);
int pthread_mutex_trylock(pthread_mutex_t* m);
int pthread_mutex_unlock(pthread_mutex_t* m);
int pthread_mutexattr_init(pthread_mutexattr_t* a);
int pthread_mutexattr_settype(pthread_mutexattr_t* a, int type);
int pthread_mutexattr_destroy(pthread_mutexattr_t* a);

int pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a);
int pthread_cond_destroy(pthread_cond_t* c);
int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m);
int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* abstime);
int pthread_cond_signal(pthread_cond_t* c);
int pthread_cond_broadcast(pthread_cond_t* c);

int pthread_once(pthread_once_t* o, void (*fn)(void));
int pthread_rwlock_init(pthread_rwlock_t* l, const pthread_rwlockattr_t* a);
int pthread_rwlock_destroy(pthread_rwlock_t* l);
int pthread_rwlock_rdlock(pthread_rwlock_t* l);
int pthread_rwlock_tryrdlock(pthread_rwlock_t* l);
int pthread_rwlock_wrlock(pthread_rwlock_t* l);
int pthread_rwlock_trywrlock(pthread_rwlock_t* l);
int pthread_rwlock_unlock(pthread_rwlock_t* l);
int pthread_cancel(pthread_t t);  /* not supported: ENOSYS */
int pthread_key_create(pthread_key_t* k, void (*dtor)(void*));
int pthread_key_delete(pthread_key_t k);
void* pthread_getspecific(pthread_key_t k);
int pthread_setspecific(pthread_key_t k, const void* v);

/* semaphores (also in <semaphore.h>) */
typedef struct { volatile int value; } sem_t;
int sem_init(sem_t* s, int pshared, unsigned value);
int sem_wait(sem_t* s);
int sem_trywait(sem_t* s);
int sem_post(sem_t* s);
int sem_destroy(sem_t* s);
int sched_yield(void);
#ifdef __cplusplus
}
#endif
#endif
