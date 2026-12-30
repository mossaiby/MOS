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
#include "arch/arch.h"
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
    uint32_t seq;                  // wake-ups of either side (FileOps::poll_seq)
    Ring in;                       // characters ready for read() on the terminal side
    char line[512];                // cooked-mode line being edited
    size_t line_len;
    bool raw;                      // no line editing (termios ~ICANON)
    bool noecho, nosig;            // termios ~ECHO, ~ISIG
    int sid, fg_pgid;              // session it controls and foreground process group (0: none)
    uint16_t rows, cols;           // window size (0: not known)
    sched::WaitQueue readers;
    bool is_console;
    // pty only
    Ring out;                      // terminal output waiting for the master
    sched::WaitQueue master_readers;
    int refs;                      // open master + slave files
    bool master_open;
    ListNode link;                 // g_ptys
};

static Tty g_console = {};
static List g_ptys;                // scheduler lock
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
    t->seq++, fs::poll_notify_locked();
    sched::unlock(f);
}

void write(const char* s, size_t n) { tty_output(&g_console, s, n); }
void set_output_hook(void (*hook)(const char*, size_t)) { g_output_hook = hook; }

static void tty_input(Tty* t, char c) {
    uint64_t f = sched::lock();
    if (!t->nosig && (c == 3 || c == 26 || c == 28)) { // ^C ^Z ^\\: signal the foreground group
        t->line_len = 0;
        proc::signal_group_locked(t->fg_pgid, c == 3 ? MOS_SIGINT : c == 26 ? MOS_SIGTSTP : MOS_SIGQUIT);
        sched::unlock(f);
        tty_output(t, c == 3 ? "^C\n" : c == 26 ? "^Z\n" : "^\\\n", 3);
        return;
    }
    if (t->raw) {
        t->in.push(c);
        sched::wake_all_locked(&t->readers);
        t->seq++, fs::poll_notify_locked();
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
        t->seq++, fs::poll_notify_locked();
    } else if (c == 4) { // ^D: flush line, EOF if empty
        for (size_t i = 0; i < t->line_len; i++) t->in.push(t->line[i]);
        if (!t->line_len) t->in.push(4);
        t->line_len = 0;
        sched::wake_all_locked(&t->readers);
        t->seq++, fs::poll_notify_locked();
    } else if ((uint8_t)c >= 32 && t->line_len < sizeof t->line - 1) {
        t->line[t->line_len++] = c;
        echo[0] = c;
        en = 1;
    }
    sched::unlock(f);
    if (en && !t->noecho) tty_output(t, echo, en);
}

void input_char(char c) { tty_input(&g_console, c); }

static bool interrupted() { return proc::interrupted(); }

// Window size, on either side of a pty or on the console. A change reaches the foreground job
// as SIGWINCH (ignored unless it is caught).
static int set_winsz_locked(Tty* t, uint64_t arg) {
    uint64_t rows = arg >> 16, cols = arg & 0xffff;
    if (rows > 0x7fff) return -MOS_EINVAL;
    bool changed = rows != t->rows || cols != t->cols;
    t->rows = (uint16_t)rows;
    t->cols = (uint16_t)cols;
    if (changed && t->fg_pgid) proc::signal_group_locked(t->fg_pgid, MOS_SIGWINCH);
    return 0;
}

static int winsz_ioctl(Tty* t, uint64_t req, uint64_t arg) {
    uint64_t fl = sched::lock();
    int r = req == IOCTL_TTY_GET_WINSZ ? (int)((uint32_t)t->rows << 16 | t->cols) : set_winsz_locked(t, arg);
    sched::unlock(fl);
    return r;
}

void set_size(unsigned rows, unsigned cols) {
    if (rows > 0x7fff) rows = 0x7fff;
    if (cols > 0xffff) cols = 0xffff;
    winsz_ioctl(&g_console, IOCTL_TTY_SET_WINSZ, (uint64_t)rows << 16 | cols);
}

// ---- terminal (slave) side
static int64_t tty_read(fs::File* f, void* buf, size_t n) {
    Tty* t = (Tty*)f->priv;
    char* out = (char*)buf;
    uint64_t fl = sched::lock();
    if (int e = proc::tty_background_locked(t->sid, t->fg_pgid, MOS_SIGTTIN)) { // background read
        sched::unlock(fl);
        return e;
    }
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
    if (req == IOCTL_TTY_SET_FG || req == IOCTL_TTY_SET_CTTY || req == fs::IOCTL_TTY_SET_RAW ||
        req == IOCTL_TTY_SET_MODE) {
        proc::Process* p = proc::current();
        int r = 0;
        uint64_t fl = sched::lock();
        if (req == IOCTL_TTY_SET_CTTY) {
            if (t->sid != p->sid && (p->sid != p->pid || !acquire_locked(f, p->sid, p->pgid))) r = -MOS_EPERM;
        } else if (req == IOCTL_TTY_SET_FG && p->sid != t->sid) {
            r = -MOS_ENOTTY; // not this process's controlling terminal
        } else if ((r = proc::tty_background_locked(t->sid, t->fg_pgid, MOS_SIGTTOU)) == 0) {
            if (req == fs::IOCTL_TTY_SET_RAW || req == IOCTL_TTY_SET_MODE) {
                uint64_t mode = req == IOCTL_TTY_SET_MODE ? arg : arg ? 0 : TTY_MODE_ALL;
                bool raw = !(mode & TTY_MODE_ICANON);
                // A line typed ahead in cooked mode, not yet ended, goes ahead of the characters
                // that come after it (a shell going raw for its next prompt, say).
                if (raw && !t->raw && t->line_len) {
                    for (size_t i = 0; i < t->line_len; i++) t->in.push(t->line[i]);
                    t->line_len = 0;
                    sched::wake_all_locked(&t->readers);
                    t->seq++, fs::poll_notify_locked();
                }
                t->raw = raw;
                t->noecho = !(mode & TTY_MODE_ECHO);
                t->nosig = !(mode & TTY_MODE_ISIG);
            }
            else if (proc::group_in_session_locked((int)arg, t->sid)) t->fg_pgid = (int)arg;
            else r = -MOS_EPERM;
        }
        sched::unlock(fl);
        return r;
    }
    switch (req) {
    case IOCTL_TTY_GET_WINSZ: case IOCTL_TTY_SET_WINSZ: return winsz_ioctl(t, req, arg);
    case fs::IOCTL_TTY_GET_RAW: return t->raw ? 1 : 0;
    case IOCTL_TTY_GET_MODE:
        return (t->raw ? 0 : TTY_MODE_ICANON) | (t->noecho ? 0 : TTY_MODE_ECHO) | (t->nosig ? 0 : TTY_MODE_ISIG);
    case IOCTL_TTY_GET_FG: return t->sid && t->sid == proc::current()->sid ? t->fg_pgid : -MOS_ENOTTY;
    case IOCTL_TTY_GET_SID: return t->sid ? t->sid : -MOS_ENOTTY;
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
    if (dead) g_ptys.remove(&t->link);
    else { // the other side sees the hang-up
        sched::wake_all_locked(&t->master_readers);
        sched::wake_all_locked(&t->readers);
        t->seq++, fs::poll_notify_locked();
    }
    sched::unlock(f);
    if (dead) mm::kfree(t);
}

static void slave_close(fs::File* f) {
    Tty* t = (Tty*)f->priv;
    if (!t->is_console) pty_release(t);
}

static uint32_t tty_poll(fs::File* f) {
    Tty* t = (Tty*)f->priv;
    uint32_t r = MOS_POLLOUT;
    uint64_t fl = sched::lock();
    if (t->in.avail()) r |= MOS_POLLIN;
    if (!t->is_console && !t->master_open) r |= MOS_POLLHUP | MOS_POLLIN;
    sched::unlock(fl);
    return r;
}

static uint32_t tty_seq(fs::File* f) { return __atomic_load_n(&((Tty*)f->priv)->seq, __ATOMIC_ACQUIRE); }

static const fs::FileOps g_tty_ops = {tty_read, tty_write, nullptr, nullptr, tty_stat, tty_ioctl,
                                      slave_close, tty_poll, nullptr, nullptr, nullptr, tty_seq};

// ---- job control
template <typename F> static void for_each_tty(F fn) {
    fn(&g_console);
    list_for_each(n, g_ptys) fn(container_of(n, Tty, link));
}

bool acquire_locked(fs::File* f, int sid, int pgid) {
    if (f->ops != &g_tty_ops) return false;
    Tty* t = (Tty*)f->priv;
    bool taken = t->sid != 0;
    for_each_tty([&](Tty* o) { taken |= o->sid == sid; }); // one terminal per session
    if (taken) return false;
    t->sid = sid;
    t->fg_pgid = pgid;
    return true;
}

void hand_over_locked(int sid, int from_pgid, int pgid) {
    for_each_tty([&](Tty* t) { if (t->sid == sid && t->fg_pgid == from_pgid) t->fg_pgid = pgid; });
}

void session_ended_locked(int sid) {
    for_each_tty([&](Tty* t) {
        if (t->sid != sid) return;
        proc::signal_group_locked(t->fg_pgid, MOS_SIGHUP);
        proc::signal_group_locked(t->fg_pgid, MOS_SIGCONT);
        t->sid = t->fg_pgid = 0;
        t->raw = t->noecho = t->nosig = false;
        t->line_len = 0;
    });
}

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
    if (t->sid) { // hang up: the session leader and the foreground job
        if (proc::Process* leader = proc::find_locked(t->sid)) proc::post_signal_locked(leader, MOS_SIGHUP, nullptr);
        if (t->fg_pgid != t->sid) proc::signal_group_locked(t->fg_pgid, MOS_SIGHUP);
        proc::signal_group_locked(t->fg_pgid, MOS_SIGCONT);
    }
    sched::wake_all_locked(&t->readers);
    sched::unlock(fl);
    pty_release(t);
}

static uint32_t master_poll(fs::File* f) {
    Tty* t = (Tty*)f->priv;
    uint32_t r = MOS_POLLOUT;
    uint64_t fl = sched::lock();
    if (t->out.avail()) r |= MOS_POLLIN;
    if (t->refs < 2) r |= MOS_POLLHUP;
    sched::unlock(fl);
    return r;
}

// The terminal emulator sets the window size on its side: the same ioctls as the terminal side.
static int master_ioctl(fs::File* f, uint64_t req, uint64_t arg) {
    if (req == IOCTL_TTY_GET_WINSZ || req == IOCTL_TTY_SET_WINSZ) return winsz_ioctl((Tty*)f->priv, req, arg);
    return -MOS_ENOTTY;
}

static const fs::FileOps g_master_ops = {master_read, master_write, nullptr, nullptr, master_stat, master_ioctl,
                                         master_close, master_poll, nullptr, nullptr, nullptr, tty_seq};

int pty_open(fs::File** master, fs::File** slave) {
    Tty* t = (Tty*)mm::kcalloc(1, sizeof(Tty));
    if (!t) return -MOS_ENOMEM;
    t->refs = 2;
    t->master_open = true;
    uint64_t fl = sched::lock();
    g_ptys.push_back(&t->link);
    sched::unlock(fl);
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
    g_ptys.init();
    serial::enable_rx_irq(serial_irq);
}

} // namespace dev::console
