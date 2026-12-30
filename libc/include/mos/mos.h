/* MOS-specific user API (process control, system information). */
#ifndef MOS_MOS_H
#define MOS_MOS_H
#include <mos/syscall.h>
#include <sys/types.h>
#include <mos/net.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Start a program. stdio_fds: {in, out, err} of the caller to pass, or NULL to inherit.
 * Returns pid or -1 (errno set). */
pid_t mos_spawn(const char* path, char* const argv[], char* const envp[], const int* stdio_fds, int flags);
/* The same with a process group: MOS_SPAWN_PGROUP puts the child into group pgid (0: a new
 * one) before it runs, MOS_SPAWN_FOREGROUND also gives that group the terminal. */
pid_t mos_spawn_group(const char* path, char* const argv[], char* const envp[], const int* stdio_fds, int flags,
                      pid_t pgid);
pid_t waitpid(pid_t pid, int* status, int flags);
pid_t wait(int* status);
int mos_get_sysinfo(mos_sysinfo* info);
int mos_proc_list(mos_procinfo* out, int max);
int mos_uname(mos_utsname* u);
long mos_uptime_ms(void);
int mos_thread_create(void (*fn)(void*), void* arg, void* stack_top); /* returns tid */
int mos_thread_join(int tid, int* code);
int mos_gettid(void);
void mos_yield(void);
int mos_sleep_ms(unsigned ms);
/* IPC (mos/ipc.h): message ports, shared memory, display hand-over. -1 + errno on error. */
#include <mos/ipc.h>
int mos_port_create(const char* name, unsigned capacity);   /* name may be NULL */
int mos_port_destroy(int port);
int mos_port_lookup(const char* name);
int mos_port_send(int port, const void* msg, unsigned len);
int mos_port_recv(int port, void* buf, unsigned cap, unsigned timeout_ms, mos_port_msg_info* info);
int mos_shm_create(unsigned long size);
void* mos_shm_map(int shm, mos_map_info* info);             /* NULL on error */
int mos_shm_unmap(void* addr);
int mos_shm_grant(int shm, int pid);
int mos_shm_release(int shm);
int mos_fb_acquire(mos_map_info* info);
/* Display driver: mode list, resolution changes, flushes and the hardware cursor (mos/ipc.h). */
int mos_display_get_info(mos_display_info* info);
/* Root. The screen's owner (the compositor) gets its new mapping in *info, the old one is gone;
   anyone else asks the owner to change it (returns 1). */
int mos_display_set_mode(unsigned w, unsigned h, mos_map_info* info);
int mos_display_flush(const mos_rect* rects, int n);
int mos_display_cursor(int op, long a, long b, long c);
int mos_display_read(uint32_t* buf, unsigned long len, uint32_t wh[2]); /* root: a screenshot, 0x00RRGGBB */
int mos_display_brightness(int level); /* the backlight, 1..100 %; -1 reads it; -1/ENODEV without one */
/* Access control lists (MOS_ACL_* in mos/syscall.h): entries, or -1 with errno (ENOTSUP off MOSFS). */
int mos_acl_get(const char* path, mos_acl_entry* out, int max);
int mos_acl_set(const char* path, const mos_acl_entry* e, int n);
/* Disk quotas (MOS_QUOTA_*, see mos/syscall.h) */
int mos_quotactl(int op, const char* path, mos_quota* q, int n);
int mos_input_attach(int port);
int mos_proc_watch(int port);
/* CPU affinity of a thread of this process (tid 0 = caller); bit n = CPU n */
int mos_set_affinity(int tid, unsigned long mask);
long mos_get_affinity(int tid); /* -1 on error, but also for a full mask of 64 CPUs: prefer the next one */
int mos_get_affinity_mask(int tid, unsigned long* mask);
int mos_futex_wait(volatile int* addr, int val, unsigned timeout_ms);
int mos_futex_wake(volatile int* addr, int count);
void* mos_mmap(size_t len, int prot);
int mos_munmap(void* p, size_t len);
int mos_ioctl(int fd, unsigned long req, unsigned long arg);
int mos_readdir(int fd, mos_dirent* out, int max);
void mos_debug_log(const char* s);
int mos_poweroff(int code);
int mos_reboot(void);
/* Swap space: op is MOS_SWAP_*; see <mos/syscall.h>. */
long mos_swapctl(int op, const void* arg, void* out);
/* capabilities (SYS_CAPCTL, MOS_CAP_*) */
int mos_capctl(int op, int pid, void* arg);
int mos_cap_get(int pid, mos_caps* out);     /* pid 0: the caller */
int mos_cap_set(const mos_caps* in);
int mos_cap_bound_drop(uint64_t mask);
int mos_cap_keep(int on);
const char* mos_cap_name(int cap);           /* "chown", ...; NULL for unused numbers */
int mos_cap_from_name(const char* name);     /* with or without "cap_", any case; -1 if unknown */
/* Kernel log ring from absolute position from; *next receives the position after the bytes. */
long mos_klog(unsigned long from, char* buf, unsigned long len, unsigned long* next);
int mos_set_tls(void* tp);
int mos_pty_open(int fds[2]);   /* fds[0] master, fds[1] slave terminal */
int mos_net_info(mos_netinfo* out);
int mos_net_config(const mos_netcfg* cfg);
/* ICMP echo: ip in network byte order; returns 0 and the round-trip time, or -1 (errno) */
int mos_ping(uint32_t ip_be, int seq, unsigned timeout_ms, unsigned* rtt_ms);
int mos_ping6(const void* addr16, int seq, unsigned timeout_ms, unsigned* rtt_ms);
int mos_net_info6(mos_netinfo6* out);

#define MOS_TTY_SET_RAW 0x5401
#define MOS_TTY_GET_RAW 0x5402
#define MOS_TTY_SET_FG  0x5403   /* tcsetpgrp */
#define MOS_TTY_GET_FG  0x5404   /* tcgetpgrp */
#define MOS_TTY_SET_CTTY 0x5405  /* session leader without a terminal: take this one */
#define MOS_TTY_GET_SID 0x5406
#define MOS_TTY_GET_WINSZ 0x5407 /* -> rows << 16 | columns (0: not known) */
#define MOS_TTY_SET_WINSZ 0x5408 /* arg: rows << 16 | columns */
#define MOS_TTY_SET_MODE 0x5409  /* arg: MOS_TTY_ICANON | MOS_TTY_ECHO | MOS_TTY_ISIG */
#define MOS_TTY_GET_MODE 0x540A
#define MOS_TTY_ICANON 1
#define MOS_TTY_ECHO   2
#define MOS_TTY_ISIG   4

extern char** environ;

#ifdef __cplusplus
}
#endif
#endif
