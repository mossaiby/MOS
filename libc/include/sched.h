#ifndef _SCHED_H
#define _SCHED_H
#ifdef __cplusplus
extern "C" {
#endif
int sched_yield(void);
int sched_getcpu(void);   /* CPU the caller is running on */
#ifdef __cplusplus
}
#endif
#endif
