// System console TTY: output goes to the kernel log sinks (serial + screen),
// input comes from the serial port and the keyboard through a line discipline.
#include "drivers/console.h"
#include "drivers/serial.h"
#include "fs/file.h"
#include "sched/sched.h"
#include "proc/process.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "mos_common.h"

namespace dev::console {

static constexpr size_t BUF = 4096;
static char g_in[BUF];          // characters ready for read()
static size_t g_head, g_tail;   // ring indices
static char g_line[512];        // cooked-mode line being edited
static size_t g_line_len;
static bool g_raw;
static int g_fg_pid;
static sched::WaitQueue g_readers;
static void (*g_output_hook)(const char*, size_t);

static size_t avail() { return (g_tail - g_head) & (BUF - 1); }

static void push_ready_locked(char c) {
    if (avail() == BUF - 1) return;
    g_in[g_tail] = c;
    g_tail = (g_tail + 1) & (BUF - 1);
}

void write(const char* s, size_t n) {
    if (g_output_hook) g_output_hook(s, n);
    kern::console_write(s, n);
}

void set_output_hook(void (*hook)(const char*, size_t)) { g_output_hook = hook; }

// Feed one input character (from IRQ context or a thread).
void input_char(char c) {
    uint64_t f = sched::lock();
    if (c == 3) { // ^C
        int pid = g_fg_pid;
        sched::unlock(f);
        if (pid > 0) proc::kill(pid);
        write("^C\n", 3);
        return;
    }
    if (g_raw) {
        push_ready_locked(c);
        sched::wake_all_locked(&g_readers);
        sched::unlock(f);
        return;
    }
    char echo[4];
    size_t en = 0;
    if (c == '\r') c = '\n';
    if (c == 8 || c == 127) {
        if (g_line_len) {
            g_line_len--;
            echo[0] = 8; echo[1] = ' '; echo[2] = 8;
            en = 3;
        }
    } else if (c == '\n') {
        for (size_t i = 0; i < g_line_len; i++) push_ready_locked(g_line[i]);
        push_ready_locked('\n');
        g_line_len = 0;
        echo[0] = '\n';
        en = 1;
        sched::wake_all_locked(&g_readers);
    } else if (c == 4) { // ^D: flush line (EOF if empty)
        for (size_t i = 0; i < g_line_len; i++) push_ready_locked(g_line[i]);
        if (!g_line_len) push_ready_locked(4);
        g_line_len = 0;
        sched::wake_all_locked(&g_readers);
    } else if ((uint8_t)c >= 32 && g_line_len < sizeof g_line - 1) {
        g_line[g_line_len++] = c;
        echo[0] = c;
        en = 1;
    }
    sched::unlock(f);
    if (en) write(echo, en);
}

static int64_t con_read(fs::File* f, void* buf, size_t n) {
    char* out = (char*)buf;
    uint64_t fl = sched::lock();
    while (avail() == 0) {
        if (f->flags & MOS_O_NONBLOCK) {
            sched::unlock(fl);
            return -MOS_EAGAIN;
        }
        sched::block_locked(&g_readers);
        sched::Thread* t = sched::current();
        if (t->process && t->process->killed) {
            sched::unlock(fl);
            return -MOS_EINTR;
        }
    }
    size_t i = 0;
    while (i < n && avail()) {
        char c = g_in[g_head];
        if (c == 4 && !g_raw) { // EOF marker
            if (i == 0) g_head = (g_head + 1) & (BUF - 1);
            break;
        }
        g_head = (g_head + 1) & (BUF - 1);
        out[i++] = c;
        if (c == '\n' && !g_raw) break;
    }
    sched::unlock(fl);
    return (int64_t)i;
}

static int64_t con_write(fs::File*, const void* buf, size_t n) {
    write((const char*)buf, n);
    return (int64_t)n;
}

static int con_ioctl(fs::File*, uint64_t req, uint64_t arg) {
    switch (req) {
    case fs::IOCTL_TTY_SET_RAW: g_raw = arg != 0; return 0;
    case fs::IOCTL_TTY_GET_RAW: return g_raw ? 1 : 0;
    case IOCTL_TTY_SET_FG: g_fg_pid = (int)arg; return 0;
    }
    return -MOS_ENOTTY;
}

static int con_stat(fs::File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_DEV;
    st->mode = 0666;
    return 0;
}

static const fs::FileOps g_ops = {con_read, con_write, nullptr, nullptr, con_stat, con_ioctl, nullptr};

fs::File* open() { return fs::file_new(&g_ops, nullptr, MOS_O_RDWR, MOS_FT_DEV); }

static void serial_irq(arch::InterruptFrame*) {
    int c;
    while ((c = serial::getc()) >= 0) input_char((char)c);
}

void init() {
    arch::set_handler(arch::VEC_IRQ_BASE + 4, serial_irq);
    arch::outb(0x3F8 + 1, 0x01); // UART: interrupt on received data
    arch::ioapic_route_isa(4, arch::VEC_IRQ_BASE + 4, 0);
}

} // namespace dev::console
