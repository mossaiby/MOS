# MOS Kernel

A modular monolithic kernel in C++20 (no exceptions/RTTI), running at
`0xFFFFFFFF80100000`. Source: `kernel/`.

## Initialisation order

`kmain` (core/main.cpp): copy boot info → global constructors → PMM → VMM →
heap → IDT → per-CPU GDT/TSS/GS → framebuffer console → ACPI → PIC off →
LAPIC → IOAPIC → APIC timer → `sti` → (test mode: "early" kernel tests) →
`kernel_main_late` (core/init.cpp): scheduler → processes → syscalls →
console TTY → SMP bring-up → `kinit` thread: RTC → ATA → mount MOSFS root →
devfs → PCI → PS/2 → USB → GUI → network → `/bin/init` (or the "late" tests).

## Virtual memory layout

| Range | Use |
|---|---|
| `0x0000000000400000` | user program image (ELF `ET_EXEC`, `ET_DYN` loaded at 4 MiB) |
| `0x0000100000000000` | user `mmap` area (and window surfaces) |
| `0x0000600000000000` | user thread stacks |
| `0x00007FFFFFFFE000` (top) | main user stack, grows down on demand (8 MiB max) |
| `0xFFFF800000000000` | direct map of all physical memory (2 MiB pages; device memory in 3–4 GiB uncached) |
| `0xFFFFC00000000000` | kernel heap (starts at a random 2 MiB-aligned offset below 8 TiB) |
| `0xFFFFD00000000000` | MMIO mappings above the direct map (random offset below 4 TiB) |
| `0xFFFFDA0000000000` | window surfaces (kernel view) |
| `0xFFFFE00000000000` | kernel stacks (random offset below 16 TiB; guard page below each; a freed stack's range is reused once every CPU's TLB has been flushed, `kernel/mm/kstack.cpp`) |
| `0xFFFFFFFF80000000` | kernel image (first GiB, 2 MiB pages) |

PML4 entries 256–511 are created once at boot and shared by every address
space, so kernel mappings never need to be synchronised between processes.

## Memory management (`kernel/mm`)

- **PMM**: one bit per 4 KiB frame, next-fit search, contiguous allocations
  for DMA, double-free detection, and a 16-bit share count per frame
  (`page_ref`, `page_owners`; `free_page` drops one owner).
  All RAM the firmware reports as usable is managed. General allocations come from above
  4 GiB first; `alloc_pages_low` serves devices with 32-bit DMA. `pmm_add_region` returns
  boot-time reservations such as an unused RAM disk.
- **VMM**: 4-level paging; map/unmap/translate; user ranges; address-space
  creation, destruction (frees all owned user frames and page tables) and
  copy-on-write clone. NX and write-protect (CR0.WP) enabled.
- **Copy-on-write** (`fork`): `clone_address_space` shares every user frame,
  clearing the write bit and setting the software `PTE_COW` bit in both spaces;
  the parent's TLB is flushed (all CPUs if it has other threads). A write fault
  on a COW page (from user mode, or from the kernel through `copy_to_user`,
  which also checks for COW) copies the frame, or just restores write access
  when the faulting space is the last owner. `PTE_SHARED` marks mappings the
  space does not own (GUI window surfaces): they are neither inherited nor freed.
- **Heap**: boundary-tag allocator with explicit free list and coalescing in a
  dedicated VA region growing page by page; aligned allocations; magic
  numbers detect invalid frees, double frees and overflows; `heap_check()`
  walks the whole heap; debug builds poison freed memory. `new`/`delete` map to it.

## Interrupts (`kernel/arch/x86_64`)

256 assembly stubs build an `InterruptFrame`; `interrupt_dispatch` routes
exceptions (user faults raise SIGSEGV/SIGFPE/SIGILL/SIGTRAP/SIGBUS; kernel
faults print registers and a frame-pointer backtrace and panic), IRQs
(EOI sent before the handler so handlers may switch threads) and IPIs.
Vectors: ISA IRQ n → 0x20+n through the IOAPIC (honouring ACPI overrides),
PCI 0x30+, `int 0x80` syscall gate, LAPIC timer 0xF0, TLB-shootdown IPI 0xF3.
Double fault and NMI run on IST stacks.

## SMP

ACPI MADT lists the CPUs; APs start with INIT-SIPI-SIPI through a real-mode
trampoline at 0x8000 that switches to long mode with a temporary identity
map, then loads the shared kernel page tables. Each CPU has its own GDT,
TSS, IST stacks, GS-based `arch::Cpu`, LAPIC timer (1 kHz) and idle thread.
TLB shootdown flushes all CPUs (toggle CR4.PGE) when kernel mappings are removed.

## Scheduling (`kernel/sched`)

Per-CPU run queues, each with four strict priority levels (round robin,
10 ms slices within a level).

- **Placement**: a thread that becomes ready goes to its last CPU (warm
  caches) unless another CPU it may use has a lower load (queued + running).
  The target CPU is woken with a reschedule IPI if it is idle or running
  lower-priority work.
- **Picking**: a CPU first takes higher-priority work queued on any CPU (so
  priorities stay strict machine-wide), then its own queue, and when that is
  empty steals from the busiest CPU.
- **Balancing**: every 50 ticks each CPU pulls one thread from a CPU with at
  least two more queued threads.
- **Affinity**: per-thread CPU mask (`sched::set_affinity`, syscalls
  `SYS_SET_AFFINITY`/`SYS_GET_AFFINITY`, `SYS_GETCPU`); changing it moves a
  queued or running thread immediately.
- **Idle**: the idle loop checks its queue with interrupts disabled and halts
  with `sti; hlt`, so work queued by an interrupt handler is picked up at once.

**Locking**: each run queue has its own lock, so CPUs pick, preempt and
switch threads without touching a shared lock. The global scheduler lock is
left for wait queues, the sleep list, the thread list and the transitions to
blocked, sleeping and dead. The order is global lock before a run-queue lock;
a CPU holds at most its own run-queue lock and only tries (never waits for)
another CPU's when it steals or balances. A CPU switches with its own
run-queue lock held, and the next thread releases it (`finish_switch`). A
thread's `on_cpu` flag stays set until its context is saved, and no other CPU
takes a thread whose flag is set, so a thread woken or preempted onto another
queue never runs on two CPUs at once. The timer tick takes the global lock
only when a sleeper or a process timer is due. Sleeping
(sorted timer list), wait queues with timeouts, kernel mutex / semaphore /
condition variable (with timed wait), futexes for user space, a reaper thread
that frees dead threads' stacks. FPU/SSE state is saved with `fxsave` for user
threads; the kernel itself is compiled without SSE.

## Hardening

- **KASLR**: the kernel runs at a random 2 MiB-aligned address chosen at every
  boot. It is linked with `--emit-relocs`; `tools/kaslr_relocs.py` keeps
  the absolute relocations that point into the image (x86_64 `R_X86_64_64` and
  `R_X86_64_32S`, AArch64 `R_AARCH64_ABS64`) and stores their offsets in the
  image's `.kaslr` section, which the link sizes to fit: the kernel is linked
  twice, the first time with a 4 KiB section that `kaslr_relocs.py --size`
  measures. Before anything else runs, the entry code adds the
  slide to each of those words and moves to the new address. On x86_64
  (`entry.asm`) the image moves into the top GiB (about 500 slots; entropy from
  RDRAND when the CPU has it, mixed with the TSC), and the loaders' window at
  the link address becomes no-execute. On AArch64 (`boot.S`) it moves within its
  GiB (502 slots; RNDR when present, mixed with the counter). The log line
  `[kaslr] kernel at ... (slide ...)` gives the address; panic backtraces print
  link addresses, so `addr2line -e kernel.elf` works unchanged. About nine bits
  of entropy for the image: this hides the kernel from guessing, not from a
  kernel address leak. The heap, MMIO and stack areas get their own random
  2 MiB-aligned offsets (`kernel/mm/regions.cpp`, about 22, 21 and 23 bits;
  `[kaslr] heap at ..., mmio at ..., stacks at ...`), so a leaked image address
  does not give them away. They stay at their bases when the image is not
  randomized. The direct map is not randomized.

- **SMEP** (CR4.20) and **SMAP** (CR4.21) are enabled on every CPU that has
  them. All kernel accesses to user memory go through `copy_from_user`,
  `copy_to_user`, `strncpy_from_user`, `user_memcpy` and `user_read_u32`,
  which bracket the access with `stac`/`clac`. RFLAGS.AC is cleared on every
  kernel entry (`FMASK` for SYSCALL, `clac` in the interrupt stub). A
  violation panics with a message naming the address and instruction. The
  kernel test `smep_smap_enforced` proves enforcement with a fault-recovery
  probe: a read of a user page without `stac` faults, with `stac` succeeds,
  and executing a user page faults.
- **ASLR**: every exec gets a random stack top (up to 1 GiB below the
  default, 18 bits), mmap base (28 bits of pages) and thread-stack base
  (24 bits). The randomness comes from `kern::random64`: RDRAND when
  available, otherwise a TSC-seeded mixer (also `SYS_GETRANDOM`). `fork` keeps
  the parent's layout. Programs are static ET_EXEC images, so the code itself
  is not randomised (that needs position-independent executables).

## Processes and system calls (`kernel/proc`, `kernel/syscall`)

A process owns an address space, threads, 64 file descriptors and a working
directory. `spawn` loads an ELF64 image from MOSFS, builds
`argc/argv/envp/auxv` on the user stack (auxv carries the program headers for
TLS), and inherits or redirects stdin/stdout/stderr. Exit closes descriptors,
destroys windows and the address space, re-parents children, wakes
`waitpid` and sends SIGCHLD to the parent. SIGKILL marks the process; threads
exit at the next syscall return or timer tick in user mode.

**fork** duplicates the calling process: copy-on-write address space, all file
descriptors (shared open-file objects), working directory, signal dispositions
and the calling thread's signal mask; pending signals, windows and other threads
are not inherited. The child's single thread resumes from a copy of the
caller's system-call frame with RAX = 0, with the caller's FPU state and FS base.

**execve** builds the new image in a fresh address space first, so a failure
(missing file, bad ELF, E2BIG) returns to the old program unchanged. Then it
destroys the process's windows and old address space, resets caught signals
to the default (ignored ones stay ignored), clears FS base and FPU state and
rewrites the system-call frame to enter the new program. File descriptors are
kept unless marked close-on-exec (`O_CLOEXEC`, `pipe2`, `SOCK_CLOEXEC`,
`fcntl(F_SETFD)`). Any thread may exec. Once the new image is loaded the caller
makes the process single-threaded: every other thread gets `exit_requested` (the
same checkpoints that end a killed process end it: return to user mode, the timer
tick, interruptible sleeps, which are woken) and the caller waits on the process's
`exec_wq` until it is the only live thread; then the old image is torn down. Unjoined
threads are detached so nothing waits for them. A second exec racing the first, or a
kill meanwhile, makes the later call fail with EINTR, before anything was changed.

Wait status uses the POSIX layout: `(code & 0xff) << 8` for a normal exit,
the signal number for a process terminated by a signal, `(sig << 8) | 0x7f` for
a stopped child (WUNTRACED) and 0xffff for a continued one (WCONTINUED).

### Signals (`kernel/proc/signal.cpp`)

- Linux numbering, 31 standard signals and 33 real-time ones; one pending set per process
  (standard signals are not queued, last siginfo wins), a blocked mask per thread, dispositions per process.
- Generation: `kill(pid, sig)` (sig 0 probes), CPU exceptions (synchronous,
  delivered to the faulting thread; terminate if blocked or not caught), ^C, ^Z and
  ^\\ on a terminal (SIGINT, SIGTSTP, SIGQUIT to the foreground process group),
  SIGCHLD when a child exits, stops or continues, `alarm`/`setitimer`, SIGPIPE
  on writing to a pipe without readers. Ignored signals are discarded at
  generation. SIGKILL and SIGSTOP cannot be caught or blocked.
- Generation interrupts one thread that does not block the signal: blocking
  calls (pipe/TTY/socket reads, waitpid, sleep, futex, GUI events, sigsuspend)
  return EINTR. The dispatcher then restarts the call by moving the user's rip back
  onto the system-call instruction: always when no handler ran (the process was stopped
  and continued), and for reads, writes, waits and socket calls when the handler has
  SA_RESTART. Timed calls keep their original deadline across a restart. Sleeps, `poll`
  and `sigsuspend` report EINTR after any handler.
- Delivery happens on every return to user mode (end of a system call, and
  after interrupts/exceptions taken in user mode, so a busy thread sees a signal
  within one timer tick). Default actions: terminate (exit code 128+sig), stop
  (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU) or ignore (SIGCHLD, SIGURG, SIGWINCH, SIGCONT).
- Handler frame: below the red zone the kernel pushes a `mos_ucontext`
  (general registers, rip/rflags/rsp, old mask, FXSAVE image, siginfo) and the
  restorer address, then enters `handler(sig, &info, &uc)` with a clean FPU
  state and the action's mask plus the signal blocked (unless SA_NODEFER).
  The libc restorer issues `SYS_SIGRETURN`, which validates and restores the
  context (canonical rip/rsp, user selectors, sanitised RFLAGS and MXCSR).
- Alternate signal stack: `sigaltstack` (at least `MINSIGSTKSZ` = 2048 bytes, within the
  user half) is per thread, inherited by `fork` and cleared by `exec`. A handler installed with
  `SA_ONSTACK` gets its frame at the top of that stack unless the thread is already running on
  it (nested signals continue below the current stack pointer), so a stack-overflow SIGSEGV can
  still be handled. Changing the stack while on it gives `EPERM`; `ss_flags` reports `SS_ONSTACK`
  or `SS_DISABLE`.
- Real-time signals 32..64 (`SIGRTMIN`..`SIGRTMAX`): `record_locked` appends each one to the
  process's queue (`Process::rtq`, at most `MOS_SIGQUEUE_MAX` = 64 entries, each a full
  `mos_siginfo`); the pending bit stays set while an entry remains, and `take_locked` hands out
  the oldest. Standard signals keep one siginfo each. `SYS_SIGQUEUE` sends a value (`SI_QUEUE`,
  `si_value`) and fails with EAGAIN on a full queue. `SYS_SIGTIMEDWAIT` takes a pending signal of
  a set without running a handler; while it waits, `Thread::sig_wait_set` makes generation pick
  that thread even though it blocks the signal. Its deadline survives restarts; a timeout gives
  EAGAIN. Ignoring a signal drops its queue.
- Not implemented: ITIMER_VIRTUAL/ITIMER_PROF.

### ptrace (`kernel/proc/ptrace.cpp`)
- A process has at most one tracer (`Process::tracer`, set by `PTRACE_TRACEME` or
  `PTRACE_ATTACH`). A trace stop is process-wide state: the stopping thread records the signal,
  its siginfo and its interrupt frame (`trace_thread`, `trace_frame`), sets `report_trace`, wakes
  the tracer's `child_wq` (and sends `SIGCHLD` unless `SA_NOCLDSTOP`) and sleeps on `stop_wq`.
  The other threads park in `deliver_signals` until it resumes, so registers and memory hold
  still. The tracer's resume sets `trace_resume_sig`: 0 swallows the signal, anything else is
  delivered in its place.
- Stops: every dequeued signal of a traced process (`deliver_signals`), faults (`user_fault` calls
  `trace_fault` first), breakpoints and single steps (SIGTRAP), and a successful exec (the thread's
  `trace_exec` flag makes the system call return path stop with SIGTRAP before the first user
  instruction).
- Single-step: `frame_set_step` sets x86 `RFLAGS.TF` or AArch64 `SPSR.SS`; on AArch64 the EL0
  return path copies `SPSR.SS` into `MDSCR_EL1.SS`, and the OS lock is cleared at boot so software
  step exceptions (EC 0x32) are taken. `SYSCALL` masks TF, so a step over a system call is
  completed by the dispatcher (`trace_syscall_exit`). The `int3` gate is DPL 3.
- Memory: `PEEKDATA`/`POKEDATA` walk the tracee's page tables (`access_memory`); a write first
  gives the tracee a private copy of a page that is shared (copy-on-write after fork, code shared
  with other processes), with `unshare_page`, a TLB shootdown and an instruction-cache sync, so a
  breakpoint never reaches another process. Shared mappings are refused. The tracee's exit and
  exec wait for an access in progress (`trace_access`).
- `waitpid` reports tracees as well as children (without `WUNTRACED`); a tracee that is not the
  tracer's child is reported once when it exits (`report_trace_exit`) and reaped by its parent.
  When a tracer exits its tracees are detached and resumed. Attaching needs the same uid and gid
  and no permitted capability the tracer lacks, or `CAP_SYS_PTRACE`; a process traced by a tracer
  without `CAP_SYS_PTRACE` ignores setuid and setgid bits at exec.

### Job control and timers (`kernel/proc/jobs.cpp`, `kernel/drivers/console.cpp`)

- Every process has a process group and a session, inherited by fork and spawn.
  `setpgid`, `setsid`, `kill(-pgid)` and `waitpid(-pgid)` follow POSIX. `SYS_SPAWN` can
  place the child into a group and hand that group the terminal before it runs, so a
  shell needs no fork and there is no start-up race.
- A stopped process has `Process::stopped` set; its threads leave their blocking calls and
  park on the way back to user mode until SIGCONT or SIGKILL. An orphaned group (no
  parent in the same session outside it) ignores the terminal stop signals.
- A terminal belongs to one session and has a foreground group. A read from a background
  group sends it SIGTTIN; changing the terminal's mode or foreground group sends SIGTTOU;
  background output is allowed. When the session leader exits, the foreground group and
  stopped jobs get SIGHUP and SIGCONT; closing a pty's master also sends SIGHUP to the leader.
- ITIMER_REAL has 1 ms resolution. The CPU 0 tick compares one global "next expiry" and
  scans the process list only when it is due.

### poll

`FileOps::poll` returns the ready bits of a descriptor (regular files have none and are
always ready). All waiters share one queue with a generation counter: anything that can
make a descriptor ready calls `fs::poll_notify`, and each waiter rescans its set. The
counter is read before the scan, so no change is lost. `select` is built on `poll` in libc.

### epoll (`kernel/fs/epoll.cpp`)

`epoll_create1`, `epoll_ctl` and `epoll_wait` keep an interest list (up to 1024
descriptors) and wait on the same generation counter as `poll`. Level-triggered by
default; `EPOLLONESHOT` disarms an entry after one report until `EPOLL_CTL_MOD`;
`EPOLLET` reports an entry once per wake-up of its object, as on Linux: pipes, terminals
and TCP, UDP and Unix sockets count their wake-ups (`FileOps::poll_seq`: new data, a
connection, room to write, a hang-up), so a second arrival is reported although the
descriptor never stopped being readable; other files report a ready bit they did not show
at the previous report. An epoll descriptor is itself pollable, but adding one
epoll set to another is refused (`EINVAL`). An entry is dropped when its descriptor is
closed or now refers to another file.

### /proc (`kernel/fs/procfs.cpp`)

Text files generated when opened, so a reader sees one snapshot however it splits its
reads: `meminfo`, `cpuinfo`, `uptime`, `version`, `mounts`, `stat`, and per process
`/proc/<pid>/status` and `maps`; `/proc/self` is the caller's directory.

### File-backed mmap (`kernel/proc/filemap.cpp`)

`MAP_PRIVATE` mappings are private copies, made from the file's current contents.
Writable `MAP_SHARED` mappings remember their file; `msync`, `munmap`, `exec` and process
exit write the pages the CPU marked dirty back to it (a `fork` child gets its own list
and writes back what it changes).

### Page cache for shared mappings (`kernel/fs/pcache.cpp`)

`MAP_SHARED` file pages come from a page cache keyed by (volume, inode, page): every
mapping of a page, in any process, maps the same frame, so stores are seen at once.
Such entries carry `PTE_PCACHE` (x86 bit 11, AArch64 software bit 59): `fork` shares
them as they are instead of copy-on-write, `mprotect` toggles them like shared pages,
and unmapping drops one reference. `read` and `write` stay coherent with the cache:
MOSFS and the FAT/ext/NTFS layer call `pcache_write` after a write (the cached pages
take the new bytes), `pcache_read` after a read (cached pages, which may hold stores not
yet written back, replace what the disk returned) and `pcache_truncate` (bytes past the
new end become zeros). A fill reads the page with no lock held and is retried if the file
was written or truncated meanwhile (a per-file generation count). A page no mapping
holds any more is clean (`munmap`, `exec` and exit write it back first) and stays
cached, so mapping the file again finds it. It goes when memory runs short
(`pcache_shrink`, called by `kpaged` below its low watermark and by the OOM path before
it writes anything to swap: a clock sweep over the hash buckets, a page used since the
hand last passed getting another round), when more than an eighth of memory is cached
unmapped (`pcache_prune`, after each unmap), and when its file loses a name or its last
open goes after that (`pcache_forget`, from unlink and rename in MOSFS and the
FAT/ext/NTFS layer), since the inode number may then be reused. `/proc/meminfo` shows
the cache as `FileShared` and the unmapped part of it as `FileCached`. `MAP_SHARED |
MAP_ANONYMOUS` memory is marked the same way, so it is shared with `fork` children.

### Demand paging, mprotect and madvise (`kernel/proc/vma.cpp`)

`mmap` records a region (`Vma`: range, protection, file and offset) in a per-process
list and maps nothing. The first touch of a page faults; `vma_fault` takes a zeroed
frame, reads the file page into it with no lock held, and maps it only if the region
list did not change meanwhile (`vma_gen`), so two threads touching one page get one
frame and a racing `munmap` wins. `MAP_POPULATE` and `madvise(MADV_WILLNEED)` fault the
range in at once; `MADV_DONTNEED` writes back shared pages and unmaps the range, so
it is filled again on the next touch. The advice `MADV_SEQUENTIAL` and `MADV_RANDOM` is
kept per region (`Vma::advice`, split and joined like the protection): a fault on a file
page of a sequential region also fills the next 31 pages (`fault_ahead`, only while more
than 4 MiB above the user reserve is free, never calling the OOM killer), and a random
region's reads set `Thread::no_readahead`, which the MOSFS read-ahead hook obeys. `fork` copies the list (and the present pages
copy-on-write); `exec` and exit free it.

`mprotect` splits regions at the range ends, sets their protection and joins neighbours
that continue each other with equal protection, then rewrites
the present pages: a page without write access becomes copy-on-write, and the fault
handler refuses the write when its region is read-only (`resolve_cow` checks the
region), so a page shared with a `fork` child stays private; `PROT_NONE` pages lose
user access (on AArch64 they stay non-global). Making a page executable synchronises
the instruction cache on AArch64. Lock order: `vma_lock`, then the address space lock.

`/proc/<pid>/maps` shows each region as `start-end perms pages [mmap] / [mmap file]
N present` along with the program image and stack.

### Out of memory

The physical allocator keeps a reserve for the kernel (1/64 of memory, 1–16 MiB) that
user page allocations may not take. When a page fault (demand paging, copy-on-write)
cannot get a frame, the OOM killer kills the process with the most user pages (never
init), waits for its memory to come back and retries the fault; if the faulting
process is the largest, it is the one killed. The kill is logged (`[oom]` in the kernel
log). System calls that undo everything they did when they fail (`fork`, `execve`, `spawn`,
`thread_create`, `mmap`, `pipe`, `pipe2`, `shm_create`, `socket`, `socketpair`,
`epoll_create`) and fail with `ENOMEM` while memory is in fact short are run again by
`syscall_dispatch` after `oom_recover(p, want)` has freed `want` pages above the reserve
(1, 2, 4 and 8 MiB in four tries): cached pages, swap, then the OOM killer, as for a fault.
`/proc/meminfo` counts the reruns (`SyscallRetries`) and the kills (`OomKills`). A process that
was killed but has not yet released its memory is waited for instead of choosing a
second victim.

### Swap (`kernel/proc/swap.cpp`)

Up to 8 swap areas can be on (`Area`): a partition (MBR type 0x82, `MOSSWAP1` in its
first page, slot *s* at sector 8*s*) or a swap file on MOSFS. For a file, `swapon` calls
the `swap_file` file operation, which maps every page of the file to the volume's device
(`mosfs_bmap`; a hole fails with `EINVAL`), merges the runs into extents, flushes and
forgets the file's cached blocks and marks the inode: from then on `open`, `unlink`,
`rename` and `truncate` of it fail with `ETXTBSY`, and `slot_io` reads and writes the
device directly (a binary search over the extents). A global slot is the area index
shifted by 20 plus the slot in the area. `slot_alloc` takes a free slot of the area of
highest priority that has room and is not being turned off, round robin among areas of
equal priority; `swapon` without `-p` gives -1, -2 and so on. `swapoff` of one area marks
it draining and reads back only the entries of that area. With swap on, the OOM path
first asks `swap_reclaim` for pages: it walks the processes
round-robin (not zombies, not traced ones) and writes out user pages in batches of 32,
skipping shared file mappings (`vma_swappable_locked`). The first pass clears accessed
bits and takes only pages not used since; the second takes any. A page out replaces
the PTE with a swap entry (not present, bit 52, the slot in bits 12-51, and the user,
write, NX and copy-on-write flags kept), shoots down the TLB, writes the batch and frees
the frames. A fault on a swap entry (also from `user_range_ok` and the `vma_fault`
path) reads the slot into a new frame and maps it back. `fork` copies swap entries and
counts the slot twice (16-bit counts under `g_slot_lock`); unmapping or exit drops the
count. `g_reclaim` serialises reclaim and `swapoff`; exit and `exec` call
`swap_barrier` before the address space is destroyed. The OOM victim's score adds its
swapped pages. `SYS_SWAPCTL` turns areas on and off, formats a partition, reports usage
(`MOS_SWAP_INFO` in all, `MOS_SWAP_LIST` per area, `/proc/swaps`, `/proc/meminfo`:
`SwapTotal`, `SwapFree`) and writes out a process on request (for the tests).

`kpaged`, a kernel thread started before `/bin/init`, wakes every 100 ms. With free
memory under the low watermark (the user reserve plus 1/128 of memory, at least 256
pages) it first drops unmapped page-cache pages (`pcache_shrink`) and then, with swap
on, calls `swap_reclaim` for enough pages to reach the high watermark (one more step);
when nothing could be written out it waits a second. Once a second it also writes back
dirty `MAP_SHARED` pages (`filemap_writeback`). A page's age starts when a pass first
sees its dirty bit (kept in the page cache, `pcache_dirty_since`); pages dirty for 5 s
are written, and when more pages than the dirty limit (1/64 of memory, at least 4 MiB)
are still waiting, all of them are written in the same pass (`Dirty`, `DirtyLimit` and `DirtyLimitHits`
in `/proc/meminfo`). Mappings of files without a page cache have no age and are
written in every pass. The write-back runs under
`g_reclaim`, so a process it found cannot finish exiting, and with a TLB shootdown
after clearing the dirty bits, since the process may be running on another CPU.
`background_stop` (at shutdown, under `g_reclaim`) ends both before the file systems
are flushed.

### Power (`kernel/arch/x86_64/acpi.cpp`)

`poweroff` (root or `wheel`) flushes the file systems and disks and enters S5 with the
sleep type from the DSDT's `_S5` package. `reboot` does the same flushing, then tries
the FADT reset register, the 8042 reset line, port 0xCF9 and finally a triple fault.
The power button is handled when the FADT describes a fixed-feature button: MOS turns
on ACPI mode through `SMI_CMD` if the firmware has not (only under a hypervisor; on
real hardware legacy mode is left alone), masks all general-purpose events (there is
no AML interpreter to answer them), enables only the button and routes the SCI. A press
sends SIGTERM to every process, gives them up to two seconds, then powers off.
Sleep states, lid, battery and thermal events need AML and are not supported.

System call ABI (stable, see `include/mos/syscall.h`): `syscall` with RAX =
number, arguments in RDI, RSI, RDX, R10, R8, R9; result in RAX, negative
`MOS_E*` on error. The entry stub builds the same frame as interrupts and
returns with `iretq`, so system calls can block and switch threads.
All user pointers are validated page by page (present, user, writable)
before use and accessed only through the SMAP-aware helpers; strings are
copied with explicit limits.

### Users and permissions (`kernel/proc/cred.cpp`, `kernel/fs/mosfs_vfs.cpp`)

- Every process has real, effective and saved user and group ids, up to 16
  supplementary groups, a umask and capability sets (`proc::Cred`). Processes
  inherit them on spawn and fork; kernel threads and kernel-started processes
  are root with every capability.
- Capabilities (`MOS_CAP_*`, Linux numbering; `SYS_CAPCTL`, caps(8)): every
  privilege check asks `proc::capable(cred, cap)` of the effective set, never
  `euid == 0`. execve: with real or effective uid 0 (or a setuid-root image)
  permitted = bounding and, with effective uid 0, effective = permitted; other
  programs keep permitted & inheritable & bounding. A uid change that leaves
  no id 0 clears permitted and effective unless keepcaps (cleared by execve);
  effective uid 0 -> non-zero clears effective, back to 0 restores it from
  permitted. `access()` counts DAC capabilities only for real uid 0 (from the
  permitted set). Binding a TCP or UDP port below 1024 needs
  `CAP_NET_BIND_SERVICE` (`EACCES`). `/proc/PID/status` shows `CapInh`,
  `CapPrm`, `CapEff`, `CapBnd`.
- `setuid`/`setgid`: with `CAP_SETUID` (`CAP_SETGID`) all three ids change;
  others may switch the effective id between the real and saved ids.
  `setgroups` needs `CAP_SETGID`. Executing a file
  with the setuid (setgid) bit sets the effective and saved user (group) id to
  the file's owner (group).
- File access (MOSFS): owner/group/other `rwx` bits against the effective ids;
  `CAP_DAC_OVERRIDE` passes read/write checks and may execute files with any
  `x` bit, `CAP_DAC_READ_SEARCH` passes reads and directory searches. Every
  directory on a path needs search (`x`) permission; creating, deleting or
  renaming needs write + search on the parent; the sticky bit (`/tmp` is 1777)
  lets only the entry's owner, the directory's owner or `CAP_FOWNER` delete or rename;
  new files get the effective ids and `mode & ~umask`. Program loading needs
  execute (not read) permission. `chmod`: owner or `CAP_FOWNER`; `chown`:
  `CAP_CHOWN` (the owner may only change the group to one of its own; this
  clears setuid/setgid).
  `access()` uses the real ids. Devices in `/dev` are open to everybody.
- Privileged operations: framebuffer/input/process-watch hand-over, display
  modes and swap need `CAP_SYS_ADMIN`, network configuration `CAP_NET_ADMIN`;
  `poweroff` needs `CAP_SYS_BOOT` or group `wheel` (gid 10); signals need
  `CAP_KILL` or a matching real/effective vs real/saved uid.

## Devices and drivers

| Driver | File | Notes |
|---|---|---|
| 16550 UART | drivers/serial.cpp | kernel log, console input (IRQ 4) |
| Console / PTY | drivers/console.cpp | TTY line discipline (cooked/raw, echo, ^C to foreground pid) |
| CMOS RTC | drivers/rtc.cpp | wall-clock time |
| ATA PIO | drivers/ata.cpp | LBA28/48, polling, flush cache |
| Block layer | drivers/block.cpp | MBR partitions as block devices |
| PS/2 | drivers/ps2.cpp | scan set 1 keyboard, IntelliMouse wheel |
| USB UHCI | drivers/usb_uhci.cpp | root-hub ports, HID boot keyboard/mouse, QEMU tablet |
| PCI | drivers/pci.cpp | config mechanism #1, BARs, bus mastering |
| e1000 | drivers/e1000.cpp | 82540EM legacy descriptors, IRQ + polling fallback |
| Framebuffer | gui/fbcon.cpp, gui/gui.cpp | VBE linear framebuffer from the boot protocol |

Drivers report to device-independent layers (`dev::block`, `input`, `net::NetIf`).
See [DRIVERS.md](DRIVERS.md) for the driver model and the Linux-driver reuse strategy.
