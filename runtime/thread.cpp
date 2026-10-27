#include "thread.h"

#include "dispatch.h"
#include "heap.h"
#include "mem.h"
#include "objects.h"

#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace rt {

uint32_t g_peb;

namespace {

thread_local GuestThread *t_self;
std::atomic<uint32_t> g_next_tid{0x1004};

struct TlsTemplate {
    uint32_t start, size, zero_fill;
};

// Under g_threads_m.
std::mutex g_threads_m;
std::vector<GuestThread *> g_threads;
std::vector<TlsTemplate> g_tls;

void tls_fill(uint32_t teb, int index) {
    const TlsTemplate &t = g_tls[index];
    uint32_t block = heap_alloc(t.size + t.zero_fill, true);
    std::memcpy(ptr(block), ptr(t.start), t.size);
    wr32(teb + TEB_IMPLICIT_TLS + 4 * uint32_t(index), block);
}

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
    wr32(t->teb + TEB_TLS_POINTER, t->teb + TEB_IMPLICIT_TLS);
    {
        std::lock_guard<std::mutex> l(g_threads_m);
        for (int i = 0; i < int(g_tls.size()); i++)
            tls_fill(t->teb, i);
        g_threads.push_back(t);
    }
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
    // An empty RTL_USER_PROCESS_PARAMETERS in the same page; newer CRTs read its flags at startup.
    uint32_t params = g_peb + 0x800;
    wr32(params, 0x2A0);     // MaximumLength
    wr32(params + 4, 0x2A0); // Length
    wr32(params + 8, 1);     // RTL_USER_PROC_PARAMS_NORMALIZED
    wr32(g_peb + PEB_PROCESS_PARAMETERS, params);
}

GuestThread *thread_current() { return t_self; }

int tls_add(uint32_t start, uint32_t size, uint32_t zero_fill) {
    std::lock_guard<std::mutex> l(g_threads_m);
    if (g_tls.size() == kImplicitTlsSlots)
        return -1;
    int index = int(g_tls.size());
    g_tls.push_back({start, size, zero_fill});
    for (GuestThread *t : g_threads)
        tls_fill(t->teb, index);
    return index;
}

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
