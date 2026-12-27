// Host test of the AML interpreter (kernel/acpi/aml.cpp).
//   aml-test                 unit tests: hand-assembled AML (aml_unit.inc), HTEST lines
//   aml-test TABLE...        loads DSDT/SSDT files (e.g. from acpidump or QEMU), prints
//                            statistics, \_PIC(1), init_devices, the root bridge's _PRT for
//                            every slot and pin, _S5, then runs every method without arguments
//   aml-test --fuzz N TABLE  N randomly mutated copies of a table, each in a child process
#include "acpi/aml.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <map>
#include <vector>
#include <chrono>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>

static int g_fast_clock;
static uint64_t g_fake_ticks;

using namespace aml;

static std::map<uint32_t, uint8_t> g_pci;   // (bdf << 12 | off) -> byte
static std::map<uint32_t, uint64_t> g_io;
static int g_notifies, g_quiet;

static uint32_t key(uint8_t b, uint8_t d, uint8_t f, uint16_t off) { return (uint32_t)b << 20 | d << 15 | f << 12 | off; }

namespace aml::host {
uint64_t io_read(uint32_t port, int bits) { auto it = g_io.find(port); return it == g_io.end() ? 0 : it->second & (bits == 64 ? ~0ull : (1ull << bits) - 1); }
void io_write(uint32_t port, int bits, uint64_t v) { g_io[port] = v; (void)bits; }
uint64_t mem_read(uint64_t, int) { return 0; }
void mem_write(uint64_t, int, uint64_t) {}
uint64_t pci_read(uint16_t, uint8_t b, uint8_t d, uint8_t f, uint16_t off, int bits) {
    uint64_t v = 0;
    for (int i = 0; i < bits / 8; i++) { auto it = g_pci.find(key(b, d, f, off + i)); v |= (uint64_t)(it == g_pci.end() ? 0xFF : it->second) << (8 * i); }
    return v;
}
void pci_write(uint16_t, uint8_t b, uint8_t d, uint8_t f, uint16_t off, int bits, uint64_t v) {
    for (int i = 0; i < bits / 8; i++) g_pci[key(b, d, f, off + i)] = (uint8_t)(v >> (8 * i));
}
void stall_us(uint32_t) {}
void sleep_ms(uint32_t) {}
uint64_t ticks_100ns() { if (g_fast_clock) return g_fake_ticks += 10000000; return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 100; }
void notify(Node* n, uint32_t v) { char p[128]; g_notifies++; printf("notify %s 0x%x\n", path_of(n, p, sizeof p), v); }
void log(const char* fmt, ...) { if (g_quiet) return; va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); }
const void* find_table(const char*, const char*, const char*) { return nullptr; }
}

static std::vector<uint8_t> slurp(const char* path) {
    std::vector<uint8_t> v;
    FILE* f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    uint8_t b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f))) v.insert(v.end(), b, b + n);
    fclose(f);
    return v;
}

#include <algorithm>
#include "aml_unit.inc"

static int counts[32];
static bool count(Node* n, void*) { counts[type_of(n) < 32 ? type_of(n) : 0]++; return true; }

int main(int argc, char** argv) {
    if (argc < 2 || !strcmp(argv[1], "--unit")) return run_unit();
    if (!strcmp(argv[1], "--fuzz") && argc == 4) {      // --fuzz N table: N mutated copies, each in a child
        std::vector<uint8_t> orig = slurp(argv[3]);
        int n = atoi(argv[2]), crashes = 0, hangs = 0, errors = 0;
        int first = getenv("SEED") ? atoi(getenv("SEED")) : 0;
        if (getenv("SEED")) n = first + 1;
        for (int i = first; i < n; i++) {
            pid_t pid = getenv("SEED") ? 0 : fork();
            if (!pid) {
                srand(i * 7919 + 1);
                std::vector<uint8_t> t = orig;
                int muts = 1 + rand() % 8;
                for (int k = 0; k < muts; k++) {
                    size_t at = 36 + rand() % (t.size() - 36);
                    switch (rand() % 3) {
                    case 0: t[at] = (uint8_t)rand(); break;
                    case 1: t[at] ^= (uint8_t)(1 << (rand() % 8)); break;
                    default: t[at] = (uint8_t)"\x00\x01\xff\x5b\x12\x10\x14\xa4"[rand() % 8]; break;
                    }
                }
                g_quiet = 1;
                g_fast_clock = 1;
                alarm(20);
                bool ok = load_table(t.data());
                Object* one = make_int(1);
                eval_path(nullptr, "\\_PIC", &one, 1, nullptr);
                release(one);
                init_devices();
                Node* br = pci_root_bridge();
                for (int d = 0; br && d < 32; d++) for (int pin = 1; pin <= 4; pin++) { Irq q; pci_route(br, d, pin, &q); }
                walk(nullptr, [](Node* n, void*) {
                    if (type_of(n) != T_METHOD || (n->obj->flags & 7) || n->obj->native) return true;
                    Object* r; if (eval(n, nullptr, 0, &r) == OK) release(r);
                    return true;
                }, nullptr);
                _exit(ok ? 0 : 3);
            }
            int st;
            waitpid(pid, &st, 0);
            if (WIFSIGNALED(st)) {
                if (WTERMSIG(st) == SIGALRM) hangs++, printf("hang: seed %d\n", i);
                else crashes++, printf("crash: seed %d signal %d\n", i, WTERMSIG(st));
            } else if (WEXITSTATUS(st) == 3) errors++;
            else if (WEXITSTATUS(st) != 0) crashes++, printf("abnormal exit %d: seed %d\n", WEXITSTATUS(st), i);
        }
        printf("fuzz: %d runs, %d load errors, %d crashes, %d hangs\n", n, errors, crashes, hangs);
        return crashes || hangs;
    }
    // PIIX3 (0:1.0) PIRQA-D and ICH9 LPC (0:1f.0) PIRQA-H, as QEMU's firmware sets them
    for (int i = 0; i < 4; i++) g_pci[key(0, 1, 0, 0x60 + i)] = i < 2 ? 10 : 11;
    for (int i = 0; i < 4; i++) g_pci[key(0, 0x1f, 0, 0x60 + i)] = 10 + (i & 1), g_pci[key(0, 0x1f, 0, 0x68 + i)] = 10 + (i & 1);
    static std::vector<std::vector<uint8_t>> tables;
    bool all_ok = true;
    for (int i = 1; i < argc; i++) {
        tables.push_back(slurp(argv[i]));
        bool ok = load_table(tables.back().data());
        printf("%s: %s, %u nodes\n", argv[i], ok ? "loaded" : "ERRORS", node_count());
        all_ok &= ok;
    }
    walk(nullptr, count, nullptr);
    printf("devices %d methods %d fields %d regions %d names(int %d str %d buf %d pkg %d)\n",
           counts[T_DEVICE], counts[T_METHOD], counts[T_FIELD], counts[T_REGION], counts[T_INT], counts[T_STR], counts[T_BUF], counts[T_PKG]);

    Object* one = make_int(1);
    Status st = eval_path(nullptr, "\\_PIC", &one, 1, nullptr);
    printf("_PIC(1): %s\n", st == OK ? "ok" : st == E_NOT_FOUND ? "none" : "FAILED");
    release(one);
    init_devices();

    Node* br = pci_root_bridge();
    char p[128];
    printf("root bridge %s\n", br ? path_of(br, p, sizeof p) : "(none)");
    for (int d = 0; br && d < 32; d++) {
        printf("slot %2d:", d);
        for (int pin = 1; pin <= 4; pin++) {
            Irq q;
            if (pci_route(br, d, pin, &q)) { printf(" %c=%u%s%s", 'A' + pin - 1, q.gsi, q.level ? "L" : "E", q.active_low ? "-" : "+"); }
            else printf(" %c=?", 'A' + pin - 1);
        }
        printf("\n");
    }
    uint8_t a, b;
    if (sleep_type(5, &a, &b)) printf("_S5: %u %u\n", a, b);
    else printf("_S5: none\n");
    // _OSI and a few built-ins
    Object* s = make_str("Windows 2015");
    Object* r = nullptr;
    eval_path(nullptr, "\\_OSI", &s, 1, &r);
    printf("_OSI(Windows 2015) = %llx\n", r ? (unsigned long long)r->value : 0ull);
    release(r);
    release(s);
    // Evaluate every method without arguments under \_SB, to shake out interpreter errors.
    g_quiet = argc > 1 && getenv("QUIET");
    struct Ctx { int ok, bad; } c{};
    walk(nullptr, [](Node* n, void* cx) {
        Ctx* c = (Ctx*)cx;
        if (type_of(n) != T_METHOD || (n->obj->flags & 7) || n->obj->native) return true;
        char nm[5] = {n->name[0], n->name[1], n->name[2], n->name[3], 0};
        // side effects that would tear the simulated machine down are fine; skip ejects only
        if (!strcmp(nm, "_EJ0") || !strcmp(nm, "_PTS") || !strcmp(nm, "_WAK")) return true;
        Object* r;
        if (eval(n, nullptr, 0, &r) == OK) c->ok++;
        else { char p[128]; printf("  FAILED %s\n", path_of(n, p, sizeof p)); c->bad++; }
        release(r);
        return true;
    }, &c);
    uint32_t objs = object_count();
    for (int d = 0; br && d < 32; d++) for (int pin = 1; pin <= 4; pin++) { Irq q; pci_route(br, d, pin, &q); }
    walk(nullptr, [](Node* n, void*) {
        if (type_of(n) != T_METHOD || (n->obj->flags & 7) || n->obj->native) return true;
        char nm[5] = {n->name[0], n->name[1], n->name[2], n->name[3], 0};
        if (!strcmp(nm, "_EJ0") || !strcmp(nm, "_PTS") || !strcmp(nm, "_WAK")) return true;
        Object* r; if (eval(n, nullptr, 0, &r) == OK) release(r);
        return true;
    }, nullptr);
    if (object_count() != objs) { printf("LEAK: %u objects before, %u after\n", objs, object_count()); c.bad++; }
    printf("methods without args: %d ok, %d failed; notifies %d; final nodes %u\n", c.ok, c.bad, g_notifies, node_count());
    return all_ok && c.bad == 0 ? 0 : 1;
}
