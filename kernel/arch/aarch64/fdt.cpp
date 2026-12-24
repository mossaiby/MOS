#include "arch/aarch64/fdt.h"
#include "mos_common.h"

namespace fdt {

enum : uint32_t { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, NOP = 4, END = 9 };

static const uint8_t* g_blob;
static const uint8_t* g_struct;
static const char* g_strings;
static uint32_t g_struct_size;

static int k_strcmp(const char* a, const char* b) {
    while (*a && *a == *b) a++, b++;
    return (uint8_t)*a - (uint8_t)*b;
}
static size_t k_strlen(const char* s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}
static uint32_t align4(uint32_t v) { return (v + 3) & ~3u; }

bool init(const void* blob) {
    g_blob = nullptr;
    if (!blob) return false;
    const uint8_t* b = (const uint8_t*)blob;
    if (be32(b) != 0xD00DFEED) return false;
    g_blob = b;
    g_struct = b + be32(b + 8);
    g_strings = (const char*)b + be32(b + 12);
    g_struct_size = be32(b + 36);
    return true;
}
bool valid() { return g_blob != nullptr; }
const void* blob() { return g_blob; }
uint32_t total_size() { return g_blob ? be32(g_blob + 4) : 0; }

static uint32_t tok(uint32_t off) { return be32(g_struct + off); }

const char* name(const Node& n) { return (const char*)g_struct + n.off + 4; }

// Offset of the first token after the node's name.
static uint32_t after_name(uint32_t off) { return off + 4 + align4((uint32_t)k_strlen((const char*)g_struct + off + 4) + 1); }

const void* prop(const Node& n, const char* pname, uint32_t* len) {
    if (!g_blob) return nullptr;
    uint32_t off = after_name(n.off);
    for (;;) {
        uint32_t t = tok(off);
        if (t == NOP) { off += 4; continue; }
        if (t != PROP) return nullptr;     // properties precede subnodes
        uint32_t plen = be32(g_struct + off + 4), nameoff = be32(g_struct + off + 8);
        if (!k_strcmp(g_strings + nameoff, pname)) {
            if (len) *len = plen;
            return g_struct + off + 12;
        }
        off += 12 + align4(plen);
    }
}

bool prop_u32(const Node& n, const char* pname, uint32_t* out) {
    uint32_t len;
    const void* p = prop(n, pname, &len);
    if (!p || len < 4) return false;
    *out = be32(p);
    return true;
}

bool is_compatible(const Node& n, const char* compat) {
    uint32_t len;
    const char* p = (const char*)prop(n, "compatible", &len);
    if (!p) return false;
    for (uint32_t i = 0; i < len;) {
        if (!k_strcmp(p + i, compat)) return true;
        i += (uint32_t)k_strlen(p + i) + 1;
    }
    return false;
}

bool okay(const Node& n) {
    const char* s = (const char*)prop(n, "status");
    return !s || !k_strcmp(s, "okay") || !k_strcmp(s, "ok");
}

// Walk the structure block, calling fn for every node with its ancestry filled in.
void for_each_node(bool (*fn)(const Node& n, void* ctx), void* ctx) {
    if (!g_blob) return;
    Node cur;
    int depth = -1;
    uint32_t off = 0;
    bool pending = false;          // a node whose properties have been read but not reported yet
    while (off < g_struct_size) {
        uint32_t t = tok(off);
        if (t == BEGIN_NODE) {
            if (pending && !fn(cur, ctx)) return;
            pending = false;
            depth++;
            if (depth >= MAX_DEPTH) return;
            cur.depth = depth;
            cur.off = off;
            cur.anc[depth] = off;
            cur.ac[depth] = 2;     // defaults (devicetree spec 2.3.5)
            cur.sc[depth] = 1;
            off = after_name(off);
            // read this node's cell counts before reporting it
            uint32_t p = off;
            while (tok(p) == PROP || tok(p) == NOP) {
                if (tok(p) == NOP) { p += 4; continue; }
                uint32_t plen = be32(g_struct + p + 4);
                const char* pn = g_strings + be32(g_struct + p + 8);
                if (plen >= 4 && !k_strcmp(pn, "#address-cells")) cur.ac[depth] = (uint8_t)be32(g_struct + p + 12);
                if (plen >= 4 && !k_strcmp(pn, "#size-cells")) cur.sc[depth] = (uint8_t)be32(g_struct + p + 12);
                p += 12 + align4(plen);
            }
            off = p;
            pending = true;
        } else if (t == END_NODE) {
            if (pending && !fn(cur, ctx)) return;
            pending = false;
            depth--;
            off += 4;
        } else if (t == PROP) {
            off += 12 + align4(be32(g_struct + off + 4));
        } else if (t == NOP) {
            off += 4;
        } else {
            break;
        }
    }
}

namespace {
struct CompatCtx { const char* compat; int index; Node* out; bool found; };
struct PathCtx { const char* path; Node* out; bool found; };
}

bool find_compatible(const char* compat, int index, Node* out) {
    CompatCtx c{compat, index, out, false};
    for_each_node(
        [](const Node& n, void* p) {
            auto* c = (CompatCtx*)p;
            if (!is_compatible(n, c->compat) || !okay(n)) return true;
            if (c->index-- > 0) return true;
            *c->out = n;
            c->found = true;
            return false;
        },
        &c);
    return c.found;
}

// Does node n (at depth d) match path component comp?
static bool comp_match(const char* nm, const char* comp, size_t clen) {
    size_t i = 0;
    while (i < clen && nm[i] && nm[i] == comp[i]) i++;
    if (i != clen) return false;
    return nm[i] == 0 || (nm[i] == '@' && memchr(comp, '@', clen) == nullptr);
}

bool find_path(const char* path, Node* out) {
    PathCtx c{path, out, false};
    for_each_node(
        [](const Node& n, void* p) {
            auto* c = (PathCtx*)p;
            // compare components 1..depth of the node's ancestry against the path
            const char* s = c->path;
            int comps = 0;
            for (const char* q = s; *q; q++)
                if (*q == '/' && q[1]) comps++;
            if (comps != n.depth) return true;
            for (int d = 1; d <= n.depth; d++) {
                while (*s == '/') s++;
                const char* e = s;
                while (*e && *e != '/') e++;
                Node a = n;
                a.off = n.anc[d];
                if (!comp_match(name(a), s, (size_t)(e - s))) return true;
                s = e;
            }
            *c->out = n;
            c->found = true;
            return false;
        },
        &c);
    return c.found;
}

bool reg(const Node& n, int i, uint64_t* addr, uint64_t* size) {
    if (n.depth < 1) return false;
    int ac = n.ac[n.depth - 1], sc = n.sc[n.depth - 1];
    uint32_t len;
    const uint8_t* p = (const uint8_t*)prop(n, "reg", &len);
    uint32_t stride = 4u * (ac + sc);
    if (!p || !stride || (uint32_t)(i + 1) * stride > len) return false;
    uint64_t a = cells(p + i * stride, ac);
    uint64_t s = sc ? cells(p + i * stride + 4 * ac, sc) : 0;
    // Translate through each ancestor's ranges (child addr, parent addr, size).
    for (int d = n.depth - 1; d >= 1; d--) {
        Node b = n;
        b.off = n.anc[d];
        uint32_t rlen;
        const uint8_t* r = (const uint8_t*)prop(b, "ranges", &rlen);
        if (!r) break;             // no ranges: not translatable further
        if (!rlen) continue;       // empty ranges: identity
        int cac = n.ac[d], pac = n.ac[d - 1], csc = n.sc[d];
        uint32_t rs = 4u * (cac + pac + csc);
        bool hit = false;
        for (uint32_t o = 0; o + rs <= rlen; o += rs) {
            uint64_t cb = cells(r + o, cac), pb = cells(r + o + 4 * cac, pac), sz = cells(r + o + 4 * (cac + pac), csc);
            if (a >= cb && a < cb + sz) {
                a = a - cb + pb;
                hit = true;
                break;
            }
        }
        if (!hit) return false;
    }
    *addr = a;
    if (size) *size = s;
    return true;
}

bool find_phandle(uint32_t ph, Node* out) {
    struct Ctx { uint32_t ph; Node* out; bool found; } c{ph, out, false};
    for_each_node(
        [](const Node& m, void* p) {
            auto* c = (Ctx*)p;
            uint32_t v;
            if ((prop_u32(m, "phandle", &v) || prop_u32(m, "linux,phandle", &v)) && v == c->ph) {
                *c->out = m;
                c->found = true;
                return false;
            }
            return true;
        },
        &c);
    return c.found;
}

bool interrupt_parent(const Node& n, Node* out) {
    uint32_t ph = 0;
    for (int d = n.depth; d >= 0 && !ph; d--) {
        Node a = n;
        a.off = n.anc[d];
        prop_u32(a, "interrupt-parent", &ph);
    }
    return ph && find_phandle(ph, out);
}

// The interrupt parent's #interrupt-cells.
static int interrupt_cells(const Node& n) {
    Node p;
    uint32_t ic;
    if (interrupt_parent(n, &p) && prop_u32(p, "#interrupt-cells", &ic)) return (int)ic;
    return 3;
}

int irq_cells(const Node& n, int i, uint32_t* out, int max) {
    uint32_t len;
    const uint8_t* p = (const uint8_t*)prop(n, "interrupts", &len);
    if (!p) return 0;
    int ic = interrupt_cells(n);
    if ((uint32_t)(i + 1) * 4 * ic > len) return 0;
    int k = ic < max ? ic : max;
    for (int j = 0; j < k; j++) out[j] = be32(p + 4 * (i * ic + j));
    return k;
}

bool mem_reserve(int i, uint64_t* addr, uint64_t* size) {
    if (!g_blob) return false;
    const uint8_t* r = g_blob + be32(g_blob + 16) + 16 * i;
    uint64_t a = cells(r, 2), s = cells(r + 8, 2);
    if (!a && !s) return false;
    *addr = a;
    *size = s;
    return true;
}

} // namespace fdt
