// tests/unit/StackGuardTest.cpp: the stack guard (opt/StackGuard.h), in the JIT at each level, on threads whose stacks
// have a size of the test's choosing: a recursion that never ends, through itself, another function, a parallel region,
// or with a large array in each call, and a local array larger than the stack, each stop the call before the stack runs
// out, with kStoppedByStack; what fits runs, and computes what it does without the budget; locals that share a place
// are counted once, and what an unoptimised function spills with its locals, at -O2 too in a program too long for the
// optimiser; a window set by another thread, and a stack that is none of the thread's, stop nothing; a call within the
// window its host set asks the system nothing, in a parallel region too; and the module the guard leaves is a valid
// one, whose attributes are true.
#include "Compile.h"
#include "HeapCalls.h"
#include "StrictMode.h"
#include "opt/LongChains.h"
#include "opt/LoopBudget.h"
#include "runtime/Runtime.h"
#include "support/HostTarget.h"

#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/ModRef.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#endif

namespace
{
    using fminus::runtime::kNoStackWindow;
    using fminus::runtime::kStoppedByBudget;
    using fminus::runtime::kStoppedByStack;
    using fminus::test::lookup;

    constexpr std::size_t kKiB = 1024;
    constexpr std::size_t kMiB = 1024 * kKiB;

    constexpr std::array<llvm::OptimizationLevel, 4> kLevels{llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1,
                                                             llvm::OptimizationLevel::O2, llvm::OptimizationLevel::O3};

    std::unique_ptr<llvm::Module> lowered(std::string_view source, llvm::LLVMContext& context, bool budget = true,
                                          unsigned lanes = 4)
    {
        fminus::Diagnostics diagnostics("test.fm");
        const auto program = fminus::frontend::parse(source, diagnostics);
        fminus::ir::Options options;
        options.loopBudget = budget;
        options.polyLanes = lanes;
        std::unique_ptr<llvm::Module> module =
            program ? fminus::ir::lower(*program, context, diagnostics, options) : nullptr;
        INFO(diagnostics.format());
        REQUIRE(module);
        return module;
    }

    std::unique_ptr<fminus::jit::Jit> compileAt(std::string_view source, int level, bool budget = true,
                                                unsigned lanes = 4)
    {
        auto context = std::make_unique<llvm::LLVMContext>();
        std::unique_ptr<llvm::Module> module = lowered(source, *context, budget, lanes);
        auto jit = llvm::cantFail(fminus::jit::Jit::create(kLevels[static_cast<std::size_t>(level)]));
        llvm::cantFail(jit->add(std::move(module), std::move(context)));
        return jit;
    }

    // The module the JIT would compile: with the budget, and what the pipeline makes of it.
    std::unique_ptr<llvm::Module> optimised(std::string_view source, int level, llvm::LLVMContext& context,
                                            unsigned lanes = 4)
    {
        std::unique_ptr<llvm::Module> module = lowered(source, context, true, lanes);
        auto machine = llvm::cantFail(fminus::hostTargetMachine());
        fminus::prepareModule(*module, *machine);
        fminus::optimiseModule(*module, *machine, kLevels[static_cast<std::size_t>(level)]);
        return module;
    }

    fminus_rt_loop_budget_state& budgetOf(fminus::jit::Jit& jit)
    {
        return *lookup<fminus_rt_loop_budget_state>(jit, fminus::opt::kLoopBudgetSymbol);
    }

    // As a host does before a call: a budget no test here spends, and the window of the thread that calls this, or
    // none.
    void arm(fminus_rt_loop_budget_state& budget, std::int64_t window = kNoStackWindow)
    {
        budget.left = std::int64_t{1} << 60;
        budget.stopped = 0;
        budget.stack = window;
    }

    // Runs `body` on a thread of its own, whose stack is `bytes`, and waits for it. Catch2's checks stay outside.
    template <typename Body>
    void onStack(std::size_t bytes, Body body)
    {
#if defined(_WIN32)
        const HANDLE thread = CreateThread(
            nullptr, bytes,
            [](void* run) -> DWORD {
                (*static_cast<Body*>(run))();
                return 0;
            },
            &body, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        REQUIRE(thread != nullptr);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
#else
        pthread_attr_t attributes;
        REQUIRE(pthread_attr_init(&attributes) == 0);
        REQUIRE(pthread_attr_setstacksize(&attributes, bytes) == 0);
        pthread_t thread;
        REQUIRE(pthread_create(
                    &thread, &attributes,
                    [](void* run) -> void* {
                        (*static_cast<Body*>(run))();
                        return nullptr;
                    },
                    &body)
                == 0);
        pthread_attr_destroy(&attributes);
        REQUIRE(pthread_join(thread, nullptr) == 0);
#endif
    }

    // What a call gave, and how it ended.
    template <typename T>
    struct Ended
    {
        T value{};
        std::int32_t stopped = 0;
        std::int64_t left = 0;
    };

    // call(), armed, on a stack of `bytes`.
    template <typename Call>
    auto endOf(fminus_rt_loop_budget_state& budget, std::size_t bytes, Call call) -> Ended<decltype(call())>
    {
        Ended<decltype(call())> ended;
        onStack(bytes, [&] {
            arm(budget);
            ended.value = call();
            ended.stopped = budget.stopped;
            ended.left = budget.left;
        });
        return ended;
    }

    // A recursion no optimiser makes a loop: what it adds waits for the call. down(n) goes n calls deep; `once` tells
    // a caller that went on after a stopped call (it would add its 100) from one that returned.
    const char* const kDown = "float down(int n) { return n <= 0 ? 0 : 1 + 0.5f * down(n - 1); }\n"
                              "float once(int n) { return 100 + down(n); }\n";

    // A recursive function of `statements` statements over poly floats, `wide`, each with three values that live across
    // calls of the runtime's sine: at -O0 the code generator gives each a place in the frame.
    std::string wide(int statements)
    {
        std::string body;
        for (int i = 0; i < statements; ++i)
            body += "    v = v * 0.5f + w * v - sinf(v) * (w + v);\n";
        return "float wide(int n, float x)\n{\n    poly float v = x;\n    poly float w = x * 0.5f;\n" + body
               + "    return n <= 0 ? reduce_add(v) : 1 + 0.5f * wide(n - 1, x) + 0 * reduce_add(v);\n}\n";
    }
} // namespace

TEST_CASE("a recursion that would run out of stack stops, on a small stack and a large one", "[budget][stack]")
{
    const std::string source = std::string(kDown)
                               + "float odd(int n);\n"
                                 "float even(int n) { return n <= 0 ? 1 : 0.25f * odd(n - 1) + 1; }\n"
                                 "float odd(int n) { return n <= 0 ? 0 : 0.5f * even(n - 1) + 1; }\n"
                                 "module Tree\n"
                                 "{\n"
                                 "    float sum;\n"
                                 "    float grow(int n) { if (n <= 0) return sum; sum = sum + 1; "
                                 "return 0.5f * this->grow(n - 1) + sum; }\n"
                                 "};\n"
                                 "float tree(int n) { Tree t; return t.grow(n); }\n";
    constexpr int kEndless = 1'000'000'000;   // 32 GB of frames, at 32 bytes each
    for (int level = 0; level <= 3; ++level)
    {
        auto jit = compileAt(source, level);
        auto plain = compileAt(source, level, false);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        for (const char* name : {"down", "once", "even", "tree"})
        {
            auto* function = lookup<float(int)>(*jit, name);
            auto* reference = lookup<float(int)>(*plain, name);
            for (const std::size_t bytes : {256 * kKiB, 512 * kKiB, 8 * kMiB})
            {
                INFO("-O" << level << " " << name << " on a stack of " << bytes / kKiB << " KiB");
                const auto endless = endOf(budget, bytes, [&] { return function(kEndless); });
                CHECK(endless.value == 0.0f);   // and no caller went on
                CHECK(endless.stopped == kStoppedByStack);
                CHECK(endless.left == -1);

                // The next call is as if nothing had happened, and what fits is what it was.
                const auto shallow = endOf(budget, bytes, [&] { return function(100); });
                CHECK(shallow.stopped == 0);
                CHECK(shallow.value == reference(100));
            }
            // Deeper than the 128 KiB a call may use before it asks, and far from the end.
            INFO("-O" << level << " " << name);
            const auto deep = endOf(budget, 16 * kMiB, [&] { return function(20'000); });
            CHECK(deep.stopped == 0);
            float expected = 0;
            onStack(16 * kMiB, [&] { expected = reference(20'000); });
            CHECK(deep.value == expected);
        }
    }
}

TEST_CASE("a small stack keeps less of itself free, so that what fits it runs", "[budget][stack]")
{
    auto jit = compileAt(kDown, 2);
    auto* down = lookup<float(int)>(*jit, "down");
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    const auto shallow = endOf(budget, 96 * kKiB, [&] { return down(100); });
    CHECK(shallow.stopped == 0);
    CHECK(shallow.value == 2.0f);
    CHECK(endOf(budget, 96 * kKiB, [&] { return down(1'000'000'000); }).stopped == kStoppedByStack);
}

TEST_CASE("the budget still stops a recursion that spends it first", "[budget][stack]")
{
    auto jit = compileAt(kDown, 2);
    auto* down = lookup<float(int)>(*jit, "down");
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    arm(budget);
    budget.left = 100;
    CHECK(down(1'000'000'000) == 0.0f);
    CHECK(budget.stopped == kStoppedByBudget);
}

TEST_CASE("local arrays larger than the stack stop the call before it makes its frame", "[budget][stack]")
{
    const std::string source =
        "float big(int n)\n"   // 1 MiB
        "{\n"
        "    float a[262144];\n"
        "    for (int i = 0; i < n; ++i)\n"
        "        a[i] = 0.5f * (float)i;\n"
        "    float sum = 0;\n"
        "    for (int i = n - 1; i >= 0; --i)\n"
        "        sum = sum + a[i] * a[n - 1 - i];\n"
        "    return sum;\n"
        "}\n"
        "float caller(int n) { return 1 + big(n); }\n"
        "float huge(int n) { float a[1000000000]; a[n] = 2; return a[n] + a[n / 2]; }\n"   // 4 GB
        // Each call has 32 KiB of its own: a frame made apart, in a recursion.
        "float fold(int n, float x)\n"
        "{\n"
        "    float a[8192];\n"
        "    for (int i = 0; i < 8192; ++i)\n"
        "        a[i] = x + (float)i;\n"
        "    return n <= 0 ? a[4096] : 0.5f * fold(n - 1, a[n & 8191]) + a[(n * 7) & 8191];\n"
        "}\n";
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(source, level);
        auto plain = compileAt(source, level, false);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        auto* caller = lookup<float(int)>(*jit, "caller");
        auto* huge = lookup<float(int)>(*jit, "huge");
        auto* fold = lookup<float(int, float)>(*jit, "fold");

        const auto small = endOf(budget, 512 * kKiB, [&] { return caller(1000); });
        CHECK(small.value == 0.0f);
        CHECK(small.stopped == kStoppedByStack);
        CHECK(small.left == -1);
        const auto large = endOf(budget, 2 * kMiB, [&] { return caller(1000); });
        CHECK(large.stopped == 0);
        float expected = 0;
        onStack(2 * kMiB, [&] { expected = lookup<float(int)>(*plain, "caller")(1000); });
        CHECK(large.value == expected);

        const auto never = endOf(budget, 8 * kMiB, [&] { return huge(10); });
        CHECK(never.value == 0.0f);
        CHECK(never.stopped == kStoppedByStack);

        const auto folded = endOf(budget, 2 * kMiB, [&] { return fold(1000, 1.0f); });
        CHECK(folded.value == 0.0f);
        CHECK(folded.stopped == kStoppedByStack);
        const auto few = endOf(budget, 2 * kMiB, [&] { return fold(20, 1.0f); });
        CHECK(few.stopped == 0);
        onStack(2 * kMiB, [&] { expected = lookup<float(int, float)>(*plain, "fold")(20, 1.0f); });
        CHECK(few.value == expected);
    }
}

TEST_CASE("locals that are never live at once count once, as they share a place", "[budget][stack]")
{
    // Two calls inlined one after the other, and a method whose bool knobs give it eight copies (opt/KnobVersioning.h),
    // each with an array of its own: 256 KiB each, of a stack that has 512 KiB, so what ran without the guard runs.
    const std::string sum = "    float a[65536];\n"
                            "    for (int i = 0; i < n; ++i)\n"
                            "        a[i] = x * (float)i;\n"
                            "    for (int i = n - 1; i >= 0; --i)\n"
                            "        out[i] = out[i] + a[n - 1 - i];\n";
    const std::string source = "void one(float* restrict out, int n, float x)\n{\n" + sum
                               + "}\n"
                                 "void two(float* restrict out, int n, float x)\n"
                                 "{ one(out, n, x); one(out, n, x + 1); }\n"
                                 "module Voice\n"
                                 "{\n"
                                 "    param bool p;\n    param bool q;\n    param bool r;\n"
                                 "    void process(float* restrict out, int n, float x)\n    {\n"
                               + sum
                               + "        for (int i = 0; i < n; ++i)\n"
                                 "        {\n"
                                 "            if (p[i]) out[i] = out[i] * 2;\n"
                                 "            if (q[i]) out[i] = out[i] + 1;\n"
                                 "            if (r[i]) out[i] = out[i] * x;\n"
                                 "        }\n"
                                 "    }\n"
                                 "};\n";
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(source, level);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        std::vector<float> out(256, 0.0f);
        const auto two = endOf(budget, 512 * kKiB, [&] {
            lookup<void(float*, int, float)>(*jit, "two")(out.data(), 256, 1.0f);
            return out[0];
        });
        CHECK(two.stopped == 0);
        CHECK(two.value == 255.0f + 2 * 255.0f);
        alignas(16) std::array<unsigned char, 64> voice{};
        const auto process = endOf(budget, 512 * kKiB, [&] {
            lookup<void(void*, float*, int, float)>(*jit, "Voice::process")(voice.data(), out.data(), 256, 1.0f);
            return out[0];
        });
        CHECK(process.stopped == 0);
        CHECK(process.value == 4 * 255.0f);
    }
}

TEST_CASE("the vectors of an unoptimised function count as its locals do", "[budget][stack]")
{
    // 150 KiB a call at -O0, in 64 lanes, of which its locals are half a KiB.
    auto jit = compileAt(wide(200), 0, true, 64);
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    auto* function = lookup<float(int, float)>(*jit, "wide");
    for (const std::size_t bytes : {600 * kKiB, 1 * kMiB, 1400 * kKiB, 2 * kMiB})
    {
        INFO("on a stack of " << bytes / kKiB << " KiB");
        const auto endless = endOf(budget, bytes, [&] { return function(1'000'000'000, 0.0f); });
        CHECK(endless.value == 0.0f);
        CHECK(endless.stopped == kStoppedByStack);
    }
    const auto few = endOf(budget, 2 * kMiB, [&] { return function(4, 0.0f); });
    CHECK(few.stopped == 0);
    CHECK(few.value == 1.875f);
}

#if !defined(_WIN32)
TEST_CASE("a program too long for the optimiser leaves as much of the stack free when it stops",
          "[budget][stack][nesting]")
{
    // At -O2, `far` is left as it is for its chain of values, and so the whole program has -O0's code
    // (opt/LongChains.h). Each of its 2500 ints that wait for the end of it has a place of its own then, some 25 KiB a
    // call, and so has each of the 30 arrays of 1 KiB that `arrays` gets from the function inlined there, which
    // optimised code has share one.
    std::string source = "int once(int y, int n)\n{\n    int a[256];\n    a[n & 255] = y;\n"
                         "    return (y * 3) ^ a[(y ^ n) & 255];\n}\n"
                         "int arrays(int n, int m)\n{\n    if (n <= 0)\n        return m;\n";
    for (int i = 0; i < 30; ++i)
        source += "    m = once(m, n);\n";
    source += "    return m ^ (3 * arrays(n - 1, m));\n}\n"   // no sum, which the optimiser would make a loop
              "int far(int n, int m)\n{\n    if (n <= 0)\n        return m;\n";
    for (unsigned i = 0; i < fminus::opt::kMostSteps / 2; ++i)   // two steps each
        source += "    m = (m * 3) ^ n;\n";
    for (int i = 0; i < 2500; ++i)
        source += "    const int k" + std::to_string(i) + " = m * 2 + n;\n    m = (m * 3) ^ n;\n";
    for (int i = 0; i < 2500; ++i)
        source += "    m = m ^ k" + std::to_string(i) + ";\n";
    source += "    return m ^ (3 * far(n - 1, m));\n}\n";
    auto jit = compileAt(source, 2);
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);

    // The calls run on a stack of the test's own, painted, which shows afterwards how far down it was used: on eight
    // sizes, as where a recursion stops depends on where its frames fall.
    constexpr std::size_t kMost = 640 * kKiB;
    constexpr std::size_t kPage = 16 * kKiB;
    constexpr unsigned char kPaint = 0xA5;
    const std::unique_ptr<unsigned char, void (*)(void*)> stack(
        static_cast<unsigned char*>(std::aligned_alloc(kPage, kMost)), std::free);
    REQUIRE(stack);
    for (const char* name : {"arrays", "far"})
    {
        for (std::size_t size = kMost; size > kMost - 8 * kPage; size -= kPage)
        {
            INFO(name << " on " << size / kKiB << " KiB");
            std::fill_n(stack.get(), size, kPaint);
            auto run = [&budget, function = lookup<int(int, int)>(*jit, name)] {
                arm(budget);
                function(1'000'000'000, 1);
            };
            pthread_attr_t attributes;
            REQUIRE(pthread_attr_init(&attributes) == 0);
            REQUIRE(pthread_attr_setstack(&attributes, stack.get(), size) == 0);
            pthread_t thread;
            REQUIRE(pthread_create(
                        &thread, &attributes,
                        [](void* call) -> void* {
                            (*static_cast<decltype(run)*>(call))();
                            return nullptr;
                        },
                        &run)
                    == 0);
            pthread_attr_destroy(&attributes);
            REQUIRE(pthread_join(thread, nullptr) == 0);
            CHECK(budget.stopped == kStoppedByStack);
            const std::span<const unsigned char> bytes(stack.get(), size);
            const auto used = std::ranges::find_if(bytes, [](unsigned char byte) { return byte != kPaint; });
            CHECK(used - bytes.begin() > static_cast<std::ptrdiff_t>(48 * kKiB));   // of the 64 kept free
        }
    }
}
#endif

TEST_CASE("a recursion in a parallel region, and through one, stops too", "[budget][stack][parallel]")
{
    const std::string source = std::string(kDown)
                               + "void all(float* restrict out, int n, int depth)\n"
                                 "{\n"
                                 "    parallel for (int i = 0; i < n; ++i)\n"
                                 "        out[i] = down(depth + i);\n"
                                 "}\n"
                                 "void through(float* out, int n)\n"
                                 "{\n"
                                 "    parallel for (int i = 0; i < 1; ++i)\n"
                                 "    {\n"
                                 "        out[i] = out[i] + 1;\n"
                                 "        if (n > 1)\n"
                                 "            through(out, n - 1);\n"
                                 "    }\n"
                                 "}\n";
    fminus_rt_parallel_start();
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(source, level);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        auto* all = lookup<void(float*, int, int)>(*jit, "all");
        auto* through = lookup<void(float*, int)>(*jit, "through");
        std::vector<float> out(64, -1.0f);
        const auto endless = endOf(budget, 512 * kKiB, [&] { return all(out.data(), 64, 1'000'000'000), 0; });
        CHECK(endless.stopped == kStoppedByStack);
        for (int turn = 0; turn < 50; ++turn)   // whichever threads run it, and wherever the window is
        {
            std::fill(out.begin(), out.end(), -1.0f);
            const auto fits = endOf(budget, 512 * kKiB, [&] { return all(out.data(), 64, 100), 0; });
            REQUIRE(fits.stopped == 0);
            REQUIRE(std::all_of(out.begin(), out.end(), [](float x) { return x == 2.0f; }));
        }

        out[0] = 0;
        const auto deep = endOf(budget, 512 * kKiB, [&] { return through(out.data(), 1'000'000'000), 0; });
        CHECK(deep.stopped == kStoppedByStack);
        out[0] = 0;
        const auto few = endOf(budget, 512 * kKiB, [&] { return through(out.data(), 50), 0; });
        CHECK(few.stopped == 0);
        CHECK(out[0] == 50.0f);
    }
    fminus_rt_parallel_stop();
}

TEST_CASE("a window is only another thread's word: a call outside it asks", "[budget][stack]")
{
    auto jit = compileAt(kDown, 2);
    auto* down = lookup<float(int)>(*jit, "down");
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    const std::int64_t mine =
        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)))
        - fminus::runtime::kStackWindow;
    Ended<float> shallow;
    Ended<float> endless;
    onStack(512 * kKiB, [&] {
        arm(budget, mine);
        shallow = {down(100), budget.stopped, 0};
        arm(budget, mine);
        endless = {down(1'000'000'000), budget.stopped, 0};
    });
    CHECK(shallow.value == 2.0f);
    CHECK(shallow.stopped == 0);
    CHECK(endless.stopped == kStoppedByStack);
}

#if !defined(_WIN32)
namespace
{
    float (*tDown)(int) = nullptr;
    volatile float tReturned = 0;
} // namespace

TEST_CASE("a call on a stack that is not its thread's is not stopped", "[budget][stack]")
{
    // A signal handler on a stack of its own, as a coroutine's is: the system knows only the thread's.
    auto jit = compileAt(kDown, 2);
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    tDown = lookup<float(int)>(*jit, "down");
    std::vector<unsigned char> memory(kMiB);
    stack_t own{};
    stack_t before{};
    own.ss_sp = memory.data();
    own.ss_size = memory.size();
    REQUIRE(sigaltstack(&own, &before) == 0);
    struct sigaction action{};
    struct sigaction old{};
    action.sa_handler = [](int) { tReturned = tDown(2000); };
    action.sa_flags = SA_ONSTACK;
    REQUIRE(sigaction(SIGUSR1, &action, &old) == 0);
    arm(budget);
    REQUIRE(raise(SIGUSR1) == 0);
    sigaction(SIGUSR1, &old, nullptr);
    sigaltstack(&before, nullptr);
    CHECK(tReturned == 2.0f);
    CHECK(budget.stopped == 0);
}
#endif

TEST_CASE("a call within its host's window allocates nothing and makes no system call", "[budget][stack]")
{
    // On a thread that has asked for nothing before, as an audio thread's first call is.
    auto jit = compileAt(kDown, 2);
    auto* down = lookup<float(int)>(*jit, "down");
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    long calls = -1;
    float value = 0;
    std::optional<fminus::test::Sealed<float>> sealed;
    onStack(512 * kKiB, [&] {
        const auto within = [&] {
            arm(budget, fminus::runtime::stackWindowBelow(__builtin_frame_address(0)));
            return down(500);
        };
        {
            const fminus::test::HeapCalls heap;
            value = within();
            calls = heap.count();
        }
        sealed = fminus::test::runInStrictMode(within);
    });
    CHECK(value == 2.0f);
    CHECK(budget.stopped == 0);
    if (fminus::test::HeapCalls::counted())
        CHECK(calls == 0);
    REQUIRE(sealed);
    INFO(sealed->why());
    if (sealed->available())
    {
        REQUIRE(sealed->returned());
        CHECK(**sealed == 2.0f);
    }
}

TEST_CASE("a region's calls within its host's window allocate nothing on the caller's thread",
          "[budget][stack][parallel]")
{
    // The pool's threads recurse on stacks of their own meanwhile, and leave the caller its window. Each turn is a
    // thread's first call.
    if (!fminus::test::HeapCalls::counted())
        SKIP("this build does not count the heap's calls");
    const std::string source = std::string(kDown)
                               + "void all(float* restrict out, int n, int depth)\n"
                                 "{\n"
                                 "    parallel for (int i = 0; i < n; ++i)\n"
                                 "        out[i] = down(depth);\n"
                                 "}\n";
    fminus_rt_parallel_start();
    for (const int level : {0, 2})
    {
        INFO("-O" << level);
        auto jit = compileAt(source, level);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        auto* all = lookup<void(float*, int, int)>(*jit, "all");
        std::vector<float> out(1024);
        for (int turn = 0; turn < 50; ++turn)
        {
            std::fill(out.begin(), out.end(), -1.0f);
            long calls = -1;
            onStack(512 * kKiB, [&] {
                arm(budget, fminus::runtime::stackWindowBelow(__builtin_frame_address(0)));
                const fminus::test::HeapCalls heap;
                all(out.data(), 1024, 200);
                calls = heap.count();
            });
            REQUIRE(calls == 0);
            REQUIRE(budget.stopped == 0);
            REQUIRE(std::all_of(out.begin(), out.end(), [](float x) { return x == 2.0f; }));
        }
    }
    fminus_rt_parallel_stop();
}

TEST_CASE("the module the guard leaves is valid, and its attributes are true", "[budget][stack]")
{
    // Functions made apart (one called, one an entry, a method, a region's body), in place, and those that call them.
    const std::string source = std::string(kDown)
                               + "float big(int n, float x) { float a[262144]; a[n] = x; return a[0] + a[n / 2]; }\n"
                                 "float calls(int n, float x) { return big(n, x) + once(n); }\n"
                                 "float entry(int n, float x) [[clang::nonblocking]]\n"
                                 "{ float a[50000]; a[n] = x; return a[0] + a[n / 2]; }\n"
                                 "module Tree\n"
                                 "{\n"
                                 "    float x;\n"
                                 "    float grow(int n) { float a[8192]; a[n & 8191] = x; "
                                 "return n <= 0 ? a[0] : a[n & 7] + 0.5f * this->grow(n - 1); }\n"
                                 "};\n"
                                 "void region(float* restrict out, int n)\n"
                                 "{\n"
                                 "    parallel for (int i = 0; i < n; ++i)\n"
                                 "    {\n"
                                 "        float a[50000];\n"
                                 "        a[i] = out[i];\n"
                                 "        out[i] = a[i / 2] + a[i];\n"
                                 "    }\n"
                                 "}\n";
    for (int level = 0; level <= 3; ++level)
    {
        llvm::LLVMContext context;
        const std::unique_ptr<llvm::Module> module = optimised(source, level, context);
        std::string why;
        llvm::raw_string_ostream os(why);
        const bool broken = llvm::verifyModule(*module, &os);
        INFO("-O" << level << "\n" << why);
        CHECK_FALSE(broken);

        const llvm::Function* apart = module->getFunction("big.stack");
        REQUIRE(apart != nullptr);
        CHECK(apart->hasInternalLinkage());
        CHECK(apart->isDSOLocal());   // called directly, not through a PLT

        // What a function calls uses no memory that the function says it leaves alone (llvm.stacksave aside: it reads
        // a register, and LLVM declares nothing of it).
        for (const llvm::Function& function : *module)
        {
            for (const llvm::BasicBlock& block : function)
            {
                for (const llvm::Instruction& instruction : block)
                {
                    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                    const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
                    if (callee == nullptr || callee->isIntrinsic())
                        continue;
                    const auto unseen = [](llvm::MemoryEffects memory) {
                        return memory.getModRef(llvm::IRMemLocation::InaccessibleMem);
                    };
                    const llvm::ModRefInfo uses = unseen(call->getMemoryEffects());
                    INFO(function.getName().str() << " calls " << callee->getName().str());
                    CHECK((uses & unseen(function.getMemoryEffects())) == uses);
                }
            }
        }
    }
}

TEST_CASE("a program that neither recurses nor has large locals has no check", "[budget][stack]")
{
    // 128 KiB, less a frame's few words, in one function's locals and those of what it calls.
    const auto checks = [](std::string_view source, unsigned lanes = 4) {
        llvm::LLVMContext context;
        return optimised(source, 0, context, lanes)->getFunction("fminus_rt_stack_left") != nullptr;
    };
    const std::string leaf = "float leaf(int n) { float a[16000]; a[n] = 1; return a[0]; }\n";   // 62.5 KiB
    CHECK_FALSE(checks("float gain(float x) { for (int i = 0; i < 9; ++i) x = x * 0.5f; return x; }"));
    CHECK_FALSE(checks(leaf + "float both(int n) { float b[16000]; b[n] = leaf(n); return b[n]; }"));
    CHECK(checks(leaf + "float both(int n) { float b[17000]; b[n] = leaf(n); return b[n]; }"));
    CHECK(checks("float whole(int n) { float a[40000]; a[n] = 1; return a[0]; }"));
    CHECK(checks(kDown));

    // An unoptimised function's vectors that live across a call, three a statement: 10 KiB, and 300.
    const auto statements = [](int count) {
        std::string body;
        for (int i = 0; i < count; ++i)
            body += "    v = v * 0.5f + sinf(v) * (v + 1);\n";
        return "float vectors(float x)\n{\n    poly float v = x;\n" + body + "    return reduce_add(v);\n}\n";
    };
    CHECK_FALSE(checks(statements(100), 8));
    CHECK(checks(statements(400), 64));
}
