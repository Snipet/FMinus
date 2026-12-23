// src/support/DeepStack.cpp
#include "support/DeepStack.h"

#include <cstddef>
#include <cstdint>
#include <exception>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <clocale>
#include <process.h>   // _beginthreadex
#include <string>
#include <windows.h>
#else
#include <locale.h>
#include <pthread.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#include <xlocale.h>
#elif defined(__linux__)
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

namespace fminus::detail
{
    namespace
    {
        thread_local bool deep = false;   // this thread is runOnDeepStack's, or runs its work for want of one

        // The stacks asked for, in order, until the system gives a thread: the second for a process whose address space
        // is limited (ulimit -v), and still enough for the deepest syntax tree and the longest chain of values.
        constexpr std::size_t kStacks[] = {kDeepStackBytes, kDeepStackBytes / 4};

        // The most of the address space left that a stack may take, as a divisor: the compile needs the rest. LLVM ends
        // the process when it is refused memory, and a program that nests little compiles on any stack.
        constexpr std::size_t kShare = 4;

        // How much more address space this process may map: all there is, but for one whose limit (RLIMIT_AS) Linux
        // keeps it to. Worked out, not tried: another thread's allocation could fail while a trial mapping stood.
        std::size_t addressSpaceLeft() noexcept
        {
#if defined(__linux__)
            rlimit limit{};
            if (getrlimit(RLIMIT_AS, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY)
                return SIZE_MAX;
            std::size_t mapped = 0;   // statm's first number, in pages
            if (const int file = open("/proc/self/statm", O_RDONLY | O_CLOEXEC); file >= 0)
            {
                char text[32] = {};
                if (read(file, text, sizeof text - 1) > 0)
                    mapped = std::strtoul(text, nullptr, 10) * static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
                close(file);
            }
            return limit.rlim_cur > mapped ? static_cast<std::size_t>(limit.rlim_cur) - mapped : 0;
#else
            return SIZE_MAX;
#endif
        }

        // The thread's floating-point control register: FPCR on arm64, MXCSR on x86-64.
        std::uint64_t floatingPointMode() noexcept
        {
#if defined(__aarch64__) || defined(_M_ARM64)
            std::uint64_t mode = 0;
            __asm__ volatile("mrs %0, fpcr" : "=r"(mode));
            return mode;
#elif defined(__x86_64__) || defined(_M_X64)
            return _mm_getcsr();
#else
            return 0;
#endif
        }

        void setFloatingPointMode([[maybe_unused]] std::uint64_t mode) noexcept
        {
#if defined(__aarch64__) || defined(_M_ARM64)
            __asm__ volatile("msr fpcr, %0" : : "r"(mode));
#elif defined(__x86_64__) || defined(_M_X64)
            _mm_setcsr(static_cast<unsigned>(mode));
#endif
        }

        // The locale of the calling thread, for a thread that begins in the process's: attributes' numbers are read by
        // strtod (frontend/Ast.cpp), and a host may keep C's locale on the thread it compiles on.
#if defined(_WIN32)
        struct Locale
        {
            bool own = _configthreadlocale(0) == _ENABLE_PER_THREAD_LOCALE;
            std::string name = own ? std::setlocale(LC_ALL, nullptr) : "";

            void set() const
            {
                if (!own)
                    return;
                _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
                std::setlocale(LC_ALL, name.c_str());
            }
        };
#else
        struct Locale
        {
            locale_t locale = uselocale(static_cast<locale_t>(nullptr));

            void set() const
            {
                uselocale(locale);
            }
        };
#endif

        struct Job
        {
            void (*work)(void*);
            void* context;
            std::uint64_t mode = floatingPointMode();
            Locale locale = {};
            std::exception_ptr thrown = nullptr;

            void run() noexcept
            {
                deep = true;
                try
                {
                    locale.set();
                    setFloatingPointMode(mode);
                    work(context);
                }
                catch (...)
                {
                    thrown = std::current_exception();
                }
            }
        };

#if !defined(_WIN32)
        // The stack of a thread to be made with `attributes`, which must be gone before this is.
        class Stack
        {
        public:
            Stack(pthread_attr_t& attributes, std::size_t bytes) noexcept
#if defined(__linux__)
                // Mapped here, for a host that keeps its memory locked (mlockall with MCL_FUTURE, as a real-time audio
                // host does): Linux reads every page of a locked mapping in as soon as it may be written, all 256 MB of
                // a stack that pthread_create maps. So this one begins with no access, is unlocked, and only then may
                // be written, all but a guard at its end (64 KB, a whole number of any machine's pages).
                : memory_(mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1,
                               0)),
                  bytes_(bytes)
            {
                constexpr std::size_t kGuard = 64 * 1024;
                if (memory_ == MAP_FAILED)
                    return;
                munlock(memory_, bytes);
                char* const usable = static_cast<char*>(memory_) + kGuard;
                ready_ = mprotect(usable, bytes - kGuard, PROT_READ | PROT_WRITE) == 0
                         && pthread_attr_setstack(&attributes, usable, bytes - kGuard) == 0;
            }

            ~Stack()
            {
                if (memory_ != MAP_FAILED)
                    munmap(memory_, bytes_);
            }

            Stack(const Stack&) = delete;
            Stack& operator=(const Stack&) = delete;
#else
                : ready_(pthread_attr_setstacksize(&attributes, bytes) == 0)
            {
            }
#endif

            bool ready() const noexcept
            {
                return ready_;
            }

        private:
#if defined(__linux__)
            void* memory_;
            std::size_t bytes_;
#endif
            bool ready_ = false;
        };
#endif

        // `job` on a thread with a stack of `bytes`, waited for; or false, and nothing has run.
        bool onThread(Job& job, std::size_t bytes) noexcept
        {
#if defined(_WIN32)
            const auto start = [](void* job) -> unsigned {
                static_cast<Job*>(job)->run();
                return 0;
            };
            // The size is what the stack may grow to, reserved: its pages are committed as they are touched.
            constexpr unsigned kHow = STACK_SIZE_PARAM_IS_A_RESERVATION | CREATE_SUSPENDED;
            const std::uintptr_t started =
                _beginthreadex(nullptr, static_cast<unsigned>(bytes), start, &job, kHow, nullptr);
            if (started == 0)
                return false;
            const auto thread = reinterpret_cast<HANDLE>(started);
            if (const int priority = GetThreadPriority(GetCurrentThread()); priority != THREAD_PRIORITY_ERROR_RETURN)
                SetThreadPriority(thread, priority);
            ResumeThread(thread);
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
            return true;
#else
            pthread_attr_t attributes;
            if (pthread_attr_init(&attributes) != 0)
                return false;
#if defined(__APPLE__)
            // Linux's threads begin with their maker's policy and priority; macOS's with a quality of service of their
            // own, which the caller, waiting, would wait at.
            qos_class_t quality = QOS_CLASS_UNSPECIFIED;
            int relative = 0;
            if (pthread_get_qos_class_np(pthread_self(), &quality, &relative) == 0 && quality != QOS_CLASS_UNSPECIFIED)
                pthread_attr_set_qos_class_np(&attributes, quality, relative);
#endif
            const auto start = [](void* job) -> void* {
                static_cast<Job*>(job)->run();
                return nullptr;
            };
            const Stack stack(attributes, bytes);
            pthread_t thread{};
            const bool started = stack.ready() && pthread_create(&thread, &attributes, start, &job) == 0;
            pthread_attr_destroy(&attributes);
            if (started)
                pthread_join(thread, nullptr);
            return started;
#endif
        }
    } // namespace

    void runOnDeepStack(void (*work)(void*), void* context)
    {
        if (deep)
        {
            work(context);
            return;
        }
        Job job{work, context};
        const std::size_t most = addressSpaceLeft() / kShare;
        for (const std::size_t bytes : kStacks)
        {
            if (bytes > most || !onThread(job, bytes))
                continue;
            if (job.thrown)
                std::rethrow_exception(job.thrown);
            return;
        }
        struct OnTheCaller
        {
            OnTheCaller()
            {
                deep = true;
            }
            ~OnTheCaller()
            {
                deep = false;
            }
        } const caller;
        work(context);
    }
} // namespace fminus::detail
