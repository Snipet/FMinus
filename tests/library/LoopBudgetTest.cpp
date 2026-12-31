// tests/library/LoopBudgetTest.cpp: Program::Options::loopBudget, runaway-loop protection, as a plugin host uses it
// (C++17, FMinus::FMinus alone): the host sets the budget before each call (setLoopBudget), and a process() that would
// never end returns early, with loopBudgetExceeded() set, on the calling thread, in a parallel region's threads, and from
// an entry point that flushes subnormals, which hands the host's floating-point mode back as it was; -1 is left after a
// stop, and a negative budget is -1; and a call that would run out of its thread's stack stops as well, with
// stackExceeded() set too. Within its budget a call computes what it would without it, bit for bit; a program
// compiled without it reads and writes a budget nothing counts down.
#include "fminus/FMinus.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <malloc.h>   // _aligned_malloc, _aligned_free
#endif
#if defined(__x86_64__)
#include <immintrin.h>
#endif

namespace
{
    // An instance of a module, as a host makes one: aligned, zeroed, the module's size (FMinus.h, Module).
    struct Instance
    {
        explicit Instance(const fminus::Program::Module& module)
        {
            const std::size_t alignment = module.alignment < alignof(std::max_align_t) ? alignof(std::max_align_t)
                                                                                       : module.alignment;
            size = (module.size + alignment - 1) / alignment * alignment;
#if defined(_WIN32)
            memory = _aligned_malloc(size, alignment);
#else
            memory = std::aligned_alloc(alignment, size);
#endif
            std::memset(memory, 0, size);
        }
        ~Instance()
        {
#if defined(_WIN32)
            _aligned_free(memory);
#else
            std::free(memory);
#endif
        }
        Instance(const Instance&) = delete;
        Instance& operator=(const Instance&) = delete;

        std::size_t size = 0;
        void* memory = nullptr;
    };

    // An oscillator whose phase wraps in a while loop: an infinite frequency makes the phase infinite, and infinity
    // less one is infinity, so the loop never ends. A plugin's bug of the kind the budget is for.
    const char* const kOsc = "module Osc\n"
                             "{\n"
                             "    param float frequency [[fminus::default(440)]];\n"
                             "    float phase;\n"
                             "\n"
                             "    void process(float* restrict out, int n) [[clang::nonblocking]]\n"
                             "    {\n"
                             "        const float step = frequency[0] / 48000.0f;\n"
                             "        for (int i = 0; i < n; ++i)\n"
                             "        {\n"
                             "            phase = phase + step;\n"
                             "            while (phase >= 1.0f)\n"
                             "                phase = phase - 1.0f;\n"
                             "            out[i] = phase;\n"
                             "        }\n"
                             "    }\n"
                             "};\n";

    using Process = void(void*, float*, int);
} // namespace

TEST_CASE("Options::loopBudget: a process() that never ends returns early, and the host is told",
          "[library][budget]")
{
    std::string errors;
    fminus::Program::Options options;
    CHECK_FALSE(options.loopBudget);   // off by default
    options.loopBudget = true;
    auto program = fminus::Program::compile(kOsc, errors, options);
    INFO(errors);
    REQUIRE(program);
    auto* process = program->function<Process>("Osc::process", errors);
    REQUIRE(process != nullptr);
    const fminus::Program::Module* osc = program->module("Osc");
    const fminus::Program::Parameter* frequency = program->parameter("Osc::frequency");
    REQUIRE(osc != nullptr);
    REQUIRE(frequency != nullptr);
    Instance instance(*osc);
    fminus::Program::setDefaults(instance.memory, *osc);
    std::vector<float> out(256, -1.0f);

    // Unlimited until the host sets it.
    CHECK(program->loopBudgetLeft() == std::numeric_limits<std::int64_t>::max());
    CHECK_FALSE(program->loopBudgetExceeded());

    program->setLoopBudget(1'000'000);
    process(instance.memory, out.data(), 256);
    CHECK_FALSE(program->loopBudgetExceeded());
    CHECK(program->loopBudgetLeft() > 0);
    CHECK(program->loopBudgetLeft() < 1'000'000);   // the block's loop, and the wraps
    CHECK(out[255] > 0.0f);
    CHECK(out[255] < 1.0f);

    // The bug: an infinite frequency. The call returns, early, with the flag set, and -1 left.
    fminus::Program::setValue(instance.memory, *frequency, std::numeric_limits<double>::infinity());
    std::fill(out.begin(), out.end(), -1.0f);
    program->setLoopBudget(1'000'000);
    process(instance.memory, out.data(), 256);
    CHECK(program->loopBudgetExceeded());
    CHECK(program->loopBudgetLeft() == -1);
    CHECK(out[255] == -1.0f);

    // Not set again, the next call stops at its first check, and -1 is still left.
    process(instance.memory, out.data(), 256);
    CHECK(program->loopBudgetExceeded());
    CHECK(program->loopBudgetLeft() == -1);

    // The host silences it, fixes it (or keeps the program it had), and runs it again on an instance it made again: the
    // stopped call left this one as its optimised code had it, which need not be any point of the source (`phase` is
    // kept in a register through the block's loop, and stored after it).
    fminus::Program::setValue(instance.memory, *frequency, 440.0);
    std::memset(instance.memory, 0, instance.size);
    fminus::Program::setDefaults(instance.memory, *osc);
    program->setLoopBudget(1'000'000);
    CHECK_FALSE(program->loopBudgetExceeded());
    process(instance.memory, out.data(), 256);
    CHECK_FALSE(program->loopBudgetExceeded());
    CHECK(out[255] > 0.0f);
}

TEST_CASE("Options::loopBudget: a negative budget is -1, and stops a call at its first check", "[library][budget]")
{
    std::string errors;
    fminus::Program::Options options;
    options.loopBudget = true;
    auto program = fminus::Program::compile("float halvings(float x)\n"
                                            "{\n"
                                            "    float n = 0;\n"
                                            "    while (x > 1)\n"
                                            "    {\n"
                                            "        x = x * 0.5f;\n"
                                            "        n = n + 1;\n"
                                            "    }\n"
                                            "    return n;\n"
                                            "}\n",
                                            errors, options);
    INFO(errors);
    REQUIRE(program);
    auto* halvings = program->function<float(float)>("halvings", errors);
    REQUIRE(halvings != nullptr);
    // INT64_MIN less a branch back would wrap to INT64_MAX, a budget that never runs out.
    for (const std::int64_t budget : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1000}, std::int64_t{-1}})
    {
        INFO("budget " << budget);
        program->setLoopBudget(budget);
        CHECK(program->loopBudgetLeft() == -1);
        CHECK_FALSE(program->loopBudgetExceeded());
        CHECK(halvings(1024.0f) == 0.0f);
        CHECK(program->loopBudgetExceeded());
        CHECK(program->loopBudgetLeft() == -1);
    }
    program->setLoopBudget(100);
    CHECK(halvings(1024.0f) == 10.0f);
    CHECK_FALSE(program->loopBudgetExceeded());
}

TEST_CASE("Options::loopBudget: within its budget a call computes what it would without it, bit for bit",
          "[library][budget]")
{
    std::string errors;
    fminus::Program::Options options;
    auto plain = fminus::Program::compile(kOsc, errors, options);
    options.loopBudget = true;
    auto budgeted = fminus::Program::compile(kOsc, errors, options);
    INFO(errors);
    REQUIRE(plain);
    REQUIRE(budgeted);
    auto* processPlain = plain->function<Process>("Osc::process", errors);
    auto* processBudgeted = budgeted->function<Process>("Osc::process", errors);
    REQUIRE(processPlain != nullptr);
    REQUIRE(processBudgeted != nullptr);
    Instance a(*plain->module("Osc"));
    Instance b(*budgeted->module("Osc"));
    for (const double hz : {440.0, 12345.6, 96000.0 * 3.5})
    {
        fminus::Program::setValue(a.memory, *plain->parameter("Osc::frequency"), hz);
        fminus::Program::setValue(b.memory, *budgeted->parameter("Osc::frequency"), hz);
        std::vector<float> expected(1000);
        std::vector<float> got(1000);
        for (int block = 0; block < 4; ++block)
        {
            processPlain(a.memory, expected.data(), 1000);
            budgeted->setLoopBudget(1'000'000);
            processBudgeted(b.memory, got.data(), 1000);
            CHECK_FALSE(budgeted->loopBudgetExceeded());
            CHECK(std::memcmp(expected.data(), got.data(), sizeof(float) * expected.size()) == 0);
        }
    }
}

TEST_CASE("Options::loopBudget: a program compiled without it counts nothing", "[library][budget]")
{
    std::string errors;
    auto program = fminus::Program::compile(kOsc, errors);
    REQUIRE(program);
    auto* process = program->function<Process>("Osc::process", errors);
    REQUIRE(process != nullptr);
    Instance instance(*program->module("Osc"));
    fminus::Program::setDefaults(instance.memory, *program->module("Osc"));
    std::vector<float> out(256);
    program->setLoopBudget(0);
    process(instance.memory, out.data(), 256);
    CHECK_FALSE(program->loopBudgetExceeded());
    CHECK(program->loopBudgetLeft() == 0);
    CHECK(out[255] > 0.0f);
}

TEST_CASE("Options::loopBudget: a parallel region's threads stop too", "[library][budget]")
{
    // Each iteration spins for x > 0. The region's threads each count from where their part starts, run out and
    // return; the call returns after the region, at once.
    const char* const source = "void spin_all(float* restrict out, int n, float x) [[clang::nonblocking]]\n"
                               "{\n"
                               "    parallel for (int i = 0; i < n; ++i)\n"
                               "    {\n"
                               "        float y = x + (float)i;\n"
                               "        while (y > 0)\n"
                               "            y = y * 1.0f;\n"
                               "        out[i] = y;\n"
                               "    }\n"
                               "}\n";
    for (const unsigned threads : {0u, 1u})
    {
        INFO("threads " << threads);
        std::string errors;
        fminus::Program::Options options;
        options.loopBudget = true;
        options.threads = threads;
        auto program = fminus::Program::compile(source, errors, options);
        INFO(errors);
        REQUIRE(program);
        auto* spinAll = program->function<void(float*, int, float)>("spin_all", errors);
        REQUIRE(spinAll != nullptr);
        std::vector<float> out(64, 1.0f);

        program->setLoopBudget(100'000);
        spinAll(out.data(), 64, -10.0f);   // from i = 11, y > 0: these spin
        CHECK(program->loopBudgetExceeded());

        program->setLoopBudget(100'000);
        spinAll(out.data(), 64, -1000.0f);   // none spins
        CHECK_FALSE(program->loopBudgetExceeded());
        CHECK(out[63] == -937.0f);
    }
}

#if defined(__aarch64__) || defined(__x86_64__)
namespace
{
#if defined(__aarch64__)
    constexpr std::uint64_t kFlushBits = std::uint64_t{1} << 24;   // FPCR.FZ

    std::uint64_t controlRegister()
    {
        std::uint64_t value = 0;
        asm volatile("mrs %0, fpcr" : "=r"(value) : : "memory");
        return value;
    }

    void setControlRegister(std::uint64_t value)
    {
        asm volatile("msr fpcr, %0" : : "r"(value) : "memory");
    }
#else
    constexpr std::uint64_t kFlushBits = 0x8040;   // MXCSR's FTZ and DAZ
    constexpr std::uint64_t kExceptionFlags = 0x3F;

    std::uint64_t controlRegister()
    {
        return _mm_getcsr() & ~kExceptionFlags;
    }

    void setControlRegister(std::uint64_t value)
    {
        _mm_setcsr(static_cast<unsigned>(value));
    }
#endif
} // namespace

TEST_CASE("Options::loopBudget: an entry point that flushes hands the host's mode back when it stops",
          "[library][budget][denormals]")
{
    const std::uint64_t host = controlRegister() & ~kFlushBits;   // an IEEE host
    setControlRegister(host);
    std::string errors;
    fminus::Program::Options options;
    options.loopBudget = true;
    options.denormals = fminus::Program::Denormals::Flush;
    auto program = fminus::Program::compile(kOsc, errors, options);
    INFO(errors);
    REQUIRE(program);
    auto* process = program->function<Process>("Osc::process", errors);
    REQUIRE(process != nullptr);
    Instance instance(*program->module("Osc"));
    fminus::Program::setValue(instance.memory, *program->parameter("Osc::frequency"),
                              std::numeric_limits<double>::infinity());
    std::vector<float> out(16);
    program->setLoopBudget(10'000);
    process(instance.memory, out.data(), 16);
    const std::uint64_t after = controlRegister();
    setControlRegister(host);
    CHECK(program->loopBudgetExceeded());
    CHECK(after == host);
}
#endif

TEST_CASE("Options::loopBudget: a call that would run out of stack returns early, and the host is told which it was",
          "[library][budget][stack]")
{
    // Through every path a host calls: a method, an entry point that flushes, a parallel region's threads.
    const char* const source = "module Tree\n"
                               "{\n"
                               "    float leaf;\n"
                               "    float climb(int n) { return n <= 0 ? leaf : 1 + 0.5f * this->climb(n - 1); }\n"
                               "    void process(float* restrict out, int n, int depth) [[clang::nonblocking]]\n"
                               "    {\n"
                               "        for (int i = 0; i < n; ++i)\n"
                               "            out[i] = climb(depth);\n"
                               "    }\n"
                               "    void spread(float* restrict out, int n, int depth) [[clang::nonblocking]]\n"
                               "    {\n"
                               "        parallel for (int i = 0; i < n; ++i)\n"
                               "            out[i] = climb(depth + i);\n"
                               "    }\n"
                               "};\n"
                               "float huge(int n) { float a[100000000]; a[n] = (float)n; return a[n] + a[n / 2]; }\n"
                               "float spin(float x) { while (x > 0) x = x * 1.0f; return x; }\n";
    std::string errors;
    fminus::Program::Options options;
    options.loopBudget = true;
#if defined(__aarch64__) || defined(__x86_64__)
    options.denormals = fminus::Program::Denormals::Flush;
#endif
    auto program = fminus::Program::compile(source, errors, options);
    INFO(errors);
    REQUIRE(program);
    auto* huge = program->function<float(int)>("huge", errors);
    auto* spin = program->function<float(float)>("spin", errors);
    REQUIRE(huge != nullptr);
    REQUIRE(spin != nullptr);
    CHECK_FALSE(program->stackExceeded());
    Instance instance(*program->module("Tree"));
    std::vector<float> out(8, -1.0f);
    constexpr std::int64_t kPlenty = std::int64_t{1} << 60;
    constexpr int kEndless = 1'000'000'000;

    for (const char* name : {"Tree::process", "Tree::spread"})
    {
        INFO(name);
        auto* process = program->function<void(void*, float*, int, int)>(name, errors);
        REQUIRE(process != nullptr);
        program->setLoopBudget(kPlenty);
        process(instance.memory, out.data(), 8, 100);
        CHECK_FALSE(program->loopBudgetExceeded());
        CHECK_FALSE(program->stackExceeded());
        CHECK(out[7] == 2.0f);

        program->setLoopBudget(kPlenty);
        process(instance.memory, out.data(), 8, kEndless);
        CHECK(program->loopBudgetExceeded());   // a host that knows only the budget is told that the call stopped
        CHECK(program->stackExceeded());
        CHECK(program->loopBudgetLeft() == -1);
    }

    program->setLoopBudget(kPlenty);
    CHECK(huge(3) == 0.0f);
    CHECK(program->stackExceeded());

    // The calls that follow without setLoopBudget stop at their first check, for want of a budget, and leave what
    // stopped the first: a host may set one budget for several calls, and ask after the last.
    CHECK(spin(1.0f) == 0.0f);
    CHECK(program->stackExceeded());
    program->function<void(void*, float*, int, int)>("Tree::spread", errors)(instance.memory, out.data(), 8, 5);
    CHECK(program->stackExceeded());
    CHECK(program->loopBudgetLeft() == -1);

    program->setLoopBudget(1000);   // and the budget's own stop is not the stack's
    CHECK_FALSE(program->stackExceeded());
    CHECK(spin(1.0f) == 0.0f);
    CHECK(program->loopBudgetExceeded());
    CHECK_FALSE(program->stackExceeded());

    // Without setLoopBudget at all, the budget is unlimited and the stack is not.
    auto fresh = fminus::Program::compile(source, errors, options);
    REQUIRE(fresh);
    CHECK(fresh->function<float(int)>("huge", errors)(3) == 0.0f);
    CHECK(fresh->stackExceeded());

    options.loopBudget = false;   // and without the option neither is watched
    auto without = fminus::Program::compile(source, errors, options);
    REQUIRE(without);
    CHECK_FALSE(without->stackExceeded());
}

TEST_CASE("Options::loopBudget: the optimised IR shows the checks", "[library][budget][ir]")
{
    std::string errors;
    fminus::Program::Options options;
    options.loopBudget = true;
    options.keepIr = fminus::Program::KeepIr::Optimised;
    auto program = fminus::Program::compile(kOsc, errors, options);
    INFO(errors);
    REQUIRE(program);
    const std::string& ir = program->optimisedIr();
    CHECK(ir.find("@fminus_rt_loop_budget = ") != std::string::npos);
    CHECK(ir.find("budget.stop:") != std::string::npos);
    CHECK(ir.find("\"fminus-loop-budget\"=\"counts\"") != std::string::npos);
}
