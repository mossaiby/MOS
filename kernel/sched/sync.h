// Sleeping synchronisation primitives built on scheduler wait queues.
// All state changes happen under the scheduler lock, so wake-ups cannot be lost.
#pragma once
#include "sched/sched.h"

namespace sched {

class Mutex {
public:
    void lock() {
        uint64_t f = sched::lock();
        while (m_locked) block_locked(&m_wq);
        m_locked = true;
        m_owner = current();
        sched::unlock(f);
    }
    bool try_lock() {
        uint64_t f = sched::lock();
        bool ok = !m_locked;
        if (ok) { m_locked = true; m_owner = current(); }
        sched::unlock(f);
        return ok;
    }
    void unlock() {
        uint64_t f = sched::lock();
        m_locked = false;
        m_owner = nullptr;
        wake_one_locked(&m_wq);
        sched::unlock(f);
    }
    bool held_by_me() const { return m_locked && m_owner == current(); }

private:
    friend class CondVar;
    bool m_locked = false;
    Thread* m_owner = nullptr;
    WaitQueue m_wq;
};

class Semaphore {
public:
    explicit Semaphore(int initial = 0) : m_count(initial) {}
    void down() {
        uint64_t f = sched::lock();
        while (m_count <= 0) block_locked(&m_wq);
        m_count--;
        sched::unlock(f);
    }
    // Returns false on timeout.
    bool down_timeout(uint64_t ms) {
        uint64_t f = sched::lock();
        uint64_t deadline = kern_ticks_plus(ms);
        while (m_count <= 0) {
            uint64_t now = kern_now();
            if (now >= deadline || block_locked(&m_wq, deadline - now) == 1) {
                if (m_count <= 0) { sched::unlock(f); return false; }
            }
        }
        m_count--;
        sched::unlock(f);
        return true;
    }
    bool try_down() {
        uint64_t f = sched::lock();
        bool ok = m_count > 0;
        if (ok) m_count--;
        sched::unlock(f);
        return ok;
    }
    void up() {
        uint64_t f = sched::lock();
        m_count++;
        wake_one_locked(&m_wq);
        sched::unlock(f);
    }
    // Usable from interrupt handlers (interrupts already disabled).
    void up_from_irq() { up(); }
    int count() const { return m_count; }

private:
    static uint64_t kern_now();
    static uint64_t kern_ticks_plus(uint64_t ms);
    int m_count;
    WaitQueue m_wq;
};

class CondVar {
public:
    void wait(Mutex& m) {
        uint64_t f = sched::lock();
        m.m_locked = false;
        m.m_owner = nullptr;
        wake_one_locked(&m.m_wq);
        block_locked(&m_wq);
        while (m.m_locked) block_locked(&m.m_wq);
        m.m_locked = true;
        m.m_owner = current();
        sched::unlock(f);
    }
    // Returns false if the timeout expired before a signal.
    bool wait_for(Mutex& m, uint64_t ms) {
        uint64_t f = sched::lock();
        m.m_locked = false;
        m.m_owner = nullptr;
        wake_one_locked(&m.m_wq);
        int why = block_locked(&m_wq, ms);
        while (m.m_locked) block_locked(&m.m_wq);
        m.m_locked = true;
        m.m_owner = current();
        sched::unlock(f);
        return why != 1;
    }
    void signal() {
        uint64_t f = sched::lock();
        wake_one_locked(&m_wq);
        sched::unlock(f);
    }
    void broadcast() {
        uint64_t f = sched::lock();
        wake_all_locked(&m_wq);
        sched::unlock(f);
    }

private:
    WaitQueue m_wq;
};

class MutexGuard {
public:
    explicit MutexGuard(Mutex& m) : m_m(m) { m_m.lock(); }
    ~MutexGuard() { m_m.unlock(); }

private:
    Mutex& m_m;
};

} // namespace sched
