#pragma once
#include <stddef.h>

namespace dev::serial {
void init();
void putc(char c);
void write(const char* s, size_t n);
bool can_read();
int getc(); // -1 if nothing available
} // namespace dev::serial
