// ACPI Machine Language interpreter (see aml.h). AML is executed straight from the table:
// one recursive-descent pass both parses and runs a term, and a table's top-level code is run
// like a method body whose names stay in the namespace. Method bodies are only parsed when
// called, after every table is loaded, so a call's argument count is always known.
#include "acpi/aml.h"
#include <stdarg.h>

#define NOINLINE __attribute__((noinline))

namespace aml {

namespace {

// ---------------------------------------------------------------- small helpers
void mset(void* d, int c, size_t n) { for (size_t i = 0; i < n; i++) ((uint8_t*)d)[i] = (uint8_t)c; }
void mcpy(void* d, const void* s, size_t n) { for (size_t i = 0; i < n; i++) ((uint8_t*)d)[i] = ((const uint8_t*)s)[i]; }
int mcmp(const void* a, const void* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint8_t x = ((const uint8_t*)a)[i], y = ((const uint8_t*)b)[i];
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}
size_t slen(const char* s) { size_t n = 0; while (s[n]) n++; return n; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) a++, b++; return *a == *b; }

constexpr int MAX_CALL_DEPTH = 24;      // nested method calls
constexpr int MAX_TERM_DEPTH = 256;     // nested terms, calls included
constexpr uintptr_t STACK_BUDGET = 16384;   // bytes of stack the interpreter may use (of 32 KiB)
constexpr uint64_t LOOP_TIMEOUT = 30ull * 10000000;   // While: 30 s, in 100 ns units
constexpr uint32_t MAX_PKG = 1u << 16;

Node g_root;
uint64_t g_ones = ~0ull;     // integer width: 32 bits for revision 1 tables
bool g_width_set, g_inited;
uint32_t g_nodes, g_objects;
int g_calls, g_terms, g_entries;
uintptr_t g_stack_base;

// Public entry points nest (eval_int from a PCI region's address lookup): the outermost one
// marks where the interpreter's stack starts.
struct Entry {
    Entry() { if (!g_entries++) g_stack_base = (uintptr_t)__builtin_frame_address(0); }
    ~Entry() { g_entries--; }
};
uint32_t g_errors;

int width_bits() { return g_ones == ~0ull ? 64 : 32; }

// ---------------------------------------------------------------- objects
Object* new_obj(Type t) {
    Object* o = new Object();
    if (!o) return nullptr;
    mset(o, 0, sizeof *o);
    o->refs = 1;
    o->type = t;
    g_objects++;
    return o;
}

Object* ref(Object* o) {
    if (o) o->refs++;
    return o;
}

Object* new_bytes(Type t, const void* data, uint32_t len, uint32_t cap) {
    Object* o = new_obj(t);
    if (!o) return nullptr;
    if (cap < len) cap = len;
    o->bytes = new uint8_t[cap + 1];
    if (!o->bytes) { delete o; g_objects--; return nullptr; }
    mset(o->bytes, 0, cap + 1);
    if (data) mcpy(o->bytes, data, len);
    o->len = t == T_STR ? len : cap;
    return o;
}

Object* new_pkg(uint32_t n) {
    Object* o = new_obj(T_PKG);
    if (!o) return nullptr;
    if (n) {
        o->elems = new Object*[n];
        if (!o->elems) { delete o; g_objects--; return nullptr; }
        for (uint32_t i = 0; i < n; i++) o->elems[i] = nullptr;
    }
    o->len = n;
    return o;
}

// The value semantics of Store: integers, strings and buffers are copied, packages deeply.
Object* copy_value(Object* v) {
    if (!v) return nullptr;
    switch (v->type) {
    case T_INT: return make_int(v->value);
    case T_STR: return new_bytes(T_STR, v->bytes, v->len, v->len);
    case T_BUF: return new_bytes(T_BUF, v->bytes, v->len, v->len);
    case T_PKG: {
        Object* p = new_pkg(v->len);
        if (!p) return nullptr;
        for (uint32_t i = 0; i < v->len; i++) p->elems[i] = copy_value(v->elems[i]);
        return p;
    }
    default: return ref(v);
    }
}

// ---------------------------------------------------------------- the namespace
Node* child_of(Node* parent, const void* seg) {
    for (Node* c = parent->child; c; c = c->next)
        if (!mcmp(c->name, seg, 4)) return c;
    return nullptr;
}

Node* add_child(Node* parent, const void* seg, Object* o) {
    Node* n = new Node();
    if (!n) return nullptr;
    mset(n, 0, sizeof *n);
    mcpy(n->name, seg, 4);
    n->parent = parent;
    n->obj = o;
    Node** tail = &parent->child;
    while (*tail) tail = &(*tail)->next;
    *tail = n;
    g_nodes++;
    return n;
}

void delete_node(Node* n) {
    Node** pp = &n->parent->child;
    while (*pp && *pp != n) pp = &(*pp)->next;
    if (*pp) *pp = n->next;
    release(n->obj);
    delete n;
    g_nodes--;
}

bool is_lead(uint8_t c) { return c == '_' || (c >= 'A' && c <= 'Z'); }
bool is_name_char(uint8_t c) { return is_lead(c) || (c >= '0' && c <= '9'); }
bool is_name_start(uint8_t c) { return is_lead(c) || c == '\\' || c == '^' || c == 0x2E || c == 0x2F; }

// A NameString, pointing at its segments in the AML (or in a caller's buffer).
struct Name {
    bool root;
    uint8_t up;      // ^ prefixes
    uint8_t n;       // segments
    const uint8_t* seg;
};

Node* resolve(Node* scope, const Name& nm) {
    Node* n = nm.root ? &g_root : scope;
    for (int i = 0; i < nm.up; i++) {
        if (!n->parent) return nullptr;
        n = n->parent;
    }
    if (nm.n == 0) return n;
    if (!nm.root && !nm.up && nm.n == 1) {         // a single name is searched for upwards
        for (Node* s = n; s; s = s->parent)
            if (Node* c = child_of(s, nm.seg)) return c;
        return nullptr;
    }
    for (int i = 0; i < nm.n && n; i++) n = child_of(n, nm.seg + 4 * i);
    return n;
}

// Text path to a Name: "\\_SB.PCI0", "^PCI0.S08", "_PRT" (segments padded with '_').
bool parse_path(const char* path, uint8_t* buf, int max_segs, Name& nm) {
    nm = {};
    if (*path == '\\') nm.root = true, path++;
    else while (*path == '^') nm.up++, path++;
    nm.seg = buf;
    while (*path) {
        if (nm.n >= max_segs) return false;
        uint8_t* s = buf + 4 * nm.n;
        int k = 0;
        while (*path && *path != '.') {
            if (k >= 4 || !is_name_char((uint8_t)*path)) return false;
            s[k++] = (uint8_t)*path++;
        }
        if (!k || !is_lead(s[0])) return false;
        while (k < 4) s[k++] = '_';
        nm.n++;
        if (*path == '.') path++;
    }
    return true;
}

// ---------------------------------------------------------------- interpreter state
enum Flow : uint8_t { F_NONE, F_RETURN, F_BREAK, F_CONTINUE };

struct Frame {
    Object* args[7];
    Object* locals[8];
    Object* ret;
    Node* temps;
};

struct St {
    const uint8_t* p;
    const uint8_t* end;
    Node* scope;
    Frame* f;       // null while a table loads
    Flow flow;
    bool err;
};

bool fail(St& s, const char* what) {
    if (!s.err) {
        char path[128];
        host::log("aml: %s (byte %02x in %s)", what, s.p < s.end ? *s.p : 0, path_of(s.scope, path, sizeof path));
        g_errors++;
    }
    s.err = true;
    return false;
}

bool pkg_value(St& s, uint32_t* out) {
    if (s.p >= s.end) return fail(s, "truncated PkgLength");
    uint8_t b0 = *s.p++;
    uint32_t n = b0 >> 6, len;
    if (!n) {
        len = b0 & 0x3F;
    } else {
        if (s.p + n > s.end) return fail(s, "truncated PkgLength");
        len = b0 & 0x0F;
        for (uint32_t i = 0; i < n; i++) len |= (uint32_t)s.p[i] << (4 + 8 * i);
        s.p += n;
    }
    *out = len;
    return true;
}

// PkgLength counts from its own first byte; *endp is the end of the package.
bool pkg_end(St& s, const uint8_t** endp) {
    const uint8_t* start = s.p;
    uint32_t len;
    if (!pkg_value(s, &len)) return false;
    *endp = start + len;
    if (*endp > s.end || *endp < s.p) return fail(s, "PkgLength out of range");
    return true;
}

bool name_string(St& s, Name& nm) {
    nm = {};
    if (s.p >= s.end) return fail(s, "truncated name");
    if (*s.p == '\\') nm.root = true, s.p++;
    else while (s.p < s.end && *s.p == '^') nm.up++, s.p++;
    if (s.p >= s.end) return fail(s, "truncated name");
    uint8_t c = *s.p;
    if (c == 0x00) { s.p++; return true; }                 // NullName
    if (c == 0x2E) nm.n = 2, s.p++;                         // DualNamePrefix
    else if (c == 0x2F) {                                   // MultiNamePrefix
        if (s.p + 1 >= s.end) return fail(s, "truncated name");
        nm.n = s.p[1];
        s.p += 2;
    } else nm.n = 1;
    if (s.p + 4 * nm.n > s.end) return fail(s, "truncated name");
    for (int i = 0; i < nm.n; i++)
        if (!is_lead(s.p[4 * i])) return fail(s, "bad name");
    nm.seg = s.p;
    s.p += 4 * nm.n;
    return true;
}

Object* term(St& s);
void exec(St& s, const uint8_t* end);
Object* call(St& s, Node* m, Object** args, int n);
bool to_int(St& s, Object* o, uint64_t* v);

// A TermArg: a value is required.
Object* arg(St& s) {
    Object* o = term(s);
    if (!o && !s.err) fail(s, "missing value");
    return o;
}

bool arg_int(St& s, uint64_t* v) {
    Object* o = arg(s);
    if (!o) return false;
    bool ok = to_int(s, o, v);
    release(o);
    return ok;
}

// Creates the last segment of nm in its scope. A name that exists is reported and kept
// (Device and the other scopes are entered again instead). Takes `o`.
Node* create(St& s, const Name& nm, Object* o, bool* existed = nullptr) {
    if (existed) *existed = false;
    if (!o) { fail(s, "out of memory"); return nullptr; }
    if (!nm.n) { release(o); fail(s, "empty name"); return nullptr; }
    Name parent = nm;
    parent.n--;
    Node* scope = nm.root || nm.up || nm.n > 1 ? resolve(s.scope, parent) : s.scope;
    if (!scope) { release(o); fail(s, "scope of a new name not found"); return nullptr; }
    const uint8_t* last = nm.seg + 4 * (nm.n - 1);
    if (Node* ex = child_of(scope, last)) {
        if (existed) *existed = true;
        else {
            char path[128];
            host::log("aml: %s already exists", path_of(ex, path, sizeof path));
        }
        release(o);
        return ex;
    }
    Node* n = add_child(scope, last, o);
    if (!n) { release(o); fail(s, "out of memory"); return nullptr; }
    if (s.f) { n->temp_next = s.f->temps; s.f->temps = n; }
    return n;
}

// ---------------------------------------------------------------- conversions
Object* deref(St& s, Object* o);

uint64_t hex_value(const uint8_t* p, uint32_t n, bool* ok) {
    uint64_t v = 0;
    *ok = true;
    uint32_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == '\t')) i++;
    if (i + 1 < n && p[i] == '0' && (p[i + 1] == 'x' || p[i + 1] == 'X')) i += 2;
    for (; i < n && p[i]; i++) {
        uint8_t c = p[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = v << 4 | d;
    }
    return v & g_ones;
}

bool to_int(St& s, Object* o, uint64_t* v) {
    switch (o->type) {
    case T_INT: *v = o->value & g_ones; return true;
    case T_STR: { bool ok; *v = hex_value(o->bytes, o->len, &ok); return true; }
    case T_BUF: {
        uint64_t x = 0;
        uint32_t n = o->len < (uint32_t)width_bits() / 8 ? o->len : width_bits() / 8;
        for (uint32_t i = 0; i < n; i++) x |= (uint64_t)o->bytes[i] << (8 * i);
        *v = x;
        return true;
    }
    case T_REF: {
        Object* d = deref(s, o);
        if (!d) return false;
        bool ok = d->type != T_REF && to_int(s, d, v);
        release(d);
        return ok || fail(s, "reference is not an integer");
    }
    default: return fail(s, "not an integer");
    }
}

const char HEX[] = "0123456789ABCDEF";

Object* int_to_hex_string(uint64_t v) {
    char t[17];
    int n = width_bits() / 4;
    for (int i = 0; i < n; i++) t[i] = HEX[(v >> (4 * (n - 1 - i))) & 15];
    return new_bytes(T_STR, t, n, n);
}

// Implicit conversions of an operand to the type an operator needs (ACPI 19.3.5.4).
Object* to_buffer(St& s, Object* o) {
    switch (o->type) {
    case T_BUF: return ref(o);
    case T_INT: {
        uint8_t b[8];
        for (int i = 0; i < 8; i++) b[i] = (uint8_t)(o->value >> (8 * i));
        return new_bytes(T_BUF, b, width_bits() / 8, 0);
    }
    case T_STR: return new_bytes(T_BUF, o->bytes, o->len + 1, 0);   // with its NUL
    case T_REF: {
        Object* d = deref(s, o);
        if (!d) return nullptr;
        Object* r = d->type == T_REF ? nullptr : to_buffer(s, d);
        release(d);
        if (!r) fail(s, "not a buffer");
        return r;
    }
    default: fail(s, "not a buffer"); return nullptr;
    }
}

Object* to_string(St& s, Object* o) {
    switch (o->type) {
    case T_STR: return ref(o);
    case T_INT: return int_to_hex_string(o->value);
    case T_BUF: {   // "XX XX ..." as ACPICA's implicit conversion
        uint32_t n = o->len ? o->len * 3 - 1 : 0;
        Object* r = new_bytes(T_STR, nullptr, n, n);
        if (!r) return nullptr;
        for (uint32_t i = 0; i < o->len; i++) {
            r->bytes[3 * i] = HEX[o->bytes[i] >> 4];
            r->bytes[3 * i + 1] = HEX[o->bytes[i] & 15];
            if (i + 1 < o->len) r->bytes[3 * i + 2] = ' ';
        }
        return r;
    }
    case T_REF: {
        Object* d = deref(s, o);
        if (!d) return nullptr;
        Object* r = d->type == T_REF ? nullptr : to_string(s, d);
        release(d);
        if (!r) fail(s, "not a string");
        return r;
    }
    default: fail(s, "not a string"); return nullptr;
    }
}

Object* bool_obj(bool b) { return make_int(b ? g_ones : 0); }

// ---------------------------------------------------------------- operation regions and fields
Node* ancestor_device(Node* n) {
    for (n = n ? n->parent : nullptr; n; n = n->parent)
        if (type_of(n) == T_DEVICE) return n;
    return nullptr;
}

bool is_root_bridge(Node* d) { return device_is(d, "PNP0A08") || device_is(d, "PNP0A03"); }

// The bus, device and function of the PCI device `d` (whose _ADR gives device and function;
// the bus comes from the root bridge's _BBN or the parent bridge's secondary bus register).
bool pci_address(Node* d, uint16_t* seg, uint8_t* bus, uint8_t* dev, uint8_t* fn, int depth = 0) {
    if (!d || depth > 16) return false;
    uint64_t adr = 0;
    eval_int(d, "_ADR", &adr);
    *dev = (uint8_t)(adr >> 16);
    *fn = (uint8_t)adr;
    if (is_root_bridge(d)) {
        uint64_t bbn = 0, sg = 0;
        if (child_of(d, "_BBN")) eval_int(d, "_BBN", &bbn);
        if (child_of(d, "_SEG")) eval_int(d, "_SEG", &sg);
        *seg = (uint16_t)sg;
        *bus = (uint8_t)bbn;
        return true;
    }
    Node* parent = ancestor_device(d);
    if (!parent) return false;
    uint16_t ps;
    uint8_t pb, pd, pf;
    if (!pci_address(parent, &ps, &pb, &pd, &pf, depth + 1)) return false;
    *seg = ps;
    *bus = is_root_bridge(parent) ? pb : (uint8_t)host::pci_read(ps, pb, pd, pf, 0x19, 8);
    return true;
}

bool region_pci(Object* r) {
    if (r->pci_known) return true;
    Node* d = ancestor_device(r->node);
    if (!d || !pci_address(d, &r->seg, &r->bus, &r->dev, &r->fn)) {
        char path[128];
        host::log("aml: no PCI address for %s", path_of(r->node, path, sizeof path));
        return false;
    }
    r->pci_known = true;
    return true;
}

bool region_check(St& s, Object* r, uint64_t off, int bytes) {
    if (off + bytes > r->length) return fail(s, "access beyond an operation region");
    return true;
}

uint64_t region_read(St& s, Object* r, uint64_t off, int bytes) {
    if (!region_check(s, r, off, bytes)) return 0;
    uint64_t a = r->value + off;
    switch (r->kind) {
    case SPACE_MEMORY: return host::mem_read(a, bytes * 8);
    case SPACE_IO: return host::io_read((uint32_t)a, bytes * 8);
    case SPACE_PCI: return region_pci(r) ? host::pci_read(r->seg, r->bus, r->dev, r->fn, (uint16_t)a, bytes * 8) : ~0ull;
    case SPACE_TABLE: {
        uint64_t v = 0;
        mcpy(&v, (const void*)(uintptr_t)a, bytes);
        return v;
    }
    default: return 0;   // no handler (embedded controller, SMBus...): reads as zero
    }
}

void region_write(St& s, Object* r, uint64_t off, int bytes, uint64_t v) {
    if (!region_check(s, r, off, bytes)) return;
    uint64_t a = r->value + off;
    switch (r->kind) {
    case SPACE_MEMORY: host::mem_write(a, bytes * 8, v); break;
    case SPACE_IO: host::io_write((uint32_t)a, bytes * 8, v); break;
    case SPACE_PCI: if (region_pci(r)) host::pci_write(r->seg, r->bus, r->dev, r->fn, (uint16_t)a, bytes * 8, v); break;
    default: break;
    }
}

bool write_field(St& s, Object* f, Object* v);
Object* read_field(St& s, Object* f);

// Access width in bytes: the field's AccessType, or for AnyAcc the narrowest width up to a
// dword in which the field fits in one aligned access (bytes when there is none).
int access_bytes(const Object* f) {
    switch (f->flags & 0x0F) {
    case 1: return 1;
    case 2: return 2;
    case 3: return 4;
    case 4: return 8;
    case 5: return 1;
    default:
        for (int w = 1; w <= 4; w *= 2)
            if (f->bit_off / (8 * w) == (f->bit_off + f->bit_len - 1) / (8 * w)) return w;
        return 1;
    }
}

uint64_t datum_read(St& s, Object* f, uint64_t off, int w) {
    switch (f->kind) {
    case FIELD_REGION: return region_read(s, f->node->obj, off, w);
    case FIELD_BANK: {
        Object* bv = make_int(f->bank_value);
        write_field(s, f->obj, bv);
        release(bv);
        return region_read(s, f->node->obj, off, w);
    }
    case FIELD_INDEX: {
        Object* iv = make_int(off);
        bool ok = write_field(s, f->node->obj, iv);
        release(iv);
        if (!ok) return 0;
        Object* d = read_field(s, f->obj);
        uint64_t v = 0;
        if (d) to_int(s, d, &v);
        release(d);
        return v;
    }
    }
    return 0;
}

void datum_write(St& s, Object* f, uint64_t off, int w, uint64_t v) {
    switch (f->kind) {
    case FIELD_REGION: region_write(s, f->node->obj, off, w, v); break;
    case FIELD_BANK: {
        Object* bv = make_int(f->bank_value);
        write_field(s, f->obj, bv);
        release(bv);
        region_write(s, f->node->obj, off, w, v);
        break;
    }
    case FIELD_INDEX: {
        Object* iv = make_int(off);
        bool ok = write_field(s, f->node->obj, iv);
        release(iv);
        Object* dv = make_int(v);
        if (ok) write_field(s, f->obj, dv);
        release(dv);
        break;
    }
    }
}

uint64_t get_bits(const uint8_t* b, uint32_t pos, uint32_t n) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++)
        if (b[(pos + i) / 8] >> ((pos + i) % 8) & 1) v |= 1ull << i;
    return v;
}

void put_bits(uint8_t* b, uint32_t pos, uint32_t n, uint64_t v) {
    for (uint32_t i = 0; i < n; i++) {
        uint8_t m = (uint8_t)(1u << ((pos + i) % 8));
        if (v >> i & 1) b[(pos + i) / 8] |= m;
        else b[(pos + i) / 8] &= (uint8_t)~m;
    }
}

// A field value is an integer if it fits in one, else a buffer.
Object* bits_object(const uint8_t* b, uint32_t nbits) {
    if (nbits <= (uint32_t)width_bits()) return make_int(get_bits(b, 0, nbits));
    return new_bytes(T_BUF, b, (nbits + 7) / 8, 0);
}

// A value's bytes (little-endian for integers), into buf of n bytes (zero-padded).
bool value_bytes(St& s, Object* v, uint8_t* buf, uint32_t n) {
    mset(buf, 0, n);
    switch (v->type) {
    case T_INT: for (uint32_t i = 0; i < n && i < 8; i++) buf[i] = (uint8_t)(v->value >> (8 * i)); return true;
    case T_BUF:
    case T_STR: mcpy(buf, v->bytes, v->len < n ? v->len : n); return true;
    case T_REF: {
        Object* d = deref(s, v);
        bool ok = d && d->type != T_REF && value_bytes(s, d, buf, n);
        release(d);
        return ok || fail(s, "bad field value");
    }
    default: return fail(s, "bad field value");
    }
}

NOINLINE Object* read_field(St& s, Object* f) {
    uint32_t nbytes = (f->bit_len + 7) / 8;
    uint8_t small[16];
    uint8_t* out = nbytes <= sizeof small ? small : new uint8_t[nbytes];
    if (!out) { fail(s, "out of memory"); return nullptr; }
    mset(out, 0, nbytes);
    int w = access_bytes(f);
    uint32_t wb = 8 * w;
    uint64_t first = f->bit_off / wb, last = (f->bit_off + f->bit_len - 1) / wb;
    for (uint64_t d = first; d <= last && !s.err; d++) {
        uint64_t v = datum_read(s, f, d * w, w);
        uint32_t lo = d == first ? f->bit_off % wb : 0;                       // datum bits used
        uint32_t hi = d == last ? (f->bit_off + f->bit_len - 1) % wb + 1 : wb;
        uint32_t pos = (uint32_t)(d * wb + lo - f->bit_off);                 // field bit
        uint64_t chunk = (v >> lo) & (hi - lo == 64 ? ~0ull : (1ull << (hi - lo)) - 1);
        put_bits(out, pos, hi - lo, chunk);
    }
    Object* r = s.err ? nullptr : bits_object(out, f->bit_len);
    if (out != small) delete[] out;
    return r;
}

NOINLINE bool write_field(St& s, Object* f, Object* v) {
    uint32_t nbytes = (f->bit_len + 7) / 8;
    uint8_t small[16];
    uint8_t* in = nbytes <= sizeof small ? small : new uint8_t[nbytes];
    if (!in) return fail(s, "out of memory");
    bool ok = value_bytes(s, v, in, nbytes);
    int w = access_bytes(f);
    uint32_t wb = 8 * w;
    uint64_t first = f->bit_off / wb, last = (f->bit_off + f->bit_len - 1) / wb;
    int rule = (f->flags >> 5) & 3;
    for (uint64_t d = first; ok && d <= last && !s.err; d++) {
        uint32_t lo = d == first ? f->bit_off % wb : 0;
        uint32_t hi = d == last ? (f->bit_off + f->bit_len - 1) % wb + 1 : wb;
        uint64_t mask = (hi - lo == 64 ? ~0ull : (1ull << (hi - lo)) - 1) << lo;
        uint64_t old = 0;
        if (mask != (wb == 64 ? ~0ull : (1ull << wb) - 1)) {   // part of the datum: per UpdateRule
            if (rule == 0) old = datum_read(s, f, d * w, w);
            else if (rule == 1) old = ~0ull;
        }
        uint32_t pos = (uint32_t)(d * wb + lo - f->bit_off);
        uint64_t chunk = get_bits(in, pos, hi - lo);
        uint64_t nv = (old & ~mask) | (chunk << lo & mask);
        if (wb < 64) nv &= (1ull << wb) - 1;
        datum_write(s, f, d * w, w, nv);
    }
    if (in != small) delete[] in;
    return ok && !s.err;
}

NOINLINE Object* read_buffield(St& s, Object* f) {
    Object* b = f->obj;
    if ((uint64_t)f->bit_off + f->bit_len > (uint64_t)b->len * 8) { fail(s, "buffer field beyond its buffer"); return nullptr; }
    if (f->bit_len <= (uint32_t)width_bits()) return make_int(get_bits(b->bytes, f->bit_off, f->bit_len));
    uint32_t n = (f->bit_len + 7) / 8;
    Object* r = new_bytes(T_BUF, nullptr, n, n);
    if (!r) return nullptr;
    for (uint32_t i = 0; i < f->bit_len; i++)
        put_bits(r->bytes, i, 1, get_bits(b->bytes, f->bit_off + i, 1));
    return r;
}

NOINLINE bool write_buffield(St& s, Object* f, Object* v) {
    Object* b = f->obj;
    if ((uint64_t)f->bit_off + f->bit_len > (uint64_t)b->len * 8) return fail(s, "buffer field beyond its buffer");
    uint32_t n = (f->bit_len + 7) / 8;
    uint8_t small[16];
    uint8_t* in = n <= sizeof small ? small : new uint8_t[n];
    if (!in) return fail(s, "out of memory");
    bool ok = value_bytes(s, v, in, n);
    for (uint32_t i = 0; ok && i < f->bit_len; i++) put_bits(b->bytes, f->bit_off + i, 1, get_bits(in, i, 1));
    if (in != small) delete[] in;
    return ok;
}

// ---------------------------------------------------------------- values of names, references
NOINLINE Object* node_value(St& s, Node* n) {
    Object* o = n->obj;
    if (!o) { fail(s, "name without a value"); return nullptr; }
    switch (o->type) {
    case T_METHOD: return call(s, n, nullptr, 0);
    case T_FIELD: return read_field(s, o);
    case T_BUFFIELD: return read_buffield(s, o);
    default: return ref(o);
    }
}

Node* ref_target(St& s, const Object* r) {
    if (r->kind == REF_NODE) return r->node;
    if (r->kind == REF_NAME) {
        St t{r->bytes, r->bytes + r->len, r->node, nullptr, F_NONE, false};
        Name nm;
        if (!name_string(t, nm)) return nullptr;
        return resolve(r->node, nm);
    }
    return nullptr;
}

// DerefOf: the value a reference points at (an element, a byte, a named object's value).
NOINLINE Object* deref(St& s, Object* o) {
    if (o->type == T_STR) {     // DerefOf of a string: the object it names
        uint8_t buf[4 * 32];
        Name nm;
        if (!parse_path((const char*)o->bytes, buf, 32, nm)) { fail(s, "bad path string"); return nullptr; }
        Node* n = resolve(s.scope, nm);
        if (!n) { fail(s, "path string names nothing"); return nullptr; }
        return node_value(s, n);
    }
    if (o->type != T_REF) return ref(o);
    if (o->kind == REF_INDEX) {
        Object* t = o->obj;
        if (o->value >= t->len) { fail(s, "index out of range"); return nullptr; }
        if (t->type == T_PKG) {
            Object* e = t->elems[o->value];
            if (!e) { fail(s, "uninitialized package element"); return nullptr; }
            return ref(e);
        }
        return make_int(t->bytes[o->value]);
    }
    Node* n = ref_target(s, o);
    if (!n) { fail(s, "reference to nothing"); return nullptr; }
    return node_value(s, n);
}

// ---------------------------------------------------------------- targets and Store
enum TargetKind : uint8_t { TG_NONE, TG_LOCAL, TG_ARG, TG_DEBUG, TG_NODE, TG_REF };
struct Target {
    TargetKind k = TG_NONE;
    uint8_t i = 0;
    Node* node = nullptr;
    Object* ref = nullptr;     // owned
};

void drop(Target& t) { release(t.ref); t.ref = nullptr; }

// SuperName or Target. With `soft`, a name that does not resolve is not an error (t.k stays
// TG_NONE and *missing is set): CondRefOf.
NOINLINE bool target(St& s, Target& t, bool soft = false, bool* missing = nullptr) {
    t = {};
    if (s.p >= s.end) return fail(s, "missing target");
    uint8_t c = *s.p;
    if (c == 0x00) { s.p++; return true; }
    if (c >= 0x60 && c <= 0x67) {
        if (!s.f) return fail(s, "local outside a method");
        s.p++; t.k = TG_LOCAL; t.i = c - 0x60;
        return true;
    }
    if (c >= 0x68 && c <= 0x6E) {
        if (!s.f) return fail(s, "argument outside a method");
        s.p++; t.k = TG_ARG; t.i = c - 0x68;
        return true;
    }
    if (c == 0x5B && s.p + 1 < s.end && s.p[1] == 0x31) { s.p += 2; t.k = TG_DEBUG; return true; }
    if (is_name_start(c)) {
        Name nm;
        if (!name_string(s, nm)) return false;
        Node* n = resolve(s.scope, nm);
        if (!n) {
            if (soft) { if (missing) *missing = true; return true; }
            return fail(s, "undefined name");
        }
        t.k = TG_NODE;
        t.node = n;
        return true;
    }
    Object* r = term(s);                    // Index, RefOf, DerefOf, or a method returning one
    if (!r) return s.err ? false : fail(s, "bad target");
    if (r->type != T_REF) { release(r); return fail(s, "target is not a reference"); }
    t.k = TG_REF;
    t.ref = r;
    return true;
}

void debug_print(Object* v) {
    switch (v->type) {
    case T_INT: host::log("aml debug: 0x%llx", (unsigned long long)v->value); break;
    case T_STR: host::log("aml debug: \"%s\"", (const char*)v->bytes); break;
    case T_BUF: host::log("aml debug: buffer of %u bytes", v->len); break;
    case T_PKG: host::log("aml debug: package of %u elements", v->len); break;
    default: host::log("aml debug: object of type %d", v->type); break;
    }
}

bool store_node(St& s, Node* n, Object* v);

bool store_ref(St& s, Object* r, Object* v) {
    if (r->kind == REF_INDEX) {
        Object* t = r->obj;
        if (r->value >= t->len) return fail(s, "index out of range");
        if (t->type == T_PKG) {
            Object* c = copy_value(v);
            if (!c) return fail(s, "out of memory");
            release(t->elems[r->value]);
            t->elems[r->value] = c;
            return true;
        }
        uint64_t x;
        if (!to_int(s, v, &x)) return false;
        t->bytes[r->value] = (uint8_t)x;
        return true;
    }
    Node* n = ref_target(s, r);
    return n ? store_node(s, n, v) : fail(s, "reference to nothing");
}

// Store to a named object: fields are written, integers, strings and buffers keep their type
// (a buffer its size), other objects are replaced by a copy.
NOINLINE bool store_node(St& s, Node* n, Object* v) {
    Object* cur = n->obj;
    Object* nv = nullptr;
    switch (cur ? cur->type : T_UNINIT) {
    case T_FIELD: return write_field(s, cur, v);
    case T_BUFFIELD: return write_buffield(s, cur, v);
    case T_INT: {
        uint64_t x;
        if (!to_int(s, v, &x)) return false;
        nv = make_int(x);
        break;
    }
    case T_STR: nv = to_string(s, v); break;
    case T_BUF: {
        Object* b = to_buffer(s, v);
        if (!b) return false;
        mset(cur->bytes, 0, cur->len);
        mcpy(cur->bytes, b->bytes, b->len < cur->len ? b->len : cur->len);
        release(b);
        return true;
    }
    case T_UNINIT:
    case T_PKG:
    case T_REF: nv = copy_value(v); break;
    case T_DEBUG: debug_print(v); return true;
    default: return fail(s, "cannot store to this object");
    }
    if (!nv) return s.err ? false : fail(s, "out of memory");
    release(n->obj);
    n->obj = nv;
    return true;
}

NOINLINE bool store(St& s, Target& t, Object* v) {
    switch (t.k) {
    case TG_NONE: return true;
    case TG_DEBUG: debug_print(v); return true;
    case TG_LOCAL: {
        Object* c = copy_value(v);
        if (!c) return fail(s, "out of memory");
        release(s.f->locals[t.i]);
        s.f->locals[t.i] = c;
        return true;
    }
    case TG_ARG: {
        Object* a = s.f->args[t.i];
        if (a && a->type == T_REF) return store_ref(s, a, v);   // RefOf passed in: write through
        Object* c = copy_value(v);
        if (!c) return fail(s, "out of memory");
        release(a);
        s.f->args[t.i] = c;
        return true;
    }
    case TG_NODE: return store_node(s, t.node, v);
    case TG_REF: return store_ref(s, t.ref, v);
    }
    return false;
}

// The current value of a SuperName (Increment, SizeOf...): no method is called.
NOINLINE Object* target_value(St& s, Target& t) {
    switch (t.k) {
    case TG_LOCAL:
    case TG_ARG: {
        Object* o = t.k == TG_LOCAL ? s.f->locals[t.i] : s.f->args[t.i];
        if (!o) { fail(s, "uninitialized local or argument"); return nullptr; }
        if (o->type == T_REF) return deref(s, o);
        return ref(o);
    }
    case TG_NODE: {
        Object* o = t.node->obj;
        if (o && o->type == T_METHOD) { fail(s, "method used as a value"); return nullptr; }
        return node_value(s, t.node);
    }
    case TG_REF: return deref(s, t.ref);
    default: fail(s, "no value"); return nullptr;
    }
}

// The node a SuperName names (Notify, Acquire...), through references in locals and args.
Node* target_node(St& s, Target& t) {
    if (t.k == TG_NODE) return t.node;
    Object* o = t.k == TG_REF ? t.ref : t.k == TG_LOCAL ? s.f->locals[t.i] : t.k == TG_ARG ? s.f->args[t.i] : nullptr;
    if (o && o->type == T_REF && o->kind != REF_INDEX) return ref_target(s, o);
    return nullptr;
}

// ---------------------------------------------------------------- method calls
void free_frame(Frame& f) {
    for (Object*& a : f.args) release(a), a = nullptr;
    for (Object*& l : f.locals) release(l), l = nullptr;
    release(f.ret);
    f.ret = nullptr;
    while (Node* n = f.temps) {
        f.temps = n->temp_next;
        delete_node(n);
    }
}

// Takes the args. A method that returns nothing gives 0.
NOINLINE Object* call(St& s, Node* m, Object** args, int n) {
    Object* mo = m->obj;
    if (mo->native) {
        Object* r = nullptr;
        int rc = mo->native(args, n, &r);
        for (int i = 0; i < n; i++) release(args[i]);
        if (rc) { release(r); fail(s, "built-in method failed"); return nullptr; }
        return r ? r : make_int(0);
    }
    if (g_calls >= MAX_CALL_DEPTH) {
        for (int i = 0; i < n; i++) release(args[i]);
        fail(s, "methods nest too deep");
        return nullptr;
    }
    Frame* f = new Frame();
    if (!f) { fail(s, "out of memory"); return nullptr; }
    mset(f, 0, sizeof *f);
    for (int i = 0; i < n && i < 7; i++) f->args[i] = args[i];
    St ms{mo->code, mo->code + mo->len, m, f, F_NONE, false};
    g_calls++;
    exec(ms, ms.end);
    g_calls--;
    Object* r = f->ret;
    f->ret = nullptr;
    free_frame(*f);
    delete f;
    if (ms.err) {
        release(r);
        s.err = true;      // the error is reported; the whole call chain is abandoned
        return nullptr;
    }
    return r ? r : make_int(0);
}

NOINLINE Object* call_by_name(St& s, Node* n) {
    Object* m = n->obj;
    int nargs = m->flags & 7;
    Object* args[7] = {};
    for (int i = 0; i < nargs; i++) {
        args[i] = arg(s);
        if (!args[i]) {
            for (int k = 0; k < i; k++) release(args[k]);
            return nullptr;
        }
    }
    return call(s, n, args, nargs);
}

NOINLINE Object* name_term(St& s) {
    Name nm;
    if (!name_string(s, nm)) return nullptr;
    Node* n = resolve(s.scope, nm);
    if (!n) {
        fail(s, "undefined name");
        return nullptr;
    }
    if (n->obj && n->obj->type == T_METHOD) return call_by_name(s, n);
    return node_value(s, n);
}

// ---------------------------------------------------------------- data objects
NOINLINE Object* buffer_op(St& s) {
    const uint8_t* end;
    if (!pkg_end(s, &end)) return nullptr;
    const uint8_t* saved = s.end;
    s.end = end;
    uint64_t size;
    bool ok = arg_int(s, &size);
    s.end = saved;
    if (!ok) return nullptr;
    uint32_t init = (uint32_t)(end - s.p);
    if (size > (1u << 20)) { fail(s, "buffer too large"); return nullptr; }
    Object* b = new_bytes(T_BUF, s.p, init, (uint32_t)size);
    s.p = end;
    if (!b) fail(s, "out of memory");
    return b;
}

NOINLINE Object* package_op(St& s, bool var) {
    const uint8_t* end;
    if (!pkg_end(s, &end)) return nullptr;
    const uint8_t* saved = s.end;
    s.end = end;
    uint64_t n = 0;
    if (var) {
        if (!arg_int(s, &n)) { s.end = saved; return nullptr; }
    } else if (s.p < end) n = *s.p++;
    if (n > MAX_PKG) { s.end = saved; fail(s, "package too large"); return nullptr; }
    Object* p = new_pkg((uint32_t)n);
    if (!p) { s.end = saved; fail(s, "out of memory"); return nullptr; }
    for (uint32_t i = 0; s.p < end && !s.err; i++) {
        Object* e;
        if (is_name_start(*s.p)) {          // a name: resolved when used (it may come later)
            const uint8_t* at = s.p;
            Name nm;
            if (!name_string(s, nm)) break;
            e = new_obj(T_REF);
            if (e) {
                Node* t = resolve(s.scope, nm);
                if (t) {
                    e->kind = REF_NODE;
                    e->node = t;
                } else {
                    e->kind = REF_NAME;
                    e->node = s.scope;
                    e->len = (uint32_t)(s.p - at);
                    e->bytes = new uint8_t[e->len];
                    if (e->bytes) mcpy(e->bytes, at, e->len);
                    else { release(e); e = nullptr; }
                }
            }
            if (!e) fail(s, "out of memory");
        } else {
            e = arg(s);
        }
        if (i < n) p->elems[i] = e;
        else release(e);
    }
    s.end = saved;
    s.p = end;
    if (s.err) { release(p); return nullptr; }
    return p;
}

// ---------------------------------------------------------------- named objects
NOINLINE bool scope_op(St& s, uint8_t kind) {   // 0x10 Scope, 0x82 Device, 0x83 Processor, 0x84 PowerRes, 0x85 ThermalZone
    const uint8_t* end;
    if (!pkg_end(s, &end)) return false;
    Name nm;
    if (!name_string(s, nm)) return false;
    Node* n;
    if (kind == 0x10) {
        n = resolve(s.scope, nm);
        if (!n) {
            fail(s, "Scope of an undefined name");
            if (!s.f) { s.err = false; s.p = end; return true; }   // skip it, go on loading
            return false;
        }
    } else {
        Object* o = new_obj(kind == 0x82 ? T_DEVICE : kind == 0x83 ? T_PROCESSOR : kind == 0x84 ? T_POWER : T_THERMAL);
        if (o && kind == 0x83) {
            if (s.p + 6 > end) { release(o); return fail(s, "truncated Processor"); }
            o->length = (uint64_t)s.p[0] << 8 | s.p[5];
            o->value = (uint32_t)s.p[1] | (uint32_t)s.p[2] << 8 | (uint32_t)s.p[3] << 16 | (uint32_t)s.p[4] << 24;
            s.p += 6;
        } else if (o && kind == 0x84) {
            if (s.p + 3 > end) { release(o); return fail(s, "truncated PowerResource"); }
            o->value = s.p[0];
            o->length = (uint32_t)s.p[1] | (uint32_t)s.p[2] << 8;
            s.p += 3;
        }
        bool existed;
        n = create(s, nm, o, &existed);
        if (!n) return false;
    }
    Node* saved = s.scope;
    s.scope = n;
    exec(s, end);
    s.scope = saved;
    if (s.err && !s.f) { s.err = false; s.flow = F_NONE; }   // loading: drop the rest of this block only
    if (!s.err && !s.flow) s.p = end;
    return !s.err;
}

NOINLINE bool method_op(St& s) {
    const uint8_t* end;
    if (!pkg_end(s, &end)) return false;
    Name nm;
    if (!name_string(s, nm)) return false;
    if (s.p >= end) return fail(s, "truncated Method");
    Object* m = new_obj(T_METHOD);
    if (m) {
        m->flags = *s.p++;
        m->code = s.p;
        m->len = (uint32_t)(end - s.p);
    }
    Node* n = create(s, nm, m);
    if (n && n->obj == m) m->node = n;
    s.p = end;
    return n != nullptr;
}

NOINLINE bool name_op(St& s) {
    Name nm;
    if (!name_string(s, nm)) return false;
    Object* v = arg(s);
    if (!v) return false;
    // Name (X, ...) owns its value: a copy, so a constant shared elsewhere is not changed
    Object* c = copy_value(v);
    release(v);
    return create(s, nm, c) != nullptr;
}

NOINLINE bool alias_op(St& s) {
    Name src, dst;
    if (!name_string(s, src) || !name_string(s, dst)) return false;
    Node* t = resolve(s.scope, src);
    if (!t) return fail(s, "Alias of an undefined name");
    return create(s, dst, ref(t->obj)) != nullptr;
}

NOINLINE bool region_op(St& s) {
    Name nm;
    if (!name_string(s, nm)) return false;
    if (s.p >= s.end) return fail(s, "truncated OperationRegion");
    uint8_t space = *s.p++;
    if (space == SPACE_TABLE) space = 0xFF;   // that code is DataTableRegion's: no handler here
    uint64_t off, len;
    if (!arg_int(s, &off) || !arg_int(s, &len)) return false;
    Object* r = new_obj(T_REGION);
    if (r) {
        r->kind = space;
        r->value = off;
        r->length = len;
    }
    Node* n = create(s, nm, r);
    if (n && n->obj == r) r->node = n;
    return n != nullptr;
}

NOINLINE bool data_region_op(St& s) {
    Name nm;
    if (!name_string(s, nm)) return false;
    Object* a[3] = {};
    bool ok = true;
    for (int i = 0; i < 3 && ok; i++) ok = (a[i] = arg(s)) && a[i]->type == T_STR;
    const void* t = ok ? host::find_table((const char*)a[0]->bytes, (const char*)a[1]->bytes, (const char*)a[2]->bytes) : nullptr;
    for (Object* o : a) release(o);
    if (!ok) return s.err ? false : fail(s, "bad DataTableRegion");
    Object* r = new_obj(T_REGION);
    if (r) {
        r->kind = SPACE_TABLE;
        r->value = (uintptr_t)t;
        r->length = t ? ((const uint32_t*)t)[1] : 0;
    }
    Node* n = create(s, nm, r);
    if (n && n->obj == r) r->node = n;
    return n != nullptr;
}

// The FieldList of Field, IndexField and BankField: field units over `base`'s source.
NOINLINE bool field_list(St& s, const uint8_t* end, const Object& base) {
    uint64_t bit = 0;
    uint8_t flags = base.flags, attrib = 0;
    while (s.p < end && !s.err) {
        uint8_t c = *s.p;
        uint32_t len;
        if (c == 0x00) {                                  // ReservedField
            s.p++;
            if (!pkg_value(s, &len)) return false;
            bit += len;
        } else if (c == 0x01) {                           // AccessField
            if (s.p + 3 > end) return fail(s, "truncated AccessField");
            flags = (uint8_t)((flags & 0xF0) | (s.p[1] & 0x0F));
            attrib = s.p[2];
            s.p += 3;
        } else if (c == 0x03) {                           // ExtendedAccessField
            if (s.p + 4 > end) return fail(s, "truncated ExtendedAccessField");
            flags = (uint8_t)((flags & 0xF0) | (s.p[1] & 0x0F));
            attrib = s.p[2];
            s.p += 4;
        } else if (c == 0x02) {                           // ConnectField (GPIO, serial buses)
            s.p++;
            if (s.p < end && *s.p == 0x11) {
                Object* b = term(s);
                release(b);
            } else {
                Name nm;
                if (!name_string(s, nm)) return false;
            }
        } else {
            if (s.p + 4 > end || !is_lead(c)) return fail(s, "bad field name");
            const uint8_t* seg = s.p;
            s.p += 4;
            if (!pkg_value(s, &len)) return false;
            Object* f = new_obj(T_FIELD);
            if (!f) return fail(s, "out of memory");
            f->kind = base.kind;
            f->node = base.node;
            f->obj = ref(base.obj);
            f->bank_value = base.bank_value;
            f->flags = flags;
            f->attrib = attrib;
            f->bit_off = (uint32_t)bit;
            f->bit_len = len;
            Name nm{false, 0, 1, seg};
            if (len && !create(s, nm, f)) return false;
            if (!len) release(f);
            bit += len;
        }
    }
    s.p = end;
    return !s.err;
}

Node* name_node(St& s, const char* what) {
    Name nm;
    if (!name_string(s, nm)) return nullptr;
    Node* n = resolve(s.scope, nm);
    if (!n) fail(s, what);
    return n;
}

NOINLINE bool field_op(St& s, uint8_t op) {   // 0x81 Field, 0x86 IndexField, 0x87 BankField
    const uint8_t* end;
    if (!pkg_end(s, &end)) return false;
    const uint8_t* saved = s.end;
    s.end = end;
    Object base;
    mset(&base, 0, sizeof base);
    bool ok = true;
    if (op == 0x81) {
        base.kind = FIELD_REGION;
        base.node = name_node(s, "Field of an undefined region");
        ok = base.node && type_of(base.node) == T_REGION;
    } else if (op == 0x86) {
        base.kind = FIELD_INDEX;
        base.node = name_node(s, "IndexField of an undefined index");
        Node* data = base.node ? name_node(s, "IndexField of an undefined data field") : nullptr;
        ok = data && type_of(base.node) == T_FIELD && type_of(data) == T_FIELD;
        if (ok) base.obj = data->obj;
    } else {
        base.kind = FIELD_BANK;
        base.node = name_node(s, "BankField of an undefined region");
        Node* bank = base.node ? name_node(s, "BankField of an undefined bank") : nullptr;
        ok = bank && type_of(base.node) == T_REGION && type_of(bank) == T_FIELD;
        uint64_t v = 0;
        if (ok) ok = arg_int(s, &v);
        if (ok) base.obj = bank->obj, base.bank_value = v;
    }
    if (ok && s.p >= end) ok = fail(s, "truncated field");
    if (ok) {
        base.flags = *s.p++;
        ok = field_list(s, end, base);
    } else if (!s.err) {
        fail(s, "field of the wrong kind of object");
    }
    s.end = saved;
    if (!ok && !s.f) { s.err = false; ok = true; }    // loading: skip this field list
    s.p = end;
    return ok;
}

NOINLINE bool create_field_op(St& s, uint8_t op) {   // CreateBit/Byte/Word/DWord/QWordField, CreateField
    Object* b = arg(s);
    if (!b) return false;
    if (b->type != T_BUF) { release(b); return fail(s, "CreateField of a non-buffer"); }
    uint64_t index, bits = 0;
    bool ok = arg_int(s, &index);
    if (ok && op == 0x13) ok = arg_int(s, &bits);
    Name nm;
    if (ok) ok = name_string(s, nm);
    if (!ok) { release(b); return false; }
    Object* f = new_obj(T_BUFFIELD);
    if (!f) { release(b); return fail(s, "out of memory"); }
    f->obj = b;
    switch (op) {
    case 0x8D: f->bit_off = (uint32_t)index; f->bit_len = 1; break;
    case 0x8C: f->bit_off = (uint32_t)index * 8; f->bit_len = 8; break;
    case 0x8B: f->bit_off = (uint32_t)index * 8; f->bit_len = 16; break;
    case 0x8A: f->bit_off = (uint32_t)index * 8; f->bit_len = 32; break;
    case 0x8F: f->bit_off = (uint32_t)index * 8; f->bit_len = 64; break;
    default: f->bit_off = (uint32_t)index; f->bit_len = (uint32_t)bits; break;
    }
    if ((uint64_t)f->bit_off + f->bit_len > (uint64_t)b->len * 8 || !f->bit_len) {
        release(f);
        return fail(s, "buffer field beyond its buffer");
    }
    // in a method called again, the field is made again (the old one was deleted on return)
    return create(s, nm, f) != nullptr;
}

NOINLINE bool sync_op(St& s, uint8_t op) {   // 0x01 Mutex, 0x02 Event
    Name nm;
    if (!name_string(s, nm)) return false;
    Object* o = new_obj(op == 0x01 ? T_MUTEX : T_EVENT);
    if (o && op == 0x01) {
        if (s.p >= s.end) { release(o); return fail(s, "truncated Mutex"); }
        o->flags = *s.p++ & 0x0F;
    }
    return create(s, nm, o) != nullptr;
}

// ---------------------------------------------------------------- operators
uint64_t bin_op(uint8_t op, uint64_t a, uint64_t b, bool* div0) {
    switch (op) {
    case 0x72: return a + b;
    case 0x74: return a - b;
    case 0x77: return a * b;
    case 0x79: return b >= 64 ? 0 : a << b;
    case 0x7A: return b >= 64 ? 0 : a >> b;
    case 0x7B: return a & b;
    case 0x7C: return ~(a & b);
    case 0x7D: return a | b;
    case 0x7E: return ~(a | b);
    case 0x7F: return a ^ b;
    case 0x85: if (!b) { *div0 = true; return 0; } return a % b;
    }
    return 0;
}

NOINLINE Object* binary(St& s, uint8_t op) {
    uint64_t a, b;
    if (!arg_int(s, &a) || !arg_int(s, &b)) return nullptr;
    bool div0 = false;
    Object* r = make_int(bin_op(op, a, b, &div0) & g_ones);
    if (div0) { release(r); fail(s, "division by zero"); return nullptr; }
    Target t;
    if (!target(s, t) || !store(s, t, r)) { drop(t); release(r); return nullptr; }
    drop(t);
    return r;
}

NOINLINE Object* divide(St& s) {
    uint64_t a, b;
    if (!arg_int(s, &a) || !arg_int(s, &b)) return nullptr;
    if (!b) { fail(s, "division by zero"); return nullptr; }
    Object* rem = make_int(a % b);
    Object* quo = make_int(a / b);
    Target tr, tq;
    bool ok = target(s, tr) && target(s, tq) && store(s, tr, rem) && store(s, tq, quo);
    drop(tr);
    drop(tq);
    release(rem);
    if (!ok) { release(quo); return nullptr; }
    return quo;
}

NOINLINE Object* unary(St& s, uint8_t op) {   // Not, FindSetLeftBit, FindSetRightBit, FromBCD, ToBCD
    uint64_t a;
    if (!arg_int(s, &a)) return nullptr;
    uint64_t r = 0;
    switch (op) {
    case 0x80: r = ~a & g_ones; break;
    case 0x81: for (int i = 63; i >= 0; i--) if (a >> i & 1) { r = i + 1; break; } break;
    case 0x82: for (int i = 0; i < 64; i++) if (a >> i & 1) { r = i + 1; break; } break;
    case 0x28: for (uint64_t m = 1; a; a >>= 4, m *= 10) r += (a & 15) * m; break;
    case 0x29: for (int sh = 0; a && sh < 64; a /= 10, sh += 4) r |= (a % 10) << sh; break;
    }
    Object* o = make_int(r & g_ones);
    Target t;
    if (!target(s, t) || !store(s, t, o)) { drop(t); release(o); return nullptr; }
    drop(t);
    return o;
}

NOINLINE Object* incdec(St& s, bool inc) {
    Target t;
    if (!target(s, t)) return nullptr;
    Object* v = target_value(s, t);
    uint64_t x = 0;
    bool ok = v && to_int(s, v, &x);
    release(v);
    Object* r = ok ? make_int((inc ? x + 1 : x - 1) & g_ones) : nullptr;
    if (ok && !store(s, t, r)) { release(r); r = nullptr; }
    drop(t);
    return r;
}

// LEqual, LGreater, LLess (and their LNot forms): by the first operand's type.
int compare(St& s, Object* a, Object* b, bool* ok) {
    *ok = true;
    if (a->type == T_INT || a->type == T_REF) {
        uint64_t x, y;
        if (!to_int(s, a, &x) || !to_int(s, b, &y)) { *ok = false; return 0; }
        return x < y ? -1 : x > y;
    }
    Object* c = a->type == T_STR ? to_string(s, b) : a->type == T_BUF ? to_buffer(s, b) : nullptr;
    if (!c) { *ok = false; if (!s.err) fail(s, "cannot compare"); return 0; }
    uint32_t n = a->len < c->len ? a->len : c->len;
    int r = mcmp(a->bytes, c->bytes, n);
    if (!r) r = a->len < c->len ? -1 : a->len > c->len;
    release(c);
    return r;
}

NOINLINE Object* logical(St& s, uint8_t op, bool negate) {
    Object* a = arg(s);
    Object* b = a ? arg(s) : nullptr;
    if (!b) { release(a); return nullptr; }
    bool ok = true, r = false;
    if (op == 0x90 || op == 0x91) {
        uint64_t x, y;
        ok = to_int(s, a, &x) && to_int(s, b, &y);
        r = op == 0x90 ? x && y : x || y;
    } else {
        int c = compare(s, a, b, &ok);
        r = op == 0x93 ? c == 0 : op == 0x94 ? c > 0 : c < 0;
    }
    release(a);
    release(b);
    if (!ok) return nullptr;
    return bool_obj(negate ? !r : r);
}

NOINLINE Object* concat(St& s) {
    Object* a = arg(s);
    Object* b = a ? arg(s) : nullptr;
    if (!b) { release(a); return nullptr; }
    Object* r = nullptr;
    if (a->type == T_INT) {
        uint64_t x = a->value, y;
        if (to_int(s, b, &y)) {
            int w = width_bits() / 8;
            uint8_t t[16];
            for (int i = 0; i < w; i++) t[i] = (uint8_t)(x >> (8 * i)), t[w + i] = (uint8_t)(y >> (8 * i));
            r = new_bytes(T_BUF, t, 2 * w, 0);
        }
    } else if (a->type == T_STR || a->type == T_BUF) {
        Object* c = a->type == T_STR ? to_string(s, b) : to_buffer(s, b);
        if (c) {
            r = new_bytes(a->type, a->bytes, a->len, a->len + c->len);
            if (r) mcpy(r->bytes + a->len, c->bytes, c->len), r->len = a->len + c->len;
            release(c);
        }
    } else {
        fail(s, "Concatenate of this type");
    }
    release(a);
    release(b);
    if (!r) return nullptr;
    Target t;
    if (!target(s, t) || !store(s, t, r)) { drop(t); release(r); return nullptr; }
    drop(t);
    return r;
}

// The length of a resource template up to (not including) its end tag.
uint32_t template_body(const Object* b) {
    uint32_t i = 0;
    while (i < b->len) {
        uint8_t tag = b->bytes[i];
        if (!(tag & 0x80)) {
            if (((tag >> 3) & 0x0F) == 0x0F) return i;
            i += 1 + (tag & 7);
        } else {
            if (i + 3 > b->len) return i;
            i += 3 + (b->bytes[i + 1] | b->bytes[i + 2] << 8);
        }
    }
    return b->len < i ? b->len : i;
}

NOINLINE Object* concat_res(St& s) {
    Object* a = arg(s);
    Object* b = a ? arg(s) : nullptr;
    if (!b) { release(a); return nullptr; }
    Object* r = nullptr;
    if (a->type == T_BUF && b->type == T_BUF) {
        uint32_t la = template_body(a), lb = template_body(b);
        r = new_bytes(T_BUF, a->bytes, la, la + lb + 2);
        if (r) {
            mcpy(r->bytes + la, b->bytes, lb);
            r->bytes[la + lb] = 0x79;
            r->bytes[la + lb + 1] = 0;
        }
    } else {
        fail(s, "ConcatenateResTemplate of a non-buffer");
    }
    release(a);
    release(b);
    if (!r) return nullptr;
    Target t;
    if (!target(s, t) || !store(s, t, r)) { drop(t); release(r); return nullptr; }
    drop(t);
    return r;
}

NOINLINE Object* index_op(St& s) {
    Object* src = arg(s);
    if (!src) return nullptr;
    if (src->type == T_REF) {          // Index (DerefOf (...)) or a reference in an argument
        Object* d = deref(s, src);
        release(src);
        if (!d) return nullptr;
        src = d;
    }
    uint64_t i;
    if (!arg_int(s, &i)) { release(src); return nullptr; }
    if (src->type != T_PKG && src->type != T_BUF && src->type != T_STR) { release(src); fail(s, "Index of a non-package"); return nullptr; }
    if (i >= src->len) { release(src); fail(s, "index out of range"); return nullptr; }
    Object* r = new_obj(T_REF);
    if (!r) { release(src); fail(s, "out of memory"); return nullptr; }
    r->kind = REF_INDEX;
    r->obj = src;
    r->value = i;
    Target t;
    if (!target(s, t) || !store(s, t, r)) { drop(t); release(r); return nullptr; }
    drop(t);
    return r;
}

bool match_one(St& s, uint8_t op, Object* e, Object* v, bool* ok) {
    if (op == 0) return true;   // MTR
    int c = compare(s, e, v, ok);
    if (!*ok) return false;
    switch (op) {
    case 1: return c == 0;
    case 2: return c <= 0;
    case 3: return c < 0;
    case 4: return c >= 0;
    case 5: return c > 0;
    }
    return false;
}

NOINLINE Object* match_op(St& s) {
    Object* p = arg(s);
    if (!p) return nullptr;
    Object* v1 = nullptr;
    Object* v2 = nullptr;
    uint8_t op1 = 0, op2 = 0;
    uint64_t start = 0;
    bool ok = p->type == T_PKG;
    if (ok && s.p < s.end) op1 = *s.p++;
    ok = ok && (v1 = arg(s));
    if (ok && s.p < s.end) op2 = *s.p++;
    ok = ok && (v2 = arg(s)) && arg_int(s, &start);
    uint64_t found = g_ones;
    for (uint64_t i = start; ok && i < p->len; i++) {
        Object* e = p->elems[i];
        if (!e || (e->type != T_INT && e->type != T_STR && e->type != T_BUF)) continue;
        bool m1 = match_one(s, op1, e, v1, &ok);
        if (ok && m1 && match_one(s, op2, e, v2, &ok) && ok) { found = i; break; }
    }
    if (!ok && !s.err) fail(s, "bad Match");
    release(p);
    release(v1);
    release(v2);
    return ok ? make_int(found) : nullptr;
}

NOINLINE Object* mid_op(St& s) {
    Object* src = arg(s);
    if (!src) return nullptr;
    uint64_t idx, len;
    if (!arg_int(s, &idx) || !arg_int(s, &len)) { release(src); return nullptr; }
    Object* r = nullptr;
    if (src->type == T_STR || src->type == T_BUF) {
        uint64_t n = idx >= src->len ? 0 : src->len - idx < len ? src->len - idx : len;
        r = new_bytes(src->type, src->bytes + (n ? idx : 0), (uint32_t)n, (uint32_t)n);
    } else {
        fail(s, "Mid of a non-string");
    }
    release(src);
    if (!r) return nullptr;
    Target t;
    if (!target(s, t) || !store(s, t, r)) { drop(t); release(r); return nullptr; }
    drop(t);
    return r;
}

Object* decimal_string(uint64_t v) {
    char t[24];
    int n = 0;
    do t[n++] = (char)('0' + v % 10), v /= 10; while (v);
    char u[24];
    for (int i = 0; i < n; i++) u[i] = t[n - 1 - i];
    return new_bytes(T_STR, u, n, n);
}

// ToBuffer, ToDecimalString, ToHexString, ToInteger, ToString.
NOINLINE Object* convert_op(St& s, uint8_t op) {
    Object* v = arg(s);
    if (!v) return nullptr;
    uint64_t maxlen = ~0ull;
    if (op == 0x9C && !arg_int(s, &maxlen)) { release(v); return nullptr; }
    if (v->type == T_REF) {
        Object* d = deref(s, v);
        release(v);
        if (!d) return nullptr;
        v = d;
    }
    Object* r = nullptr;
    switch (op) {
    case 0x96: r = to_buffer(s, v); break;
    case 0x99:
        if (v->type == T_STR) {                    // "0x..." hexadecimal, else decimal
            const uint8_t* p = v->bytes;
            uint64_t x = 0;
            bool okh;
            if (v->len > 1 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) x = hex_value(p, v->len, &okh);
            else for (uint32_t i = 0; i < v->len && p[i] >= '0' && p[i] <= '9'; i++) x = x * 10 + (p[i] - '0');
            r = make_int(x & g_ones);
        } else {
            uint64_t x;
            if (to_int(s, v, &x)) r = make_int(x);
        }
        break;
    case 0x97:
    case 0x98:
        if (v->type == T_INT) {
            r = op == 0x97 ? decimal_string(v->value) : int_to_hex_string(v->value);
        } else if (v->type == T_STR) {
            r = ref(v);
        } else if (v->type == T_BUF) {     // "1,2,3" or "0x01,0x02,0x03"
            uint32_t cap = v->len * 5 + 1, n = 0;
            char* t = new char[cap];
            if (!t) break;
            for (uint32_t i = 0; i < v->len; i++) {
                if (i) t[n++] = ',';
                uint8_t b = v->bytes[i];
                if (op == 0x98) t[n++] = '0', t[n++] = 'x', t[n++] = HEX[b >> 4], t[n++] = HEX[b & 15];
                else {
                    if (b >= 100) t[n++] = (char)('0' + b / 100);
                    if (b >= 10) t[n++] = (char)('0' + b / 10 % 10);
                    t[n++] = (char)('0' + b % 10);
                }
            }
            r = new_bytes(T_STR, t, n, n);
            delete[] t;
        } else {
            fail(s, "cannot convert to a string");
        }
        break;
    case 0x9C:
        if (v->type == T_BUF) {
            uint32_t n = 0;
            while (n < v->len && v->bytes[n] && n < maxlen) n++;
            r = new_bytes(T_STR, v->bytes, n, n);
        } else {
            fail(s, "ToString of a non-buffer");
        }
        break;
    }
    release(v);
    if (!r) { if (!s.err) fail(s, "conversion failed"); return nullptr; }
    Target t;
    if (!target(s, t) || !store(s, t, r)) { drop(t); release(r); return nullptr; }
    drop(t);
    return r;
}

NOINLINE Object* sizeof_op(St& s) {
    Target t;
    if (!target(s, t)) return nullptr;
    Object* v = target_value(s, t);
    drop(t);
    if (!v) return nullptr;
    Object* r = nullptr;
    if (v->type == T_STR || v->type == T_BUF || v->type == T_PKG) r = make_int(v->len);
    else fail(s, "SizeOf of this object");
    release(v);
    return r;
}

NOINLINE Object* object_type_op(St& s) {
    Target t;
    if (!target(s, t)) return nullptr;
    Object* o = nullptr;
    if (t.k == TG_NODE) o = t.node->obj;
    else if (t.k == TG_LOCAL) o = s.f->locals[t.i];
    else if (t.k == TG_ARG) o = s.f->args[t.i];
    else if (t.k == TG_DEBUG) { drop(t); return make_int(T_DEBUG); }
    Object* d = nullptr;
    if (t.k == TG_REF || (o && o->type == T_REF)) {
        Node* n = target_node(s, t);
        if (n) o = n->obj;
        else if ((d = deref(s, t.k == TG_REF ? t.ref : o))) o = d;
    }
    uint64_t type = !o ? 0 : o->type == T_SCOPE ? 0 : o->type == T_REF ? 0 : o->type;
    release(d);
    drop(t);
    return s.err ? nullptr : make_int(type);
}

NOINLINE Object* refof_op(St& s, bool cond) {
    Target t;
    bool missing = false;
    if (!target(s, t, cond, &missing)) return nullptr;
    Object* r = nullptr;
    if (missing || (t.k == TG_LOCAL && !s.f->locals[t.i]) || (t.k == TG_ARG && !s.f->args[t.i])) {
        drop(t);
        if (!cond) { fail(s, "RefOf of nothing"); return nullptr; }
        Target out;
        if (!target(s, out)) return nullptr;
        drop(out);
        return bool_obj(false);
    }
    if (t.k == TG_NODE) {
        r = new_obj(T_REF);
        if (r) r->kind = REF_NODE, r->node = t.node;
    } else if (t.k == TG_REF) {
        r = ref(t.ref);
    } else if (t.k == TG_LOCAL || t.k == TG_ARG) {   // a reference held in a local stays one
        Object* o = t.k == TG_LOCAL ? s.f->locals[t.i] : s.f->args[t.i];
        r = o->type == T_REF ? ref(o) : nullptr;
        if (!r) { drop(t); fail(s, "RefOf a local is not supported"); return nullptr; }
    } else {
        drop(t);
        fail(s, "RefOf of this target");
        return nullptr;
    }
    drop(t);
    if (!r) { fail(s, "out of memory"); return nullptr; }
    if (!cond) return r;
    Target out;
    bool ok = target(s, out) && store(s, out, r);
    drop(out);
    release(r);
    return ok ? bool_obj(true) : nullptr;
}

NOINLINE Object* copy_object_op(St& s) {
    Object* v = arg(s);
    if (!v) return nullptr;
    Target t;
    if (!target(s, t)) { release(v); return nullptr; }
    Object* c = copy_value(v);
    bool ok = c != nullptr;
    if (ok) {
        if (t.k == TG_LOCAL || t.k == TG_ARG) {
            Object*& slot = t.k == TG_LOCAL ? s.f->locals[t.i] : s.f->args[t.i];
            release(slot);
            slot = c;
        } else if (t.k == TG_NODE) {
            release(t.node->obj);
            t.node->obj = c;
        } else {
            ok = store(s, t, c);
            release(c);
        }
    }
    drop(t);
    if (!ok) { release(v); return s.err ? nullptr : (fail(s, "out of memory"), nullptr); }
    return v;
}

NOINLINE Object* notify_op(St& s) {
    Target t;
    if (!target(s, t)) return nullptr;
    uint64_t v;
    Node* n = target_node(s, t);
    drop(t);
    if (!arg_int(s, &v)) return nullptr;
    if (!n) { fail(s, "Notify of a non-object"); return nullptr; }
    host::notify(n, (uint32_t)v);
    return nullptr;
}

// Acquire, Release, Signal, Wait, Reset: one caller at a time (see aml.h), so a mutex is
// always free and an event only counts signals.
NOINLINE Object* sync_ops(St& s, uint8_t op) {
    Target t;
    if (!target(s, t)) return nullptr;
    Node* n = target_node(s, t);
    drop(t);
    Object* o = n ? n->obj : nullptr;
    Type want = op == 0x23 || op == 0x27 ? T_MUTEX : T_EVENT;
    uint64_t timeout = 0;
    if (op == 0x23) {
        if (s.p + 2 > s.end) { fail(s, "truncated Acquire"); return nullptr; }
        timeout = s.p[0] | s.p[1] << 8;
        s.p += 2;
    } else if (op == 0x25 && !arg_int(s, &timeout)) {
        return nullptr;
    }
    if (!o || o->type != want) { fail(s, "synchronization object of the wrong type"); return nullptr; }
    switch (op) {
    case 0x23: o->count++; return make_int(0);
    case 0x27: if (o->count) o->count--; return nullptr;
    case 0x24: o->count++; return nullptr;
    case 0x26: o->count = 0; return nullptr;
    case 0x25:
        if (o->count) { o->count--; return make_int(0); }
        if (timeout && timeout != 0xFFFF) host::sleep_ms((uint32_t)timeout);
        return make_int(g_ones);   // timed out: no one else can signal it
    }
    return nullptr;
}

NOINLINE Object* load_table_op(St& s) {
    Object* a[6] = {};
    bool ok = true;
    for (int i = 0; i < 6 && ok; i++) ok = (a[i] = arg(s)) != nullptr;
    bool loaded = false;
    if (ok && a[0]->type == T_STR && a[1]->type == T_STR && a[2]->type == T_STR) {
        if (const void* t = host::find_table((const char*)a[0]->bytes, (const char*)a[1]->bytes, (const char*)a[2]->bytes))
            loaded = load_table(t);
    }
    for (Object* o : a) release(o);
    return ok ? bool_obj(loaded) : nullptr;
}

NOINLINE Object* load_op(St& s) {
    Name nm;
    if (!name_string(s, nm)) return nullptr;
    Target t;
    if (!target(s, t)) return nullptr;
    host::log("aml: Load of a table from a region is not supported");
    Object* r = bool_obj(false);
    bool ok = store(s, t, r);
    drop(t);
    release(r);
    return ok ? bool_obj(false) : nullptr;
}

// ---------------------------------------------------------------- control flow
NOINLINE bool if_op(St& s) {
    const uint8_t* end;
    if (!pkg_end(s, &end)) return false;
    const uint8_t* saved = s.end;
    s.end = end;
    uint64_t c;
    bool ok = arg_int(s, &c);
    s.end = saved;
    if (!ok) return false;
    if (c) {
        exec(s, end);
        if (s.err || s.flow) return !s.err;
    }
    s.p = end;
    if (s.p < s.end && *s.p == 0xA1) {      // Else
        s.p++;
        const uint8_t* eend;
        if (!pkg_end(s, &eend)) return false;
        if (!c) {
            exec(s, eend);
            if (s.err || s.flow) return !s.err;
        }
        s.p = eend;
    }
    return true;
}

NOINLINE bool while_op(St& s) {
    const uint8_t* end;
    if (!pkg_end(s, &end)) return false;
    const uint8_t* cond = s.p;
    uint64_t start = host::ticks_100ns();
    for (uint32_t iter = 0;; iter++) {
        if ((iter & 1023) == 1023 && host::ticks_100ns() - start > LOOP_TIMEOUT) return fail(s, "While loop timed out");
        s.p = cond;
        const uint8_t* saved = s.end;
        s.end = end;
        uint64_t c;
        bool ok = arg_int(s, &c);
        s.end = saved;
        if (!ok) return false;
        if (!c) break;
        exec(s, end);
        if (s.err) return false;
        if (s.flow == F_BREAK) { s.flow = F_NONE; break; }
        if (s.flow == F_CONTINUE) s.flow = F_NONE;
        if (s.flow == F_RETURN) return true;
    }
    s.p = end;
    return true;
}

NOINLINE bool return_op(St& s) {
    Object* v = arg(s);
    if (!v) return false;
    if (s.f) {
        release(s.f->ret);
        // a reference to a local would outlive it: return the value
        s.f->ret = v;
    } else {
        release(v);
    }
    s.flow = F_RETURN;
    return true;
}

// ---------------------------------------------------------------- the term dispatcher
NOINLINE Object* ext_term(St& s) {
    if (s.p >= s.end) { fail(s, "truncated opcode"); return nullptr; }
    uint8_t op = *s.p++;
    switch (op) {
    case 0x01: case 0x02: sync_op(s, op); return nullptr;
    case 0x12: return refof_op(s, true);
    case 0x13: create_field_op(s, 0x13); return nullptr;
    case 0x1F: return load_table_op(s);
    case 0x20: return load_op(s);
    case 0x21: { uint64_t us; if (arg_int(s, &us)) host::stall_us((uint32_t)(us > 100 ? 100 : us)); return nullptr; }
    case 0x22: { uint64_t ms; if (arg_int(s, &ms)) host::sleep_ms((uint32_t)(ms > 10000 ? 10000 : ms)); return nullptr; }
    case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: return sync_ops(s, op);
    case 0x28: case 0x29: return unary(s, op);
    case 0x30: return make_int(2);                       // Revision
    case 0x31: { Object* d = new_obj(T_DEBUG); if (!d) fail(s, "out of memory"); return d; }
    case 0x32: {                                         // Fatal
        if (s.p + 5 > s.end) { fail(s, "truncated Fatal"); return nullptr; }
        uint8_t type = s.p[0];
        uint32_t code = s.p[1] | s.p[2] << 8 | s.p[3] << 16 | (uint32_t)s.p[4] << 24;
        s.p += 5;
        uint64_t a;
        if (!arg_int(s, &a)) return nullptr;
        host::log("aml: Fatal (type %u, code %x, argument %llx)", type, code, (unsigned long long)a);
        return nullptr;
    }
    case 0x33: return make_int(host::ticks_100ns() & g_ones);   // Timer
    case 0x80: region_op(s); return nullptr;
    case 0x81: case 0x86: case 0x87: field_op(s, op); return nullptr;
    case 0x82: case 0x83: case 0x84: case 0x85: scope_op(s, op); return nullptr;
    case 0x88: data_region_op(s); return nullptr;
    }
    s.p--;
    fail(s, "unknown extended opcode");
    return nullptr;
}

Object* term_body(St& s) {
    uint8_t op = *s.p++;
    switch (op) {
    case 0x00: return make_int(0);
    case 0x01: return make_int(1);
    case 0xFF: return make_int(g_ones);
    case 0x0A:
        if (s.p + 1 > s.end) break;
        s.p += 1;
        return make_int(s.p[-1]);
    case 0x0B:
        if (s.p + 2 > s.end) break;
        s.p += 2;
        return make_int((uint64_t)s.p[-2] | (uint64_t)s.p[-1] << 8);
    case 0x0C:
        if (s.p + 4 > s.end) break;
        s.p += 4;
        return make_int((uint64_t)s.p[-4] | (uint64_t)s.p[-3] << 8 | (uint64_t)s.p[-2] << 16 | (uint64_t)s.p[-1] << 24);
    case 0x0E: {
        if (s.p + 8 > s.end) break;
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)s.p[i] << (8 * i);
        s.p += 8;
        return make_int(v & g_ones);
    }
    case 0x0D: {
        const uint8_t* q = s.p;
        while (q < s.end && *q) q++;
        if (q >= s.end) break;
        Object* o = new_bytes(T_STR, s.p, (uint32_t)(q - s.p), (uint32_t)(q - s.p));
        s.p = q + 1;
        if (!o) fail(s, "out of memory");
        return o;
    }
    case 0x06: alias_op(s); return nullptr;
    case 0x08: name_op(s); return nullptr;
    case 0x10: scope_op(s, 0x10); return nullptr;
    case 0x11: return buffer_op(s);
    case 0x12: return package_op(s, false);
    case 0x13: return package_op(s, true);
    case 0x14: method_op(s); return nullptr;
    case 0x15: {                                       // External: a declaration only
        Name nm;
        if (name_string(s, nm)) {
            if (s.p + 2 > s.end) break;
            s.p += 2;
        }
        return nullptr;
    }
    case 0x5B: return ext_term(s);
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
    case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E: {
        if (!s.f) { s.p--; fail(s, "local or argument outside a method"); return nullptr; }
        Object* o = op < 0x68 ? s.f->locals[op - 0x60] : s.f->args[op - 0x68];
        if (!o) { s.p--; fail(s, "uninitialized local or argument"); return nullptr; }
        return ref(o);
    }
    case 0x70: {                                       // Store
        Object* v = arg(s);
        if (!v) return nullptr;
        Target t;
        if (!target(s, t) || !store(s, t, v)) { drop(t); release(v); return nullptr; }
        drop(t);
        return v;
    }
    case 0x71: return refof_op(s, false);
    case 0x72: case 0x74: case 0x77: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D:
    case 0x7E: case 0x7F: case 0x85:
        return binary(s, op);
    case 0x73: return concat(s);
    case 0x75: return incdec(s, true);
    case 0x76: return incdec(s, false);
    case 0x78: return divide(s);
    case 0x80: case 0x81: case 0x82: return unary(s, op);
    case 0x83: {                                       // DerefOf
        Object* v = arg(s);
        if (!v) return nullptr;
        Object* r = deref(s, v);
        release(v);
        return r;
    }
    case 0x84: return concat_res(s);
    case 0x86: return notify_op(s);
    case 0x87: return sizeof_op(s);
    case 0x88: return index_op(s);
    case 0x89: return match_op(s);
    case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8F: create_field_op(s, op); return nullptr;
    case 0x8E: return object_type_op(s);
    case 0x90: case 0x91: case 0x93: case 0x94: case 0x95: return logical(s, op, false);
    case 0x92: {                                       // LNot, LNotEqual, LLessEqual, LGreaterEqual
        if (s.p < s.end && (*s.p == 0x93 || *s.p == 0x94 || *s.p == 0x95)) {
            uint8_t o2 = *s.p++;
            return logical(s, o2, true);
        }
        uint64_t v;
        if (!arg_int(s, &v)) return nullptr;
        return bool_obj(!v);
    }
    case 0x96: case 0x97: case 0x98: case 0x99: case 0x9C: return convert_op(s, op);
    case 0x9D: return copy_object_op(s);
    case 0x9E: return mid_op(s);
    case 0x9F: s.flow = F_CONTINUE; return nullptr;
    case 0xA0: if_op(s); return nullptr;
    case 0xA1: {                                       // Else without If: skipped
        const uint8_t* end;
        if (pkg_end(s, &end)) s.p = end;
        return nullptr;
    }
    case 0xA2: while_op(s); return nullptr;
    case 0xA3: return nullptr;                         // Noop
    case 0xA4: return_op(s); return nullptr;
    case 0xA5: s.flow = F_BREAK; return nullptr;
    case 0xCC: return nullptr;                         // BreakPoint
    default:
        if (is_name_start(op)) {
            s.p--;
            return name_term(s);
        }
        s.p--;
        fail(s, "unknown opcode");
        return nullptr;
    }
    s.p--;
    fail(s, "truncated data");
    return nullptr;
}

Object* term(St& s) {
    if (s.p >= s.end) { fail(s, "unexpected end of code"); return nullptr; }
    if (g_terms >= MAX_TERM_DEPTH || g_stack_base - (uintptr_t)__builtin_frame_address(0) > STACK_BUDGET) {
        fail(s, "terms nest too deep");
        return nullptr;
    }
    g_terms++;
    Object* r = term_body(s);
    g_terms--;
    if (s.err) { release(r); return nullptr; }
    return r;
}

void exec(St& s, const uint8_t* end) {
    const uint8_t* saved = s.end;
    s.end = end;
    while (s.p < end && !s.err && !s.flow) release(term(s));
    s.end = saved;
}

// ---------------------------------------------------------------- predefined objects
int osi(Object** a, int n, Object** r) {
    static const char* const yes[] = {
        "Windows 2000", "Windows 2001", "Windows 2001 SP1", "Windows 2001.1", "Windows 2001 SP2",
        "Windows 2001.1 SP1", "Windows 2006", "Windows 2006.1", "Windows 2006 SP1", "Windows 2006 SP2",
        "Windows 2009", "Windows 2012", "Windows 2013", "Windows 2015", "Windows 2016", "Windows 2017",
        "Windows 2017.2", "Windows 2018", "Windows 2018.2", "Windows 2019", "Windows 2020", "Windows 2021",
        "Windows 2022", "Module Device", "Processor Device", "3.0 Thermal Model", "3.0 _SCP Extensions",
        "Processor Aggregator Device", "Extended Address Space Descriptor",
    };
    bool found = false;
    if (n >= 1 && a[0]->type == T_STR)
        for (const char* y : yes) found |= seq((const char*)a[0]->bytes, y);
    *r = bool_obj(found);
    return 0;
}

void init_namespace() {
    if (g_inited) return;
    g_inited = true;
    mset(&g_root, 0, sizeof g_root);
    mcpy(g_root.name, "\\___", 4);
    g_root.obj = new_obj(T_SCOPE);
    static const char* const scopes[] = {"_GPE", "_PR_", "_SB_", "_SI_", "_TZ_"};
    for (const char* sc : scopes) add_child(&g_root, sc, new_obj(T_SCOPE));
    add_child(&g_root, "_OS_", make_str("Microsoft Windows NT"));
    add_child(&g_root, "_REV", make_int(2));
    Object* gl = new_obj(T_MUTEX);
    add_child(&g_root, "_GL_", gl);
    Object* m = new_obj(T_METHOD);
    if (m) {
        m->flags = 1;
        m->native = osi;
        m->node = add_child(&g_root, "_OSI", m);
    }
}

void init_walk(Node* n, int depth) {
    for (Node* c = n->child; c; c = c->next) {
        Type t = type_of(c);
        if (t != T_DEVICE && t != T_PROCESSOR && t != T_THERMAL && t != T_SCOPE) continue;
        if (t != T_SCOPE) {
            uint32_t sta = device_status(c);
            if (!(sta & 1)) {
                if (sta & 8) init_walk(c, depth + 1);   // functioning but not present: children may be
                continue;
            }
            if (Node* ini = child_of(c, "_INI"); ini && type_of(ini) == T_METHOD) {
                if (eval(ini, nullptr, 0, nullptr) != OK) {
                    char path[128];
                    host::log("aml: %s failed", path_of(ini, path, sizeof path));
                }
            }
        }
        if (depth < 32) init_walk(c, depth + 1);
    }
}

bool walk_rec(Node* n, bool (*fn)(Node*, void*), void* ctx, int depth) {
    for (Node* c = n->child; c; c = c->next) {
        if (fn(c, ctx) && depth < 64) walk_rec(c, fn, ctx, depth + 1);
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------- the interface
Object* make_int(uint64_t v) {
    Object* o = new_obj(T_INT);
    if (o) o->value = v;
    return o;
}

Object* make_str(const char* s) { return new_bytes(T_STR, s, (uint32_t)slen(s), (uint32_t)slen(s)); }
Object* make_buf(const void* data, uint32_t len) { return new_bytes(T_BUF, data, len, len); }

void release(Object* o) {
    if (!o || --o->refs) return;
    switch (o->type) {
    case T_PKG:
        for (uint32_t i = 0; i < o->len; i++) release(o->elems[i]);
        delete[] o->elems;
        break;
    case T_REF:
        if (o->kind == REF_INDEX) release(o->obj);
        delete[] o->bytes;
        break;
    case T_FIELD:
    case T_BUFFIELD:
        release(o->obj);
        break;
    default:
        delete[] o->bytes;
        break;
    }
    delete o;
    g_objects--;
}

Node* ref_node(const Object* o) {
    if (!o || o->type != T_REF) return nullptr;
    St s{};
    return ref_target(s, o);
}

Node* root() {
    init_namespace();
    return &g_root;
}

uint32_t node_count() { return g_nodes; }
uint32_t object_count() { return g_objects; }

Node* lookup(Node* scope, const char* path) {
    init_namespace();
    uint8_t buf[4 * 32];
    Name nm;
    if (!parse_path(path, buf, 32, nm)) return nullptr;
    return resolve(scope ? scope : &g_root, nm);
}

const char* path_of(const Node* n, char* buf, size_t len) {
    if (!len) return buf;
    const Node* chain[64];
    int k = 0;
    for (const Node* p = n; p && p->parent && k < 64; p = p->parent) chain[k++] = p;
    size_t o = 0;
    if (o + 1 < len) buf[o++] = '\\';
    for (int i = k - 1; i >= 0; i--) {
        int w = 4;
        while (w > 1 && chain[i]->name[w - 1] == '_') w--;
        for (int j = 0; j < w && o + 1 < len; j++) buf[o++] = chain[i]->name[j];
        if (i && o + 1 < len) buf[o++] = '.';
    }
    buf[o] = 0;
    return buf;
}

void walk(Node* n, bool (*fn)(Node*, void*), void* ctx) {
    init_namespace();
    walk_rec(n ? n : &g_root, fn, ctx, 0);
}

bool load_table(const void* table) {
    init_namespace();
    Entry e;
    const uint8_t* t = (const uint8_t*)table;
    uint32_t len = t[4] | t[5] << 8 | t[6] << 16 | (uint32_t)t[7] << 24;
    if (len < 36) return false;
    if (!g_width_set) {
        g_ones = t[8] < 2 ? 0xFFFFFFFFull : ~0ull;
        g_width_set = true;
    }
    St s{t + 36, t + len, &g_root, nullptr, F_NONE, false};
    exec(s, s.end);
    if (s.err) {
        host::log("aml: %.4s stopped at offset %u of %u", (const char*)t, (unsigned)(s.p - t), len);
        return false;
    }
    return true;
}

void init_devices() {
    init_namespace();
    if (Node* sb = lookup(nullptr, "\\_SB._INI"); sb && type_of(sb) == T_METHOD) eval(sb, nullptr, 0, nullptr);
    init_walk(&g_root, 0);
}

Status eval(Node* n, Object** args, int nargs, Object** result) {
    Entry e;
    if (result) *result = nullptr;
    if (!n || !n->obj) return E_NOT_FOUND;
    St s{nullptr, nullptr, n->parent ? n->parent : n, nullptr, F_NONE, false};
    Object* r;
    if (n->obj->type == T_METHOD) {
        Object* a[7] = {};
        if (nargs > 7) nargs = 7;
        for (int i = 0; i < nargs; i++) a[i] = ref(args[i]);
        r = call(s, n, a, nargs);
    } else {
        r = node_value(s, n);
    }
    if (s.err) {
        release(r);
        return E_AML;
    }
    if (result) *result = r;
    else release(r);
    return OK;
}

Status eval_path(Node* scope, const char* path, Object** args, int nargs, Object** result) {
    if (result) *result = nullptr;
    Node* n = lookup(scope, path);
    if (!n) return E_NOT_FOUND;
    return eval(n, args, nargs, result);
}

bool eval_int(Node* scope, const char* path, uint64_t* out) {
    Object* r;
    if (eval_path(scope, path, nullptr, 0, &r) != OK || !r) return false;
    St s{};
    bool ok = to_int(s, r, out);
    release(r);
    return ok;
}

// ---------------------------------------------------------------- resources and devices
int resource_irqs(const Object* b, Irq* out, int max) {
    if (!b || b->type != T_BUF) return 0;
    int n = 0;
    uint32_t i = 0;
    while (i < b->len) {
        uint8_t tag = b->bytes[i];
        if (!(tag & 0x80)) {
            uint32_t len = tag & 7, type = (tag >> 3) & 0x0F;
            if (type == 0x0F || i + 1 + len > b->len) break;
            if (type == 0x04 && len >= 2) {                    // IRQ: a mask
                uint16_t mask = b->bytes[i + 1] | b->bytes[i + 2] << 8;
                uint8_t info = len >= 3 ? b->bytes[i + 3] : 0x01;   // default: edge, active high
                for (int k = 0; k < 16; k++) {
                    if (!(mask >> k & 1)) continue;
                    if (n < max) out[n] = {(uint32_t)k, !(info & 1), (info & 8) != 0, (info & 0x10) != 0};
                    n++;
                }
            }
            i += 1 + len;
        } else {
            if (i + 3 > b->len) break;
            uint32_t len = b->bytes[i + 1] | b->bytes[i + 2] << 8;
            if (i + 3 + len > b->len) break;
            if ((tag & 0x7F) == 0x09 && len >= 6) {            // Extended Interrupt
                uint8_t fl = b->bytes[i + 3], count = b->bytes[i + 4];
                for (uint32_t k = 0; k < count && 5 + 4 * k + 4 <= 3 + len; k++) {
                    const uint8_t* q = b->bytes + i + 5 + 4 * k;
                    uint32_t gsi = q[0] | q[1] << 8 | q[2] << 16 | (uint32_t)q[3] << 24;
                    if (n < max) out[n] = {gsi, !(fl & 2), (fl & 4) != 0, (fl & 8) != 0};
                    n++;
                }
            }
            i += 3 + len;
        }
    }
    return n;
}

namespace {

void eisa_id(uint32_t v, char* out) {
    uint32_t x = (v & 0xFF) << 24 | (v >> 8 & 0xFF) << 16 | (v >> 16 & 0xFF) << 8 | v >> 24;
    out[0] = (char)('@' + (x >> 26 & 0x1F));
    out[1] = (char)('@' + (x >> 21 & 0x1F));
    out[2] = (char)('@' + (x >> 16 & 0x1F));
    for (int i = 0; i < 4; i++) out[3 + i] = HEX[x >> (12 - 4 * i) & 15];
    out[7] = 0;
}

bool id_matches(const Object* o, const char* id) {
    if (!o) return false;
    if (o->type == T_INT) {
        char t[8];
        eisa_id((uint32_t)o->value, t);
        return seq(t, id);
    }
    if (o->type == T_STR) return seq((const char*)o->bytes, id);
    if (o->type == T_PKG) {
        for (uint32_t i = 0; i < o->len; i++)
            if (id_matches(o->elems[i], id)) return true;
    }
    return false;
}

} // namespace

bool device_is(Node* dev, const char* id) {
    static const char* const ids[] = {"_HID", "_CID"};
    for (const char* m : ids) {
        Node* n = dev ? child_of(dev, m) : nullptr;
        if (!n) continue;
        Object* r;
        if (eval(n, nullptr, 0, &r) != OK) continue;
        bool hit = id_matches(r, id);
        release(r);
        if (hit) return true;
    }
    return false;
}

uint32_t device_status(Node* dev) {
    Node* n = child_of(dev, "_STA");
    if (!n) return 0x0F;
    Object* r;
    if (eval(n, nullptr, 0, &r) != OK || !r) return 0;
    St s{};
    uint64_t v = 0;
    to_int(s, r, &v);
    release(r);
    return (uint32_t)v;
}

namespace {

// The root bridge of bus 0 (no _BBN means bus 0), else the first one.
bool find_bridge(Node* n, void* ctx) {
    Node** out = (Node**)ctx;
    if (type_of(n) != T_DEVICE || !is_root_bridge(n)) return true;
    uint64_t bbn = 0;
    if (child_of(n, "_BBN")) eval_int(n, "_BBN", &bbn);
    if (!out[0] && !bbn) out[0] = n;
    if (!out[1]) out[1] = n;
    return false;
}

// The link device's IRQ now, or (when it has none) the first of its _PRS, set with _SRS.
bool link_irq(Node* link, uint32_t index, Irq* out) {
    Object* crs;
    Irq irqs[16];
    if (eval_path(link, "_CRS", nullptr, 0, &crs) == OK) {
        int n = resource_irqs(crs, irqs, 16);
        release(crs);
        if (n > 0 && index < (uint32_t)n && irqs[index].gsi) { *out = irqs[index]; return true; }
    }
    Object* prs;
    if (eval_path(link, "_PRS", nullptr, 0, &prs) != OK) return false;
    int n = resource_irqs(prs, irqs, 16);
    if (n <= 0 || !lookup(link, "_SRS")) { release(prs); return false; }
    // the setting: the _PRS template with only the chosen interrupt
    uint8_t t[16];
    uint32_t len;
    const uint8_t* p = prs->bytes;
    if (!(p[0] & 0x80)) {
        uint32_t irq = irqs[0].gsi;
        t[0] = 0x23;
        t[1] = (uint8_t)(1u << irq);
        t[2] = (uint8_t)((1u << irq) >> 8);
        t[3] = (p[0] & 7) >= 3 ? p[3] : 0x01;
        len = 4;
    } else {
        t[0] = 0x89; t[1] = 6; t[2] = 0;
        t[3] = p[3]; t[4] = 1;
        for (int i = 0; i < 4; i++) t[5 + i] = (uint8_t)(irqs[0].gsi >> (8 * i));
        len = 9;
    }
    t[len++] = 0x79;
    t[len++] = 0;
    release(prs);
    Object* setting = make_buf(t, len);
    Status st = eval_path(link, "_SRS", &setting, 1, nullptr);
    release(setting);
    if (st != OK) return false;
    *out = irqs[0];
    return true;
}

} // namespace

Node* pci_root_bridge() {
    Node* sb = lookup(nullptr, "\\_SB");
    Node* found[2] = {};
    if (sb) walk(sb, find_bridge, found);
    return found[0] ? found[0] : found[1];
}

bool pci_route(Node* bridge, uint8_t dev, uint8_t pin, Irq* out) {
    if (!bridge || pin < 1 || pin > 4) return false;
    Object* prt;
    if (eval_path(bridge, "_PRT", nullptr, 0, &prt) != OK || !prt) return false;
    bool found = false;
    St s{};
    for (uint32_t i = 0; prt->type == T_PKG && i < prt->len && !found; i++) {
        Object* e = prt->elems[i];
        if (!e || e->type != T_PKG || e->len < 4) continue;
        uint64_t addr, p, index;
        if (!e->elems[0] || !e->elems[1] || !e->elems[3]) continue;
        if (!to_int(s, e->elems[0], &addr) || !to_int(s, e->elems[1], &p) || !to_int(s, e->elems[3], &index)) continue;
        if ((addr >> 16 & 0xFFFF) != dev || p != (uint64_t)(pin - 1)) continue;
        Object* src = e->elems[2];
        if (!src || (src->type == T_INT && src->value == 0)) {
            *out = {(uint32_t)index, true, true, true};   // a GSI: level-triggered, active low
            found = true;
        } else {
            Node* link = src->type == T_REF ? ref_node(src) : src->type == T_STR ? lookup(bridge, (const char*)src->bytes) : nullptr;
            found = link && link_irq(link, (uint32_t)index, out);
        }
    }
    release(prt);
    return found;
}

bool sleep_type(int state, uint8_t* typa, uint8_t* typb) {
    char path[6] = {'\\', '_', 'S', (char)('0' + state), '_', 0};
    Object* r;
    if (eval_path(nullptr, path, nullptr, 0, &r) != OK || !r) return false;
    bool ok = false;
    St s{};
    uint64_t a, b;
    if (r->type == T_PKG && r->len >= 1 && r->elems[0] && to_int(s, r->elems[0], &a)) {
        b = a;
        if (r->len >= 2 && r->elems[1]) to_int(s, r->elems[1], &b);
        *typa = (uint8_t)(a & 7);
        *typb = (uint8_t)(b & 7);
        ok = true;
    }
    release(r);
    return ok;
}

} // namespace aml
