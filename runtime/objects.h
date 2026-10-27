// Kernel object handles and waiting (events, semaphores, mutexes, threads, files).
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace rt {

struct GuestThread;

struct KObject {
    virtual ~KObject() = default;
    virtual const char *type() const = 0;
    // Called with the wait lock held.
    virtual bool signaled(GuestThread *) const { return false; }
    virtual void acquire(GuestThread *) {}
};

struct KEvent : KObject {
    bool manual = false, state = false;
    const char *type() const override { return "event"; }
    bool signaled(GuestThread *) const override { return state; }
    void acquire(GuestThread *) override {
        if (!manual)
            state = false;
    }
};

struct KSemaphore : KObject {
    int32_t count = 0, max = 0;
    const char *type() const override { return "semaphore"; }
    bool signaled(GuestThread *) const override { return count > 0; }
    void acquire(GuestThread *) override { count--; }
};

struct KMutex : KObject {
    GuestThread *owner = nullptr;
    uint32_t recursion = 0;
    const char *type() const override { return "mutex"; }
    bool signaled(GuestThread *t) const override { return !owner || owner == t; }
    void acquire(GuestThread *t) override {
        owner = t;
        recursion++;
    }
};

struct KThread : KObject {
    GuestThread *t;
    explicit KThread(GuestThread *g) : t(g) {}
    const char *type() const override { return "thread"; }
    bool signaled(GuestThread *) const override;
};

constexpr uint32_t kCurrentProcess = 0xFFFFFFFF;
constexpr uint32_t kCurrentThread = 0xFFFFFFFE;
constexpr uint32_t kWaitTimeout = 0x102;
constexpr uint32_t kWaitFailed = 0xFFFFFFFF;
constexpr uint32_t kInfinite = 0xFFFFFFFF;

uint32_t handle_new(std::shared_ptr<KObject> o);
std::shared_ptr<KObject> handle_get(uint32_t h);
bool handle_close(uint32_t h);
uint32_t handle_dup(uint32_t h);
template <class T> std::shared_ptr<T> handle_as(uint32_t h) { return std::dynamic_pointer_cast<T>(handle_get(h)); }

// WaitForMultipleObjects semantics: returns the index of the acquired object, kWaitTimeout or kWaitFailed.
uint32_t wait_objects(const std::vector<std::shared_ptr<KObject>> &objs, bool all, uint32_t timeout_ms);
// Runs f with the wait lock held, then wakes all waiters (for state changes like SetEvent).
template <class F> void signal_with(F f);
void wait_lock();
void wait_unlock_notify();
// Wakes waiters after a state change made elsewhere (thread exit).
void thread_signal_all();

template <class F> void signal_with(F f) {
    wait_lock();
    f();
    wait_unlock_notify();
}

} // namespace rt
