// Message ports: per-port byte ring of length-prefixed messages, protected by the scheduler
// lock (so interrupt handlers can send and receivers block without lost wake-ups).
#include "ipc/ipc.h"
#include "proc/process.h"
#include "syscall/syscall.h"
#include "sched/sched.h"
#include "core/time.h"
#include "mm/mm.h"
#include "core/log.h"
#include "mos_common.h"

namespace ipc {

static constexpr int MAX_PORTS = 256;

struct Port {
    int id;
    int owner;               // pid
    char name[MOS_PORT_NAME_MAX];
    uint8_t* ring;
    uint32_t cap, head, used;
    sched::WaitQueue readers;
    uint64_t sent, dropped;
};

struct MsgHdr {
    uint32_t len;
    int32_t sender;
};

static Port* g_ports[MAX_PORTS];
static int g_next_id = 1;

static Port* find_locked(int id) {
    for (auto* p : g_ports)
        if (p && p->id == id) return p;
    return nullptr;
}

int port_create(proc::Process* p, const char* name, uint32_t capacity) {
    if (!capacity) capacity = MOS_PORT_DEFAULT_CAPACITY;
    if (capacity < 4096) capacity = 4096;
    if (capacity > 1024 * 1024) return -MOS_EINVAL;
    capacity = (uint32_t)mm::align_up(capacity, 8);
    Port* port = (Port*)mm::kcalloc(1, sizeof(Port));
    uint8_t* ring = (uint8_t*)mm::kmalloc(capacity);
    if (!port || !ring) {
        mm::kfree(port);
        mm::kfree(ring);
        return -MOS_ENOMEM;
    }
    port->owner = p->pid;
    port->ring = ring;
    port->cap = capacity;
    port->readers.waiters.init();
    if (name) strlcpy(port->name, name, sizeof port->name);
    uint64_t f = sched::lock();
    int slot = -1;
    bool taken = false;
    for (int i = 0; i < MAX_PORTS; i++) {
        if (!g_ports[i]) { if (slot < 0) slot = i; continue; }
        if (name && name[0] && !strcmp(g_ports[i]->name, name)) taken = true;
    }
    if (slot < 0 || taken) {
        sched::unlock(f);
        mm::kfree(ring);
        mm::kfree(port);
        return taken ? -MOS_EEXIST : -MOS_ENFILE;
    }
    port->id = g_next_id++;
    g_ports[slot] = port;
    sched::unlock(f);
    return port->id;
}

static void free_port(Port* port) {
    mm::kfree(port->ring);
    mm::kfree(port);
}

// Remove from the table (scheduler lock held); waiters see the port gone.
static void unlink_locked(Port* port) {
    for (auto*& slot : g_ports)
        if (slot == port) slot = nullptr;
    sched::wake_all_locked(&port->readers);
}

int port_destroy(proc::Process* p, int id) {
    uint64_t f = sched::lock();
    Port* port = find_locked(id);
    if (!port || port->owner != p->pid) {
        sched::unlock(f);
        return -MOS_EPERM;
    }
    unlink_locked(port);
    sched::unlock(f);
    free_port(port); // no receiver can be inside: only the owner receives, and it is here
    return 0;
}

int port_lookup(const char* name) {
    if (!name || !name[0]) return -MOS_EINVAL;
    uint64_t f = sched::lock();
    int id = -MOS_ENOENT;
    for (auto* p : g_ports)
        if (p && !strcmp(p->name, name)) id = p->id;
    sched::unlock(f);
    return id;
}

static void ring_write(Port* p, uint32_t pos, const void* src, uint32_t n) {
    uint32_t first = p->cap - pos < n ? p->cap - pos : n;
    memcpy(p->ring + pos, src, first);
    if (first < n) memcpy(p->ring, (const uint8_t*)src + first, n - first);
}

static void ring_read(Port* p, uint32_t pos, void* dst, uint32_t n) {
    uint32_t first = p->cap - pos < n ? p->cap - pos : n;
    memcpy(dst, p->ring + pos, first);
    if (first < n) memcpy((uint8_t*)dst + first, p->ring, n - first);
}

int port_send(int id, int sender_pid, const void* msg, uint32_t len) {
    if (len > MOS_PORT_MSG_MAX) return -MOS_EINVAL;
    uint32_t need = (uint32_t)mm::align_up(sizeof(MsgHdr) + len, 8);
    uint64_t f = sched::lock();
    Port* p = find_locked(id);
    if (!p) {
        sched::unlock(f);
        return -MOS_ENOENT;
    }
    if (p->cap - p->used < need) {
        p->dropped++;
        sched::unlock(f);
        return -MOS_EAGAIN;
    }
    MsgHdr h = {len, sender_pid};
    uint32_t tail = (p->head + p->used) % p->cap;
    ring_write(p, tail, &h, sizeof h);
    ring_write(p, (tail + sizeof h) % p->cap, msg, len);
    p->used += need;
    p->sent++;
    sched::wake_one_locked(&p->readers);
    sched::unlock(f);
    return 0;
}

int port_recv(proc::Process* proc_, int id, void* buf, uint32_t cap, uint32_t timeout_ms, int* sender_pid) {
    uint64_t deadline = timeout_ms == MOS_PORT_NOWAIT || !timeout_ms ? 0 : sys::restart_deadline(timeout_ms);
    uint64_t f = sched::lock();
    for (;;) {
        Port* p = find_locked(id);
        if (!p || p->owner != proc_->pid) {
            sched::unlock(f);
            return p ? -MOS_EPERM : -MOS_ENOENT;
        }
        if (p->used) {
            MsgHdr h;
            ring_read(p, p->head, &h, sizeof h);
            uint32_t n = h.len < cap ? h.len : cap; // truncated if the buffer is too small
            ring_read(p, (p->head + sizeof h) % p->cap, buf, n);
            uint32_t need = (uint32_t)mm::align_up(sizeof(MsgHdr) + h.len, 8);
            p->head = (p->head + need) % p->cap;
            p->used -= need;
            if (sender_pid) *sender_pid = h.sender;
            sched::unlock(f);
            return (int)n;
        }
        if (timeout_ms == MOS_PORT_NOWAIT) {
            sched::unlock(f);
            return -MOS_EAGAIN;
        }
        if (proc::interrupted()) {
            sched::unlock(f);
            return -MOS_EINTR;
        }
        uint64_t now = kern::uptime_ms();
        if (timeout_ms && now >= deadline) {
            sched::unlock(f);
            return -MOS_ETIMEDOUT;
        }
        sched::block_locked(&p->readers, timeout_ms ? deadline - now : 0);
    }
}

void ports_on_exit(int pid) {
    for (;;) {
        uint64_t f = sched::lock();
        Port* victim = nullptr;
        for (auto* p : g_ports)
            if (p && p->owner == pid) { victim = p; break; }
        if (victim) unlink_locked(victim);
        sched::unlock(f);
        if (!victim) return;
        free_port(victim);
    }
}

} // namespace ipc
