#pragma once
#include <stddef.h>
#include <stdint.h>

namespace fs { struct File; }
namespace proc { struct Process; }

namespace dev::console {
constexpr uint64_t IOCTL_TTY_SET_FG = 0x5403;    // arg: foreground process group (tcsetpgrp)
constexpr uint64_t IOCTL_TTY_GET_FG = 0x5404;    // -> foreground process group (tcgetpgrp)
constexpr uint64_t IOCTL_TTY_SET_CTTY = 0x5405;  // session leader: make this its controlling terminal
constexpr uint64_t IOCTL_TTY_GET_SID = 0x5406;   // -> session of the terminal
constexpr uint64_t IOCTL_TTY_GET_WINSZ = 0x5407; // -> rows << 16 | columns (0: not known)
constexpr uint64_t IOCTL_TTY_SET_WINSZ = 0x5408; // arg: rows << 16 | columns; SIGWINCH to the foreground
constexpr uint64_t IOCTL_TTY_SET_MODE = 0x5409;  // arg: TTY_MODE_* (SET_RAW 1 is mode 0, SET_RAW 0 all of them)
constexpr uint64_t IOCTL_TTY_GET_MODE = 0x540A;  // -> TTY_MODE_*
constexpr uint64_t TTY_MODE_ICANON = 1, TTY_MODE_ECHO = 2, TTY_MODE_ISIG = 4, TTY_MODE_ALL = 7;
void init();
fs::File* open();
void input_char(char c);
void write(const char* s, size_t n);
// Size of the system console in character cells, from whoever draws it (0: not known).
void set_size(unsigned rows, unsigned cols);
// Extra output consumer (e.g. the GUI terminal window).
void set_output_hook(void (*hook)(const char*, size_t));
// Pseudo-terminal pair: the master reads terminal output and writes keyboard input.
int pty_open(fs::File** master, fs::File** slave);
// Job control (scheduler lock held).
bool acquire_locked(fs::File* f, int sid, int pgid);     // f becomes the terminal of session sid
void hand_over_locked(int sid, int from_pgid, int pgid); // foreground group of the session's terminal
void session_ended_locked(int sid);                      // leader exited: SIGHUP to the foreground
} // namespace dev::console
