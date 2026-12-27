// ACPI Machine Language: an interpreter that loads the DSDT and SSDTs into a namespace and
// runs their control methods (ACPI 6.5, chapters 5.5, 19 and 20). It is portable code: the
// kernel provides the services in aml::host (port, memory and PCI configuration access,
// delays, notifications), and a host program can load tables from files to test it.
//
// One caller at a time: the kernel serializes every entry point with one lock, so Acquire,
// Wait and Serialized methods need no locking of their own.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace aml {

// ObjectType() codes, and two internal ones.
enum Type : uint8_t {
    T_UNINIT = 0, T_INT = 1, T_STR = 2, T_BUF = 3, T_PKG = 4, T_FIELD = 5, T_DEVICE = 6,
    T_EVENT = 7, T_METHOD = 8, T_MUTEX = 9, T_REGION = 10, T_POWER = 11, T_PROCESSOR = 12,
    T_THERMAL = 13, T_BUFFIELD = 14, T_DEBUG = 16,
    T_REF = 20,    // RefOf, Index or a name in a package
    T_SCOPE = 21,  // \, \_SB, \_GPE and the other predefined scopes (ObjectType 0)
};

enum RefKind : uint8_t { REF_NODE, REF_INDEX, REF_NAME };
enum FieldKind : uint8_t { FIELD_REGION, FIELD_INDEX, FIELD_BANK };
enum Space : uint8_t { SPACE_MEMORY = 0, SPACE_IO = 1, SPACE_PCI = 2, SPACE_EC = 3, SPACE_SMBUS = 4,
                       SPACE_CMOS = 5, SPACE_PCIBAR = 6, SPACE_TABLE = 0x80 /* DataTableRegion */ };

struct Node;

// Values and named objects. refs counts the owners: a node, a package, a local, a reference.
struct Object {
    uint32_t refs;
    Type type;
    uint8_t kind;        // RefKind, FieldKind or Space
    uint8_t flags;       // MethodFlags, FieldFlags, a mutex's SyncLevel
    uint8_t attrib;      // a field's AccessAttrib
    uint64_t value;      // T_INT; a region's base; a reference's index; a processor's PBLK address
    uint64_t length;     // a region's length; a processor's PBLK length and id (id << 8 | len)
    uint32_t len;        // bytes of a string (not counting its NUL) or buffer; package elements
    uint8_t* bytes;      // a string (NUL-terminated) or buffer
    Object** elems;      // a package's elements (null entries are uninitialized)
    const uint8_t* code; // a method's body; the end is code + len
    Node* node;          // a method's or region's own node; a field's region, index or bank node;
                         // REF_NODE's target; REF_NAME's scope
    Object* obj;         // REF_INDEX's target (package, buffer or string); a buffer field's buffer;
                         // an index field's data field; a bank field's bank field
    uint32_t bit_off, bit_len;  // field units and buffer fields
    uint64_t bank_value;
    int (*native)(Object** args, int n, Object** ret);  // built-in methods (_OSI)
    uint32_t count;      // an event's pending signals; a mutex's depth
    bool pci_known;      // a PCI_Config region: the device's address below, found once
    uint16_t seg;
    uint8_t bus, dev, fn;
};

struct Node {
    char name[4];
    Node* parent;
    Node* child;   // first child
    Node* next;    // next sibling
    Object* obj;
    Node* temp_next;  // the method invocation that created it deletes it on return
};

enum Status { OK = 0, E_NOT_FOUND, E_TYPE, E_AML, E_LIMIT, E_NO_MEMORY, E_FATAL };

// ---- the platform: defined by the kernel, or by a test program
namespace host {
uint64_t io_read(uint32_t port, int bits);
void io_write(uint32_t port, int bits, uint64_t v);
uint64_t mem_read(uint64_t addr, int bits);
void mem_write(uint64_t addr, int bits, uint64_t v);
uint64_t pci_read(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, int bits);
void pci_write(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, int bits, uint64_t v);
void stall_us(uint32_t us);
void sleep_ms(uint32_t ms);
uint64_t ticks_100ns();
void notify(Node* n, uint32_t value);
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// A table by signature and, when not empty, OEM ID and table ID (LoadTable, DataTableRegion).
const void* find_table(const char* sig, const char* oem, const char* oem_table);
} // namespace host

// ---- loading
// Runs a DSDT or SSDT's code: the first table's revision fixes the integer width (32 bits
// before revision 2). Returns false if the code stopped on an error (what ran is kept).
bool load_table(const void* table);
// The ACPI initialization of devices: \_SB._INI, then _STA and _INI of every device, parents
// first, skipping the children of devices neither present nor functioning.
void init_devices();
uint32_t node_count();
// Objects alive (a leak check: repeating an evaluation must not change it).
uint32_t object_count();

// ---- the namespace
Node* root();
// A path such as "\\_SB.PCI0", "_PRT" or "^^PCI0.S08": a single name is searched for in
// `scope` and then its parents, as in AML. Null if it does not exist.
Node* lookup(Node* scope, const char* path);
// "\\_SB_.PCI0.S08_"-style absolute path (trailing underscores dropped), into buf.
const char* path_of(const Node* n, char* buf, size_t len);
inline Type type_of(const Node* n) { return n && n->obj ? n->obj->type : T_UNINIT; }
// Calls fn for every node below `n` (not `n` itself), parents before children; fn returns
// false to skip a node's children.
void walk(Node* n, bool (*fn)(Node*, void*), void* ctx);

// ---- evaluation
// Evaluates `n`: calls a method with args (nargs of them; the args are borrowed), or reads a
// named object's value. *result is a new reference (release() it) or null if not wanted.
Status eval(Node* n, Object** args, int nargs, Object** result);
Status eval_path(Node* scope, const char* path, Object** args, int nargs, Object** result);
// The integer value of scope.path (a method without arguments, or a named object).
bool eval_int(Node* scope, const char* path, uint64_t* out);

Object* make_int(uint64_t v);
Object* make_str(const char* s);
Object* make_buf(const void* data, uint32_t len);
void release(Object* o);
// A reference's target node (REF_NODE, or REF_NAME resolved from its scope), else null.
Node* ref_node(const Object* o);

// ---- resources and devices
struct Irq {
    uint32_t gsi;
    bool level, active_low, shared;
};
// The interrupts of a resource template buffer (_CRS, _PRS): IRQ and Extended Interrupt
// descriptors. Returns how many were found (up to max are stored).
int resource_irqs(const Object* buf, Irq* out, int max);
// Hardware ID or compatible ID of a device (_HID, _CID; EISA IDs decoded to "PNP0A08").
bool device_is(Node* dev, const char* id);
// The _STA of a device: 0x0F when it has none.
uint32_t device_status(Node* dev);

// The interrupt of PCI device `dev` (slot) pin `pin` (1 = INTA) on root bridge `bridge`'s
// bus, through its _PRT: a GSI directly, or the current setting of a link device (which is
// given one from its _PRS when it has none). Call \_PIC(1) first for I/O APIC routing.
bool pci_route(Node* bridge, uint8_t dev, uint8_t pin, Irq* out);
// The first PCI root bridge (PNP0A03 or PNP0A08) under \_SB.
Node* pci_root_bridge();

// Sleep state Sx's SLP_TYPa and SLP_TYPb, from the \_Sx package.
bool sleep_type(int state, uint8_t* typa, uint8_t* typb);

} // namespace aml
