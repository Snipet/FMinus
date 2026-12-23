// src/runtime/Stack.cpp: how deep the calling thread's stack is, for the stack guard (opt/StackGuard.h): the runtime's
// half of what stops a call before it runs out of stack. The program's code asks only when it is about to use stack
// that no answer has covered yet (Runtime.h, fminus_rt_loop_budget_state::stack), and here the system says where the
// thread's stack ends.
//
//   macOS     pthread_get_stackaddr_np and pthread_get_stacksize_np read the thread's own record: no lock, no
//             allocation and no system call (but on the main thread, whose size may take a getrlimit).
//   Windows   GetCurrentThreadStackLimits reads the thread's own block, as cheaply. Its lowest address is the end of
//             what the stack may grow to, not of what is committed.
//   Linux     glibc's pthread_getattr_np takes the thread's own lock, allocates a CPU set and asks the kernel for it,
//             and on the main thread reads /proc/self/maps. So a thread asks once, and keeps the answer; and a host's
//             thread that sets the budget before its call (Program::setLoopBudget) asks only when the call uses more
//             than the window setLoopBudget gives it (stackWindowBelow, Runtime.h). The pool's threads ask as they
//             start, and leave that window alone, so that a parallel region does not take it from its caller. Two of
//             a host's threads that run one program at once do take it from each other, and then ask, once a thread,
//             however shallow the call. Another C library's pthread_getattr_np may give a main thread's stack as it
//             is now, not as it may grow (musl's), so there nothing is known.
//
// Where nothing is known, or the call runs on a stack the system does not know as its thread's (a host's coroutine's),
// nothing is stopped: the program runs as it would without the guard.
#include "runtime/Runtime.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#endif

namespace
{
    // What stays free below the program's own frames: for what the functions it calls take (the runtime's, the C
    // library's), a signal handler that runs on the stack, and what a frame takes beyond the guard's count. Windows'
    // file functions keep 64 KB buffers on it (FilesWindows.cpp), and its threads have 1 MB. A stack smaller than four
    // times as much, which a host may give a thread of its own, keeps a quarter of what it is.
#if defined(_WIN32)
    constexpr std::int64_t kKept = 128 * 1024;
#else
    constexpr std::int64_t kKept = 64 * 1024;
#endif

    // The addresses of a thread's stack, low to high - 1; none (0 and 0) when the system does not say.
    struct Extent
    {
        std::int64_t low = 0;
        std::int64_t high = 0;
    };

#if defined(__linux__) && defined(__GLIBC__)
    Extent askSystem() noexcept
    {
        pthread_attr_t attributes;
        if (pthread_getattr_np(pthread_self(), &attributes) != 0)
            return {};
        void* low = nullptr;
        std::size_t size = 0;
        const bool known = pthread_attr_getstack(&attributes, &low, &size) == 0;
        pthread_attr_destroy(&attributes);
        if (!known)
            return {};
        const auto start = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(low));
        return {start, start + static_cast<std::int64_t>(size)};
    }
#endif

    // The calling thread's stack.
    Extent threadStack() noexcept
    {
#if defined(_WIN32)
        ULONG_PTR low = 0;
        ULONG_PTR high = 0;
        GetCurrentThreadStackLimits(&low, &high);
        return {static_cast<std::int64_t>(low), static_cast<std::int64_t>(high)};
#elif defined(__APPLE__)
        const pthread_t self = pthread_self();
        const auto high =
            static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(self)));
        return {high - static_cast<std::int64_t>(pthread_get_stacksize_np(self)), high};
#elif defined(__linux__) && defined(__GLIBC__)
        thread_local const Extent mine = askSystem();
        return mine;
#else
        return {};
#endif
    }

    // Whether the calling thread leaves the window as it finds it: a thread of the pool's, on Linux, where whoever set
    // it should not have to ask.
#if defined(__linux__)
    thread_local bool leavesWindow = false;
#else
    constexpr bool leavesWindow = false;
#endif
} // namespace

void fminus::runtime::prepareStackOfPoolThread() noexcept
{
#if defined(__linux__)
    threadStack();
    leavesWindow = true;
#endif
}

extern "C" std::int32_t fminus_rt_stack_left(std::int64_t* window, std::int64_t deepest) noexcept
{
    const Extent stack = threadStack();
    const auto here = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)));
    // The next window reaches as far below what was asked for as above it, so that a recursion that comes back up and
    // goes down again does not ask at each turn; but not past this stack's top, where another thread's may begin, nor
    // into what is kept.
    std::int64_t next = deepest - fminus::runtime::kStackWindow / 2;
    if (here >= stack.low && here < stack.high)
    {
        const std::int64_t lowest = stack.low + std::min(kKept, (stack.high - stack.low) / 4);
        if (deepest < lowest)
            return 0;
        next = std::max(std::min(next, stack.high - fminus::runtime::kStackWindow), lowest);
    }
    if (!leavesWindow)
        std::atomic_ref(*window).store(next, std::memory_order_relaxed);
    return 1;
}
