// In-kernel test framework. Tests run when the image is built in test mode
// (boot flag bit 0) and report "KTEST <name> PASS|FAIL" on the serial port.
#pragma once
#include "core/log.h"

namespace kern {

using KtestFn = bool (*)();
struct KtestReg {
    KtestReg(const char* name, const char* subsystem, KtestFn fn);
};
// Runs all registered tests whose stage matches; returns failure count.
int ktest_run_all(const char* stage);

} // namespace kern

// Define a test: KTEST(stage, name) { ...; return true; }
// stage selects when it runs ("early" after mm/irq init, "late" with scheduler running).
#define KTEST(stage, name)                                                  \
    static bool ktest_##name();                                             \
    static ::kern::KtestReg ktest_reg_##name(#name, stage, ktest_##name);   \
    static bool ktest_##name()

#define KEXPECT(cond)                                                                  \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ::kern::kprintf("  expectation failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
            return false;                                                              \
        }                                                                              \
    } while (0)
