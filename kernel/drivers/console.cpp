// Terminals: a TTY line discipline shared by the system console and pseudo-terminals.
//   console: output -> kernel log sinks (serial + screen); input <- serial port / keyboard
//   pty:     output -> ring buffer read by the master fd; input <- writes to the master fd
#include "drivers/console.h"
#include "drivers/serial.h"
#include "fs/file.h"
#include "sched/sched.h"
#include "proc/process.h"
#include "core/log.h"
#include "mm/mm.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "mos_common.h"

namespace dev::console {

static constexpr size_t BUF = 4096;

struct Ring {
    char data[BUF];
    size_t head, tail;
    size_t avail() const { return (tail - head) & (BUF - 1); }
    bool full() const { return avail() == BUF - 1; }
    void push(char c) {
        if (full()) return;
        data[tail] = c;
        tail = (tail + 1) & (BUF - 1);
    }
    char pop() {
        char c = data[head];
        head = (head + 1) & (BUF - 1);
        return c;
    }
};

struct Tty {
    Ring in;                       // characters ready for read() on the terminal side
    char line[512];                // cooked-mode line being edited
    size_t line_len;
    bool raw;
    int fg_pid;
    sched::WaitQueue readers;
    bool is_console;
    // pty only
    Ring out;                      // terminal output waiting for the master
    sched::WaitQueue master_readers;
    int refs;                      // open master + slave files
    bool master_open;
};

static Tty g_console = {};
static void (*g_output_hook)(const char*, size_t);

// Output from the terminal side (program writes, echo).
static void tty_output(Tty* t, const char* s, size_t n) {
    if (t->is_console) {
        if (g_output_hook) g_output_hook(s, n);
        kern::console_write(s, n);
        return;
    }
    uint64_t f = sched::lock();
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n') t->out.push('\r');
        t->out.push(s[i]);
    }
    sched::wake_all_locked(&t->master_readers);
    sched::unlock(f);
}

void write(const char* s, size_t n) { tty_output(&g_console, s, n); }
void set_output_hook(void (*hook)(const char*, size_t)) { g_output_hook = hook; }

static void tty_input(Tty* t, char c) {
    uint64_t f = sched::lock();
    if (c == 3 && !t->raw) { // ^C sends SIGINT to the foreground process
        int pid = t->fg_pid;
        t->line_len = 0;
        sched::unlock(f);
        if (pid > 0) proc::send_signal(pid, MOS_SIGINT, MOS_SI_KERNEL);
        tty_output(t, "^C\n", 3);
        return;
    }
    if (t->raw) {
        t->in.push(c);
        sched::wake_all_locked(&t->readers);
        sched::unlock(f);
        return;
    }
    char echo[4];
    size_t en = 0;
    if (c == '\r') c = '\n';
    if (c == 8 || c == 127) {
        if (t->line_len) {
            t->line_len--;
            echo[0] = 8; echo[1] = ' '; echo[2] = 8;
            en = 3;
        }
    } else if (c == '\n') {
        for (size_t i = 0; i < t->line_len; i++) t->in.push(t->line[i]);
        t->in.push('\n');
        t->line_len = 0;
        echo[0] = '\n';
        en = 1;
        sched::wake_all_locked(&t->readers);
    } else if (c == 4) { // ^D: flush line, EOF if empty
        for (size_t i = 0; i < t->line_len; i++) t->in.push(t->line[i]);
        if (!t->line_len) t->in.push(4);
        t->line_len = 0;
        sched::wake_all_locked(&t->readers);
    } else if ((uint8_t)c >= 32 && t->line_len < sizeof t->line - 1) {
        t->line[t->line_len++] = c;
        echo[0] = c;
        en = 1;
    }
    sched::unlock(f);
    if (en) tty_output(t, echo, en);
}

void input_char(char c) { tty_input(&g_console, c); }

static bool interrupted() { return proc::interrupted(); }

// ---- terminal (slave) side
static int64_t tty_read(fs::File* f, void* buf, size_t n) {
    Tty* t = (Tty*)f->priv;
    char* out = (char*)buf;
    uint64_t fl = sched::lock();
    while (t->in.avail() == 0) {
        if (!t->is_console && !t->master_open) { sched::unlock(fl); return 0; }
        if (f->flags & MOS_O_NONBLOCK) { sched::unlock(fl); return -MOS_EAGAIN; }
        sched::block_locked(&t->readers);
        if (interrupted()) { sched::unlock(fl); return -MOS_EINTR; }
    }
    size_t i = 0;
    while (i < n && t->in.avail()) {
        char c = t->in.data[t->in.head];
        if (c == 4 && !t->raw) {
            if (i == 0) t->in.pop();
            break;
        }
        t->in.pop();
        out[i++] = c;
        if (c == '\n' && !t->raw) break;
    }
    sched::unlock(fl);
    return (int64_t)i;
}

static int64_t tty_write(fs::File* f, const void* buf, size_t n) {
    tty_output((Tty*)f->priv, (const char*)buf, n);
    return (int64_t)n;
}

static int tty_ioctl(fs::File* f, uint64_t req, uint64_t arg) {
    Tty* t = (Tty*)f->priv;
    switch (req) {
    case fs::IOCTL_TTY_SET_RAW: t->raw = arg != 0; return 0;
    case fs::IOCTL_TTY_GET_RAW: return t->raw ? 1 : 0;
    case IOCTL_TTY_SET_FG: t->fg_pid = (int)arg; return 0;
    }
    return -MOS_ENOTTY;
}

static int tty_stat(fs::File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_DEV;
    st->mode = 0620;
    return 0;
}

static void pty_release(Tty* t) {
    uint64_t f = sched::lock();
    bool dead = --t->refs == 0;
    sched::unlock(f);
    if (dead) mm::kfree(t);
}

static void slave_close(fs::File* f) {
    Tty* t = (Tty*)f->priv;
    if (!t->is_console) {
        sched::wake_all(&t->master_readers);
        pty_release(t);
    }
}

static const fs::FileOps g_tty_ops = {tty_read, tty_write, nullptr, nullptr, tty_stat, tty_ioctl, slave_close};

fs::File* open() {
    g_console.is_console = true;
    return fs::file_new(&g_tty_ops, &g_console, MOS_O_RDWR, MOS_FT_DEV);
}

// ---- pty master side
static int64_t master_read(fs::File* f, void* buf, size_t n) {
    Tty* t = (Tty*)f->priv;
    char* out = (char*)buf;
    uint64_t fl = sched::lock();
    while (t->out.avail() == 0) {
        if (t->refs < 2) { sched::unlock(fl); return 0; } // slave closed
        if (f->flags & MOS_O_NONBLOCK) { sched::unlock(fl); return -MOS_EAGAIN; }
        sched::block_locked(&t->master_readers);
        if (interrupted()) { sched::unlock(fl); return -MOS_EINTR; }
    }
    size_t i = 0;
    while (i < n && t->out.avail()) out[i++] = t->out.pop();
    sched::unlock(fl);
    return (int64_t)i;
}

static int64_t master_write(fs::File* f, const void* buf, size_t n) {
    Tty* t = (Tty*)f->priv;
    for (size_t i = 0; i < n; i++) tty_input(t, ((const char*)buf)[i]);
    return (int64_t)n;
}

static int master_stat(fs::File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_PIPE;
    st->mode = 0600;
    return 0;
}

static void master_close(fs::File* f) {
    Tty* t = (Tty*)f->priv;
    uint64_t fl = sched::lock();
    t->master_open = false;
    sched::wake_all_locked(&t->readers);
    sched::unlock(fl);
    pty_release(t);
}

static const fs::FileOps g_master_ops = {master_read, master_write, nullptr, nullptr, master_stat, nullptr, master_close};

int pty_open(fs::File** master, fs::File** slave) {
    Tty* t = (Tty*)mm::kcalloc(1, sizeof(Tty));
    if (!t) return -MOS_ENOMEM;
    t->refs = 2;
    t->master_open = true;
    *master = fs::file_new(&g_master_ops, t, MOS_O_RDWR, MOS_FT_PIPE);
    *slave = fs::file_new(&g_tty_ops, t, MOS_O_RDWR, MOS_FT_DEV);
    return 0;
}

// ---- serial input
static void serial_irq(arch::InterruptFrame*) {
    int c;
    while ((c = serial::getc()) >= 0) input_char((char)c);
}

void init() {
    g_console.is_console = true;
    arch::set_handler(arch::VEC_IRQ_BASE + 4, serial_irq);
    arch::outb(0x3F8 + 1, 0x01); // UART: interrupt on received data
    arch::ioapic_route_isa(4, arch::VEC_IRQ_BASE + 4, 0);
}

} // namespace dev::console
