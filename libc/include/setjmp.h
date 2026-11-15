#ifndef _SETJMP_H
#define _SETJMP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef unsigned long jmp_buf[8];
int setjmp(jmp_buf env) __attribute__((returns_twice));
void longjmp(jmp_buf env, int val) __attribute__((noreturn));

/* sigsetjmp saves the signal mask when savemask != 0; siglongjmp restores it. */
typedef struct {
    jmp_buf __jb;
    int __saved;
    uint64_t __mask;
} sigjmp_buf[1];
int sigprocmask(int how, const uint64_t* set, uint64_t* old);
#define sigsetjmp(env, savemask)                                                      \
    ((env)->__saved = (savemask),                                                     \
     (env)->__saved ? (void)sigprocmask(0 /* SIG_BLOCK */, 0, &(env)->__mask) : (void)0, \
     setjmp((env)->__jb))
void siglongjmp(sigjmp_buf env, int val) __attribute__((noreturn));
#ifdef __cplusplus
}
#endif
#endif
