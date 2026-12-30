// Kernel logging and panic.
#pragma once
#include <stdarg.h>
#include <stdint.h>
#include "mos_common.h"

namespace kern {

void log_init();
// Optional extra sink (e.g. the graphical console); called for every character.
void log_set_sink(void (*sink)(char c));
// A second sink for a board's crash log (the LT29i's RAM console); fed the whole ring first.
void log_set_mirror(void (*sink)(char c));
// Called after each write to the sink (displays that need changed pixels pushed out).
void log_set_sink_flush(void (*fn)());
// Attach a sink after feeding it the last max_lines lines of the log ring (atomically, so no
// output is lost or doubled in between).
void log_set_sink_replay(void (*sink)(char c), uint32_t max_lines);
// Copy log output starting at absolute position `from` (clamped to what the ring still
// holds); returns the byte count and the position after them in *next.
uint64_t log_read(uint64_t from, char* buf, uint64_t n, uint64_t* next);
// Run fn under the log lock (it may draw on the sink), then flush the sink.
void log_call_locked(void (*fn)());
// Called first thing in a panic (with the log lock possibly held by the panicking code).
void log_set_panic_hook(void (*fn)());
int kprintf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int vkprintf(const char* fmt, va_list ap);
// Raw console output (serial + screen sink), serialized with the log.
void console_write(const char* s, size_t n);
int ksnprintf(char* buf, size_t n, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

[[noreturn]] void panic(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// QEMU isa-debug-exit (port 0xF4): QEMU exits with status (code << 1) | 1.
void qemu_exit(uint32_t code);

} // namespace kern

#define KASSERT(cond)                                                                  \
    do {                                                                               \
        if (!(cond)) ::kern::panic("assertion failed: %s at %s:%d", #cond, __FILE__, __LINE__); \
    } while (0)

#define LOG(tag, fmt, ...) ::kern::kprintf("[" tag "] " fmt "\n", ##__VA_ARGS__)
