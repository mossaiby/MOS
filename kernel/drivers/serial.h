#pragma once
#include <stddef.h>
#include "arch/arch.h"

namespace dev::serial {
void init();
void putc(char c);
void write(const char* s, size_t n);
bool can_read();
int getc(); // -1 if nothing available
void enable_rx_irq(arch::InterruptHandler h); // call h when input arrives
} // namespace dev::serial
