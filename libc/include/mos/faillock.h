/* Lock-out after failed logins (libc/src/faillock.c), used by login, su, passwd and the greeter.
 *
 * After `deny` consecutive failed password checks an account is locked for `unlock_time`
 * seconds; a successful check clears the count. Settings come from /etc/faillock.conf
 * ("deny = N", "unlock_time = S", "even_deny_root = 0|1"; defaults 5, 60 and 0: root is never
 * locked unless even_deny_root is set). The counts live in /var/lib/faillock/USER (root only). */
#ifndef _MOS_FAILLOCK_H
#define _MOS_FAILLOCK_H
#include <time.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MOS_FAILLOCK_DIR "/var/lib/faillock"
#define MOS_FAILLOCK_CONF "/etc/faillock.conf"

typedef struct {
    int deny;            /* failures that lock the account (0: never lock) */
    int unlock_time;     /* seconds; 0: until faillock --reset */
    int even_deny_root;
} mos_faillock_conf;

typedef struct {
    int failures;        /* consecutive failures */
    time_t last;         /* time of the last failure */
} mos_faillock_state;

void mos_faillock_config(mos_faillock_conf* out);
int mos_faillock_get(const char* user, mos_faillock_state* out);  /* 0, or -1 with errno */
/* Seconds the account stays locked (-1: until reset), or 0 if it may log in. */
long mos_faillock_locked(const char* user);
/* Record the result of a password check. */
void mos_faillock_record(const char* user, int success);
int mos_faillock_reset(const char* user);                         /* 0, or -1 with errno */
#ifdef __cplusplus
}
#endif
#endif
