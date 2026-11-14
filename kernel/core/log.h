// Kernel logging and panic.
#pragma once
#include <stdarg.h>
#include <stdint.h>
#include "mos_common.h"

namespace kern {

void log_init();
// Optional extra sink (e.g. the graphical console); called for every character.
void log_set_sink(void (*sink)(char c));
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
