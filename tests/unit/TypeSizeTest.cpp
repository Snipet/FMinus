// tests/unit/TypeSizeTest.cpp: how large a type may be: 2^40 bytes (kMaxTypeBytes, ir/Lowering.h), so that no size
// wraps its 64 bits: a module of 2^30 modules of 2^30 float4s would have a size of 0, and a host allocates what it says.
#include "Compile.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace fminus::test;

TEST_CASE("an array or a module past 2^40 bytes is an error, where its declaration passes it", "[codegen][size]")
{
    // 2^30 float4s are 16 GiB, and fit; 2^30 modules of them are 2^64 bytes.
    const std::string sample = "module M { float4 a[1073741824]; };\n";
    CHECK(errorsOf(sample + "module N { M m[1073741824]; };\nvoid f(N* n) {}")
          == "test.fm:2:16: error: array is too large: FMinus's types hold at most 2^40 bytes, and this one has "
             "1073741824 elements of 17179869184\n");
    CHECK(errorsOf(sample + "module N { M m[8][16]; };\nvoid f(N* n) {}")
          == "test.fm:2:16: error: array is too large: FMinus's types hold at most 2^40 bytes, and this one has "
             "128 elements of 17179869184\n");
    CHECK(errorsOf(sample + "void f() { M m[65]; m[1].a[2].x = 1.0f; }")
          == "test.fm:2:16: error: array is too large: FMinus's types hold at most 2^40 bytes, and this one has 65 "
             "elements of 17179869184\n");
    CHECK(errorsOf(sample + "int f() { return sizeof(M[65]) > 0; }")
          == "test.fm:2:27: error: array is too large: FMinus's types hold at most 2^40 bytes, and this one has 65 "
             "elements of 17179869184\n");
    // 2^40 bytes is the most; a field more is one too many, once, and what uses the module says nothing.
    std::string errors;
    CHECK(compile(sample + "module N { M m[64]; };\nfloat f(N* n) { return n->m[63].a[1].x; }", &errors) != nullptr);
    CHECK(errors.empty());
    CHECK(errorsOf(sample + "module N { M m[64]; bool on; bool off; bool is() { return on; } };\n"
                            "bool f(N* n) { return n->is() || n->m[1].a[2].x > 0.0f; }")
          == "test.fm:2:26: error: module 'N' is too large: FMinus's types hold at most 2^40 bytes, and 'on' takes "
             "this one to 1099511627777\n");
    // Modules in modules, each twice the one before: 2^41 bytes at the 39th, once.
    std::string doubled = "module M0 { float v; };\n";
    for (int i = 0; i < 60; ++i)
    {
        const std::string before = "M" + std::to_string(i);
        doubled += "module M" + std::to_string(i + 1) + " { " + before + " a; " + before + " b; };\n";
    }
    CHECK(errorsOf(doubled + "void f() {}\n")
          == "test.fm:40:25: error: module 'M39' is too large: FMinus's types hold at most 2^40 bytes, and 'b' takes "
             "this one to 2199023255552\n");
}
