// Spinlocks. IrqSpinlock also disables interrupts on the local CPU while held.
#pragma once
#include <stdint.h>
#include "arch/x86_64/cpu.h"

namespace kern {

class Spinlock {
public:
    void lock() {
        while (__atomic_exchange_n(&m_locked, 1, __ATOMIC_ACQUIRE)) {
            while (__atomic_load_n(&m_locked, __ATOMIC_RELAXED)) arch::pause();
        }
    }
    bool try_lock() { return !__atomic_exchange_n(&m_locked, 1, __ATOMIC_ACQUIRE); }
    void unlock() { __atomic_store_n(&m_locked, 0, __ATOMIC_RELEASE); }
    bool held() const { return __atomic_load_n(&m_locked, __ATOMIC_RELAXED); }

private:
    volatile uint32_t m_locked = 0;
};

// Lock that saves/disables interrupts; safe to share with interrupt handlers.
class IrqSpinlock {
public:
    void lock() {
        uint64_t f = arch::irq_save();
        m_lock.lock();
        m_flags = f;
    }
    void unlock() {
        uint64_t f = m_flags;
        m_lock.unlock();
        arch::irq_restore(f);
    }

private:
    Spinlock m_lock;
    uint64_t m_flags = 0;
};

template <typename L>
class LockGuardT {
public:
    explicit LockGuardT(L& l) : m_l(l) { m_l.lock(); }
    ~LockGuardT() { m_l.unlock(); }
    LockGuardT(const LockGuardT&) = delete;
    LockGuardT& operator=(const LockGuardT&) = delete;

private:
    L& m_l;
};

using LockGuard = LockGuardT<Spinlock>;
using IrqLockGuard = LockGuardT<IrqSpinlock>;

} // namespace kern
