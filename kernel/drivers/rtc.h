#pragma once
#include <stdint.h>
namespace dev::rtc {
void init();
uint64_t now();   // seconds since the Unix epoch (UTC)
void set(uint64_t secs);   // the wall clock from now on; the LT29i also writes its PMIC clock
}
