// Guest threads: each runs on its own host thread with its own Ctx, guest stack and TEB.
#pragma once

#include "cpu.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <condition_variable>

namespace rt {

// TEB offsets the game and CRT read through fs:.
enum : uint32_t {
    TEB_SEH = 0x00,
    TEB_STACK_BASE = 0x04,
    TEB_STACK_LIMIT = 0x08,
    TEB_SELF = 0x18,
    TEB_PID = 0x20,
    TEB_TID = 0x24,
    TEB_TLS_POINTER = 0x2C,
    TEB_PEB = 0x30,
    TEB_LAST_ERROR = 0x34,
    TEB_TLS_SLOTS = 0xE10,
    TEB_IMPLICIT_TLS = 0xF10, // our array of implicit TLS blocks, which TEB_TLS_POINTER points at
};
constexpr int kImplicitTlsSlots = 32;
constexpr int kTlsSlots = 64;

enum : uint32_t {
    PEB_IMAGE_BASE = 0x08,
    PEB_PROCESS_PARAMETERS = 0x10,
    PEB_PROCESS_HEAP = 0x18,
};

struct GuestThread {
    Ctx ctx = {};
    uint32_t id = 0;
    uint32_t teb = 0;
    uint32_t stack = 0; // lowest address
    uint32_t stack_size = 0;
    uint32_t start = 0, param = 0;
    std::atomic<int> suspend{0};
    std::atomic<bool> done{false};
    uint32_t exit_code = 0x103; // STILL_ACTIVE
    std::mutex m;
    std::condition_variable cv;
};

extern uint32_t g_peb;
constexpr uint32_t kPid = 0x1000;

void process_init(uint32_t image_base);
GuestThread *thread_current();
// Sets up the calling host thread as a guest thread (the main thread).
GuestThread *thread_adopt(uint32_t stack_size);
// Starts start(param) on a new host thread. With suspended, it waits for thread_resume.
GuestThread *thread_spawn(uint32_t start, uint32_t param, uint32_t stack_size, bool suspended);
// Returns the previous suspend count.
int thread_resume(GuestThread *t);
int thread_suspend(GuestThread *t);
// Ends the calling guest thread (ExitThread).
[[noreturn]] void thread_exit(uint32_t code);

// Registers a module's implicit TLS template (the TLS directory's raw data plus zero fill) and gives
// every thread, current and future, its own copy. Returns the module's TLS index, or -1 when full.
int tls_add(uint32_t start, uint32_t size, uint32_t zero_fill);

void set_last_error(uint32_t e);
uint32_t teb_last_error();

} // namespace rt
