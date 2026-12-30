# MOS SDK and Libraries

## Toolchain decision

MOS uses the host GCC/G++ and GNU ld in freestanding mode with MOS's own
headers, start-up code, libraries and linker script, wrapped by `moscc` and
`mosc++`. Output is static ELF64 (`x86_64`), loaded at 4 MiB. A dedicated
`x86_64-mos` GCC target would only change the wrapper scripts; it is planned
but not required, because code generation for a freestanding x86-64 target is
identical.

C++ exceptions and RTTI use GCC's `libsupc++` and `libgcc_eh` archives
(compiler runtime, not the C++ standard library). Because those archives were
built against glibc, MOS libc provides a handful of ABI shims
(`libc/src/glibc_compat.c`: `_dl_find_object` for the unwinder, the
stack-protector canary at `%fs:0x28`, `__sprintf_chk`, ...).

## Layout (`make sdk`)

```
sdk/bin/      moscc, mosc++, mosinstall, mosfs
sdk/include/  C headers (libc + <mos/*.h> ABI and GUI headers)
sdk/include/c++/  MOS libc++ headers
sdk/lib/<arch>/  crt0.o, libc.a, libc++.a, libmosgui.a, mos.ld, toolchain.conf (one per `make ARCH=<arch> sdk`)
sdk/examples/ hello.c, hellocpp.cpp, fileio.c, memory.c, process.c, threads.cpp,
              tcp_client.c, udp_echo.c, Makefile (template for applications)
```

Workflow:

```bash
sdk/bin/moscc -O2 app.c -o app.mos                    # x86_64 (default)
sdk/bin/moscc --arch=aarch64 -O2 app.c -o app.mos     # or MOS_ARCH=aarch64
sdk/bin/mosinstall build/x86_64-debug/pc/mos.img app.mos        # -> /bin/app
make -C sdk/examples ARCH=aarch64                     # -> sdk/examples/aarch64/*.mos
make -C sdk/examples install IMG=../../build/x86_64-debug/pc/mos.img
```

The wrappers read `sdk/lib/<arch>/toolchain.conf`, written by `make sdk`: the compiler (GCC for
x86_64, clang for aarch64), its flags, the linker and the compiler runtime archives. The
programs, headers and ABI are the same on every architecture.

```
```

## Compiling on MOS (`tcc`)

MOS also carries a native C compiler: TinyCC (`ports/tcc`, LGPL-2.1, see
`ports/tcc/README.MOS`), built by `ports/tcc/mos.mk` for x86_64 and AArch64 against MOS libc.
It runs on MOS and writes static ELF64 executables, the same format the SDK produces:

```
tcc hello.c -o hello            # compile and link
tcc -c a.c; tcc a.o b.o -o ab   # separate compilation
tcc -o tcc2 /usr/src/tcc/tcc.c  # tcc rebuilds itself
```

The root file system holds what it needs: `/usr/include` (libc and `<mos/*.h>`), `/usr/lib`
(`crt0.o`, `libc.a`, `libmosgui.a`, empty `libm.a`/`libpthread.a` so `-lm -lpthread` link),
`/usr/lib/tcc` (tcc's headers, `libtcc1.a`) and `/usr/src/tcc`. tcc predefines `__MOS__` and
`__unix__`; there is no `-run`, bounds checking or dynamic linking. The test suite compiles
`/usr/share/tcc/tests` on every platform and rebuilds tcc with itself.

## Manual pages (`man`)

`man/manN/*.N` are plain-text pages (headings at column 0, body indented by 7, at most 79
columns, ASCII). `tools/mkman.py build` adds headers and footers and writes the `whatis` index;
the image gets them in `/usr/share/man`. Sections: 1 commands, 2 system calls (one page for the
whole table), 3 libc and libmosgui (grouped by area: `stdio`, `string`, `socket`, `pthread`,
`mosgui`, ...), 7 overviews (`mos`, `sdk`), 8 `init`.

On MOS: `man printf`, `man 2 syscall`, `man -k WORD`, `man -f NAME`, `man -w NAME`, `man -a`.
Output to a terminal goes through `$PAGER` or `/bin/more`, the new pager (Space, Enter, b, /,
n, g, G, q). `make man-check` fails when a global function of `libc.a` or `libmosgui.a`, a
program in `/bin` or a `SYS_*` call has no page; the test suite runs it on every platform.

## MOS libc (`libc/`)

| Header | Contents |
|---|---|
| stdio.h | buffered FILE streams, printf family (incl. floating point), scanf subset (incl. `%p`), getline |
| stdlib.h | malloc/calloc/realloc/free/aligned_alloc (thread-safe), strto*, qsort, bsearch, rand, env, system, exit/atexit |
| string.h, strings.h, ctype.h | full set of common functions |
| math.h | sqrt, trig, exp/log/pow, floor/ceil/round, fmod, frexp/ldexp, ... |
| unistd.h, fcntl.h, sys/stat.h, dirent.h | files, directories, pipes, cwd |
| pthread.h, semaphore.h | threads, mutexes (recursive), condvars (timed), once, TLS keys, semaphores |
| time.h | time (RTC), clock_gettime, nanosleep, gmtime/localtime, strftime |
| sys/socket.h, sys/un.h, netinet/in.h, netinet/tcp.h, arpa/inet.h, netdb.h | BSD sockets (`AF_INET`, `AF_INET6`, `AF_UNIX`, `socketpair`, `getsockopt`/`setsockopt`, `SO_PEERCRED`, `SCM_CREDENTIALS`), address conversion (IPv4 and IPv6 text forms), DNS, `getaddrinfo` |
| sys/epoll.h, sys/mman.h | `epoll_create1`/`epoll_ctl`/`epoll_wait`; `mmap` of files, `msync` |
| unistd.h, sys/wait.h | fork, execve/execv/execvp/execvpe/execl/execlp/execle, pause, wait/waitpid with POSIX status macros |
| signal.h | sigaction (SA_SIGINFO, SA_NODEFER, SA_RESETHAND), signal, kill, raise, sigprocmask, pthread_sigmask, sigpending, sigsuspend, sigset operations |
| unistd.h, sys/wait.h (jobs) | setpgid, getpgid, getpgrp, setsid, getsid, tcsetpgrp, tcgetpgrp, killpg; WUNTRACED, WCONTINUED |
| sys/ioctl.h | `ioctl`: `TIOCGWINSZ`/`TIOCSWINSZ` (`struct winsize`; a change sends `SIGWINCH` to the foreground job), `TIOCGPGRP`/`TIOCSPGRP`, `TIOCSCTTY`; other requests go to `mos_ioctl` |
| fcntl.h, poll.h, sys/select.h, sys/time.h | fcntl (F_DUPFD, F_GETFD/SETFD, F_GETFL/SETFL, record locks F_GETLK/F_SETLK/F_SETLKW with deadlock detection), lockf, dup, pipe2, O_CLOEXEC; poll, select; alarm, setitimer, getitimer (ITIMER_REAL) |
| termios.h | tcgetattr/tcsetattr (ICANON, ECHO and ISIG act; VMIN/VTIME do not), cfmakeraw, cf*speed, tcgetsid |
| regex.h | regcomp/regexec/regerror/regfree: BRE and ERE, leftmost-longest, back-references, classes, REG_ICASE/NOSUB/NEWLINE |
| getopt.h, sys/utsname.h | getopt, getopt_long, getopt_long_only (no argument permutation); uname |
| iconv.h, fenv.h | iconv between ASCII, Latin-1, UTF-8, UTF-16 and UTF-32 (//TRANSLIT, //IGNORE); the C99 floating-point environment on x86_64, aarch64 and armv7 |
| setjmp.h, errno.h, assert.h, limits.h, stdint.h, inttypes.h | setjmp/longjmp, sigsetjmp/siglongjmp |
| sched.h, sys/random.h | sched_yield, sched_getcpu; getrandom |
| pwd.h, grp.h, shadow.h, crypt.h | getpwnam/getpwuid/getpwent, getgrnam/getgrgid, getgrouplist, initgroups, setgroups, getspnam; `crypt()` with `$pbkdf2-sha256$` hashes, `mos/crypt.h`: SHA-256, HMAC-SHA256, PBKDF2 |
| unistd.h, sys/stat.h (credentials) | getuid/geteuid/getgid/getegid, setuid/setgid, getgroups, chown, access (real ids), chmod, umask, S_ISUID/S_ISGID/S_ISVTX |
| mos/mos.h | spawn, waitpid, sysinfo, process list, uname, kernel log (`mos_klog`), futex, mmap, PTY, network config, ping, CPU affinity (`mos_set_affinity`, `mos_get_affinity`), IPC: ports, shared memory, framebuffer/input hand-over (`mos/ipc.h`) |
| mos/mosgui.h | GUI client library (libmosgui) |

`__thread` TLS works (static TLS from `PT_TLS`, variant II). errno is per thread.

`mos_spawn` (create a process from a file in one call) remains the cheapest way
to start a program; `fork` + `exec*` work as on POSIX systems. `abort()` raises
SIGABRT.

**Not supported**: locales other than "C" (UTF-8), `long double` printf,
dynamic linking.

## MOS libc++ (`libcpp/`)

Supported: exceptions, RTTI, `dynamic_cast`, global constructors/destructors,
`new`/`delete`, `thread_local`; `<string>`, `<string_view>`, `<vector>`,
`<array>`, `<deque>`, `<list>`, `<map>`, `<set>`, `<unordered_map>`, `<queue>`
(queue, priority_queue), `<stack>`, `<tuple>`, `<memory>` (unique_ptr,
shared_ptr, weak_ptr), `<functional>`, `<optional>`, `<algorithm>`,
`<numeric>`, `<iterator>`, `<utility>` (with index_sequence), `<type_traits>`,
`<iostream>` (cout, cerr, clog, cin, getline, format flags and manipulators),
`<iomanip>`, `<sstream>`, `<fstream>`, `<stdexcept>`, `<thread>`, `<mutex>`,
`<condition_variable>`, `<atomic>`, `<chrono>`, `<c*>` wrappers.

Differences from ISO C++: `std::map`/`std::set` are sorted vectors (insert and
erase invalidate iterators, element type is `pair<K, V>`); iostreams are not
templates (char only, no `streambuf`, `seekg`/`tellg` or `hexfloat`, and a
`stringstream` appends what is written to the end); no `std::regex`,
`std::filesystem`, `std::format`, locales, or allocator customisation.
