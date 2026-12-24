// Flattened device tree (DTB) reader: enough to find memory, the initrd, and devices.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace fdt {

constexpr int MAX_DEPTH = 12;

struct Node {
    uint32_t off = 0;              // offset of the FDT_BEGIN_NODE token in the structure block
    int depth = 0;                 // root = 0
    uint32_t anc[MAX_DEPTH] = {};  // ancestor node offsets, anc[depth] = off
    uint8_t ac[MAX_DEPTH] = {};    // #address-cells declared by each ancestor (for its children)
    uint8_t sc[MAX_DEPTH] = {};    // #size-cells
};

bool init(const void* blob);       // false if there is no valid DTB
bool valid();
const void* blob();
uint32_t total_size();

const char* name(const Node& n);   // "uart@9000000"
const void* prop(const Node& n, const char* pname, uint32_t* len = nullptr);
bool prop_u32(const Node& n, const char* pname, uint32_t* out);
bool is_compatible(const Node& n, const char* compat);
bool okay(const Node& n);          // status absent, "okay" or "ok"

// The index-th node (0-based, document order) whose compatible list contains compat.
bool find_compatible(const char* compat, int index, Node* out);
// Path lookup: "/chosen", "/memory" (a component without '@' matches "name@anything").
bool find_path(const char* path, Node* out);
// Iterate all nodes: fn returns false to stop.
void for_each_node(bool (*fn)(const Node& n, void* ctx), void* ctx);

// reg entry i, translated to a CPU physical address through the parents' "ranges".
bool reg(const Node& n, int i, uint64_t* addr, uint64_t* size);
// Raw "interrupts" cells of entry i (cells per entry from the interrupt parent); returns the count.
bool find_phandle(uint32_t ph, Node* out);
// The controller that a node's "interrupts" refer to (interrupt-parent, inherited).
bool interrupt_parent(const Node& n, Node* out);
int irq_cells(const Node& n, int i, uint32_t* cells, int max);

// Memory reservation block entries (/memreserve/).
bool mem_reserve(int i, uint64_t* addr, uint64_t* size);

inline uint32_t be32(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}
inline uint64_t cells(const void* p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 32) | be32((const uint8_t*)p + 4 * i);
    return v;
}

} // namespace fdt
