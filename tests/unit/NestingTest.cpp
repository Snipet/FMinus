// tests/unit/NestingTest.cpp: programs nested deeply. A tree has an end (ast::kMaxDepth, ast::kMaxLoops) and brackets
// clang's (256 of a kind): a program past one is an error where it passes it. A program within them compiles whatever
// the stack of the thread that asks, and computes what it says: what recurses, the code generator, dump(), LLVM's
// passes and its instruction selection, runs on a stack of its own (support/DeepStack.h), and a tree is destroyed
// without recursion. DeepProgramTest.cpp, in tests/library/, compiles on small stacks through the public API. What a
// few lines of nesting could multiply without end has one too: a function's copies of its deferred statements
// (kMaxDeferNodes, kMaxDeferLoops), and a JSON table's words. And a flat program that computes one value from the last
// more often than LLVM's passes have stack for is left as it is there (opt/LongChains.h), and refused if its code would
// then take a call's stack instead.
#include "Compile.h"

#include "fminus/Config.h"   // FMINUS_HAS_JSON
#include "opt/LongChains.h"
#include "opt/LoopBudget.h"
#include "runtime/Runtime.h"
#include "support/Aot.h"
#include "support/DeepStack.h"
#include "support/HostTarget.h"

#include <catch2/catch_test_macros.hpp>

#include <llvm/IR/Function.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <algorithm>
#include <cfenv>
#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <fstream>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace fminus::test;

namespace
{
    // `count` times what `piece` gives for 0, 1, 2, ...
    std::string repeated(int count, const std::function<std::string(int)>& piece)
    {
        std::string text;
        for (int i = 0; i < count; ++i)
            text += piece(i);
        return text;
    }

    std::string repeated(int count, const std::string& piece)
    {
        return repeated(count, [&](int) { return piece; });
    }

#if FMINUS_HAS_JSON   // its one caller is the json_read case below; unused, and so an error, in a build without JSON
    // Modules M0, a float, to M<count>, each of `fields` of the one before.
    std::string doubled(int count, int fields)
    {
        return "module M0 { float v; };\n" + repeated(count, [&](int i) {
                   return "module M" + std::to_string(i + 1) + " { " + repeated(fields, [&](int f) {
                              return "M" + std::to_string(i) + " " + static_cast<char>('a' + f) + "; ";
                          }) + "};\n";
               });
    }
#endif

    // How much of the calling thread's stack has been used, in MB; 0 where nothing here can tell.
    std::size_t stackTouched()
    {
#if defined(__linux__)
        pthread_attr_t attributes;
        void* low = nullptr;
        std::size_t bytes = 0;
        REQUIRE(pthread_getattr_np(pthread_self(), &attributes) == 0);
        pthread_attr_getstack(&attributes, &low, &bytes);
        pthread_attr_destroy(&attributes);
        std::vector<unsigned char> pages(bytes / static_cast<std::size_t>(sysconf(_SC_PAGESIZE)));
        REQUIRE(mincore(low, bytes, pages.data()) == 0);
        return static_cast<std::size_t>(std::count_if(pages.begin(), pages.end(), [](unsigned char page) {
                   return (page & 1) != 0;
               })) * static_cast<std::size_t>(sysconf(_SC_PAGESIZE)) >> 20;
#else
        return 0;
#endif
    }

    std::string at(const std::string& before)   // where what follows `before`, a program's first line, is
    {
        return "test.fm:1:" + std::to_string(before.size() + 1) + ": error: ";
    }

    // The program's tree, or nothing with its errors.
    std::optional<fminus::ast::Program> parsed(const std::string& source, std::string& errors)
    {
        fminus::Diagnostics diagnostics("test.fm");
        std::optional<fminus::ast::Program> program = fminus::frontend::parse(source, diagnostics);
        errors = diagnostics.format();
        return program;
    }
} // namespace

TEST_CASE("brackets of a kind nest 256 deep, as clang's, and the 257th is an error where it opens", "[nesting]")
{
    const std::string wrong = "bracket nesting level exceeded maximum of 256\n";

    // The call's own parenthesis is closed when the body's open; the body's brace is one of the braces.
    const std::string before = "int f(int x) { return ";
    std::string errors;
    auto jit = compile(before + std::string(256, '(') + "x" + std::string(256, ')') + "; }", &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<int(int)>(*jit, "f")(7) == 7);
    CHECK(errorsOf(before + std::string(300, '(') + "x" + std::string(300, ')') + "; }")
          == at(before + std::string(256, '(')) + wrong);
    CHECK(errorsOf("int f(int* p) { return " + repeated(300, "p[") + "0" + std::string(300, ']') + "; }")
          == at("int f(int* p) { return " + repeated(256, "p[") + "p") + wrong);

    jit = compile("int f(int x) " + std::string(256, '{') + " x += 1; return x; " + std::string(256, '}'), &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<int(int)>(*jit, "f")(7) == 8);
    CHECK(errorsOf("void f() " + std::string(300, '{') + std::string(300, '}'))
          == at("void f() " + std::string(256, '{')) + wrong);

    // What is closed is not counted, nor the kinds together: 200 parentheses in 200 squares, a hundred times.
    const std::string once = "x = " + repeated(200, "p[(") + "0" + repeated(200, ")]") + "; ";
    CHECK(compile("int f(int x, int* p) { " + repeated(3, once) + "return x; }", &errors) != nullptr);
    CHECK(errors.empty());

    // An #if's parentheses are the preprocessor's (its own limit, Preprocessor.cpp), and none of the program's.
    CHECK(compile("#if " + std::string(200, '(') + "1" + std::string(200, ')') + "\nint f() { return ("
                      + std::string(200, '(') + "1" + std::string(200, ')') + "); }\n#endif\n",
                  &errors)
          != nullptr);
    CHECK(errors.empty());
}

TEST_CASE("an expression nests 16384 levels deep without brackets, computes as written, and no deeper", "[nesting]")
{
    constexpr int kMost = fminus::ast::kMaxDepth;
    std::string errors;

    // A sum of 8000 terms, 8000 levels: the first operator's node is the innermost.
    auto jit = compile("int f(int x) { return x" + repeated(8000, [](int i) { return " + " + std::to_string(i); })
                           + "; }\n"
                             "int g(int x) { return " + repeated(8001, "- ") + "x; }\n"
                             "int h(int x) { return " + repeated(4000, [](int i) {
                                   return "x == " + std::to_string(i) + " ? " + std::to_string(2 * i + 1) + " : ";
                               }) + "-1; }\n",
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<int(int)>(*jit, "f")(5) == 5 + 7999 * 8000 / 2);
    CHECK(lookup<int(int)>(*jit, "g")(5) == -5);
    CHECK(lookup<int(int)>(*jit, "h")(3999) == 7999);
    CHECK(lookup<int(int)>(*jit, "h")(4000) == -1);

    // The tree of the deepest expression, made, printed and destroyed; and of one level more, an error at the
    // operator that makes it (a chain that reads from the left), or at the operand's side of one (from the right).
    const std::string wrong = "expression nested too deeply: more than 16384 levels\n";
    const std::string before = "int f(int x) { return x";
    REQUIRE(parsed(before + repeated(kMost - 1, " + x") + "; }", errors));
    CHECK(errors.empty());
    CHECK_FALSE(parsed(before + repeated(kMost, " + x") + "; }", errors));
    CHECK(errors == at(before + repeated(kMost - 1, " + x") + " ") + wrong);
    CHECK_FALSE(parsed(before + repeated(10 * kMost, " + x") + "; }", errors));
    CHECK(errors == at(before + repeated(kMost - 1, " + x") + " ") + wrong);
    const std::string prefix = "int f(int x) { return ";
    REQUIRE(parsed(prefix + repeated(kMost - 1, "~") + "x; }", errors));
    CHECK_FALSE(parsed(prefix + repeated(kMost + 9, "~") + "x; }", errors));
    CHECK(errors == at(prefix + repeated(9, "~")) + wrong);
    CHECK_FALSE(parsed(prefix + repeated(kMost, "x ? x : ") + "x; }", errors));
    CHECK(errors == at(prefix + "x ") + wrong);

    // A run of prefix operators longer than the parser keeps waiting ends there, not at its last.
    CHECK_FALSE(parsed(prefix + repeated(1000000, "- ") + "x; }", errors));
    CHECK(errors.ends_with(": error: nested too deeply: more than 16384 levels\n"));

    // The most the parser keeps waiting: the deepest expression in the deepest statement.
    const std::string both = "void f(int x, int* y) { " + repeated(kMost - 1, "if (x) ; else ") + "*y = "
                             + repeated(kMost - 2, "x ? x : ") + "x";
    REQUIRE(parsed(both + "; }", errors));
    CHECK(errors.empty());

    // A syntax error after a deep expression: what the parser held is destroyed.
    CHECK_FALSE(parsed(before + repeated(kMost - 1, " + x") + "; ) }", errors));
    CHECK(errors.contains("syntax error, unexpected )"));
}

TEST_CASE("a chain of else ifs is as long as an expression is deep, and loops nest 256 deep", "[nesting]")
{
    std::string errors;
    auto jit = compile("int f(int x) { "
                           + repeated(3000, [](int i) {
                                 return "if (x == " + std::to_string(i) + ") return " + std::to_string(i + 7)
                                        + "; else ";
                             })
                           + "return -1; }",
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<int(int)>(*jit, "f")(2999) == 3006);
    CHECK(lookup<int(int)>(*jit, "f")(3000) == -1);

    const std::string before = "void f(int x) { ";
    const std::string branch = "if (x) ; else ";
    REQUIRE(parsed(before + repeated(fminus::ast::kMaxDepth - 1, branch) + "x = 1; }", errors));
    CHECK_FALSE(parsed(before + repeated(fminus::ast::kMaxDepth + 1, branch) + "x = 1; }", errors));
    CHECK(errors == at(before + branch) + "statement nested too deeply: more than 16384 levels\n");

    // Loops: LLVM's time grows with the cube of their nesting. A body without braces has no bracket to count.
    const std::string loop = "while (x) ";
    REQUIRE(parsed(before + repeated(256, loop) + "--x; }", errors));
    CHECK_FALSE(parsed(before + repeated(258, loop) + "--x; }", errors));
    CHECK(errors == at(before + loop) + "loops nested too deeply: more than 256 levels\n");
    CHECK_FALSE(parsed(before + repeated(300, "if (x) for (int i = 0; i < x; ++i) ") + "--x; }", errors));
    CHECK(errors.ends_with("loops nested too deeply: more than 256 levels\n"));
}

TEST_CASE("a deep tree is printed whole, and a label's statement counts", "[nesting]")
{
    std::string errors;
    const auto program = parsed("int f(int x) { switch (x) " + repeated(3000, [](int i) {
                                    return "case " + std::to_string(i) + ": ";
                                }) + "return " + repeated(3000, "!") + "x; return 0; }", errors);
    INFO(errors);
    REQUIRE(program);
    const std::string text = fminus::ast::dump(*program);
    CHECK(text.contains("(case 2999\n"));
    CHECK(text.contains(repeated(3000, "(! ") + "x" + std::string(3000, ')')));
    CHECK(program->functions[0].body[0].depth == 3002);   // the switch, its labels, the return
}

TEST_CASE("the deferred statements' copies in a function have an end", "[nesting][defer]")
{
    const std::string tooMany = ": error: too many copies of deferred statements in 'f': each exit of a block has its "
                                "own, and these have ";

    // Each loop's body defers the next, and leaves it at three places: 3^n copies of the innermost, whose loops LLVM
    // takes a tenth of a second for at 6 deep, and half a minute at 8.
    const auto nested = [](int depth) {
        return "void f(int* a, int n) { "
               + repeated(depth, "for (int i = 0; i < n; ++i) { defer { ") + "a[0] += 1; "
               + repeated(depth, "} if (a[1] < n) continue; if (a[1] > n) break; } ") + "}";
    };
    std::string errors;
    for (const int depth : {3, 6})
    {
        auto jit = compile(nested(depth), &errors);
        INFO(errors);
        REQUIRE(jit);
        int a[2] = {0, 2};
        lookup<void(int*, int)>(*jit, "f")(a, 2);
        CHECK(a[0] == 1 << depth);
    }
    for (const int depth : {8, 9, 40})
    {
        CAPTURE(depth);
        CHECK(errorsOf(nested(depth)).ends_with(tooMany + "too many loops in all\n"));
    }

    // Copies without a loop are counted by what they hold, their expressions too: a sum of 1000 terms at each of the
    // 3^n exits of n switches, and 400 deferred statements at each of 1000 returns.
    const auto switches = [](int depth, int terms) {
        return "void f(int* a, int n) { " + repeated(depth, "switch (n) { default: { defer { ") + "a[0] += 1"
               + repeated(terms, " + a[2]") + "; "
               + repeated(depth, "} if (a[1] < n) break; if (a[1] > n) break; } } ") + "}";
    };
    const std::string nodes = tooMany + "more than 1048576 statements and expressions in all\n";
    auto jit = compile(switches(7, 0), &errors);
    INFO(errors);
    REQUIRE(jit);
    int a[3] = {0, 2, 0};
    lookup<void(int*, int)>(*jit, "f")(a, 2);
    CHECK(a[0] == 1);
    CHECK(errorsOf(switches(5, 1000)).ends_with(nodes));
    CHECK(errorsOf(switches(20, 0)).ends_with(nodes));
    CHECK(errorsOf("void f(int* a, int n) { " + repeated(400, "defer a[0] += n; ")
                   + repeated(1000, "if (*a == n) return; ") + "}")
              .ends_with(nodes));
}

#if FMINUS_HAS_JSON
TEST_CASE("a table of a module's fields has an end", "[nesting][json]")
{
    // Each module holds four of the one before: 4^11 floats, each a field of json_read's table by its own path.
    std::string errors;
    CHECK(compile(doubled(4, 4) + "bool f(json_doc d, M4* m) { return json_read(d, \"\", m); }\n", &errors) != nullptr);
    CHECK(errors.empty());
    CHECK(errorsOf(doubled(11, 4) + "bool f(json_doc d, M11* m) { return json_read(d, \"\", m); }\n")
          == "test.fm:13:37: error: 'json_read' cannot fill 'M11': the fields of its modules, each module's again "
             "wherever one is, make a table of more than 2^20 words, the most it may have\n");
}
#endif

TEST_CASE("a function with a chain longer than LLVM's passes have stack for is left as it is", "[nesting]")
{
    // InstCombine asks of an index whether the whole chain it is computed by could be in 64 bits, 160 bytes of stack a
    // step: 1.7 million steps overran 256 MB within seconds. The chain may be one no line of the source shows, calls of
    // a function of 60 operations; and one of blocks, each run only after the one before.
    const int statements = static_cast<int>(fminus::opt::kMostSteps) / 2 + 100;   // two steps each
    const std::string source =
        "float chain(const float* a, int i, int n) { " + repeated(statements, "i = i * 3 + n;\n")
        + "return a[i & 65535]; }\n"
          "int sixty(int i, int n) { " + repeated(30, "i = (i ^ n) * 3; ") + "return i; }\n"
          "float calls(const float* a, int i, int n) { " + repeated(statements / 30, "i = sixty(i, n);\n")
        + "return a[i & 65535]; }\n"
          "float loop(const float* a, int i, int n) { for (int k = 0; k < n; ++k) { "
        + repeated(statements, "i = i * 3 + n;\n") + "} return a[i & 65535]; }\n"
          "void next(int k);\n"
          "void blocks(float x) { " + repeated(2 * statements, [](int k) {
              const std::string at = std::to_string(k);
              return "if (x > " + at + ".0f) next(" + at + ");\n";
          }) + "}\n"
          "float ordinary(const float* a, int i, int n) { " + repeated(100, "i = i * 3 + n;\n")
        + "return a[i & 65535]; }\n"
          // As many instructions, in chains of three.
          "void wide(int* a, int n) { " + repeated(20, "defer a[0] += n; ") + repeated(1200, "if (*a == n) return; ")
        + "}\n";
    fminus::Diagnostics diagnostics("test.fm");
    const auto program = fminus::frontend::parse(source, diagnostics);
    REQUIRE(program);
    llvm::LLVMContext context;
    const std::unique_ptr<llvm::Module> module = fminus::ir::lower(*program, context, diagnostics, {});
    INFO(diagnostics.format());
    REQUIRE(module);
    REQUIRE(module->getFunction("wide")->getInstructionCount() > fminus::opt::kMostSteps);
    // IR written by hand may say how to compile a function in words that LLVM's verifier refuses beside optnone's.
    module->getFunction("chain")->addFnAttr(llvm::Attribute::AlwaysInline);
    module->getFunction("loop")->addFnAttr(llvm::Attribute::OptimizeForSize);
    module->getFunction("loop")->addFnAttr(llvm::Attribute::MinSize);
    module->getFunction("blocks")->addFnAttr(llvm::Attribute::OptimizeForDebugging);
    const auto machine = llvm::cantFail(fminus::hostTargetMachine());
    fminus::prepareModule(*module, *machine);
    fminus::optimiseModule(*module, *machine, llvm::OptimizationLevel::O2);
    for (const char* name : {"chain", "calls", "loop", "blocks"})
    {
        CAPTURE(name);
        CHECK(module->getFunction(name)->hasOptNone());
    }
    for (const char* name : {"sixty", "ordinary", "wide"})
    {
        CAPTURE(name);
        CHECK_FALSE(module->getFunction(name)->hasOptNone());
    }
    std::string broken;
    llvm::raw_string_ostream why(broken);
    CHECK_FALSE(llvm::verifyModule(*module, &why));
    CHECK(broken.empty());

    // And its module's code is -O0's, whose passes follow no chain; the machine's level is the next module's again.
    {
        const fminus::opt::PlainCode level(*module, *machine);
        CHECK(machine->getOptLevel() == llvm::CodeGenOptLevel::None);
    }
    CHECK(machine->getOptLevel() == llvm::CodeGenOptLevel::Aggressive);
    llvm::Module empty("empty", context);
    const fminus::opt::PlainCode level(empty, *machine);
    CHECK(machine->getOptLevel() == llvm::CodeGenOptLevel::Aggressive);
}

TEST_CASE("a function left as it is computes as written", "[nesting]")
{
    const int statements = static_cast<int>(fminus::opt::kMostSteps) / 2 + 100;
    std::string errors;
    auto jit = compile("float flat(float x, float n) { " + repeated(statements, "x = x * 0.75f + n;\n")
                           + "return x; }\n"
                             "int twice(int x, int n) { for (int k = 0; k < 2; ++k) { "
                           + repeated(statements, "x = x > n ? x - 7 : x * 3;\n") + "} return x; }\n"
                             "float flatLoop(float x, float n, int count) { for (int k = 0; k < count; ++k) "
                             "x = x * 0.75f + n; return x; }\n"
                             "int twiceLoop(int x, int n, int count) { for (int k = 0; k < 2 * count; ++k) "
                             "x = x > n ? x - 7 : x * 3; return x; }\n",
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    const float x = lookup<float(float, float)>(*jit, "flat")(3.0f, 0.3f);
    CHECK(x == lookup<float(float, float, int)>(*jit, "flatLoop")(3.0f, 0.3f, statements));
    CHECK(x > 1.19f);
    CHECK(x < 1.21f);
    CHECK(lookup<int(int, int)>(*jit, "twice")(5, 100)
          == lookup<int(int, int, int)>(*jit, "twiceLoop")(5, 100, statements));
}

TEST_CASE("a loop to an end that a long chain works out is stopped by its budget", "[nesting][budget]")
{
    // The pass that counts loops comes last, to a function left as it is too. It asked ScalarEvolution how many times
    // such a loop runs, which goes down the whole chain, half a kilobyte of stack a statement here: 1.2 million steps,
    // 220 KB of text, overran the 256 MB. Such a function's loops count a branch back at a time.
    const int statements = static_cast<int>(fminus::opt::kMostSteps) / 2 + 100;   // an even number: n is n again
    const std::string source = "int f(const int* a, int n, int m) { " + repeated(statements, "n = (n ^ 1) + m;\n")
                               + "int s = 0; for (int i = 0; i < n; ++i) s += a[i & 3]; return s; }";
    fminus::ir::Options options;
    options.loopBudget = true;
    const std::vector<int> a{1, 2, 3, 4};
    for (const llvm::OptimizationLevel level :
         {llvm::OptimizationLevel::O1, llvm::OptimizationLevel::O2, llvm::OptimizationLevel::O3})
    {
        INFO("-O" << static_cast<int>(fminus::codeGenLevel(level)));
        fminus::Diagnostics diagnostics("test.fm");
        const auto program = fminus::frontend::parse(source, diagnostics);
        REQUIRE(program);
        auto context = std::make_unique<llvm::LLVMContext>();
        std::unique_ptr<llvm::Module> module = fminus::ir::lower(*program, *context, diagnostics, options);
        REQUIRE(module);
        const auto machine = llvm::cantFail(fminus::hostTargetMachine(fminus::codeGenLevel(level)));
        fminus::prepareModule(*module, *machine);
        const std::size_t touched = fminus::onDeepStack([&] {   // the optimiser stays on the stack it is called on
            fminus::optimiseModule(*module, *machine, level);
            return stackTouched();
        });
        CHECK(touched < 8);   // MB: ScalarEvolution took 15
        CHECK(module->getFunction("f")->hasOptNone());

        auto jit = llvm::cantFail(fminus::jit::Jit::create(level, fminus::jit::Jit::Modules::Optimised));
        llvm::cantFail(jit->add(std::move(module), std::move(context)));
        auto* f = lookup<int(const int*, int, int)>(*jit, "f");
        auto& budget = *lookup<fminus_rt_loop_budget_state>(*jit, fminus::opt::kLoopBudgetSymbol);
        budget = {1000, 0};
        CHECK(f(a.data(), 100, 0) == 250);
        CHECK(budget.stopped == 0);
        budget = {1000, 0};
        CHECK(f(a.data(), 1'000'000'000, 0) == 0);
        CHECK(budget.stopped == 1);
        CHECK(budget.left == -1);
    }
}

TEST_CASE("code that would take too much stack for want of the optimiser is refused", "[nesting]")
{
    // At -O0 each value that a call finds alive has a place of its own in the frame, 4 bytes a statement here, 129 KB,
    // where optimised code has one place. A function's own arrays do not count, as they take the same in any code; an
    // inlined callee's do, as optimised code would keep them all in one place too.
    const int statements = static_cast<int>(fminus::opt::kMostSteps) / 2 + 100;
    const std::string values = "void next(float x);\n"
                               "float values(float x, float n) { "
                               + repeated(statements, "x = x * 0.75f + n; next(x);\n") + "return x; }\n";
    const std::string chain = repeated(statements, "n = n * 3 + m;\n");
    std::string errors;
    const auto refusal = [&](const std::string& source, const char* function) {
        const auto jit = compile(source, &errors);
        INFO(errors);
        REQUIRE(jit);
        auto found = jit->lookup(function);
        if (found)
            return std::string();
        std::string first = llvm::toString(found.takeError());
        found = jit->lookup(function);   // and again
        CHECK(llvm::toString(found.takeError()) == first);
        return first;
    };
    const std::string why = " KB of stack: the program is not optimised, as 'values' has a chain of more than 65536 "
                            "steps, each from the one before";
    const std::string refused = refusal(values, "values");
    CHECK(refused.starts_with("'values' needs 1"));
    CHECK(refused.ends_with(why));
    CHECK(refusal("int arrays(int n, int m) { int a[32768]; int b[4096]; a[n & 32767] = m; b[n & 4095] = n;\n" + chain
                      + "return a[n & 32767] + b[m & 4095]; }\n",
                  "arrays")
          == "");
    CHECK(refusal("int pick(int n, int m) { int a[64]; a[n & 63] = m; " + repeated(20, "n = n * 3 + m; ")
                      + "return n + a[m & 63]; }\n"
                        "int picks(int n, int m) { " + repeated(statements / 20, "n = pick(n, m);\n") + "return n; }\n",
                  "picks")
              .starts_with("'picks' needs 4"));   // 410 KB and more: 256 bytes a call

    // Nor is a file written, or left empty; and what the context reports goes where it did before.
    fminus::Diagnostics diagnostics("test.fm");
    const auto program = fminus::frontend::parse(values, diagnostics);
    REQUIRE(program);
    llvm::LLVMContext context;
    const std::unique_ptr<llvm::Module> module = fminus::ir::lower(*program, context, diagnostics, {});
    REQUIRE(module);
    const auto machine = llvm::cantFail(fminus::hostTargetMachine());
    fminus::prepareModule(*module, *machine);
    fminus::optimiseModule(*module, *machine, llvm::OptimizationLevel::O2);
    const llvm::DiagnosticHandler* const handler = context.getDiagHandlerPtr();
    llvm::SmallString<128> path;
    REQUIRE_FALSE(llvm::sys::fs::createTemporaryFile("fminus-nesting", "o", path));
    const std::string error = llvm::toString(
        fminus::aot::emitFile(*module, *machine, std::string(path), fminus::aot::FileKind::Object));
    CHECK(error.starts_with("'values' needs 1"));
    CHECK(error.ends_with(why));
    CHECK_FALSE(llvm::sys::fs::exists(path));
    CHECK(context.getDiagHandlerPtr() == handler);
}

TEST_CASE("work on the deep stack gives its result, or its exception, in the caller's floating-point mode", "[nesting]")
{
    CHECK(fminus::onDeepStack([] { return 42; }) == 42);
    CHECK_THROWS_AS(fminus::onDeepStack([]() -> int { throw std::runtime_error("no"); }), std::runtime_error);

    std::thread::id outer;
    std::thread::id inner;
    fminus::onDeepStack([&] {
        outer = std::this_thread::get_id();
        fminus::onDeepStack([&] { inner = std::this_thread::get_id(); });   // where it is
    });
    CHECK(outer != std::this_thread::get_id());
    CHECK(inner == outer);

    const int before = std::fegetround();
    REQUIRE(std::fesetround(FE_UPWARD) == 0);
    const int within = fminus::onDeepStack([] { return std::fegetround(); });
    std::fesetround(before);
    CHECK(within == FE_UPWARD);

    // More stack than any thread has unasked: 128 MiB, a page of each touched.
    const auto deep = [](auto self, int levels) -> int {
        volatile char room[4096];
        room[0] = static_cast<char>(levels);
        return levels == 0 ? room[0] : self(self, levels - 1) + (room[0] == static_cast<char>(levels) ? 1 : 0);
    };
    CHECK(fminus::onDeepStack([&] { return deep(deep, 30000); }) == 30000);
}

#if defined(__linux__)
TEST_CASE("the deep stack takes the memory it touches in a process that locks its memory", "[nesting]")
{
    // With mlockall(MCL_FUTURE) Linux reads a mapping's pages in as soon as they may be written: all 256 MB of a stack
    // that pthread_create maps.
    const auto resident = [] {   // in MB
        std::ifstream file("/proc/self/statm");
        long total = 0;
        long pages = 0;
        file >> total >> pages;
        return pages * (sysconf(_SC_PAGESIZE) / 1024) / 1024;
    };
    if (mlockall(MCL_FUTURE) != 0)
        SKIP("this process may not lock its memory");
    const long before = resident();
    const long within = fminus::onDeepStack(resident);
    munlockall();
    REQUIRE(before > 0);
    CHECK(within - before < 32);
}

TEST_CASE("the deep stack leaves a process of limited address space most of it", "[nesting]")
{
    // Under ulimit -v a stack of 256 MB that just fitted left the compiler too little, and LLVM, refused memory, ended
    // the process on programs that compiled without that stack.
    const auto stack = [] {   // of the calling thread, in MB, its guard with it
        pthread_attr_t attributes;
        std::size_t bytes = 0;
        if (pthread_getattr_np(pthread_self(), &attributes) == 0)
        {
            pthread_attr_getstacksize(&attributes, &bytes);
            pthread_attr_destroy(&attributes);
        }
        return (bytes + (std::size_t{1} << 20) - 1) >> 20;
    };
    rlimit before{};
    REQUIRE(getrlimit(RLIMIT_AS, &before) == 0);
    if (before.rlim_cur != RLIM_INFINITY)
        SKIP("this process's address space is limited already");
    CHECK(fminus::onDeepStack(stack) == 256);

    // The stack `work` gets where the process may map `megabytes` more, 0 for the caller's.
    const auto withLeft = [&](std::size_t megabytes) {
        std::size_t pages = 0;
        std::ifstream("/proc/self/statm") >> pages;
        rlimit limit = before;
        limit.rlim_cur = pages * static_cast<std::size_t>(sysconf(_SC_PAGESIZE)) + (megabytes << 20);
        REQUIRE(setrlimit(RLIMIT_AS, &limit) == 0);
        const std::thread::id caller = std::this_thread::get_id();
        const std::size_t got = fminus::onDeepStack(
            [&] { return std::this_thread::get_id() == caller ? std::size_t{0} : stack(); });
        REQUIRE(setrlimit(RLIMIT_AS, &before) == 0);
        return got;
    };
    CHECK(withLeft(1100) == 256);
    CHECK(withLeft(900) == 64);
    CHECK(withLeft(300) == 64);
    CHECK(withLeft(200) == 0);
}
#endif
