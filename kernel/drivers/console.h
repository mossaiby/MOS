#pragma once
#include <stddef.h>
#include <stdint.h>

namespace fs { struct File; }

namespace dev::console {
constexpr uint64_t IOCTL_TTY_SET_FG = 0x5403;  // arg: foreground pid for ^C
void init();
fs::File* open();
void input_char(char c);
void write(const char* s, size_t n);
// Extra output consumer (e.g. the GUI terminal window).
void set_output_hook(void (*hook)(const char*, size_t));
// Pseudo-terminal pair: the master reads terminal output and writes keyboard input.
int pty_open(fs::File** master, fs::File** slave);
} // namespace dev::console
