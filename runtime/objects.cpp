#include "objects.h"

#include "thread.h"

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>

namespace rt {

namespace {

std::mutex g_handles_m;
std::map<uint32_t, std::shared_ptr<KObject>> g_handles;
uint32_t g_next = 0x100;

std::mutex g_wait_m;
std::condition_variable g_wait_cv;

} // namespace

bool KThread::signaled(GuestThread *) const { return t->done.load(); }

uint32_t handle_new(std::shared_ptr<KObject> o) {
    std::lock_guard<std::mutex> l(g_handles_m);
    uint32_t h = g_next;
    g_next += 4;
    g_handles[h] = std::move(o);
    return h;
}

std::shared_ptr<KObject> handle_get(uint32_t h) {
    if (h == kCurrentThread)
        return std::make_shared<KThread>(thread_current());
    std::lock_guard<std::mutex> l(g_handles_m);
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second;
}

bool handle_close(uint32_t h) {
    std::lock_guard<std::mutex> l(g_handles_m);
    return g_handles.erase(h) != 0;
}

uint32_t handle_dup(uint32_t h) {
    auto o = handle_get(h);
    return o ? handle_new(o) : 0;
}

void wait_lock() { g_wait_m.lock(); }

void wait_unlock_notify() {
    g_wait_m.unlock();
    g_wait_cv.notify_all();
}

void thread_signal_all() {
    { std::lock_guard<std::mutex> l(g_wait_m); }
    g_wait_cv.notify_all();
}

uint32_t wait_objects(const std::vector<std::shared_ptr<KObject>> &objs, bool all, uint32_t timeout_ms) {
    for (auto &o : objs)
        if (!o)
            return kWaitFailed;
    GuestThread *self = thread_current();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> l(g_wait_m);
    while (true) {
        if (all) {
            bool ok = true;
            for (auto &o : objs)
                ok &= o->signaled(self);
            if (ok) {
                for (auto &o : objs)
                    o->acquire(self);
                return 0;
            }
        } else {
            for (size_t i = 0; i < objs.size(); i++)
                if (objs[i]->signaled(self)) {
                    objs[i]->acquire(self);
                    return uint32_t(i);
                }
        }
        if (timeout_ms == 0)
            return kWaitTimeout;
        if (timeout_ms == kInfinite)
            g_wait_cv.wait(l);
        else if (g_wait_cv.wait_until(l, deadline) == std::cv_status::timeout && std::chrono::steady_clock::now() >= deadline)
            timeout_ms = 0; // one last check
    }
}

} // namespace rt
