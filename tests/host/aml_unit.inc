// Interpreter semantics, from hand-assembled AML (included by amltest.cpp: --unit).
#include <string>
#include <initializer_list>

typedef std::vector<uint8_t> B;
static B operator+(B a, const B& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static B by(std::initializer_list<int> l) { B b; for (int x : l) b.push_back((uint8_t)x); return b; }

static B pkglen(size_t body) {     // PkgLength counting itself
    if (body + 1 <= 63) return by({(int)(body + 1)});
    size_t l = body + 2;
    if (l < 4096) return by({(int)(0x40 | (l & 15)), (int)(l >> 4)});
    l = body + 3;
    return by({(int)(0x80 | (l & 15)), (int)(l >> 4 & 0xFF), (int)(l >> 12)});
}
static B pkg(B op, B body) { return op + pkglen(body.size()) + body; }
static B fieldlen(uint32_t v) {    // a FieldElement's length: a PkgLength-coded number
    if (v < 64) return by({(int)v});
    return by({(int)(0x40 | (v & 15)), (int)(v >> 4)});
}
static B seg(const std::string& s) { B b; std::string t = s; while (t.size() < 4) t += '_'; for (char c : t) b.push_back((uint8_t)c); return b; }
static B nm(const std::string& path) {
    B b;
    size_t i = 0;
    if (path[0] == '\\') b.push_back('\\'), i = 1;
    while (i < path.size() && path[i] == '^') b.push_back('^'), i++;
    std::vector<std::string> segs;
    std::string cur;
    for (; i < path.size(); i++) { if (path[i] == '.') segs.push_back(cur), cur.clear(); else cur += path[i]; }
    if (!cur.empty()) segs.push_back(cur);
    if (segs.empty()) return b + by({0});
    if (segs.size() == 2) b.push_back(0x2E);
    else if (segs.size() > 2) b.push_back(0x2F), b.push_back((uint8_t)segs.size());
    for (auto& s : segs) b = b + seg(s);
    return b;
}
static B I(uint64_t v) {
    if (v == 0) return by({0});
    if (v == 1) return by({1});
    B b;
    int n = v < 256 ? 1 : v < 65536 ? 2 : v < (1ull << 32) ? 4 : 8;
    b.push_back(n == 1 ? 0x0A : n == 2 ? 0x0B : n == 4 ? 0x0C : 0x0E);
    for (int i = 0; i < n; i++) b.push_back((uint8_t)(v >> (8 * i)));
    return b;
}
static B S(const std::string& s) { B b = by({0x0D}); for (char c : s) b.push_back((uint8_t)c); b.push_back(0); return b; }
static B L(int i) { return by({0x60 + i}); }
static B A(int i) { return by({0x68 + i}); }
static const B NONE = by({0});
static B Method(const std::string& n, int nargs, B body) { return pkg(by({0x14}), nm(n) + by({nargs}) + body); }
static B Ret(B x) { return by({0xA4}) + x; }
static B Store(B x, B t) { return by({0x70}) + x + t; }
static B Op2(int op, B a, B b, B t = NONE) { return by({op}) + a + b + t; }
static B Add(B a, B b, B t = NONE) { return Op2(0x72, a, b, t); }
static B Sub(B a, B b, B t = NONE) { return Op2(0x74, a, b, t); }
static B Mul(B a, B b, B t = NONE) { return Op2(0x77, a, b, t); }
static B If(B c, B body) { return pkg(by({0xA0}), c + body); }
static B Else(B body) { return pkg(by({0xA1}), body); }
static B While(B c, B body) { return pkg(by({0xA2}), c + body); }
static B LLess(B a, B b) { return by({0x95}) + a + b; }
static B LEqual(B a, B b) { return by({0x93}) + a + b; }
[[maybe_unused]] static B LNot(B a) { return by({0x92}) + a; }
static B Inc(B t) { return by({0x75}) + t; }
static B Name(const std::string& n, B v) { return by({0x08}) + nm(n) + v; }
static B Buffer(B size, B init) { return pkg(by({0x11}), size + init); }
static B Package(std::vector<B> e) { B body = by({(int)e.size()}); for (auto& x : e) body = body + x; return pkg(by({0x12}), body); }
static B CreateDWord(B src, B idx, const std::string& n) { return by({0x8A}) + src + idx + nm(n); }
static B CreateBit(B src, B idx, const std::string& n) { return by({0x8D}) + src + idx + nm(n); }
static B Index(B src, B i, B t = NONE) { return by({0x88}) + src + i + t; }
static B DerefOf(B x) { return by({0x83}) + x; }
static B SizeOf(B x) { return by({0x87}) + x; }
static B Concat(B a, B b, B t = NONE) { return by({0x73}) + a + b + t; }
static B ToHex(B x, B t = NONE) { return by({0x98}) + x + t; }
static B ToDec(B x, B t = NONE) { return by({0x97}) + x + t; }
static B ToInt(B x, B t = NONE) { return by({0x99}) + x + t; }
static B RefOf(B x) { return by({0x71}) + x; }
static B CondRefOf(B x, B t) { return by({0x5B, 0x12}) + x + t; }
static B Mid(B s, B i, B n, B t = NONE) { return by({0x9E}) + s + i + n + t; }
static B Region(const std::string& n, int space, B off, B len) { return by({0x5B, 0x80}) + nm(n) + by({space}) + off + len; }
static B Field(const std::string& region, int flags, std::vector<std::pair<std::string, uint32_t>> f) {
    B body = nm(region) + by({flags});
    for (auto& [n, bits] : f) body = body + (n.empty() ? by({0}) : seg(n)) + fieldlen(bits);
    return pkg(by({0x5B, 0x81}), body);
}
static B Scope(const std::string& n, B body) { return pkg(by({0x10}), nm(n) + body); }
static B Device(const std::string& n, B body) { return pkg(by({0x5B, 0x82}), nm(n) + body); }
static B Notify(B t, B v) { return by({0x86}) + t + v; }
static B Break() { return by({0xA5}); }
static B ObjType(B x) { return by({0x8E}) + x; }
static B Match(B p, int op1, B v1, int op2, B v2, B start) { return by({0x89}) + p + by({op1}) + v1 + by({op2}) + v2 + start; }
static B Divide(B a, B b, B rem, B quo) { return by({0x78}) + a + b + rem + quo; }
static B ShiftL(B a, B b) { return Op2(0x79, a, b); }
static B FindSetLeft(B a) { return by({0x81}) + a + NONE; }

static B table(B body, int rev) {
    B h(36, 0);
    memcpy(h.data(), "DSDT", 4);
    uint32_t len = (uint32_t)(36 + body.size());
    memcpy(h.data() + 4, &len, 4);
    h[8] = (uint8_t)rev;
    return h + body;
}

static int g_fail, g_pass;
static void expect_int(const char* path, uint64_t want) {
    Object* r = nullptr;
    Status st = eval_path(nullptr, path, nullptr, 0, &r);
    if (st != OK || !r || r->type != T_INT || r->value != want) {
        printf("FAIL %s: status %d type %d value 0x%llx, want 0x%llx\n", path, st, r ? r->type : -1,
               r ? (unsigned long long)r->value : 0ull, (unsigned long long)want);
        g_fail++;
    } else g_pass++;
    release(r);
}
static void expect_str(const char* path, const char* want) {
    Object* r = nullptr;
    Status st = eval_path(nullptr, path, nullptr, 0, &r);
    if (st != OK || !r || r->type != T_STR || strcmp((const char*)r->bytes, want)) {
        printf("FAIL %s: status %d type %d \"%s\", want \"%s\"\n", path, st, r ? r->type : -1,
               r && r->type == T_STR ? (const char*)r->bytes : "", want);
        g_fail++;
    } else g_pass++;
    release(r);
}
static void expect_fail(const char* path) {
    Object* r = nullptr;
    Status st = eval_path(nullptr, path, nullptr, 0, &r);
    if (st == OK) { printf("FAIL %s: succeeded, want an error\n", path); g_fail++; }
    else g_pass++;
    release(r);
}

static int run_unit() {
    g_quiet = 1;
    B body =
        // arithmetic, locals, If/Else, While, Break
        Method("T01", 0, Store(I(5), L(0)) + Add(L(0), I(7), L(1)) + Ret(Mul(L(1), I(3)))) +
        Method("T02", 0, Store(I(0), L(0)) + Store(I(0), L(1)) +
               While(LLess(L(0), I(10)), Inc(L(0)) + Add(L(1), L(0), L(1))) + Ret(L(1))) +
        Method("T03", 0, Store(I(0), L(0)) +
               While(I(1), Inc(L(0)) + If(LEqual(L(0), I(42)), Break())) + Ret(L(0))) +
        Method("T04", 1, If(LLess(A(0), I(3)), Ret(I(100))) + Else(Ret(I(200)))) +
        Method("T05", 0, Ret(nm("T04") + I(5))) +
        // recursion: factorial
        Method("FACT", 1, If(LLess(A(0), I(2)), Ret(I(1))) +
               Ret(Mul(A(0), nm("FACT") + Sub(A(0), I(1))))) +
        Method("T06", 0, Ret(nm("FACT") + I(10))) +
        // buffers and buffer fields
        Name("BUF0", Buffer(I(8), by({1, 2, 3, 4, 5, 6, 7, 8}))) +
        Method("T07", 0, CreateDWord(nm("BUF0"), I(1), "DW01") + Ret(nm("DW01"))) +
        Method("T08", 0, CreateDWord(nm("BUF0"), I(0), "DW00") + Store(I(0xAABBCCDD), nm("DW00")) +
               Ret(DerefOf(Index(nm("BUF0"), I(2))))) +
        Method("T09", 0, CreateBit(nm("BUF0"), I(63), "BIT7") + Store(I(1), nm("BIT7")) +
               Ret(DerefOf(Index(nm("BUF0"), I(7))))) +
        // packages, Index, DerefOf, SizeOf, Store into an element
        Name("PKG0", Package({I(10), I(20), S("thirty"), Package({I(40), I(41)})})) +
        Method("T10", 0, Ret(DerefOf(Index(nm("PKG0"), I(1))))) +
        Method("T11", 0, Ret(SizeOf(nm("PKG0")))) +
        Method("T12", 0, Store(I(99), Index(nm("PKG0"), I(0))) + Ret(DerefOf(Index(nm("PKG0"), I(0))))) +
        Method("T13", 0, Ret(DerefOf(Index(DerefOf(Index(nm("PKG0"), I(3))), I(1))))) +
        Method("T14", 0, Ret(DerefOf(Index(nm("PKG0"), I(2))))) +
        // strings
        Method("T15", 0, Ret(Concat(S("abc"), S("def")))) +
        Method("T16", 0, Ret(ToHex(I(0x1F)))) +
        Method("T17", 0, Ret(ToDec(I(1234)))) +
        Method("T18", 0, Ret(ToInt(S("0x1F")))) +
        Method("T19", 0, Ret(ToInt(S("77")))) +
        Method("T20", 0, Ret(Mid(S("hello world"), I(6), I(5)))) +
        Method("T21", 0, Ret(LEqual(S("abc"), S("abc")))) +
        Method("T22", 0, Ret(Concat(S("n="), I(0x2A)))) +
        // references: RefOf as an argument, written through
        Name("VAL0", I(1)) +
        Method("SETR", 1, Store(I(77), A(0))) +
        Method("T23", 0, nm("SETR") + RefOf(nm("VAL0")) + Ret(nm("VAL0"))) +
        Method("T24", 0, Ret(CondRefOf(nm("NOPE"), L(0)))) +
        Method("T25", 0, Ret(CondRefOf(nm("VAL0"), L(0)))) +
        Method("T26", 0, Ret(ObjType(nm("PKG0")))) +
        Method("T27", 0, Ret(Match(Package({I(5), I(9), I(12), I(20)}), 4 /*MGE*/, I(10), 3 /*MLT*/, I(15), I(0)))) +
        Method("T28", 0, Divide(I(17), I(5), L(0), L(1)) + Ret(Add(Mul(L(1), I(100)), L(0)))) +
        Method("T29", 0, Ret(FindSetLeft(ShiftL(I(1), I(40))))) +
        // I/O fields: byte access, preserve, a 3-bit field at bit 2
        Region("IOR0", 1, I(0x400), I(4)) +
        Field("IOR0", 0x01 /* ByteAcc, Preserve */, {{"FB0", 8}, {"", 2}, {"FB1", 3}, {"", 3}, {"FW2", 16}}) +
        Method("T30", 0, Store(I(0x5A), nm("FB0")) + Store(I(5), nm("FB1")) + Ret(nm("FB1"))) +
        Method("T31", 0, Store(I(0xBEEF), nm("FW2")) + Ret(nm("FW2"))) +
        // names made by a method are deleted when it returns, so it can run again
        Method("T32", 0, Name("TMP0", I(3)) + Ret(Add(nm("TMP0"), I(1)))) +
        // scopes, devices, _STA and _INI, Notify
        Scope("\\_SB", Device("DEV0", Name("_HID", S("MOS0001")) + Name("INIC", I(0)) +
                                       Method("_INI", 0, Inc(nm("INIC"))) +
                                       Method("_STA", 0, Ret(I(0x0F)))) +
                       Device("DEV1", Name("_HID", I(0x030AD041)) /* PNP0A03 */ +
                                       Method("_STA", 0, Ret(I(0))) +
                                       Name("INIC", I(0)) + Method("_INI", 0, Inc(nm("INIC"))))) +
        Method("T33", 0, Notify(nm("\\_SB.DEV0"), I(0x80)) + Ret(I(1))) +
        // an error: an undefined name stops the method
        Method("T34", 0, Ret(nm("UNDF"))) +
        // integer width: 64 bits in revision 2
        Method("T35", 0, Ret(Add(I(0xFFFFFFFF), I(1)))) +
        // the result of Store is the value stored
        Method("T36", 0, Ret(Add(Store(I(6), L(0)), L(0)))) +
        // deep recursion fails cleanly; moderate recursion works
        Method("DEEP", 1, If(LEqual(A(0), I(0)), Ret(I(0))) + Ret(Add(I(1), nm("DEEP") + Sub(A(0), I(1))))) +
        Method("T37", 0, Ret(nm("DEEP") + I(15))) +
        Method("T38", 0, Ret(nm("DEEP") + I(1000))) +
        // a deeply nested expression: Add(1, Add(1, ... 0))
        Method("T39", 0, Ret([] { B e = I(0); for (int i = 0; i < 400; i++) e = Add(I(1), e); return e; }()));
    static B t = table(body, 2);
    if (!load_table(t.data())) { printf("FAIL load\n"); return 1; }
    init_devices();
    expect_int("\\T01", 36);
    expect_int("\\T02", 55);
    expect_int("\\T03", 42);
    expect_int("\\T05", 200);
    expect_int("\\T06", 3628800);
    expect_int("\\T07", 0x05040302);
    expect_int("\\T08", 0xBB);
    expect_int("\\T09", 0x88);
    expect_int("\\T10", 20);
    expect_int("\\T11", 4);
    expect_int("\\T12", 99);
    expect_int("\\T13", 41);
    expect_str("\\T14", "thirty");
    expect_str("\\T15", "abcdef");
    expect_str("\\T16", "000000000000001F");
    expect_str("\\T17", "1234");
    expect_int("\\T18", 0x1F);
    expect_int("\\T19", 77);
    expect_str("\\T20", "world");
    expect_int("\\T21", ~0ull);
    expect_str("\\T22", "n=000000000000002A");
    expect_int("\\T23", 77);
    expect_int("\\T24", 0);
    expect_int("\\T25", ~0ull);
    expect_int("\\T26", 4);
    expect_int("\\T27", 2);
    expect_int("\\T28", 302);
    expect_int("\\T29", 41);
    expect_int("\\T30", 5);
    if (g_io[0x400] != 0x5A || g_io[0x401] != (5 << 2)) { printf("FAIL io bytes %llx %llx\n", (unsigned long long)g_io[0x400], (unsigned long long)g_io[0x401]); g_fail++; } else g_pass++;
    expect_int("\\T31", 0xBEEF);
    if (g_io[0x402] != 0xEF || g_io[0x403] != 0xBE) { printf("FAIL io word\n"); g_fail++; } else g_pass++;
    uint32_t before = node_count();
    expect_int("\\T32", 4);
    expect_int("\\T32", 4);
    if (node_count() != before) { printf("FAIL temporary names kept\n"); g_fail++; } else g_pass++;
    expect_int("\\_SB.DEV0.INIC", 1);
    expect_int("\\_SB.DEV1.INIC", 0);
    int n0 = g_notifies;
    expect_int("\\T33", 1);
    if (g_notifies != n0 + 1) { printf("FAIL notify\n"); g_fail++; } else g_pass++;
    expect_fail("\\T34");
    expect_int("\\T35", 0x100000000ull);
    expect_int("\\T36", 12);
    expect_int("\\T37", 15);
    uint32_t objs0 = object_count(), nodes0 = node_count();
    expect_fail("\\T38");
    expect_fail("\\T39");
    if (object_count() != objs0 || node_count() != nodes0) { printf("FAIL leak after a failed deep call\n"); g_fail++; } else g_pass++;
    Node* d0 = lookup(nullptr, "\\_SB.DEV0");
    Node* d1 = lookup(nullptr, "\\_SB.DEV1");
    if (!device_is(d0, "MOS0001") || !device_is(d1, "PNP0A03") || device_is(d0, "PNP0A03")) { printf("FAIL device_is\n"); g_fail++; } else g_pass++;
    // eval with arguments
    Object* a = make_int(1);
    Object* r = nullptr;
    if (eval_path(nullptr, "\\T04", &a, 1, &r) != OK || !r || r->value != 100) { printf("FAIL T04(1)\n"); g_fail++; } else g_pass++;
    release(a);
    release(r);
    // resources: IRQ (small) and Extended Interrupt descriptors
    uint8_t res[] = {0x23, 0x20, 0x00, 0x18, 0x89, 0x0A, 0x00, 0x0D, 0x02, 0x10, 0, 0, 0, 0x11, 0, 0, 0, 0x79, 0};
    Object* rb = make_buf(res, sizeof res);
    Irq q[4];
    int n = resource_irqs(rb, q, 4);
    release(rb);
    if (n != 3 || q[0].gsi != 5 || !q[0].level || !q[0].active_low || !q[0].shared || q[1].gsi != 16 || !q[1].level ||
        !q[1].active_low || q[2].gsi != 17) { printf("FAIL resource_irqs (%d)\n", n); g_fail++; } else g_pass++;
    // repeat everything: no objects may leak
    uint32_t objs = object_count();
    g_quiet = 2;
    for (int rep = 0; rep < 3; rep++) {
        const char* const names[] = {"\\T01","\\T02","\\T03","\\T05","\\T06","\\T07","\\T08","\\T09","\\T10","\\T11","\\T12",
            "\\T13","\\T14","\\T15","\\T16","\\T17","\\T18","\\T19","\\T20","\\T21","\\T22","\\T23","\\T24","\\T25","\\T26",
            "\\T27","\\T28","\\T29","\\T30","\\T31","\\T32","\\T34","\\T35","\\T36"};
        for (const char* p : names) { Object* r = nullptr; eval_path(nullptr, p, nullptr, 0, &r); release(r); }
    }
    if (object_count() != objs) { printf("FAIL leak: %u objects before, %u after\n", objs, object_count()); g_fail++; } else g_pass++;
    printf("HTEST aml interpreter %s %d checks passed, %d failed\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
    return g_fail != 0;
}
