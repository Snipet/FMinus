// tests/unit/IntTest.cpp: int (extending.md, recipe 10): C's integer constants, arithmetic and conversions, casts, ++
// and --, run through the JIT.
#include "Compile.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

using namespace fminus::test;

TEST_CASE("int is C's: integer constants, arithmetic, and the usual arithmetic conversions", "[codegen][int]")
{
    std::string errors;
    auto jit = compile("int divide(int a, int b) { return a / b; }\n"      // truncates toward zero
                       "int remainder(int a, int b) { return a % b; }\n"   // with the dividend's sign
                       "int constants() { return 010 + 0x1F + 0XA + 2147483647 - 2147483647; }\n"   // 8 + 31 + 10
                       "float half() { return 1 / 2; }\n"                  // two ints divide as ints: 0
                       "float halved() { return 1 / 2.0f; }\n"             // an int meeting a float is a float
                       "int count(bool a, bool b) { return a + b; }\n"     // a bool is 0 or 1, as an int
                       "bool less(int a, int b) { return a < b; }\n"       // signed
                       "int negate(int a) { return -a; }\n"
                       "float scale(int i, float x) { return i * x; }\n"
                       "int truncate(float x) { return x; }\n"             // toward zero
                       "bool truthy(int x) { return x; }\n"                // x != 0
                       "int sum(int n) { int s = 0; for (int i = 1; i <= n; i += 1) s += i; return s; }\n"
                       "int scaled(int i) { i *= 1.5f; return i; }\n",     // a float product, truncated to int
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    auto divide = lookup<int(int, int)>(*jit, "divide");
    CHECK(divide(7, 2) == 3);
    CHECK(divide(-7, 2) == -3);
    CHECK(lookup<int(int, int)>(*jit, "remainder")(-7, 2) == -1);
    CHECK(lookup<int()>(*jit, "constants")() == 49);
    CHECK(lookup<float()>(*jit, "half")() == 0.0f);
    CHECK(lookup<float()>(*jit, "halved")() == 0.5f);
    CHECK(lookup<int(bool, bool)>(*jit, "count")(true, true) == 2);
    CHECK(lookup<bool(int, int)>(*jit, "less")(-1, 1));
    CHECK(lookup<int(int)>(*jit, "negate")(5) == -5);
    CHECK(lookup<float(int, float)>(*jit, "scale")(3, 0.5f) == 1.5f);
    auto truncate = lookup<int(float)>(*jit, "truncate");
    CHECK(truncate(2.7f) == 2);
    CHECK(truncate(-2.7f) == -2);
    CHECK(lookup<bool(int)>(*jit, "truthy")(-3));
    CHECK_FALSE(lookup<bool(int)>(*jit, "truthy")(0));
    CHECK(lookup<int(int)>(*jit, "sum")(100) == 5050);
    CHECK(lookup<int(int)>(*jit, "scaled")(3) == 4);
}

TEST_CASE("an int's / and % are defined for every operand, with what arm64's give", "[codegen][int]")
{
    std::string errors;
    auto jit = compile("int divide(int a, int b) { return a / b; }\n"
                       "int remainder(int a, int b) { return a % b; }\n"
                       "int byZero(int a) { return a / 0; }\n"
                       "int leftByZero(int a) { return a % 0; }\n"
                       "int byLess(int a) { return a / -1; }\n"
                       "int leftByLess(int a) { return a % -1; }\n"
                       "int step(int count, int steps) { count %= steps; return count; }\n",
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    constexpr int least = std::numeric_limits<int>::min();
    auto divide = lookup<int(int, int)>(*jit, "divide");
    auto remainder = lookup<int(int, int)>(*jit, "remainder");
    CHECK(divide(7, 0) == 0);
    CHECK(divide(least, 0) == 0);
    CHECK(remainder(7, 0) == 7);
    CHECK(remainder(least, 0) == least);
    CHECK(divide(least, -1) == least);
    CHECK(remainder(least, -1) == 0);
    CHECK(divide(7, -1) == -7);
    CHECK(remainder(7, -1) == 0);
    CHECK(divide(least, least) == 1);
    CHECK(remainder(7, -2) == 1);
    CHECK(lookup<int(int)>(*jit, "byZero")(7) == 0);
    CHECK(lookup<int(int)>(*jit, "leftByZero")(7) == 7);
    CHECK(lookup<int(int)>(*jit, "byLess")(least) == least);
    CHECK(lookup<int(int)>(*jit, "leftByLess")(least) == 0);
    CHECK(lookup<int(int, int)>(*jit, "step")(9, 0) == 9);
    // a constant of the top level that divides by 0 is an error still
    CHECK(errorsOf("const int N = 7 / 0;\nint f() { return N; }\n")
          == "test.fm:1:17: error: initializer element is not a compile-time constant\n");
}

TEST_CASE("casts convert between scalars, as C's implicit conversions do", "[codegen][int]")
{
    std::string errors;
    auto jit = compile("float ratio(int a, int b) { return (float)a / b; }\n"   // a float division
                       "int whole(float x) { return (int)floorf(x); }\n"
                       "bool nonzero(float x) { return (bool)x; }\n"
                       "float fraction(float x) { return x - (int)x; }\n",
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<float(int, int)>(*jit, "ratio")(7, 2) == 3.5f);
    CHECK(lookup<int(float)>(*jit, "whole")(-1.5f) == -2);
    CHECK(lookup<bool(float)>(*jit, "nonzero")(0.25f));
    CHECK(lookup<float(float)>(*jit, "fraction")(2.75f) == 0.75f);
}

TEST_CASE("a float or a double out of an int's range becomes the nearest int, and a NaN 0", "[codegen][int]")
{
    // arm64's lowering, its one instruction (llvm.fptosi.sat), and every other machine's, selects: both run here
    const std::string triple = GENERATE(as<std::string>{}, "", "arm64-apple-macosx14.0", "x86_64-unknown-linux-gnu");
    INFO("triple '" << triple << "'");
    fminus::ir::Options options;
    options.targetTriple = triple;
    std::string errors;
    auto jit = compile("int whole(float x) { return (int)x; }\n"
                       "void all(const float* x, int* out, int n) { for (int i = 0; i < n; ++i) out[i] = (int)x[i]; }\n"
                       "int wholeOf(double x) { return (int)x; }\n"
                       "int literal() { return (int)3e10f; }\n"
                       "int less() { return (int)-3e10f; }\n"
                       // a branch on one that folds: with fptosi, an `unreachable`
                       "int period() { const int n = (int)(1000.0f / 0.0f); if (n > 100) return 1; return 2; }\n",
                       &errors, options);
    INFO(errors);
    REQUIRE(jit);
    constexpr int least = std::numeric_limits<int>::min();
    constexpr int greatest = std::numeric_limits<int>::max();
    constexpr float inf = std::numeric_limits<float>::infinity();
    auto whole = lookup<int(float)>(*jit, "whole");
    auto wholeOf = lookup<int(double)>(*jit, "wholeOf");
    CHECK(whole(-2.75f) == -2);
    CHECK(whole(2147483520.0f) == 2147483520);
    CHECK(whole(2147483648.0f) == greatest);
    CHECK(whole(inf) == greatest);
    CHECK(whole(-inf) == least);
    CHECK(whole(std::numeric_limits<float>::quiet_NaN()) == 0);
    std::vector<float> x;   // a loop of them, which vectorises, gives what one does
    for (int i = 0; i < 40; ++i)
        for (const float value : {1.5f * static_cast<float>(i), inf, -3e10f, -7.25f, std::nanf(""), 2147483648.0f})
            x.push_back(value);
    std::vector<int> out(x.size(), -1);
    lookup<void(const float*, int*, int)>(*jit, "all")(x.data(), out.data(), static_cast<int>(x.size()));
    for (std::size_t i = 0; i < x.size(); ++i)
        REQUIRE(out[i] == whole(x[i]));
    CHECK(wholeOf(2147483646.5) == 2147483646);
    CHECK(wholeOf(2147483648.0) == greatest);
    CHECK(wholeOf(-1e300) == least);
    CHECK(wholeOf(std::numeric_limits<double>::quiet_NaN()) == 0);
    CHECK(lookup<int()>(*jit, "literal")() == greatest);
    CHECK(lookup<int()>(*jit, "less")() == least);
    CHECK(lookup<int()>(*jit, "period")() == 1);
    CHECK(errorsOf("const int N = (int)3e10f;\nint f() { return N; }\n")
          == "test.fm:1:15: error: initializer element is not a compile-time constant\n");
}

TEST_CASE("++ and -- are C's, prefix and postfix, on any lvalue", "[codegen][int]")
{
    std::string errors;
    auto jit = compile("int loop(int n) { int s = 0; for (int i = 0; i < n; ++i) s += i; return s; }\n"
                       "int post() { int i = 5; int j = i++; return j * 10 + i; }\n"   // 5, then 6
                       "int pre() { int i = 5; int j = --i; return j * 10 + i; }\n"    // 4 and 4
                       "float twice(float x) { x++; x++; --x; return x; }\n"           // floats too
                       "float4 lanes(float4 v) { v++; v.x--; return v; }\n"            // every lane, or one
                       "bool set() { bool b = false; b++; return b; }\n",              // ++ makes a bool true
                       &errors);
    INFO(errors);
    REQUIRE(jit);
    CHECK(lookup<int(int)>(*jit, "loop")(10) == 45);
    CHECK(lookup<int()>(*jit, "post")() == 56);
    CHECK(lookup<int()>(*jit, "pre")() == 44);
    CHECK(lookup<float(float)>(*jit, "twice")(1.5f) == 2.5f);
    CHECK(lanesOf(lookup<float4(float4)>(*jit, "lanes")(float4{1.0f, 2.0f, 3.0f, 4.0f}))
          == std::array{1.0f, 3.0f, 4.0f, 5.0f});
    CHECK(lookup<bool()>(*jit, "set")());
}

TEST_CASE("int errors are reported as clang reports them", "[codegen][int]")
{
    CHECK(errorsOf("int f(int a, float4 v)\n"
                   "{\n"
                   "    int x = 08;\n"
                   "    int y = 2147483648;\n"
                   "    ++(a + 1);\n"
                   "    const int k = 1;\n"
                   "    k++;\n"
                   "    (int)v;\n"
                   "    return a;\n"
                   "}\n")
          == "test.fm:3:13: error: invalid digit '8' in octal constant\n"
             "test.fm:4:13: error: integer constant is too large for type 'int'\n"
             "test.fm:5:5: error: expression is not assignable\n"
             "test.fm:7:6: error: cannot assign to variable 'k' with const-qualified type 'const int'\n"
             "test.fm:8:5: error: cannot cast from 'float4' to 'int'\n");
}
