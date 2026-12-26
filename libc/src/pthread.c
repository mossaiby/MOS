/* pthreads on MOS kernel threads; mutexes, condition variables and semaphores on futexes. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <mos/mos.h>
#include <mos/usys.h>
#include "libc_internal.h"

#define DEFAULT_STACK (256 * 1024)

static void run_key_destructors(struct __mos_thread* t);

static void thread_entry(void* arg) {
    struct __mos_thread* t = (struct __mos_thread*)arg;
    struct __mos_tcb* tcb = __mos_tls_init(t->tls_mem);
    tcb->thread = t;
    mos_set_tls(__mos_tp(tcb));
    pthread_exit(t->fn(t->arg));
}

int pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
    struct __mos_thread* t = (struct __mos_thread*)calloc(1, sizeof *t);
    if (!t) return EAGAIN;
    t->fn = fn;
    t->arg = arg;
    t->detached = attr ? attr->detached : 0;
    t->stack_size = attr && attr->stack_size ? attr->stack_size : DEFAULT_STACK;
    t->stack = mos_mmap(t->stack_size, MOS_PROT_READ | MOS_PROT_WRITE);
    t->tls_size = __mos_tls_alloc_size();
    t->tls_mem = malloc(t->tls_size);
    if (!t->stack || !t->tls_mem) {
        if (t->stack) mos_munmap(t->stack, t->stack_size);
        free(t->tls_mem);
        free(t);
        return EAGAIN;
    }
    void* top = (char*)t->stack + t->stack_size - 16;
    int tid = mos_thread_create(thread_entry, t, top);
    if (tid < 0) {
        mos_munmap(t->stack, t->stack_size);
        free(t->tls_mem);
        free(t);
        return EAGAIN;
    }
    t->tid = tid;
    *out = t;
    return 0;
}

void pthread_exit(void* ret) {
    struct __mos_tcb* tcb = __mos_tcb_self();
    if (tcb->thread) {
        run_key_destructors(tcb->thread);
        tcb->thread->ret = ret;
    }
    for (;;) {
        __mos_syscall6(SYS_THREAD_EXIT, 0, 0, 0, 0, 0, 0);   /* no stack use after the stack is freed */
    }
}

int pthread_join(pthread_t t, void** ret) {
    while (t->tid == 0) mos_yield(); /* creator has not stored the tid yet */
    int code;
    if (mos_thread_join(t->tid, &code) < 0) return errno;
    if (ret) *ret = t->ret;
    mos_munmap(t->stack, t->stack_size);
    free(t->tls_mem);
    free(t);
    return 0;
}

int pthread_detach(pthread_t t) {
    t->detached = 1; /* resources of detached threads are reclaimed at process exit */
    return 0;
}

pthread_t pthread_self(void) { return __mos_tcb_self()->thread; }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }
int pthread_attr_init(pthread_attr_t* a) { memset(a, 0, sizeof *a); return 0; }
int pthread_attr_destroy(pthread_attr_t* a) { (void)a; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t* a, int s) { a->detached = s; return 0; }
int pthread_attr_setstacksize(pthread_attr_t* a, unsigned long s) { a->stack_size = s; return 0; }

/* ---- mutex: state 0 free, 1 locked, 2 locked with waiters */
int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
    memset(m, 0, sizeof *m);
    m->type = a ? a->type : 0;
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t* m) { (void)m; return 0; }

int pthread_mutex_lock(pthread_mutex_t* m) {
    int me = mos_gettid();
    if (m->type == PTHREAD_MUTEX_RECURSIVE && m->owner == me) {
        m->count++;
        return 0;
    }
    int c = __sync_val_compare_and_swap(&m->state, 0, 1);
    if (c != 0) {
        do {
            if (c == 2 || __sync_val_compare_and_swap(&m->state, 1, 2) != 0) mos_futex_wait(&m->state, 2, 0);
        } while ((c = __sync_val_compare_and_swap(&m->state, 0, 2)) != 0);
    }
    m->owner = me;
    m->count = 1;
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t* m) {
    int me = mos_gettid();
    if (m->type == PTHREAD_MUTEX_RECURSIVE && m->owner == me) {
        m->count++;
        return 0;
    }
    if (__sync_val_compare_and_swap(&m->state, 0, 1) != 0) return EBUSY;
    m->owner = me;
    m->count = 1;
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t* m) {
    if (m->type == PTHREAD_MUTEX_RECURSIVE && --m->count > 0) return 0;
    m->owner = 0;
    if (__sync_fetch_and_sub(&m->state, 1) != 1) {
        m->state = 0;
        mos_futex_wake(&m->state, 1);
    }
    return 0;
}

int pthread_mutexattr_init(pthread_mutexattr_t* a) { a->type = 0; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t* a, int t) { a->type = t; return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t* a) { (void)a; return 0; }

/* ---- condition variables: sequence counter */
int pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) { (void)a; c->seq = 0; return 0; }
int pthread_cond_destroy(pthread_cond_t* c) { (void)c; return 0; }

static int cond_wait_ms(pthread_cond_t* c, pthread_mutex_t* m, unsigned ms) {
    int seq = c->seq;
    int saved = m->count;
    m->count = 1;
    pthread_mutex_unlock(m);
    int r = mos_futex_wait(&c->seq, seq, ms);
    pthread_mutex_lock(m);
    m->count = saved;
    return r == -MOS_ETIMEDOUT ? ETIMEDOUT : 0;
}

int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) { return cond_wait_ms(c, m, 0); }

int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* abst) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (abst->tv_sec - now.tv_sec) * 1000 + (abst->tv_nsec - now.tv_nsec) / 1000000;
    if (ms <= 0) return ETIMEDOUT;
    return cond_wait_ms(c, m, (unsigned)ms);
}

int pthread_cond_signal(pthread_cond_t* c) {
    __sync_fetch_and_add(&c->seq, 1);
    mos_futex_wake(&c->seq, 1);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t* c) {
    __sync_fetch_and_add(&c->seq, 1);
    mos_futex_wake(&c->seq, 0x7FFFFFFF);
    return 0;
}

int pthread_once(pthread_once_t* o, void (*fn)(void)) {
    /* 0 = not run, 1 = running, 2 = done */
    if (o->done == 2) return 0;
    if (__sync_val_compare_and_swap(&o->done, 0, 1) == 0) {
        fn();
        o->done = 2;
        mos_futex_wake(&o->done, 0x7FFFFFFF);
        return 0;
    }
    while (o->done != 2) mos_futex_wait(&o->done, 1, 10);
    return 0;
}

/* ---- thread-specific data (32 keys) */
static volatile unsigned g_keys_used;          /* bit i: key i exists */
static void (*volatile g_key_dtor[32])(void*);

int pthread_key_create(pthread_key_t* k, void (*dtor)(void*)) {
    for (;;) {
        unsigned used = g_keys_used;
        if (used == 0xFFFFFFFFu) return EAGAIN;
        int i = __builtin_ctz(~used);
        g_key_dtor[i] = dtor; /* set before the key can be seen as live */
        if (__sync_bool_compare_and_swap(&g_keys_used, used, used | (1u << i))) {
            *k = (pthread_key_t)i;
            return 0;
        }
    }
}

int pthread_key_delete(pthread_key_t k) {
    if (k >= 32 || !(g_keys_used & (1u << k))) return EINVAL;
    g_key_dtor[k] = 0;
    __sync_fetch_and_and(&g_keys_used, ~(1u << k));
    return 0;
}

void* pthread_getspecific(pthread_key_t k) {
    struct __mos_thread* t = pthread_self();
    return t && k < 32 ? t->specific[k] : 0;
}

int pthread_setspecific(pthread_key_t k, const void* v) {
    struct __mos_thread* t = pthread_self();
    if (!t || k >= 32 || !(g_keys_used & (1u << k))) return EINVAL;
    t->specific[k] = (void*)v;
    return 0;
}

/* Run the key destructors of an exiting thread: a destructor may set values again, so
 * repeat up to PTHREAD_DESTRUCTOR_ITERATIONS (4) rounds, as POSIX allows. */
static void run_key_destructors(struct __mos_thread* t) {
    for (int round = 0; round < 4; round++) {
        int any = 0;
        for (int k = 0; k < 32; k++) {
            void* v = t->specific[k];
            void (*d)(void*) = g_key_dtor[k];
            if (!v) continue;
            t->specific[k] = 0;
            if (d && (g_keys_used & (1u << k))) {
                d(v);
                any = 1;
            }
        }
        if (!any) return;
    }
}

/* ---- semaphores */
int sem_init(sem_t* s, int pshared, unsigned v) { (void)pshared; s->value = (int)v; return 0; }
int sem_destroy(sem_t* s) { (void)s; return 0; }
int sem_trywait(sem_t* s) {
    int v = s->value;
    while (v > 0) {
        if (__sync_bool_compare_and_swap(&s->value, v, v - 1)) return 0;
        v = s->value;
    }
    errno = EAGAIN;
    return -1;
}
int sem_wait(sem_t* s) {
    for (;;) {
        int v = s->value;
        if (v > 0) {
            if (__sync_bool_compare_and_swap(&s->value, v, v - 1)) return 0;
            continue;
        }
        mos_futex_wait(&s->value, v, 0);
    }
}
int sem_post(sem_t* s) {
    __sync_fetch_and_add(&s->value, 1);
    mos_futex_wake(&s->value, 1);
    return 0;
}

/* ---- readers-writer locks, on a mutex and a condition variable */
int pthread_rwlock_init(pthread_rwlock_t* l, const pthread_rwlockattr_t* a) {
    (void)a;
    pthread_rwlock_t init = PTHREAD_RWLOCK_INITIALIZER;
    *l = init;
    return 0;
}
int pthread_rwlock_destroy(pthread_rwlock_t* l) { return l->state ? EBUSY : 0; }

static int rwlock_rd(pthread_rwlock_t* l, int try) {
    pthread_mutex_lock(&l->lock);
    while (l->state < 0 || l->writers_waiting) {
        if (try) { pthread_mutex_unlock(&l->lock); return EBUSY; }
        pthread_cond_wait(&l->cond, &l->lock);
    }
    l->state++;
    pthread_mutex_unlock(&l->lock);
    return 0;
}
static int rwlock_wr(pthread_rwlock_t* l, int try) {
    pthread_mutex_lock(&l->lock);
    if (l->state && try) { pthread_mutex_unlock(&l->lock); return EBUSY; }
    l->writers_waiting++;
    while (l->state) pthread_cond_wait(&l->cond, &l->lock);
    l->writers_waiting--;
    l->state = -1;
    pthread_mutex_unlock(&l->lock);
    return 0;
}
int pthread_rwlock_rdlock(pthread_rwlock_t* l) { return rwlock_rd(l, 0); }
int pthread_rwlock_tryrdlock(pthread_rwlock_t* l) { return rwlock_rd(l, 1); }
int pthread_rwlock_wrlock(pthread_rwlock_t* l) { return rwlock_wr(l, 0); }
int pthread_rwlock_trywrlock(pthread_rwlock_t* l) { return rwlock_wr(l, 1); }
int pthread_rwlock_unlock(pthread_rwlock_t* l) {
    pthread_mutex_lock(&l->lock);
    if (l->state < 0) l->state = 0;
    else if (l->state > 0) l->state--;
    if (!l->state) pthread_cond_broadcast(&l->cond);
    pthread_mutex_unlock(&l->lock);
    return 0;
}

int pthread_cancel(pthread_t t) { (void)t; return ENOSYS; }
