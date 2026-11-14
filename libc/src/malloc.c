/* User-space allocator: boundary-tag blocks with an explicit free list inside
 * regions obtained from mmap; large requests get their own mapping. Thread-safe. */
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stdint.h>
#include <mos/mos.h>
#include "libc_internal.h"

#define HDR_MAGIC 0x4D4F534Du
#define BIG_MAGIC 0x4D4F5342u
#define ALN_MAGIC 0x4D4F5341u
#define REGION_SIZE (1u << 20)
#define BIG_THRESHOLD (256u * 1024)
#define MIN_BLOCK 48

typedef struct hdr { uint32_t magic, used; uint64_t size; } hdr;
typedef struct ftr { uint64_t size; uint32_t magic, used; } ftr;
typedef struct links { hdr* next; hdr* prev; } links;

static hdr* g_free;
static __mos_lock g_lock;

static ftr* F(hdr* h) { return (ftr*)((char*)h + h->size - sizeof(ftr)); }
static links* L(hdr* h) { return (links*)(h + 1); }
static hdr* NEXT(hdr* h) { return (hdr*)((char*)h + h->size); }

static void set(hdr* h, uint64_t size, int used) {
    h->magic = HDR_MAGIC;
    h->used = (uint32_t)used;
    h->size = size;
    ftr* f = F(h);
    f->size = size;
    f->magic = HDR_MAGIC;
    f->used = (uint32_t)used;
}

static void push(hdr* h) {
    L(h)->prev = 0;
    L(h)->next = g_free;
    if (g_free) L(g_free)->prev = h;
    g_free = h;
}

static void unlink_blk(hdr* h) {
    if (L(h)->prev) L(L(h)->prev)->next = L(h)->next;
    else g_free = L(h)->next;
    if (L(h)->next) L(L(h)->next)->prev = L(h)->prev;
}

static int grow(void) {
    char* r = (char*)mos_mmap(REGION_SIZE, MOS_PROT_READ | MOS_PROT_WRITE);
    if (!r) return 0;
    hdr* pro = (hdr*)r;
    set(pro, 32, 1);
    hdr* h = NEXT(pro);
    set(h, REGION_SIZE - 32 - sizeof(hdr), 0);
    hdr* epi = NEXT(h);
    epi->magic = HDR_MAGIC;
    epi->used = 1;
    epi->size = 0;
    push(h);
    return 1;
}

void* malloc(size_t n) {
    if (n == 0) n = 1;
    if (n >= BIG_THRESHOLD) {
        size_t total = (n + sizeof(hdr) + 4095) & ~(size_t)4095;
        hdr* h = (hdr*)mos_mmap(total, MOS_PROT_READ | MOS_PROT_WRITE);
        if (!h) { errno = ENOMEM; return 0; }
        h->magic = BIG_MAGIC;
        h->used = 1;
        h->size = total;
        return h + 1;
    }
    uint64_t need = ((n + 15) & ~(uint64_t)15) + sizeof(hdr) + sizeof(ftr);
    if (need < MIN_BLOCK) need = MIN_BLOCK;
    __mos_lock_acquire(&g_lock);
    for (int attempt = 0; attempt < 2; attempt++) {
        for (hdr* h = g_free; h; h = L(h)->next) {
            if (h->size < need) continue;
            unlink_blk(h);
            if (h->size - need >= MIN_BLOCK) {
                uint64_t rest = h->size - need;
                set(h, need, 1);
                hdr* r = NEXT(h);
                set(r, rest, 0);
                push(r);
            } else {
                set(h, h->size, 1);
            }
            __mos_lock_release(&g_lock);
            return h + 1;
        }
        if (!grow()) break;
    }
    __mos_lock_release(&g_lock);
    errno = ENOMEM;
    return 0;
}

static hdr* real_header(void* p) {
    hdr* h = (hdr*)p - 1;
    if (h->magic == ALN_MAGIC) h = (hdr*)((char*)p - h->size) - 1;
    return h;
}

void free(void* p) {
    if (!p) return;
    hdr* h = real_header(p);
    if (h->magic == BIG_MAGIC) {
        mos_munmap(h, h->size);
        return;
    }
    if (h->magic != HDR_MAGIC || !h->used) {
        static const char msg[] = "free(): invalid pointer or double free\n";
        write(2, msg, sizeof msg - 1);
        abort();
    }
    __mos_lock_acquire(&g_lock);
    set(h, h->size, 0);
    hdr* n = NEXT(h);
    if (n->size && !n->used) {
        unlink_blk(n);
        set(h, h->size + n->size, 0);
    }
    ftr* pf = (ftr*)((char*)h - sizeof(ftr));
    if (!pf->used) {
        hdr* prev = (hdr*)((char*)h - pf->size);
        unlink_blk(prev);
        set(prev, prev->size + h->size, 0);
        h = prev;
    }
    push(h);
    __mos_lock_release(&g_lock);
}

static size_t usable(void* p) {
    hdr* h = (hdr*)p - 1;
    if (h->magic == ALN_MAGIC) {
        hdr* r = real_header(p);
        size_t base = r->magic == BIG_MAGIC ? r->size - sizeof(hdr) : r->size - sizeof(hdr) - sizeof(ftr);
        return base - h->size;
    }
    if (h->magic == BIG_MAGIC) return h->size - sizeof(hdr);
    return h->size - sizeof(hdr) - sizeof(ftr);
}

void* calloc(size_t n, size_t size) {
    if (size && n > (size_t)-1 / size) { errno = ENOMEM; return 0; }
    void* p = malloc(n * size);
    if (p) memset(p, 0, n * size);
    return p;
}

void* realloc(void* p, size_t n) {
    if (!p) return malloc(n);
    if (!n) { free(p); return 0; }
    size_t old = usable(p);
    if (n <= old) return p;
    void* q = malloc(n);
    if (!q) return 0;
    memcpy(q, p, old);
    free(p);
    return q;
}

void* aligned_alloc(size_t align, size_t n) {
    if (align <= 16) return malloc(n);
    char* raw = (char*)malloc(n + align + sizeof(hdr));
    if (!raw) return 0;
    uintptr_t a = ((uintptr_t)raw + sizeof(hdr) + align - 1) & ~(uintptr_t)(align - 1);
    hdr* m = (hdr*)a - 1;
    m->magic = ALN_MAGIC;
    m->used = 1;
    m->size = (uint64_t)(a - (uintptr_t)raw);
    return (void*)a;
}

int posix_memalign(void** out, size_t align, size_t n) {
    void* p = aligned_alloc(align, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
