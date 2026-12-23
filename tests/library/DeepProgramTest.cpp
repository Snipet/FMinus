// tests/library/DeepProgramTest.cpp: programs nested deeply, compiled as a host compiles them, on a thread whose stack
// is small: 512 KB, a thread's of macOS's, which the compiler's recursion would overrun, and so end the process, on a
// sum of 730 terms or a chain of 390 ?:. The include resolver runs on the thread that called compile(), as FMinus.h
// says, the JIT's linker on the one that looks a function up, and the program's own calls on the stack of the thread
// that makes them.
#include "fminus/FMinus.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif
#if defined(FMINUS_TEST_ON_LOAD_LIBRARY)   // Linux (tests/CMakeLists.txt)
#include <dlfcn.h>
#include <unistd.h>
#endif

using fminus::Program;

namespace
{
    constexpr std::size_t kSmall = 512 * 1024;

    // Calls `work` on a thread with a stack of kSmall bytes.
    void onSmallStack(const std::function<void()>& work)
    {
#if defined(_WIN32)
        const auto start = [](void* context) -> unsigned {
            (*static_cast<const std::function<void()>*>(context))();
            return 0;
        };
        const auto thread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, static_cast<unsigned>(kSmall), start,
                                                                    const_cast<std::function<void()>*>(&work),
                                                                    STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
        REQUIRE(thread != nullptr);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
#else
        const auto start = [](void* context) -> void* {
            (*static_cast<const std::function<void()>*>(context))();
            return nullptr;
        };
        pthread_attr_t attributes;
        REQUIRE(pthread_attr_init(&attributes) == 0);
        REQUIRE(pthread_attr_setstacksize(&attributes, kSmall) == 0);
        pthread_t thread{};
        REQUIRE(pthread_create(&thread, &attributes, start, const_cast<std::function<void()>*>(&work)) == 0);
        pthread_attr_destroy(&attributes);
        pthread_join(thread, nullptr);
#endif
    }

    std::string repeated(int count, const std::function<std::string(int)>& piece)
    {
        std::string text;
        for (int i = 0; i < count; ++i)
            text += piece(i);
        return text;
    }

    // `source` compiled, looked up, run by `run` and destroyed on a small stack.
    void compiles(const std::string& source, const Program::Options& options,
                  const std::function<void(Program&)>& run)
    {
        std::string errors;
        bool compiled = false;
        std::unique_ptr<Program> program;
        onSmallStack([&] {
            program = Program::compile(source, errors, options);
            compiled = program != nullptr && program->address("f", errors) != 0;
        });
        INFO(errors);
        REQUIRE(compiled);
        run(*program);
        onSmallStack([&] { program.reset(); });
    }
} // namespace

TEST_CASE("a deep program compiles on a small stack", "[library][nesting]")
{
    for (const int optimisation : {0, 2})
    {
        CAPTURE(optimisation);
        Program::Options options;
        options.optimisation = optimisation;
        std::string errors;

        // A sum of 3000 terms.
        compiles("int f(const int* a) { return a[0]" + repeated(3000, [](int i) {
                     return " + a[" + std::to_string(i % 8) + "]";
                 }) + "; }",
                 options, [&](Program& program) {
                     const int a[8] = {1, 1, 1, 1, 1, 1, 1, 1};
                     CHECK(program.function<int(const int*)>("f", errors)(a) == 3001);
                 });
        // A chain of 2000 ?:'s, and one of 2000 else ifs.
        compiles("float f(int x) { return " + repeated(2000, [](int i) {
                     return "x == " + std::to_string(i) + " ? " + std::to_string(i) + ".5f : ";
                 }) + "0.0f; }",
                 options, [&](Program& program) {
                     CHECK(program.function<float(int)>("f", errors)(1999) == 1999.5f);
                     CHECK(program.function<float(int)>("f", errors)(2000) == 0.0f);
                 });
        compiles("void f(int x, float* y) { " + repeated(2000, [](int i) {
                     return "if (x == " + std::to_string(i) + ") *y = " + std::to_string(i) + ".5f; else ";
                 }) + "*y = 0.0f; }",
                 options, [&](Program& program) {
                     float y = 1.0f;
                     program.function<void(int, float*)>("f", errors)(1999, &y);
                     CHECK(y == 1999.5f);
                 });
    }
}

TEST_CASE("a long flat program compiles on a small stack", "[library][nesting]")
{
    // An index worked out in 3000 steps: LLVM asks of the whole chain, from its end back, whether 64 bits could hold
    // it, a call or two a step.
    std::string errors;
    compiles("int f(int x, const int* a, int n) { int y = x;\n" + repeated(3000, [](int) {
                 return std::string("y = y * 3 + n;\n");
             }) + "return a[y & 7] + a[y]; }",
             {}, [&](Program& program) {
                 const int a[8] = {5, 6, 7, 8, 9, 10, 11, 12};
                 CHECK(program.function<int(int, const int*, int)>("f", errors)(0, a, 0) == 10);
             });
}

TEST_CASE("a program too long for the optimiser runs on a small stack, or does not compile", "[library][nesting]")
{
    // Past 65536 steps in a chain a program's code is -O0's (docs/architecture.md), which keeps each value that a later
    // block needs in a place of its own, 40 bytes a call of `part` here, where optimised code takes none: 13,200 such
    // calls had a frame of 516 KB, so that a call of `f` ended a process whose threads have 512 KB.
    const auto program = [](int calls) {
        return "float part(float* a, float x) { " + repeated(5, [](int i) {
                   const std::string at = std::to_string(i);
                   return "if (x > " + at + ".5f) { a[" + at + "] = x; x = x * 0.5f; } ";
               }) + "return x + 1.25f; }\n"
                    "float steps(float x) { " + repeated(20, [](int) { return std::string("x = x * 0.75f + 0.5f; "); })
               + "return x; }\n"
                 "float f(float* a, float x) {\n"
               + repeated(calls, [](int) { return std::string("x = steps(part(a, x));\n"); })
               + "return x; }\n"
                 "float loop(float* a, float x, int calls) { for (int i = 0; i < calls; ++i) x = steps(part(a, x)); "
                 "return x; }\n";
    };
    std::string errors;
    float inF[6] = {};   // what each writes, and then its result
    float inLoop[6] = {};
    compiles(program(1500), {}, [&](Program& program) {   // 59 KB
        auto* f = program.function<float(float*, float)>("f", errors);
        onSmallStack([&] { inF[5] = f(inF, 9.0f); });
        inLoop[5] = program.function<float(float*, float, int)>("loop", errors)(inLoop, 9.0f, 1500);
    });
    for (int i = 0; i < 6; ++i)
        CHECK(inF[i] == inLoop[i]);
    CHECK(inF[1] > 1.5f);   // it went through the ifs

    std::unique_ptr<Program> refused;   // when the machine code is made, as `f` is first looked up
    std::uintptr_t address = 1;
    onSmallStack([&] {
        refused = Program::compile(program(3000), errors);
        address = refused ? refused->address("f", errors) : 1;
    });
    CHECK(address == 0);
    CHECK(errors.find("'f' needs ") == 0);
    CHECK(errors.find(" KB of stack: the program is not optimised, as 'f' has a chain of more than 65536 steps, each "
                      "from the one before\n")
          != std::string::npos);

    // With the loop budget compile() makes the machine code, and has the same words, though the code is that of a
    // function apart from its check then, f.stack.
    Program::Options budget;
    budget.loopBudget = true;
    onSmallStack([&] { refused = Program::compile(program(3000), errors, budget); });
    CHECK(refused == nullptr);
    CHECK(errors.find("'f' needs ") == 0);
}

TEST_CASE("a program's calls have the stack of the thread that makes them, not the compiler's",
          "[library][nesting][budget][stack]")
{
    // A host that compiles a program and then calls its init, all on a thread with a small stack: the compiler works on
    // a stack of its own, and a recursion in init that never ends is stopped (Options::loopBudget) at the end of the
    // thread's 512 KB. Twice, as the second compile finds the thread as the first init left it.
    const std::string source = "module Tree\n"
                               "{\n"
                               "    float sum;\n"
                               "    float down(int n) { return n == 0 ? 0 : 1 + 0.5f * this->down(n - 1); }\n"
                               "    void init(int depth) { sum = this->down(depth); }\n"
                               "};\n"
                               "int f(int x) { return x"
                               + repeated(3000, [](int i) { return " + (x ^ " + std::to_string(i) + ")"; }) + "; }";
    struct Ended
    {
        bool compiled = false;
        bool exceeded = false;
        bool outOfStack = false;
        float sum = -1.0f;
    };
    for (const int optimisation : {0, 2})
    {
        CAPTURE(optimisation);
        Program::Options options;
        options.optimisation = optimisation;
        options.loopBudget = true;
        std::string errors;
        Ended endless[2];
        Ended shallow[2];
        onSmallStack([&] {
            for (int turn = 0; turn < 2; ++turn)
            {
                const auto program = Program::compile(source, errors, options);
                auto* init = program ? program->function<void(void*, int)>("Tree::init", errors) : nullptr;
                if (init == nullptr)
                    return;
                const auto run = [&](int depth) {
                    float sum = 0.0f;   // the module, whose one field it is
                    program->setLoopBudget(1'000'000'000'000);
                    init(&sum, depth);
                    return Ended{true, program->loopBudgetExceeded(), program->stackExceeded(), sum};
                };
                endless[turn] = run(-1);
                shallow[turn] = run(500);
            }
        });
        INFO(errors);
        for (int turn = 0; turn < 2; ++turn)
        {
            CAPTURE(turn);
            REQUIRE(endless[turn].compiled);
            CHECK(endless[turn].exceeded);
            CHECK(endless[turn].outOfStack);
            CHECK_FALSE(shallow[turn].exceeded);
            CHECK(shallow[turn].sum == 2.0f);
        }
    }
}

TEST_CASE("a program too deep is an error on a small stack, its tree destroyed there", "[library][nesting]")
{
    std::string errors;
    std::unique_ptr<Program> program;
    const auto refused = [&](const std::string& source) {
        onSmallStack([&] { program = Program::compile(source, errors); });
        CHECK(program == nullptr);
        return errors;
    };
    CHECK(refused("int f(int x) { return x" + repeated(20000, [](int) { return std::string("+x"); }) + "; }")
          == "program.fm:1:32790: error: expression nested too deeply: more than 16384 levels\n");
    CHECK(refused("int f(int x) { return x" + repeated(16000, [](int) { return std::string("+x"); }) + " }")
              .find("program.fm:1:32025: error: syntax error")
          == 0);
    CHECK(refused("int f(int x) { return " + std::string(300, '(') + "x" + std::string(300, ')') + "; }")
          == "program.fm:1:279: error: bracket nesting level exceeded maximum of 256\n");
}

TEST_CASE("the include resolver runs on the thread that called compile()", "[library][nesting]")
{
    Program::Options options;
    std::thread::id resolver;
    options.include = [&](std::string_view name, std::string_view) -> std::optional<Program::IncludedFile> {
        resolver = std::this_thread::get_id();
        return Program::IncludedFile{std::string(name), "float half(float x) { return 0.5f * x; }\n"};
    };
    std::string errors;
    const auto program =
        Program::compile("#include \"half.fm\"\nfloat f(float x) { return half(x); }", errors, options);
    INFO(errors);
    REQUIRE(program);
    CHECK(resolver == std::this_thread::get_id());
}

#if defined(FMINUS_TEST_ON_LOAD_LIBRARY)
TEST_CASE("the linker asks for the process's symbols on the thread that looks a function up", "[library][nesting]")
{
    // A program that calls the C library's, compiled as dlopen loads a library, in the loader's lock: another thread's
    // dlsym would wait for that lock for ever, and the look-up for the thread. (No host may count on it: FMinus.h.)
    static float result = 0.0f;
    static std::string errors;
    const auto compileAndRun = +[] {
        const auto program =
            Program::compile("float erff(float x);\nfloat f(float x) { return erff(x); }", errors);
        if (auto* f = program ? program->function<float(float)>("f", errors) : nullptr)
            result = f(8.0f);
    };
    REQUIRE(setenv("FMINUS_TEST_ON_LOAD", std::to_string(reinterpret_cast<std::uintptr_t>(compileAndRun)).c_str(), 1)
            == 0);
    alarm(120);   // which ends the test executable if it hangs
    void* const library = dlopen(FMINUS_TEST_ON_LOAD_LIBRARY, RTLD_NOW);
    alarm(0);
    unsetenv("FMINUS_TEST_ON_LOAD");
    REQUIRE(library != nullptr);
    INFO(errors);
    CHECK(result == 1.0f);
    dlclose(library);
}
#endif
