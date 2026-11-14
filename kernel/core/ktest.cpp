#include "core/ktest.h"
#include "mos_common.h"

namespace kern {

struct Entry {
    const char* name;
    const char* stage;
    KtestFn fn;
};
static Entry g_tests[256];
static int g_count;

KtestReg::KtestReg(const char* name, const char* stage, KtestFn fn) {
    if (g_count < 256) g_tests[g_count++] = {name, stage, fn};
}

int ktest_run_all(const char* stage) {
    int pass = 0, fail = 0;
    for (int i = 0; i < g_count; i++) {
        if (strcmp(g_tests[i].stage, stage)) continue;
        bool ok = g_tests[i].fn();
        kprintf("KTEST %s %s\n", g_tests[i].name, ok ? "PASS" : "FAIL");
        ok ? pass++ : fail++;
    }
    kprintf("KTEST-STAGE %s pass=%d fail=%d\n", stage, pass, fail);
    return fail;
}

} // namespace kern
