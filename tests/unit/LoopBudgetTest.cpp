// tests/unit/LoopBudgetTest.cpp: the loop budget (ir::Options::loopBudget, opt/LoopBudget.h), in the JIT at each level:
// a call that runs out returns early with the flag set, and so does every caller; what a loop without a count, a loop
// with one and a recursion take of it; what a stopped call leaves in memory (its loop's stores to the output, and a
// module's field the optimiser kept in a register, not stored at all); -1 left after a stop, so that no count wraps
// however many calls run out; and a call within its budget computing what it would without the budget, bit for bit.
#include "Compile.h"
#include "opt/LoopBudget.h"
#include "runtime/Runtime.h"

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/SourceMgr.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    using fminus::test::lookup;

    // The program JIT-compiled at -O`level` (2 by default), with or without the budget; nothing, with its errors in
    // `errors`, when it does not compile.
    std::unique_ptr<fminus::jit::Jit> compileAt(std::string_view source, int level, bool budget = true,
                                                std::string* errors = nullptr)
    {
        constexpr std::array<llvm::OptimizationLevel, 4> levels{
            llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1, llvm::OptimizationLevel::O2,
            llvm::OptimizationLevel::O3};
        fminus::Diagnostics diagnostics("test.fm");
        const auto program = fminus::frontend::parse(source, diagnostics);
        auto context = std::make_unique<llvm::LLVMContext>();
        fminus::ir::Options options;
        options.loopBudget = budget;
        std::unique_ptr<llvm::Module> module =
            program ? fminus::ir::lower(*program, *context, diagnostics, options) : nullptr;
        if (errors != nullptr)
            *errors = diagnostics.format();
        if (!module)
            return nullptr;
        auto jit = llvm::cantFail(fminus::jit::Jit::create(levels[static_cast<std::size_t>(level)]));
        llvm::cantFail(jit->add(std::move(module), std::move(context)));
        return jit;
    }

    // The program's budget, as a host reads and writes it.
    fminus_rt_loop_budget_state& budgetOf(fminus::jit::Jit& jit)
    {
        return *lookup<fminus_rt_loop_budget_state>(jit, fminus::opt::kLoopBudgetSymbol);
    }

    void arm(fminus_rt_loop_budget_state& budget, std::int64_t left)
    {
        budget.left = left;
        budget.stopped = 0;
    }

    // Never ends for x > 0: a float's condition has no count.
    const char* const kSpin = "float spin(float x)\n"
                              "{\n"
                              "    while (x > 0)\n"
                              "        x = x * 1.0f;\n"
                              "    return x;\n"
                              "}\n";
} // namespace

TEST_CASE("a loop that never ends returns early with the flag set, at every level", "[budget]")
{
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        std::string errors;
        auto jit = compileAt(kSpin, level, true, &errors);
        INFO(errors);
        REQUIRE(jit);
        auto* spin = lookup<float(float)>(*jit, "spin");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);

        arm(budget, 1000);
        CHECK(spin(1.0f) == 0.0f);
        CHECK(budget.stopped == 1);
        CHECK(budget.left == -1);   // the branch back that went past it

        arm(budget, 1000);
        CHECK(spin(-1.0f) == -1.0f);   // no branch back
        CHECK(budget.stopped == 0);
        CHECK(budget.left == 1000);
    }
}

TEST_CASE("a loop the optimiser can prove endless stays one, which the budget stops, at every level", "[budget]")
{
    // Slips whose condition never changes, though it is no constant expression: what llvm.loop.mustprogress would let
    // LLVM delete, with the function's return.
    const std::array<std::pair<const char*, const char*>, 7> slips{{
        {"no step", "int k = 0; float s = 0; while (k < 8) s = s + x; return s;"},
        {"no step, a store", "float t[8]; int k = 0; while (k < 4) t[k] = x; return t[3];"},
        {"a nested loop's", "float s = 0; for (int row = 0; row < 2; row) for (int col = 0; col < 3; ++col) s = s + x; "
                            "return s;"},
        {"the step unused", "float s = 0; for (int k = 0; k < 8; k + 1) s = s + x; return s;"},
        {"the wrong way", "float s = 0; for (int k = 7; k >= 0; ++k) s = s + x; return s;"},
        {"a flag", "bool done = false; float s = 0; while (!done) { s = s + x; done = false; } return s;"},
        {"an empty body", "float s = x; while (s < 1) ; return s;"},
    }};
    for (const auto& [name, body] : slips)
    {
        for (int level = 0; level <= 3; ++level)
        {
            INFO(name << " -O" << level);
            std::string errors;
            auto jit = compileAt("float slip(float x) { " + std::string(body) + " }\n", level, true, &errors);
            INFO(errors);
            REQUIRE(jit);
            fminus_rt_loop_budget_state& budget = budgetOf(*jit);
            arm(budget, 100'000);
            CHECK(lookup<float(float)>(*jit, "slip")(0.5f) == 0.0f);
            CHECK(budget.stopped == 1);
            CHECK(budget.left == -1);
        }
    }
}

TEST_CASE("an int wraps under the budget, so a loop that steps past its end is counted as it runs", "[budget]")
{
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt("float past(int n)\n"
                             "{\n"
                             "    float s = 0;\n"
                             "    for (int i = n; i != 0; i -= 2)\n"
                             "        s = s * 0.5f + 1;\n"
                             "    return s;\n"
                             "}\n"
                             "int noise(int n)\n"
                             "{\n"
                             "    int seed = 1;\n"
                             "    int below = 0;\n"
                             "    for (int i = 0; i < n; ++i)\n"
                             "    {\n"
                             "        seed = seed * 1664525 + 1013904223;\n"
                             "        if (seed < 0)\n"
                             "            ++below;\n"
                             "    }\n"
                             "    return below;\n"
                             "}\n"
                             "int less(int a) { return -a; }\n",
                             level);
        REQUIRE(jit);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        auto* past = lookup<float(int)>(*jit, "past");
        arm(budget, 1'000'000);
        CHECK(past(2) == 1.0f);
        CHECK(budget.stopped == 0);
        arm(budget, 1'000'000);
        CHECK(past(257) == 0.0f);   // 257, 255, ... 1, -1, ...: never 0
        CHECK(budget.stopped == 1);
        arm(budget, 1'000'000);
        CHECK(lookup<int(int)>(*jit, "noise")(1000) == 512);
        CHECK(lookup<int(int)>(*jit, "less")(std::numeric_limits<int>::min()) == std::numeric_limits<int>::min());
    }
}

TEST_CASE("a loop that counts up to the greatest int and past it computes one answer at every level", "[budget]")
{
    // Each ends where its int wraps to a negative one. Under nsw it never does, and the optimiser, which the loops'
    // conditions told that they end (they are no constants), left an `unreachable`, which the call ran past.
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        const auto halving = [](const std::string& name, const std::string& loop) {
            return "float " + name + "(float x)\n{\n    float s = x;\n    for (" + loop
                   + ")\n        s = s * 0.5f + x;\n    return s;\n}\n";
        };
        auto jit = compileAt(halving("doubled", "int i = 1; i > 0; i += i")
                                 + halving("near", "int i = 2147483640; i > 0; ++i")
                                 + halving("far", "int i = 0; i >= 0; i += 268435456"),
                             level);
        REQUIRE(jit);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        arm(budget, 1'000'000);
        CHECK(lookup<float(float)>(*jit, "doubled")(1.0f) == 2.0f);       // 31 halvings
        CHECK(lookup<float(float)>(*jit, "near")(1.0f) == 1.99609375f);   // 8: 2 - 2^-8
        CHECK(lookup<float(float)>(*jit, "far")(1.0f) == 1.99609375f);
        CHECK(budget.stopped == 0);
    }
}

TEST_CASE("a loop that counts up by a constant ends where its step would pass the greatest int", "[budget]")
{
    // Wrapped, its int would go on below 0, for ever. Every iteration of such a loop takes its step, so the ones it
    // loses are ones C leaves undefined; a loop that a return or a break leaves, or that sets its int itself, loses
    // none.
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        std::string errors;
        const auto counting = [](const std::string& name, const std::string& loop) {
            return "int " + name + "(int i0, int n)\n{\n    int k = 0;\n    for (int i = i0; " + loop
                   + ")\n        k = i;\n    return k;\n}\n";
        };
        auto jit = compileAt(counting("below", "i < n; i += 4") + counting("upTo", "i <= n; ++i")
                                 + counting("whole", "i + 4 <= n; i = 4 + i") + counting("doubled", "i <= n; i += i")
                                 + counting("turned", "n > i; i += 4")
                                 + "int stepped(int i0, int n)\n"
                                   "{\n"
                                   "    const int step = 4;\n"
                                   "    int k = 0;\n"
                                   "    int i;\n"
                                   "    for (i = i0; i < n; i += step)\n"
                                   "        k = i;\n"
                                   "    return i > 0 ? k : 0;\n"   // read after the loop: still an int's sum
                                   "}\n"
                                   "int during(int i0, int n)\n"
                                   "{\n"
                                   "    int k = 0;\n"
                                   "    int i = i0;\n"
                                   "    while (i < n)\n"
                                   "    {\n"
                                   "        k = i;\n"
                                   "        i += 4;\n"
                                   "    }\n"
                                   "    return k;\n"
                                   "}\n"
                                 + "int found(int i0, int n, int what)\n"
                                   "{\n"
                                   "    for (int i = i0; i <= n; ++i)\n"
                                   "        if (i == what)\n"
                                   "            return i;\n"
                                   "    return -1;\n"
                                   "}\n"
                                   "int left(int i0, int n)\n"
                                   "{\n"
                                   "    int k = 0;\n"
                                   "    for (int i = i0; i < n; i += 2)\n"
                                   "    {\n"
                                   "        k = i;\n"
                                   "        if (i == n - 1)\n"
                                   "            break;\n"
                                   "    }\n"
                                   "    return k;\n"
                                   "}\n"
                                   "int again(int i0, int n)\n"
                                   "{\n"
                                   "    int k = 0;\n"
                                   "    for (int i = i0; i <= n; ++i)\n"
                                   "    {\n"
                                   "        ++k;\n"
                                   "        if (i == n)\n"
                                   "            n = i = 10;\n"
                                   "    }\n"
                                   "    return k;\n"
                                   "}\n",
                             level, true, &errors);
        INFO(errors);
        REQUIRE(jit);
        constexpr int greatest = std::numeric_limits<int>::max();
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        const auto last = [&](const char* name, int from, int n) {
            arm(budget, 1000);
            const int k = lookup<int(int, int)>(*jit, name)(from, n);
            CHECK(budget.stopped == 0);
            return k;
        };
        for (const char* name : {"below", "turned", "stepped", "during"})
        {
            INFO(name);
            CHECK(last(name, 0, 10) == 8);
            CHECK(last(name, greatest - 9, greatest - 4) == greatest - 5);
            CHECK(last(name, greatest - 9, greatest) == greatest - 5);
        }
        CHECK(last("upTo", greatest - 9, greatest - 1) == greatest - 1);
        CHECK(last("upTo", greatest - 9, greatest) == greatest - 1);
        CHECK(last("whole", 0, 12) == 8);
        CHECK(last("whole", greatest - 11, greatest) == greatest - 11);
        CHECK(last("doubled", 3, 100) == 96);   // no constant: left alone
        CHECK(last("left", greatest - 5, greatest) == greatest - 1);
        CHECK(last("again", greatest - 1, greatest) == 2);
        arm(budget, 1000);
        CHECK(lookup<int(int, int, int)>(*jit, "found")(greatest - 9, greatest, greatest) == greatest);
        CHECK(budget.stopped == 0);
    }
}

TEST_CASE("a loop whose iteration may not come to its step keeps it, near the greatest int too", "[budget]")
{
    // C defines the one iteration each of these begins, since what it calls or holds may stay for ever (C lets a loop
    // be taken to end only when its condition is no constant): lost, the call would end as though it had come back.
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        std::string errors;
        const auto looping = [](const std::string& name, const std::string& body) {
            return "float " + name + "(float x, int n)\n{\n    for (int i = 2147483646; i < n; i += 2)\n        "
                   + body + "\n    return x;\n}\n";
        };
        auto jit = compileAt("int abs(int x);\n"
                             "float wait(float x) { while (1) { x = x * 1.0f; if (x < 0) return x; } }\n"
                             "float waits(float x) { return wait(x) + 1; }\n"
                             "float again(float x) { return x > 0 ? again(x * 1.0f) + 1 : x; }\n"
                             "float half(float x) { return x * 0.5f; }\n"
                             // Duff's: case 7 enters the loop too, which has no header then, in LLVM's terms
                             "float duff(int k, float x)\n"
                             "{\n"
                             "    switch (k)\n"
                             "    {\n"
                             "    case 1:\n"
                             "        while (1)\n"
                             "        {\n"
                             "            x = x + 1;\n"
                             "    case 7:\n"
                             "            x = x * 1.0f;\n"
                             "            if (x < 0) break;\n"
                             "        }\n"
                             "    }\n"
                             "    return x;\n"
                             "}\n"
                                 + looping("inner", "while (1) { x = x * 1.0f; if (x < 0) break; }")
                                 + looping("folded", "while (1 && 1) { x = x * 1.0f; if (x < 0) break; }")
                                 + looping("never", "for (;;) x = x + 1;") + looping("called", "x = waits(x);")
                                 + looping("recursive", "x = again(x);")
                                 + looping("labelled", "switch ((int)x) { while (1) { case 1: x = x * 1.0f; "
                                                       "if (x < 0) break; } }")   // the label's block is the header
                                 + looping("entered", "switch ((int)x) { case 1: for (;;) { x = x + 1; case 7: "
                                                      "x = x * 1.0f; if (x < 0) break; } }")
                                 + looping("duffs", "x = duff((int)x, x);")
                                 + looping("declared", "x = (float)abs((int)x);")   // for all it knows, C's exit
                                 + looping("defined", "x = half(x);")
                                 + looping("skipped", "while (0) x = x + 1;"),
                             level, true, &errors);
        INFO(errors);
        REQUIRE(jit);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        for (const char* name : {"inner", "folded", "never", "called", "recursive", "labelled", "entered", "duffs",
                                 "declared"})
        {
            INFO(name);
            arm(budget, 1000);
            CHECK(lookup<float(float, int)>(*jit, name)(1.0f, std::numeric_limits<int>::max()) == 0.0f);
            CHECK(budget.stopped == 1);
        }
        for (const char* name : {"defined", "skipped"})
        {
            INFO(name);
            arm(budget, 1000);
            CHECK(lookup<float(float, int)>(*jit, name)(1.0f, std::numeric_limits<int>::max()) == 1.0f);
            CHECK(budget.stopped == 0);
        }
    }
}

TEST_CASE("many loops that share an int and a step are looked at once each", "[budget]")
{
    // Each counts with i, by hop. To look through all that sets i for each loop's step took over a minute.
    constexpr int kLoops = 16000;
    std::string source = "int f(int n)\n{\n    int i;\n    const int hop = 2;\n    int c = 0;\n";
    for (int i = 0; i < kLoops; ++i)
        source += "    for (i = 0; i < n; i += hop) c = c ^ i;\n";
    fminus::Diagnostics diagnostics("test.fm");
    const auto program = fminus::frontend::parse(source + "    return c;\n}\n", diagnostics);
    REQUIRE(program);
    llvm::LLVMContext context;
    fminus::ir::Options options;
    options.loopBudget = true;
    const auto start = std::chrono::steady_clock::now();
    const std::unique_ptr<llvm::Module> module = fminus::ir::lower(*program, context, diagnostics, options);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
    REQUIRE(module);
    int ends = 0;
    for (const llvm::User* use : module->getFunction("llvm.smin.i32")->users())
        ends += llvm::isa<llvm::CallInst>(use) ? 1 : 0;
    CHECK(ends == kLoops);
}

TEST_CASE("an index is worked out in 64 bits where it is written with + - and *, and wraps where an int holds it",
          "[budget]")
{
    // 1431655766 * 3 is 2^32 + 2: an int that takes it is 2, and an element 2^32 + 2 on would be 16 GB past the table.
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        std::string errors;
        auto jit = compileAt("int times(const int* t, int a, int b) { int h = a; return t[h *= b]; }\n"
                             "int product(const int* t, int a, int b) { int h = 0; return t[h = a * b]; }\n"
                             "int inside(const int* t, int a, int b) { int h = a; return t[(h *= b) + 1 - -h]; }\n"
                             "int from(const int* t, int a, int b) { int h = a; return *(t + (h *= b)); }\n"
                             "int held(const int* t, int a, int b) { const int h = a * b; return t[h]; }\n"
                             "int next(const int* t, int a, int b) { int h = a * b; return t[++h]; }\n"
                             "bool after(const int* t, int a, int b) { return t + a * b > t + (a + b); }\n",
                             level, true, &errors);
        INFO(errors);
        REQUIRE(jit);
        const std::array<int, 8> t{0, 10, 20, 30, 40, 50, 60, 70};
        const auto at = [&](const char* name) {
            return lookup<int(const int*, int, int)>(*jit, name)(t.data(), 1431655766, 3);
        };
        CHECK(at("times") == 20);
        CHECK(at("product") == 20);
        CHECK(at("inside") == 50);
        CHECK(at("from") == 20);
        CHECK(at("held") == 20);
        CHECK(at("next") == 30);
        CHECK(lookup<bool(const int*, int, int)>(*jit, "after")(t.data(), 1431655766, 3));
    }
}

TEST_CASE("a pointer that steps past its end is counted as it runs", "[budget]")
{
    // The optimiser may take a pointer to stay in its array, so that `q != p` is met; the budget may not, or it would
    // charge the loop that count once and let it run for ever. The body keeps the optimiser from working out what the
    // loop leaves, and so from making a loop of its own, one with that count, of it.
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt("float down(const float* p, int n)\n"
                             "{\n"
                             "    float s = 0;\n"
                             "    for (const float* q = p + n; q != p; q -= 2)\n"
                             "        s = sinf(s) + 1;\n"
                             "    return s;\n"
                             "}\n"
                             "float up(const float* p, int n)\n"
                             "{\n"
                             "    float s = 0;\n"
                             "    for (int k = 0; k < 2; ++k)\n"
                             "        for (const float* q = p; q != p + n; q += 2)\n"
                             "            s = sinf(s) + 1;\n"
                             "    return s;\n"
                             "}\n"
                             "float sum(const float* p, const float* end)\n"
                             "{\n"
                             "    float s = 0;\n"
                             "    for (; p != end; ++p)\n"
                             "        s = s * 0.5f + *p;\n"
                             "    return s;\n"
                             "}\n",
                             level);
        REQUIRE(jit);
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        const std::array<float, 8> x{1, 1, 1, 1, 1, 1, 1, 1};
        for (const char* name : {"down", "up"})
        {
            INFO(name);
            auto* loop = lookup<float(const float*, int)>(*jit, name);
            arm(budget, 100'000);
            CHECK(loop(x.data(), 4) > 1.0f);
            CHECK(budget.stopped == 0);
            arm(budget, 100'000);
            CHECK(loop(x.data(), 7) == 0.0f);   // 7, 5, 3, 1, -1, ...: never p
            CHECK(budget.stopped == 1);
            CHECK(budget.left == -1);
        }
        arm(budget, 1'000'000);
        CHECK(lookup<float(const float*, const float*)>(*jit, "sum")(x.data(), x.data() + 8) == 1.9921875f);
        CHECK(budget.stopped == 0);
    }
}

TEST_CASE("the budget is unlimited until the host sets it, and what is left carries over", "[budget]")
{
    auto jit = compileAt("int halvings(float x)\n"
                         "{\n"
                         "    int n = 0;\n"
                         "    while (x > 1)\n"
                         "    {\n"
                         "        x = x * 0.5f;\n"
                         "        n = n + 1;\n"
                         "    }\n"
                         "    return n;\n"
                         "}\n",
                         0);
    REQUIRE(jit);
    auto* halvings = lookup<int(float)>(*jit, "halvings");
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    CHECK(budget.left == std::numeric_limits<std::int64_t>::max());
    CHECK(budget.stopped == 0);
    CHECK(halvings(1024.0f) == 10);
    CHECK(budget.left == std::numeric_limits<std::int64_t>::max() - 10);

    // At -O0 a while loop branches back once an iteration: exactly as many as it halves.
    for (const int k : {1, 5, 20})
    {
        INFO("2^" << k);
        const float x = static_cast<float>(1 << k);
        arm(budget, k);
        CHECK(halvings(x) == k);
        CHECK(budget.left == 0);
        CHECK(budget.stopped == 0);
        arm(budget, k - 1);
        CHECK(halvings(x) == 0);
        CHECK(budget.stopped == 1);
    }

    // Not set again, the next call has what the last left: none, so it stops at its first branch back.
    arm(budget, 3);
    CHECK(halvings(16.0f) == 0);
    CHECK(halvings(4.0f) == 0);
    CHECK(budget.stopped == 1);
    arm(budget, 3);
    CHECK(halvings(4.0f) == 2);
}

TEST_CASE("a loop with a count is charged it before it starts: it runs whole or not at all", "[budget]")
{
    // A loop over a block, which the optimiser counts (and vectorises). Charged in its preheader, it either runs all of
    // its iterations or stops before the first, writing nothing. 1024 samples are whole vectors at any width: only the
    // vectorised loop runs, and none of its remainders, each charged where it starts.
    const char* const fill = "void fill(float* restrict out, int n)\n"
                             "{\n"
                             "    for (int i = 0; i < n; ++i)\n"
                             "        out[i] = (float)i + 1.0f;\n"
                             "}\n";
    for (int level = 1; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(fill, level);
        REQUIRE(jit);
        auto* f = lookup<void(float*, int)>(*jit, "fill");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        std::vector<float> out(1024, 0.0f);

        arm(budget, 1'000'000);
        f(out.data(), 1024);
        CHECK(budget.stopped == 0);
        CHECK(out[1023] == 1024.0f);
        const std::int64_t taken = 1'000'000 - budget.left;
        CHECK(taken > 0);
        CHECK(taken < 1024);   // a vectorised loop branches back once a vector of samples

        // Exactly enough runs it all again; one less runs none of it.
        std::fill(out.begin(), out.end(), 0.0f);
        arm(budget, taken);
        f(out.data(), 1024);
        CHECK(budget.stopped == 0);
        CHECK(budget.left == 0);
        CHECK(out[1023] == 1024.0f);
        std::fill(out.begin(), out.end(), 0.0f);
        arm(budget, taken - 1);
        f(out.data(), 1024);
        CHECK(budget.stopped == 1);
        CHECK(budget.left == -1);
        CHECK(std::all_of(out.begin(), out.end(), [](float x) { return x == 0.0f; }));
    }
}

TEST_CASE("a loop that steps by more than one vectorises under the budget, though an int wraps", "[budget]")
{
    // Two samples a step, 512 steps: a vectorised loop branches back once a vector of samples.
    const std::array<std::pair<const char*, const char*>, 6> forms{{
        {"an int of the for's own", "for (int i = 0; i < n; i += 2)"},
        {"an int of before it", "int i; for (i = 0; i < n; i += 2)"},
        {"the same, no init", "int i = 0; for (; i < n; i += 2)"},
        {"a const int's step", "const int step = 2; for (int i = 0; i < n; i += step)"},
        {"turned round", "for (int i = 0; n > i; i += 2)"},
        {"a sum", "for (int i = 0; i + 2 <= n; i = i + 2)"},
    }};
    const std::string body = " { out[i] = (float)i + 1.0f; out[i + 1] = (float)i + 2.0f; } }\n";
    std::vector<std::pair<const char*, std::string>> programs;
    for (const auto& [name, loop] : forms)
        programs.emplace_back(name, "void fill(float* restrict out, int n) { " + std::string(loop) + body);
    programs.emplace_back("a while", "void fill(float* restrict out, int n)\n"
                                     "{\n"
                                     "    int i = 0;\n"
                                     "    while (i + 1 < n)\n"
                                     "    {\n"
                                     "        out[i] = (float)i + 1.0f;\n"
                                     "        out[i + 1] = (float)i + 2.0f;\n"
                                     "        i += 2;\n"
                                     "    }\n"
                                     "}\n");
    for (const auto& [name, program] : programs)
    {
        for (int level = 1; level <= 3; ++level)
        {
            INFO(name << " -O" << level);
            std::string errors;
            auto jit = compileAt(program, level, true, &errors);
            INFO(errors);
            REQUIRE(jit);
            fminus_rt_loop_budget_state& budget = budgetOf(*jit);
            std::vector<float> out(1024, 0.0f);
            arm(budget, 1'000'000);
            lookup<void(float*, int)>(*jit, "fill")(out.data(), 1024);
            CHECK(budget.stopped == 0);
            CHECK(1'000'000 - budget.left < 256);
            for (std::size_t i = 0; i < out.size(); ++i)
                REQUIRE(out[i] == static_cast<float>(i) + 1.0f);
        }
    }
}

TEST_CASE("a stop leaves -1, so that no charge wraps however many calls run out", "[budget]")
{
    // A pointer loop over an empty range written one short, e below a: it never ends, and its count, (e - a - 4) / 4
    // unsigned, is 2^62 - 2, charged in its preheader when optimised. Were a stop to leave its own count, `left` would
    // be near -2^62 after one call, near INT64_MIN after two, and the third's charge would wrap it positive and let the
    // loop write through memory. Each call stops before the loop, writing nothing, and leaves -1.
    const char* const ramp = "void ramp(float* a, float* e)\n"
                             "{\n"
                             "    float x = 1.0f;\n"
                             "    for (float* p = a; p != e; ++p)\n"
                             "    {\n"
                             "        *p = x;\n"
                             "        x = x + 1.0f;\n"
                             "    }\n"
                             "}\n";
    for (int level = 1; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(ramp, level);
        REQUIRE(jit);
        auto* f = lookup<void(float*, float*)>(*jit, "ramp");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        std::vector<float> memory(64, 0.0f);
        float* const a = memory.data() + 32;
        arm(budget, 1000);
        f(a, a - 1);
        CHECK(budget.stopped == 1);
        REQUIRE(budget.left == -1);   // charged, not run: no more calls if it is not
        for (int call = 0; call < 4; ++call)
        {
            INFO("call " << call);
            f(a, a - 1);
            CHECK(budget.stopped == 1);
            CHECK(budget.left == -1);
        }
        CHECK(std::all_of(memory.begin(), memory.end(), [](float x) { return x == 0.0f; }));
    }
}

TEST_CASE("a loop whose count may not fit an int64_t counts a branch back at a time", "[budget]")
{
    // IR written by hand (FMinus's pointers are to 4 bytes or more): a loop over bytes, `p != e` with e one below p,
    // whose count is 2^64 - 2, kept scalar. Charged it, the subtraction would add 2 to the budget and the loop would
    // write through memory; it counts its branches back instead, and stops after the budget's, at each level.
    constexpr std::array<llvm::OptimizationLevel, 3> levels{llvm::OptimizationLevel::O1, llvm::OptimizationLevel::O2,
                                                            llvm::OptimizationLevel::O3};
    for (std::size_t level = 0; level < levels.size(); ++level)
    {
        INFO("-O" << level + 1);
        auto context = std::make_unique<llvm::LLVMContext>();
        llvm::SMDiagnostic diagnostic;
        std::unique_ptr<llvm::Module> module = llvm::parseAssemblyString(
            "@fminus_rt_loop_budget = global { i64, i32, i64 } { i64 9223372036854775807, i32 0, i64 0 }, align 8\n"
            "define void @bytes(ptr %a, ptr %e) {\n"
            "entry:\n"
            "  %empty = icmp eq ptr %a, %e\n"
            "  br i1 %empty, label %done, label %loop\n"
            "loop:\n"
            "  %p = phi ptr [ %a, %entry ], [ %next, %loop ]\n"
            "  %v = phi i8 [ 1, %entry ], [ %v.next, %loop ]\n"
            "  store i8 %v, ptr %p, align 1\n"
            "  %v.next = add i8 %v, 1\n"
            "  %next = getelementptr inbounds i8, ptr %p, i64 1\n"
            "  %more = icmp ne ptr %next, %e\n"
            "  br i1 %more, label %loop, label %done, !llvm.loop !1\n"
            "done:\n"
            "  ret void\n"
            "}\n"
            "!llvm.module.flags = !{!0}\n"
            "!0 = !{i32 7, !\"fminus.loop-budget\", i32 1}\n"
            "!1 = distinct !{!1, !2, !3}\n"
            "!2 = !{!\"llvm.loop.vectorize.enable\", i1 false}\n"
            "!3 = !{!\"llvm.loop.unroll.disable\"}\n",
            diagnostic, *context);
        REQUIRE(module);
        auto jit = llvm::cantFail(fminus::jit::Jit::create(levels[level]));
        llvm::cantFail(jit->add(std::move(module), std::move(context)));
        auto* bytes = lookup<void(std::uint8_t*, std::uint8_t*)>(*jit, "bytes");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        std::vector<std::uint8_t> memory(256, 0);
        std::uint8_t* const a = memory.data() + 16;
        arm(budget, 10);
        bytes(a, a - 1);
        CHECK(budget.stopped == 1);
        CHECK(budget.left == -1);
        for (std::size_t i = 0; i < memory.size(); ++i)
        {
            INFO("byte " << i);
            const std::size_t at = i - 16;   // eleven bytes from a: ten branches back, and the one that ran out
            CHECK(memory[i] == (i >= 16 && at <= 10 ? static_cast<std::uint8_t>(at + 1) : 0));
        }
    }
}

TEST_CASE("a loop's stores to its output are there up to the branch back where it stopped", "[budget]")
{
    // A loop with no count (a float's condition), so it stops at a branch back: as many iterations run as the budget
    // allows branches back, and one more. Its stores go through its argument, in the loop, so each that ran is there.
    const char* const ramp = "void ramp(float* restrict out, float x)\n"
                             "{\n"
                             "    int i = 0;\n"
                             "    while (x > 0)\n"
                             "    {\n"
                             "        out[i] = x;\n"
                             "        x = x - 1.0f;\n"
                             "        i = i + 1;\n"
                             "    }\n"
                             "}\n";
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(ramp, level);
        REQUIRE(jit);
        auto* f = lookup<void(float*, float)>(*jit, "ramp");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        std::vector<float> out(100, 0.0f);
        arm(budget, 10);
        f(out.data(), 100.0f);
        CHECK(budget.stopped == 1);
        for (std::size_t i = 0; i < out.size(); ++i)
        {
            INFO("out[" << i << "]");
            CHECK(out[i] == (i <= 10 ? 100.0f - static_cast<float>(i) : 0.0f));
        }
    }
}

TEST_CASE("a stopped call may leave its instance at no point of the source", "[budget]")
{
    // The oscillator's phase wrap of extending.md, recipe 29. Optimised, `phase` lives in a register through the block's
    // loop and is stored after it (LICM), so a call that stops in the wrap of its fifth sample has written four samples
    // and left `phase` as it was before the call: a state the source never passes through, which is why a host
    // re-initialises an instance after a stop. (Should the optimiser stop keeping the field in a register, this test
    // needs another example; the docs' warning stands.)
    const char* const wrap = "module Wrap\n"
                             "{\n"
                             "    float phase;\n"
                             "\n"
                             "    void process(const float* restrict in, float* restrict out, int n)\n"
                             "    {\n"
                             "        for (int i = 0; i < n; ++i)\n"
                             "        {\n"
                             "            phase = phase + in[i];\n"
                             "            while (phase >= 1.0f)\n"
                             "                phase = phase - 1.0f;\n"
                             "            out[i] = phase;\n"
                             "        }\n"
                             "    }\n"
                             "};\n";
    struct Wrap
    {
        float phase = 0.0f;
    };
    std::vector<float> in(8, 0.125f);
    in[4] = std::numeric_limits<float>::infinity();   // infinity less one is infinity: the wrap never ends
    for (int level = 1; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(wrap, level);
        REQUIRE(jit);
        auto* process = lookup<void(Wrap*, const float*, float*, int)>(*jit, "Wrap::process");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);
        Wrap instance;
        std::vector<float> out(8, -1.0f);
        arm(budget, 1000);
        process(&instance, in.data(), out.data(), 8);
        CHECK(budget.stopped == 1);
        CHECK(out[3] == 0.5f);    // four samples written
        CHECK(out[4] == -1.0f);   // and no more
        CHECK(instance.phase == 0.0f);   // but the phase they advanced, never
    }
}

TEST_CASE("a recursion counts each call, and every caller returns at once when one runs out", "[budget]")
{
    // For x > 0 the deepest calls spin. A caller that went on after a call ran out would add its 1, and the sum would
    // be 2^n - 1; each returns 0 at once instead.
    const std::string source = std::string(kSpin)
                               + "int calls(int n, float x)\n"
                                 "{\n"
                                 "    if (n == 0)\n"
                                 "        return (int)spin(x);\n"
                                 "    return calls(n - 1, x) + calls(n - 1, x) + 1;\n"
                                 "}\n"
                                 "int fib(int n)\n"
                                 "{\n"
                                 "    return n < 2 ? n : fib(n - 1) + fib(n - 2);\n"
                                 "}\n";
    for (int level = 0; level <= 3; ++level)
    {
        INFO("-O" << level);
        auto jit = compileAt(source, level);
        REQUIRE(jit);
        auto* calls = lookup<int(int, float)>(*jit, "calls");
        auto* fib = lookup<int(int)>(*jit, "fib");
        fminus_rt_loop_budget_state& budget = budgetOf(*jit);

        arm(budget, 1'000'000);
        CHECK(calls(4, 0.0f) == 15);
        CHECK(budget.stopped == 0);
        arm(budget, 1'000'000);
        CHECK(calls(4, 1.0f) == 0);
        CHECK(budget.stopped == 1);

        arm(budget, 1'000'000);
        CHECK(fib(20) == 6765);
        CHECK(budget.stopped == 0);
        arm(budget, 100);
        CHECK(fib(20) == 0);
        CHECK(budget.stopped == 1);
    }

    // At -O0 each call counts one: fib(10) makes 177.
    auto jit = compileAt(source, 0);
    REQUIRE(jit);
    auto* fib = lookup<int(int)>(*jit, "fib");
    fminus_rt_loop_budget_state& budget = budgetOf(*jit);
    arm(budget, 177);
    CHECK(fib(10) == 55);
    CHECK(budget.left == 0);
    arm(budget, 176);
    CHECK(fib(10) == 0);
    CHECK(budget.stopped == 1);
}

TEST_CASE("within its budget a call computes what it would without the budget, bit for bit", "[budget]")
{
    // Kernels of each kind: a vectorised loop of a math builtin, a recurrence with a float4's coefficients, nested
    // loops (the inner one over taps), and a while loop in a for, at each level.
    const char* const kernels = "void shape(const float* restrict in, float* restrict out, int n)\n"
                                "{\n"
                                "    for (int i = 0; i < n; ++i)\n"
                                "        out[i] = tanhf(3.0f * in[i]) + sinf(in[i]);\n"
                                "}\n"
                                "void filter(const float* restrict in, float* restrict out, int n)\n"
                                "{\n"
                                "    float s1 = 0;\n"
                                "    float s2 = 0;\n"
                                "    for (int i = 0; i < n; ++i)\n"
                                "    {\n"
                                "        const float4 k = (float4){0.2f, 0.4f, -0.3f, 0.1f} * (1.0f + 0.1f * in[i]);\n"
                                "        const float y = k.x * in[i] + s1;\n"
                                "        s1 = k.y * in[i] - k.z * y + s2;\n"
                                "        s2 = k.x * in[i] - k.w * y;\n"
                                "        out[i] = y;\n"
                                "    }\n"
                                "}\n"
                                "void fir(const float* restrict in, float* restrict out, int n)\n"
                                "{\n"
                                "    for (int i = 15; i < n; ++i)\n"
                                "    {\n"
                                "        float s = 0;\n"
                                "        for (int t = 0; t < 16; ++t)\n"
                                "            s = s + in[i - t] * (1.0f / (float)(t + 1));\n"
                                "        out[i] = s;\n"
                                "    }\n"
                                "}\n"
                                "void wrap(const float* restrict in, float* restrict out, int n)\n"
                                "{\n"
                                "    for (int i = 0; i < n; ++i)\n"
                                "    {\n"
                                "        float p = in[i] * 50.0f;\n"
                                "        while (p >= 1.0f)\n"
                                "            p = p - 1.0f;\n"
                                "        while (p < 0.0f)\n"
                                "            p = p + 1.0f;\n"
                                "        out[i] = p;\n"
                                "    }\n"
                                "}\n";
    constexpr int n = 1027;   // no multiple of a vector: every remainder loop runs
    std::vector<float> in(n);
    std::uint32_t seed = 1;
    for (float& x : in)
    {
        seed = seed * 1664525u + 1013904223u;
        x = static_cast<float>(seed >> 8) / 16777216.0f * 2.0f - 1.0f;
    }
    for (int level = 0; level <= 3; ++level)
    {
        auto plain = compileAt(kernels, level, false);
        auto budgeted = compileAt(kernels, level, true);
        REQUIRE(plain);
        REQUIRE(budgeted);
        fminus_rt_loop_budget_state& budget = budgetOf(*budgeted);
        for (const char* name : {"shape", "filter", "fir", "wrap"})
        {
            INFO("-O" << level << " " << name);
            std::vector<float> expected(n, 0.0f);
            std::vector<float> got(n, 0.0f);
            lookup<void(const float*, float*, int)>(*plain, name)(in.data(), expected.data(), n);
            arm(budget, 1'000'000);
            lookup<void(const float*, float*, int)>(*budgeted, name)(in.data(), got.data(), n);
            CHECK(budget.stopped == 0);
            CHECK(std::memcmp(expected.data(), got.data(), sizeof(float) * n) == 0);
        }
    }
}

TEST_CASE("the budget's name is its own while a program has the budget", "[budget]")
{
    const char* const source = "float fminus_rt_loop_budget(float x) { return x; }\n";
    std::string errors;
    CHECK(compileAt(source, 2, true, &errors) == nullptr);
    CHECK(errors == "test.fm:1:7: error: the loop budget reserves 'fminus_rt_loop_budget' for its counter, and this "
                    "program declares a function of that name: rename it\n");
    auto jit = compileAt(source, 2, false, &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<float(float)>(*jit, "fminus_rt_loop_budget")(2.0f) == 2.0f);
}
