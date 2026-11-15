#pragma once
#include <stdint.h>
namespace dev::rtc {
void init();
uint64_t now();   // seconds since the Unix epoch (UTC)
}
