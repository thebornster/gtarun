#include "thread.h"

#include "dispatch.h"
#include "mem.h"
#include "objects.h"

#include <cstdio>
#include <thread>

namespace rt {

uint32_t g_peb;

namespace {

thread_local GuestThread *t_self;
std::atomic<uint32_t> g_next_tid{0x1004};

struct ThreadExit {
    uint32_t code;
};

GuestThread *make_thread(uint32_t stack_size) {
    auto *t = new GuestThread();
    t->id = g_next_tid.fetch_add(4);
    stack_size = (stack_size ? stack_size : 1u << 20);
    stack_size = (stack_size + kGranule - 1) & ~(kGranule - 1);
    t->stack = vm_alloc(0, stack_size, true, P_R | P_W, "stack");
    t->stack_size = stack_size;
    t->teb = vm_alloc(0, kPage, true, P_R | P_W, "teb");
    wr32(t->teb + TEB_SEH, 0xFFFFFFFF);
    wr32(t->teb + TEB_STACK_BASE, t->stack + stack_size);
    wr32(t->teb + TEB_STACK_LIMIT, t->stack);
    wr32(t->teb + TEB_SELF, t->teb);
    wr32(t->teb + TEB_PID, kPid);
    wr32(t->teb + TEB_TID, t->id);
    wr32(t->teb + TEB_PEB, g_peb);
    Ctx &c = t->ctx;
    c.eflags = 0x202;
    c.fpu_cw = 0x027F;
    c.mxcsr = 0x1F80;
    c.fs_base = t->teb;
    c.gpr[R_ESP] = t->stack + stack_size - 16;
    c.eip = kSentinel;
    return t;
}

void thread_main(GuestThread *t) {
    t_self = t;
    {
        std::unique_lock<std::mutex> l(t->m);
        t->cv.wait(l, [&] { return t->suspend.load() == 0; });
    }
    uint32_t code;
    try {
        code = call_guest(t->ctx, t->start, {t->param});
    } catch (const ThreadExit &e) {
        code = e.code;
    }
    {
        std::lock_guard<std::mutex> l(t->m);
        t->exit_code = code;
        t->done = true;
    }
    t->cv.notify_all();
    thread_signal_all();
}

} // namespace

void process_init(uint32_t image_base) {
    g_peb = vm_alloc(0, kPage, true, P_R | P_W, "peb");
    wr32(g_peb + PEB_IMAGE_BASE, image_base);
}

GuestThread *thread_current() { return t_self; }

GuestThread *thread_adopt(uint32_t stack_size) {
    t_self = make_thread(stack_size);
    return t_self;
}

GuestThread *thread_spawn(uint32_t start, uint32_t param, uint32_t stack_size, bool suspended) {
    GuestThread *t = make_thread(stack_size);
    t->start = start;
    t->param = param;
    t->suspend = suspended ? 1 : 0;
    std::thread(thread_main, t).detach();
    return t;
}

int thread_resume(GuestThread *t) {
    int prev;
    {
        std::lock_guard<std::mutex> l(t->m);
        prev = t->suspend.load();
        if (prev > 0)
            t->suspend--;
    }
    t->cv.notify_all();
    return prev;
}

int thread_suspend(GuestThread *t) {
    // Only a thread that has not started yet can be stopped safely; running threads keep going.
    std::lock_guard<std::mutex> l(t->m);
    return t->suspend++;
}

void thread_exit(uint32_t code) { throw ThreadExit{code}; }

void set_last_error(uint32_t e) {
    if (t_self)
        wr32(t_self->teb + TEB_LAST_ERROR, e);
}

uint32_t teb_last_error() { return t_self ? rd32(t_self->teb + TEB_LAST_ERROR) : 0; }

} // namespace rt
