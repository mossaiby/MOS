// Minimal freestanding C++ runtime support for the kernel.
#include "core/log.h"

extern "C" {
void* __dso_handle = nullptr;
int __cxa_atexit(void (*)(void*), void*, void*) { return 0; } // kernel never exits
[[noreturn]] void __cxa_pure_virtual() { kern::panic("pure virtual call"); }
[[noreturn]] void __stack_chk_fail() { kern::panic("stack smashing detected"); }
}
