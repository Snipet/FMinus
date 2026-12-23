// src/frontend/Ast.h: the syntax tree of FMinus v0, a subset of C. The parser (Parser.y) builds it, dump() prints it,
// and the code generator (ir/CodeGen.cpp) lowers it to LLVM IR.
//
// Every kind of expression and statement is one alternative of a std::variant. The code that walks the tree does it
// with std::visit and no default case, so adding an alternative makes every walk that does not handle it a compile
// error: the compiler lists what to update.
#pragma once

#include "frontend/Diagnostics.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace fminus::ast
{
    // The value types. float is IEEE single precision (LLVM's float), and double IEEE double precision (LLVM's
    // double), C's two floating types. int is C's on every target FMinus runs on: 32 bits, signed. Two ints compute as
    // ints (`/` truncates toward zero), an int meeting a float converts to it, and an int or a float meeting a double
    // converts to the double, as C's usual arithmetic conversions say. bool is C23's: 0 or 1, which computes as an
    // int, and to which a number converts as `x != 0` (a NaN is true). void is C's: what a function returns when it
    // returns nothing, and no variable or parameter has it (`f(void)` is C's empty parameter list).
    //
    // A floating constant is a float unless it has a double to meet (Lowering::lowerAs): FMinus's types are float
    // first, and `x * 0.5` of a float x is a float product, as it always was. A double has no vector form: no lane of
    // a float vector or a poly float is one, and a double never meets one (clang's error for the truncation).
    //
    // float2, float4 and float8 are OpenCL C's vector types: that many floats side by side, computed on together. A
    // float4 fills one 128-bit NEON register; a float8 is two. Comparing two of them gives a lane mask, a bool2, bool4
    // or bool8, which a program cannot declare (as in OpenCL C) but can select with or use as 0s and 1s.
    //
    // poly float is a float vector as wide as the target's vector registers: 4 lanes with NEON or SSE, 8 with AVX2,
    // 16 with AVX-512. A program is written without knowing how many (poly_lanes() is the number, a constant once the
    // target is known), so it means the same on every target. Comparing two gives a poly bool, which a program can
    // declare.
    //
    // A pointer is C's: the address of a float, a double, an int, a float2, a float4 or a float8 (FMinus has no
    // pointers to pointers, to bool or to poly types). `const float*` points to floats a program reads but cannot write through
    // it. p[i] is the i-th element from p, *p is p[0], and &x is x's address; p + i, p - i, p - q (how many elements
    // apart, an int) and comparisons of two pointers of one type are C's. A void* is an address with no type, what
    // malloc returns: it converts to and from any other pointer, as in C, and has no elements.
    //
    // A module is FMinus's class: fields, and methods that reach them (`module OnePole { float y; float tick(float
    // x) { ... } };`, Module below). A module type is a name the program declares; its value lives in memory (a local,
    // a field, an element, the heap or the host's), is copied by `=` and goes to a function through a pointer. A
    // pointer to a module is C's, and `p->y` its field.
    //
    // An array is C's: `float history[16];`, a fixed number of elements side by side, of a type FMinus can point to
    // (a float, a double, an int, a float vector or a module), or of a handle (below). Its name stands for a pointer to
    // its first element, which p[i] indexes; it cannot be assigned, and a parameter declared as one is that pointer
    // (of handles none may be: a pointer to a handle is no parameter's type). Its size is an integer constant
    // expression, `float buf[ROWS * COLS]` (C11 6.6p6: enumeration constants are, a const variable is not), which the
    // code generator works out where the array is declared (the declaration keeps it as written, and the parser's
    // type has a count of 0); `float t[] = {1, 2, 3}` takes its size from its list.
    //
    // An array may be of arrays, two dimensions deep: `float grid[4][16];` is C's array of 4 rows, each a float[16],
    // side by side (64 floats, row by row). Its name stands for a pointer to its first row, a `float (*)[16]`, which
    // grid[i] indexes: the row, an array, which stands for a pointer to its first float in turn, so grid[i][j] is C's
    // element, and grid[i] goes wherever a float* does. A pointer to a row is a type of its own (pointee Kind::Array,
    // with the row's elements and count beside it), which a program reaches only through such an array's name: no
    // variable, parameter or field is one, and none converts to or from any other pointer.
    //
    // A type is a kind, and for a pointer what it points to, for an array its elements and how many, for a module
    // which; two types are the same when each of those is. Type::Float and the rest name the types that are only a
    // kind, and a kind converts to its type, so `type == Type::Float` reads as it says. A switch over a type is a
    // switch over `type.kind`, and -Wswitch lists the kinds it misses.
    //
    // An enumerated type, `enum Mode`, is the type int (or bool, C23's fixed underlying type `enum Mode : bool`), as
    // C's is compatible with an integer type, and carries which enumeration it is (`enumeration`, its Enum::id) beside
    // it: what a switch over a value of the type is checked against (clang's -Wswitch, the code generator's one
    // warning). It is no part of the type's identity, which == compares without it, so every rule for an int holds for
    // an `enum Mode` as it did, and messages say 'int'. A value keeps it where C keeps the enumerated type (a variable,
    // a field, a parameter, a result, a cast, an assignment), and loses it where C promotes it: `mode + 1` is an int.
    //
    // A handle is one of the runtime's objects, which a builtin gives and others take: `http_response`, a request the
    // program made; `http_request`, one it received; `http_server`; `json_doc` and `xml_doc`, parsed documents;
    // `file_content`, a file read whole; `file_listing`, a folder's files; and `fft_plan`. Each is C's opaque handle,
    // `typedef struct fminus_http_response* http_response;`, a pointer to a struct the program never sees: a ptr in
    // LLVM, as the void* it replaces was. A handle converts to a void* and a void* to any handle, as C's void* does;
    // two kinds of handle convert to neither. A program declares one, assigns it, compares two of a kind with == and
    // != (or one with a void*), tests one as a condition (null is false) and keeps one in an array; it has no
    // arithmetic, no element and no field, and no pointer to one (FMinus has no pointers to pointers). `handle` says
    // which, for a handle's type, or a pointer's or an array's whose pointee is one (an array of handles' name stands
    // for a pointer to its first, which only that array gives).
    //
    // A string is FMinus's, not C's: a read-only view of bytes something else owns, a pointer and a length (in C,
    // `typedef struct { const char* data; int size; } string;`), {ptr, i32} in LLVM, 16 bytes aligned to 8. No NUL
    // follows its bytes and no encoding is checked. A string literal is one wherever a string is wanted (an
    // initialiser, an assignment, an argument, an operand of == or !=, a case of a switch on a string), its bytes a
    // constant of the program. Two compare with == and != by content; nothing joins, orders or indexes them (the
    // string_* builtins read one). A declaration without an initialiser is the empty string, a null pointer and 0. It
    // lives as long as what it points into, which the compiler does not check (docs/language.md). Arrays of strings are
    // allowed, as of handles: an array's name stands for a pointer to its first, which no variable can hold.
    //
    // char is an array's element type and a pointer's pointee only, a byte: `char name[32];`, `const char* p`. No
    // variable, parameter or result is a char; an element read, name[i] or *p, is an int from 0 to 255 on every machine
    // (C leaves a plain char's sign to the implementation: FMinus's is unsigned, as clang's -funsigned-char makes it),
    // and a store keeps the low 8 bits.
    struct Module;

    enum class Handle
    {
        None,
        HttpResponse,   // http_response: http_get's and http_post's
        HttpRequest,    // http_request: http_next's and http_accept's
        HttpServer,     // http_server: http_listen's
        JsonDoc,        // json_doc: json_parse's
        XmlDoc,         // xml_doc: xml_parse's
        FileContent,    // file_content: file_read's and file_read_nth's
        FileListing,    // file_listing: file_list's
        FftPlan,        // fft_plan: fft_create's and fft_create_complex's
    };

    // A handle type's name, as a program writes it ("http_response"), and the struct C's typedef would point to, as
    // clang names it in a message about an incomplete type ("struct fminus_http_response").
    const char* handleName(Handle handle);
    std::string handleStruct(Handle handle);

    enum class Kind
    {
        Void,
        Float,
        Double,
        Bool,
        Int,
        Float2,
        Float4,
        Float8,
        Bool2,
        Bool4,
        Bool8,
        PolyFloat,
        PolyBool,
        Pointer,
        Module,
        Array,
        Handle,
        Char,     // a byte: an array's element or a pointer's pointee only
        String,   // a read-only view of bytes: a pointer and a length
    };

    struct Type
    {
        Kind kind = Kind::Float;
        Kind pointee = Kind::Void;        // a pointer's: what it points to; an array's: what its elements are
                                          // (Kind::Array for rows: rowKind and rowCount say what they are)
        bool pointeeConst = false;        // a pointer's: what it points to is read-only through it (const float*)
        const Module* module = nullptr;   // a module type's, and a pointer's or an array's whose pointee (or whose
                                          // rows' elements) is one
        int count = 0;   // an array's: how many elements, or rows (0 in the syntax tree, where its size is an expression)
        int enumeration = 0;   // an enumerated type's Enum::id, or a pointer's or an array's whose pointee is one; 0
                               // for none (above: not part of the type's identity)
        Kind rowKind = Kind::Void;   // when the pointee is a row (Kind::Array): what the row's elements are
        int rowCount = 0;            // and how many it has (0 in the syntax tree, as `count`)
        Handle handle = Handle::None;   // a handle's: which; or the handles' a pointer, an array or a row holds

        constexpr Type() = default;
        constexpr Type(Kind kind) : kind(kind) {}   // implicit: Kind::Float is the type float

        // A pointer to `pointee`, which is a kind, a module type or a handle type, or a row: a one-dimensional array,
        // what a 2-D array's name stands for a pointer to (FMinus has no pointers to pointers, and a pointer to a
        // handle is only what an array of handles' name stands for).
        static constexpr Type pointerTo(Type pointee, bool isConst)
        {
            Type type(Kind::Pointer);
            type.pointee = pointee.kind;
            type.module = pointee.module;
            type.pointeeConst = isConst;
            type.enumeration = pointee.enumeration;
            type.handle = pointee.handle;
            if (pointee.kind == Kind::Array)
            {
                type.rowKind = pointee.pointee;
                type.rowCount = pointee.count;
            }
            return type;
        }

        // The handle type `handle` (http_response, ...).
        static constexpr Type handleType(Handle handle)
        {
            Type type(Kind::Handle);
            type.handle = handle;
            return type;
        }

        // The enumerated type of the enumeration `id`: its underlying type (int, or bool), which it is to every rule.
        static constexpr Type enumerated(Type underlying, int id)
        {
            underlying.enumeration = id;
            return underlying;
        }

        static constexpr Type moduleType(const Module* module)
        {
            Type type(Kind::Module);
            type.module = module;
            return type;
        }

        // An array of `count` elements of `element`, a kind or a module type, or a one-dimensional array (rows: a
        // 2-D array, `float[4][16]` an array of 4 of float[16]).
        static constexpr Type arrayOf(Type element, int count)
        {
            Type type(Kind::Array);
            type.pointee = element.kind;
            type.module = element.module;
            type.count = count;
            type.enumeration = element.enumeration;
            type.handle = element.handle;
            if (element.kind == Kind::Array)
            {
                type.rowKind = element.pointee;
                type.rowCount = element.count;
            }
            return type;
        }

        // The same type: every field but `enumeration` (above).
        friend constexpr bool operator==(Type a, Type b)
        {
            return a.kind == b.kind && a.pointee == b.pointee && a.pointeeConst == b.pointeeConst
                   && a.module == b.module && a.count == b.count && a.rowKind == b.rowKind
                   && a.rowCount == b.rowCount && a.handle == b.handle;
        }

        static const Type Void, Float, Double, Bool, Int, Float2, Float4, Float8, Bool2, Bool4, Bool8, PolyFloat,
            PolyBool;
        static const Type Char, String;
    };

    inline constexpr Type Type::Void{Kind::Void};
    inline constexpr Type Type::Float{Kind::Float};
    inline constexpr Type Type::Double{Kind::Double};
    inline constexpr Type Type::Bool{Kind::Bool};
    inline constexpr Type Type::Int{Kind::Int};
    inline constexpr Type Type::Float2{Kind::Float2};
    inline constexpr Type Type::Float4{Kind::Float4};
    inline constexpr Type Type::Float8{Kind::Float8};
    inline constexpr Type Type::Bool2{Kind::Bool2};
    inline constexpr Type Type::Bool4{Kind::Bool4};
    inline constexpr Type Type::Bool8{Kind::Bool8};
    inline constexpr Type Type::PolyFloat{Kind::PolyFloat};
    inline constexpr Type Type::PolyBool{Kind::PolyBool};
    inline constexpr Type Type::Char{Kind::Char};
    inline constexpr Type Type::String{Kind::String};

    inline bool isPoly(Type type)
    {
        return type == Type::PolyFloat || type == Type::PolyBool;
    }

    // A vector type's number of lanes; 1 for a scalar, and 0 for a poly type, whose lanes the target decides (the code
    // generator knows how many).
    inline unsigned lanes(Type type)
    {
        switch (type.kind)
        {
        case Kind::PolyFloat:
        case Kind::PolyBool:
            return 0;
        case Kind::Void:
        case Kind::Float:
        case Kind::Double:
        case Kind::Bool:
        case Kind::Int:
        case Kind::Pointer:
        case Kind::Module:
        case Kind::Array:
        case Kind::Handle:
        case Kind::Char:
        case Kind::String:
            return 1;
        case Kind::Float2:
        case Kind::Bool2:
            return 2;
        case Kind::Float4:
        case Kind::Bool4:
            return 4;
        case Kind::Float8:
        case Kind::Bool8:
            return 8;
        }
        return 1;
    }

    inline bool isVector(Type type)
    {
        return lanes(type) > 1 || isPoly(type);
    }

    inline bool isPointer(Type type)
    {
        return type.kind == Kind::Pointer;
    }

    inline bool isModule(Type type)
    {
        return type.kind == Kind::Module;
    }

    inline bool isArray(Type type)
    {
        return type.kind == Kind::Array;
    }

    inline bool isHandle(Type type)
    {
        return type.kind == Kind::Handle;
    }

    // What a pointer of `type` points to, or what the elements of an array of `type` are: a row, for a 2-D array's.
    inline Type pointee(Type type)
    {
        if (type.pointee == Kind::Array)
        {
            Type row(Kind::Array);
            row.pointee = type.rowKind;
            row.count = type.rowCount;
            row.module = type.module;
            row.enumeration = type.enumeration;
            row.handle = type.handle;
            return row;
        }
        Type element(type.pointee);
        if (type.pointee == Kind::Module)
            element.module = type.module;
        if (type.pointee == Kind::Handle)
            element.handle = type.handle;
        element.enumeration = type.enumeration;
        return element;
    }

    // Whether the elements of an array of `type`, or what a pointer of it points to, are rows: a 2-D array, and the
    // pointer its name stands for.
    inline bool hasRows(Type type)
    {
        return (type.kind == Kind::Array || type.kind == Kind::Pointer) && type.pointee == Kind::Array;
    }

    // What an array of `type` holds, a row's elements for a 2-D array: float for float[16] and for float[4][16].
    inline Type elementOf(Type type)
    {
        const Type element = pointee(type);
        return hasRows(type) ? pointee(element) : element;
    }

    // Whether FMinus has pointers to `kind`: to float, double, int, float2, float4, float8, char, void and modules.
    inline bool canPointTo(Kind kind)
    {
        return kind == Kind::Float || kind == Kind::Double || kind == Kind::Int || kind == Kind::Float2
               || kind == Kind::Float4 || kind == Kind::Float8 || kind == Kind::Void || kind == Kind::Module
               || kind == Kind::Char;
    }

    // Whether an array may hold elements of `kind`: what FMinus can point to but void, and handles and strings, which
    // no program can point to but an array's name stands for a pointer to (FMinus's one way to keep several).
    inline bool canBeElement(Kind kind)
    {
        return (canPointTo(kind) && kind != Kind::Void) || kind == Kind::Handle || kind == Kind::String;
    }

    // Whether what a pointer of `type` points to, or an array of it holds, is a handle or a string: what only an
    // array's name points to, and no variable.
    inline bool pointsToView(Type type)
    {
        return type.pointee == Kind::Handle || type.pointee == Kind::String;
    }

    // Whether `type` is one of C's floating types, float or double: what `x != 0` tests as a float, and what converts
    // to an int by truncating toward zero.
    inline bool isFloating(Type type)
    {
        return type == Type::Float || type == Type::Double;
    }

    // Whether two pointers point to the same type (const aside): the same kind, the same module for modules, and the
    // same row for rows.
    inline bool samePointee(Type a, Type b)
    {
        return a.pointee == b.pointee && a.module == b.module && a.rowKind == b.rowKind && a.rowCount == b.rowCount
               && a.handle == b.handle;
    }

    // Whether a value of `type` takes part in arithmetic: every type's but void's, a pointer's (whose arithmetic is
    // its own), a module's, an array's, a handle's and a string's (which have none).
    inline bool isArithmetic(Type type)
    {
        return type != Type::Void && !isPointer(type) && !isModule(type) && !isArray(type) && !isHandle(type)
               && type != Type::String;
    }

    inline bool isMask(Type type)
    {
        return type == Type::Bool2 || type == Type::Bool4 || type == Type::Bool8 || type == Type::PolyBool;
    }

    // The float vector type of `count` lanes, if FMinus has one.
    inline std::optional<Type> vectorOf(unsigned count)
    {
        switch (count)
        {
        case 2:
            return Type::Float2;
        case 4:
            return Type::Float4;
        case 8:
            return Type::Float8;
        default:
            return std::nullopt;
        }
    }

    // What a comparison of two values of `type` gives: a bool for scalars, a lane mask for float vectors.
    inline Type maskOf(Type type)
    {
        switch (type.kind)
        {
        case Kind::Float2:
            return Type::Bool2;
        case Kind::Float4:
            return Type::Bool4;
        case Kind::Float8:
            return Type::Bool8;
        case Kind::PolyFloat:
            return Type::PolyBool;
        default:
            return Type::Bool;
        }
    }

    // The type a value of `type` computes as: a bool as an int (C's integer promotion), an enumerated type as its
    // integer type (an int, without the enumeration: C promotes it), a lane mask as the float vector of its size.
    inline Type arithmeticOf(Type type)
    {
        if (type == Type::Bool || type == Type::Int)
            return Type::Int;
        if (type == Type::PolyBool)
            return Type::PolyFloat;
        if (isMask(type))
            return *vectorOf(lanes(type));
        return type;
    }

    enum class UnaryOp
    {
        Negate,        // -x
        Plus,          // +x: the value itself
        Not,           // !x: a bool
        Dereference,   // *p: what p points to, an lvalue
        AddressOf,     // &x: the address of an lvalue
        Complement,    // ~x: an int's bits flipped
    };

    // The bitwise operators (&, |, ^, << and >>) take ints, as C's take integers: a bool takes part as an int, and a
    // float or a vector is an error.
    enum class BinaryOp
    {
        Add,
        Subtract,
        Multiply,
        Divide,
        Remainder,
        Less,        // the comparisons give bool; with a NaN, all but != are false
        LessEqual,
        Greater,
        GreaterEqual,
        Equal,
        NotEqual,
        BitAnd,      // a & b
        BitOr,       // a | b
        BitXor,      // a ^ b
        ShiftLeft,   // a << n: by n's low five bits, its bits shifted out lost (two's complement)
        ShiftRight,  // a >> n: by n's low five bits, its sign shifted in (arithmetic)
    };

    // && and ||: C's, so the right operand runs only when the left does not decide.
    enum class LogicalOp
    {
        And,
        Or,
    };

    // =, and the compound assignments: x op= v is x = x op v.
    enum class AssignOp
    {
        Assign,
        Add,
        Subtract,
        Multiply,
        Divide,
        Remainder,
        BitAnd,       // &=
        BitOr,        // |=
        BitXor,       // ^=
        ShiftLeft,    // <<=
        ShiftRight,   // >>=
    };

    struct Expr;
    struct Stmt;

    // How deep a tree may be. What walks one, the code generator and dump(), recurses, some C++ frames a level, on a
    // stack made for this depth (support/DeepStack.h): so a tree has an end, and a program past it an error, at the
    // node that passes it. Brackets nest at most 256 deep, each kind, as clang's do (Lexer.l); these are for what
    // nests without them.
    //   kMaxDepth   an expression's levels: a left-associated chain's operands (`a + b + c + d` is four levels), and
    //               those of ?:, of assignments, of unary operators and casts; and, apart from them, a statement's in
    //               statements: the branches of a chain of else ifs. A level takes up to 2.2 KB of the stack, so the
    //               deepest tree, both at once, under a quarter of it (docs/architecture.md).
    //   kMaxLoops   loops in loops. LLVM's time grows with the cube of their nesting: seconds at 256, hours at 2000.
    inline constexpr int kMaxDepth = 16384;
    inline constexpr int kMaxLoops = 256;

    // What makeExpr and Stmt's constructor throw for a node past those: frontend::parse() reports it, and stops.
    struct TooDeep
    {
        SourceLocation location;
        std::string message;
    };

    // The nodes' owners. A tree is destroyed wherever its Program is, on a thread of any stack: a node's destruction,
    // which destroys the nodes it owns, goes a few calls deep and leaves the rest to the first of them (Ast.cpp).
    struct Release
    {
        void operator()(Expr* expr) const noexcept;
        void operator()(Stmt* stmt) const noexcept;
    };
    using ExprPtr = std::unique_ptr<Expr, Release>;
    using StmtPtr = std::unique_ptr<Stmt, Release>;

    // A constant as written, f suffix included. An integer constant (2, 010 in octal, 0x1F in hex: no point and no
    // exponent) is an int, as in C. Any other is a float, which the code generator rounds once, straight to float (in
    // C, an unsuffixed 1.5 would be a double), unless it has no suffix and meets a double: then it is the double
    // nearest its spelling, as C reads it (Lowering::lowerAs).
    struct NumberExpr
    {
        std::string spelling;
    };

    // A string literal, C's adjacent ones joined (`"Cut" "off"` is "Cutoff"): its bytes, C's escapes resolved (a NUL
    // among them, `"a\0b"`, is a byte like any other), and where each byte is spelt, at its character or at its
    // escape's backslash, for an error about a place inside it (a format's '%': ir/Strings.cpp). A literal is the
    // argument of a builtin's string parameter, which the code generator checks (ir/Calls.cpp), or a value of type
    // string where one is wanted (Type::String); anywhere else it is an error.
    struct StringExpr
    {
        std::string value;
        std::vector<SourceLocation> at;   // one for each byte of `value`
    };

    // `true` or `false`.
    struct BoolExpr
    {
        bool value = false;
    };

    struct LogicalExpr
    {
        LogicalOp op = LogicalOp::And;
        ExprPtr lhs;
        ExprPtr rhs;
    };

    // `condition ? thenValue : elseValue`: C's, so only one branch runs. Two floats or two bools give that type;
    // a float and a bool give float.
    struct ConditionalExpr
    {
        ExprPtr condition;
        ExprPtr thenValue;
        ExprPtr elseValue;
    };

    struct VariableExpr
    {
        std::string name;
    };

    struct UnaryExpr
    {
        UnaryOp op = UnaryOp::Negate;
        ExprPtr operand;
    };

    struct BinaryExpr
    {
        BinaryOp op = BinaryOp::Add;
        ExprPtr lhs;
        ExprPtr rhs;
    };

    // A call of a function of the program, or of a builtin (ir/CodeGen.cpp lists them).
    struct CallExpr
    {
        std::string callee;
        std::vector<ExprPtr> args;
    };

    // `target op value`. As in C, an expression: its value is the one stored, so `a = b = 0` works. The parser takes
    // any expression as the target; the code generator accepts only a variable that is not const.
    struct AssignExpr
    {
        AssignOp op = AssignOp::Assign;
        ExprPtr target;
        ExprPtr value;
    };

    // `(float4)(a, b, c, d)`: OpenCL C's vector literal. One scalar is broadcast to every lane; otherwise the
    // arguments' lanes (one for a scalar, all of a vector's) fill the vector in order, and must fill it exactly.
    // `(poly float)(x)` takes one scalar, broadcast.
    //
    // `(float4){a, b, c, d}`: C's, a compound literal (braces). Scalars fill the lanes in order and the rest are 0, so
    // `(float4){x}` is x and three zeros.
    struct ConstructExpr
    {
        Type type = Type::Float4;
        std::vector<ExprPtr> args;
        bool braces = false;   // C's form
    };

    // `m.y` and `p->y`: a module's field, through the module or a pointer to it, an lvalue. Also `v.x`, `v.wzyx`,
    // `v.s07`: OpenCL C's components of a vector. x, y, z, w name lanes 0 to 3, and s followed by hex digits names any
    // lane. One component is a float, two, four or eight a vector of them; an lvalue's components can be assigned.
    // The code generator tells the two apart by the base's type.
    struct MemberExpr
    {
        ExprPtr base;
        std::string name;    // the field, or the components
        bool arrow = false;  // p->y
    };

    // `m.tick(x)` and `p->tick(x)`: a method of the module, called on it. Inside a method, `tick(x)` calls one on
    // `this` (a CallExpr: the code generator looks for a method first, as C++ does).
    struct MethodCallExpr
    {
        ExprPtr object;
        std::string method;
        std::vector<ExprPtr> args;
        bool arrow = false;
    };

    // `this`, inside a method: a pointer to the module it was called on.
    struct ThisExpr
    {
    };

    enum class IncrementOp
    {
        PreIncrement,    // ++x
        PreDecrement,    // --x
        PostIncrement,   // x++
        PostDecrement,   // x--
    };

    // ++x, --x, x++ and x--: C's. The target is an lvalue that is not const, as an assignment's is; ++x is x += 1, and
    // so is x++, whose value is the target's before.
    struct IncrementExpr
    {
        IncrementOp op = IncrementOp::PreIncrement;
        ExprPtr target;
    };

    // `p[i]`: the i-th element from the pointer p, an lvalue; i is an int (or a bool), and may be negative. As in C,
    // i[p] is the same element.
    struct IndexExpr
    {
        ExprPtr base;
        ExprPtr index;
    };

    // `sizeof(float)`, `sizeof(float4*)`, `sizeof(float[4][16])`: a type's size in bytes, an int (C's is a size_t).
    // FMinus has no sizeof of an expression. An array's sizes are expressions, as a declaration's (DeclStmt), which
    // the code generator works out.
    struct SizeofExpr
    {
        Type type = Type::Float;   // an array's counts are 0 here: `size` and `rowSize` give them
        ExprPtr size;
        ExprPtr rowSize;
    };

    // `(int)x`, `(float)x`, `(double)x`, `(bool)x`: C's casts between scalar types, the implicit conversions written
    // out. (int) truncates toward zero, and (float) of a double rounds to nearest.
    struct CastExpr
    {
        Type type = Type::Float;
        ExprPtr operand;
    };

    // A JSON literal's value: an expression (a number, a bool, a string, an enumeration's value, a vector, an array,
    // a module or json_slice(a, n), which the code generator checks), an object, `{ "gain": gain, pitch }`, whose
    // members are keys and values (a bare name is its own key and its value), or an array, `[a, b, c]`. FMinus's own,
    // not C's: docs/web.md, "The JSON literal".
    struct JsonValue
    {
        enum class Kind
        {
            Value,
            Object,
            Array,
        };
        SourceLocation location;                   // the expression's, or its `{` or `[`
        Kind kind = Kind::Value;
        ExprPtr value;                             // a Value's
        std::vector<StringExpr> keys;              // an Object's, its members' keys in order (adjacent literals one)
        std::vector<SourceLocation> keyLocations;
        std::vector<JsonValue> elements;           // an Object's members' values, in order, or an Array's values
    };

    // `json { "gain": gain }`, `json [a, b]` or `json (preset)` (one value, its Value): a JSON literal, which, as a
    // string literal, is an expression to the grammar and only an argument to the code generator: a reply's body
    // (`reply 200, json { ... };`, http_reply_json), a POST's (http_post) or a file's (file_write, file_append), never
    // a value. The dump writes the last `(json preset)`.
    struct JsonExpr
    {
        JsonValue value;
    };

    // An expression, where the tree places it (an operator written after its first operand at the operator: `a + b` at
    // `+`), and, when the source parenthesises it, `(e)`, where its outermost opening parenthesis is: the tree keeps no
    // node for the parentheses, and a diagnostic about the whole expression begins there, as clang's does
    // (Lowering::begin).
    struct Expr
    {
        SourceLocation location;
        std::variant<NumberExpr, VariableExpr, BoolExpr, UnaryExpr, BinaryExpr, LogicalExpr, CallExpr, AssignExpr,
                     ConditionalExpr, ConstructExpr, MemberExpr, MethodCallExpr, ThisExpr, IncrementExpr, CastExpr,
                     IndexExpr, SizeofExpr, StringExpr, JsonExpr>
            node;
        std::optional<SourceLocation> opening = std::nullopt;
        int depth = 1;           // its levels, its own among them (makeExpr)
        Expr* next = nullptr;    // Release's: the next one waiting to be destroyed
    };

    // A braced list inside an initialiser list: `{1, 2}` in `float g[2][2] = {{1, 2}, {3, 4}};`, a row's. The list
    // keeps its values in order, braced or not (DeclStmt::list); a Brace says which of them it holds, `count` from
    // `first`, where its `{` is, and how deep (1 in the outer list, 2 in one of those). C's rules then place each
    // value in the array (ir/Memory.cpp, placeList).
    struct Brace
    {
        SourceLocation location;
        std::size_t first = 0;
        std::size_t count = 0;
        int depth = 1;
    };

    // An attribute's argument as written: a number ("-60", "1e3", "0x10"), or a string literal's characters, its
    // escapes resolved and adjacent literals joined, as C joins them ("dB" for `"dB"`).
    struct AttributeArg
    {
        std::string text;
        bool isString = false;
    };

    // `[[clang::nonblocking]]` after a function's parameters, `[[fminus::range(20, 20000)]]` after a parameter's name,
    // `[[ui::unit("dB")]]` after a field's: C23's attribute syntax, with clang's names for a function's. The tree keeps
    // an attribute as written; the code generator gives it its meaning (ir/Effects.cpp, ir/Modules.cpp). A field's or
    // a parameter's may take arguments, numbers and strings, and one FMinus has no meaning for is the host's
    // (fminus::Program::Attribute).
    struct Attribute
    {
        SourceLocation location;
        std::string name;                   // "clang::nonblocking", or a name without its namespace
        std::vector<AttributeArg> args;     // between its parentheses, in order
    };

    // `[const] float name = init;`: a variable of the enclosing block, from its declaration to the block's end. One per
    // declarator: `float a = 1, b;` is two, and `float *p, x;` a pointer and a float, as in C. Without an initialiser
    // the variable starts at 0, and a pointer at null (C leaves them indeterminate, and reading them undefined). An
    // array's initialiser is a list, `float c[4] = {1, 2};`, whose missing elements are 0, and a 2-D array's may brace
    // its rows, `float g[2][3] = {{1, 2}, {3}};`, as C's does; a module is initialised from another of its type, or
    // starts at 0.
    struct DeclStmt
    {
        bool isConst = false;      // the variable's: `const float x`, or `float* const p` (`const float* p` is not)
        Type type = Type::Float;   // an array's count is 0 here: `size` gives it (and a 2-D one's rowCount `rowSize`)
        std::string name;
        ExprPtr init;              // null without an initialiser
        bool isRestrict = false;   // `float* restrict p`: accepted, and changes nothing for a local
        bool hasList = false;      // `= {...}`
        std::vector<ExprPtr> list;   // its values, in order, braced or not
        ExprPtr size;              // an array's size as written; null for `[]`, which its list sizes
        ExprPtr rowSize = nullptr;          // a 2-D array's rows' size as written, `[16]` in `float g[4][16]`
        std::vector<Brace> braces = {};     // the braces inside the list, in the order their `{`s are
        std::vector<Attribute> attributes = {};   // C23's, after the name: a field's (Field), refused elsewhere
    };

    // `expr;`: evaluated for its effect (an assignment, a call).
    struct ExprStmt
    {
        ExprPtr expr;
    };

    struct ReturnStmt
    {
        ExprPtr value;   // null for `return;`, a void function's
    };

    // `{ ... }`: a nested scope. Its declarations end with it, and may shadow outer ones.
    struct BlockStmt
    {
        std::vector<Stmt> items;
    };

    // `;`
    struct EmptyStmt
    {
    };

    // `if (condition) thenBranch [else elseBranch]`. A float condition is `!= 0`, as in C. C2y's (N3356) declaration in
    // its head, `if (int n = count(); n > 0)`, is `init`, its names in scope from their declaration to the end of the
    // whole statement, the else branch included, and no further. Its third form, `if (json_doc doc = json_parse(...))`,
    // one declarator with an initialiser, is the second with the declared name for its condition, as C2y rewrites it
    // (N3580): `if (json_doc doc = json_parse(...); doc)`.
    struct IfStmt
    {
        ExprPtr condition;
        StmtPtr thenBranch;
        StmtPtr elseBranch;   // null without an else
        std::vector<Stmt> init;   // its head's declarations, in order, or none
    };

    struct WhileStmt
    {
        ExprPtr condition;
        StmtPtr body;
    };

    // `for (init; condition; step) body`. The init's declarations are scoped to the loop; a missing condition is
    // true, so the loop runs until a break or a return.
    struct ForStmt
    {
        std::vector<Stmt> init;   // declarations, an expression statement, or nothing
        ExprPtr condition;        // null when omitted
        ExprPtr step;             // null when omitted
        StmtPtr body;
    };

    struct BreakStmt
    {
    };

    struct ContinueStmt
    {
    };

    // `switch (value) body`: C's. The value is an int (a bool is one, as C promotes it), and the body, usually a
    // block, holds the labels the switch jumps to by the value: `case 1:` and `default:`, wherever they are in it (in
    // a block or a loop inside it too). From one label's statements, control falls into the next's; `break` leaves
    // the switch, and `continue` goes to the loop around it. Its head may declare, as an if's (IfStmt): `switch (int k
    // = next(); k)`, or `switch (int k = next())`.
    struct SwitchStmt
    {
        ExprPtr value;
        StmtPtr body;
        std::vector<Stmt> init;   // its head's declarations, in order, or none
    };

    // `case value:`, a label of the switch around it, whose value is an integer constant expression (C11 6.6p6:
    // integer constants, sizeof, and operators and casts of them). A label is a block item of its own, as in C23,
    // without a body: what follows it in its block follows it. Where a statement is expected, `case 1: s` labels s, its
    // body.
    struct CaseStmt
    {
        ExprPtr value;
        StmtPtr body;   // null for a block item
    };

    // `default:`, where the switch goes when no case has its value (without one, past the switch).
    struct DefaultStmt
    {
        StmtPtr body;   // null for a block item
    };

    // A constant of an enumeration: `B = 4`, whose value is an integer constant expression, or `C`, whose value is the
    // one before it plus 1 (the first one's 0).
    struct Enumerator
    {
        SourceLocation location;   // of its name
        std::string name;
        ExprPtr value;   // null without `= value`
    };

    // `enum Mode { SAW, SQUARE = 4, TRIANGLE };`: C's enumeration. Its constants are ints, names from just after each
    // one's definition on, in the scope it is declared in: a block's, or the file's for one at the top level or in a
    // module (a C struct's enumeration constants are the file's), seen by the functions and modules after it, and by
    // the module's methods. Its tag, if it has one, makes `enum Mode` a name of its enumerated type there: int, with
    // the enumeration's id (Type::enumerated). C23's fixed underlying type, `enum Mode : int { ... }` or `: bool`, is
    // `underlying`, whose range each constant's value must be in; C23 declares such a tag ahead of its constants,
    // `enum Mode : int;`, which the parser keeps (the tag's id is the enumeration's) and the tree does not.
    struct Enum
    {
        SourceLocation location;   // of its tag, or of `enum` without one
        std::string tag;           // empty for `enum { ... }`
        std::vector<Enumerator> enumerators;
        int id = 0;                       // its type's (Type::enumeration), from 1, one for each enumeration parsed
        bool fixed = false;               // `enum Mode : int`
        Type underlying = Type::Int;      // int, or a fixed type's: int or bool
        // One at the top level or in a module: how many of the program's functions and modules come before it, which
        // see none of its constants, and the module it is in.
        std::size_t position = 0;
        std::size_t modules = 0;
        const Module* module = nullptr;
    };

    // An enumeration declared in a block.
    struct EnumStmt
    {
        Enum enumeration;
    };

    // `parallel for (int i = first; i < end; ++i) body`: FMinus's, not C's. Its iterations run at once, spread over the
    // machine's cores, and all of them have finished when the loop ends. The fields are a ForStmt's; the code
    // generator (ir/Parallel.cpp) takes only that counting form (i <= end too, i++ and i += 1), with the bounds
    // computed once, before the first iteration.
    struct ParallelForStmt
    {
        std::vector<Stmt> init;
        ExprPtr condition;
        ExprPtr step;
        StmtPtr body;
    };

    // `parallel { a = f(x); b = g(y); }`: FMinus's too. Each statement of the block, a task, runs at once with the
    // others, and all of them have finished at the closing brace.
    struct ParallelBlockStmt
    {
        std::vector<Stmt> tasks;
    };

    // `defer statement;`, ISO/IEC TS 25755's (`_Defer`, which FMinus also spells `defer`): reaching it runs nothing;
    // its statement, the deferred block, runs when control leaves the block the defer is in: at its end, or by
    // return, break or continue, the defers of a block in the reverse of the order they were reached, the innermost
    // block's first. A return's value is computed, and converted, before any of them runs; nothing is captured, so the
    // deferred statement reads its variables when it runs. The statement is a block of its own, which may hold
    // another defer, and which no return, and no break or continue to outside it, may leave.
    struct DeferStmt
    {
        StmtPtr body;
    };

    // A route's parameter, `float value [[fminus::range(0, 1)]]`: an int a hole of its path fills (`{note}`), an int,
    // a float or a bool the query's field of its name fills, or the request itself, an http_request. A const variable
    // of the route's block.
    struct RouteParam
    {
        SourceLocation location;   // of its name
        std::string name;
        Type type = Type::Int;
        bool isConst = false;      // written so; every route parameter is const all the same
        std::vector<Attribute> attributes;   // fminus::range and fminus::default, as a module parameter's
    };

    // `route "POST /note/{note}" (int note [[fminus::range(0, 127)]]) { ... }`, a serve's: a route literal, whose
    // holes `{name}` are its parameters' (a %d to the library), its parameters, and a block of the function around the
    // serve, which every path through must leave by a reply.
    struct Route
    {
        SourceLocation location;               // of `route`
        StringExpr literal;                    // as written, its holes and all
        SourceLocation literalLocation;        // where it begins
        bool hasParams = false;                // a parameter list is written, `()` too
        std::vector<RouteParam> params;
        std::vector<Attribute> attributes;     // after the parameter list: the code generator's error
        std::vector<Stmt> body;
        SourceLocation closing;                // its block's closing brace
    };

    // `serve (server) { routes }` and `serve (server, timeout_ms) { routes }`: FMinus's, not C's. It takes each request
    // waiting for one of its routes, oldest first, and runs that route's block, until none waits; with a timeout it
    // first waits up to that long for one (it blocks, as http_accept does). Its routes' blocks are blocks of the
    // function it is in.
    struct ServeStmt
    {
        std::vector<ExprPtr> args;      // the server, and the timeout if written (the code generator checks how many)
        std::vector<Route> routes;
    };

    // `reply status;`, `reply status, more...;`: answers the route's request (as http_reply, http_reply_bytes,
    // http_reply_text, or a JSON literal) and leaves the route, as return leaves a function.
    struct ReplyStmt
    {
        std::vector<ExprPtr> args;
    };

    // `when (condition) statement`: FMinus's, not C's. It runs the statement when the condition is true and was false
    // the last time this `when` was reached (or it was never reached): `if (c && !was) statement; was = c;`, the
    // condition computed once and `was` stored before the statement runs, so leaving it (return, break, continue) does
    // not arm it again. `was` is the compiler's, a bool of the module's instance after its declared fields, one for
    // each `when`: so a `when` is a method's statement, refused where it would change its module at once from several
    // threads (a parallel region), and a rising edge each time round a loop (`for (...) when (gate[i] > 0.5f) ...`).
    struct WhenStmt
    {
        ExprPtr condition;
        StmtPtr body;
    };

    // `within (milliseconds) { ... }`: FMinus's, not C's, a deadline scope for the web client's requests. The
    // milliseconds (an int, computed once where the block begins; negative: no deadline of its own) bound the block:
    // where it ends, every request the thread running it started in it, in the block or in a function it called, has
    // ended, those still pending at the deadline cancelled (HTTP_TIMEOUT); and the deadline bounds every wait in it
    // (http_wait, http_accept, a serve with a timeout). Leaving it by return, break, continue or a reply does the same
    // first, as its end does. Its body is a block, braces required.
    struct WithinStmt
    {
        ExprPtr timeout;
        StmtPtr body;   // a BlockStmt
    };

    struct Stmt
    {
        using Node = std::variant<DeclStmt, ExprStmt, ReturnStmt, BlockStmt, EmptyStmt, IfStmt, WhileStmt, ForStmt,
                                  BreakStmt, ContinueStmt, SwitchStmt, CaseStmt, DefaultStmt, EnumStmt, ParallelForStmt,
                                  ParallelBlockStmt, DeferStmt, ServeStmt, ReplyStmt, WhenStmt, WithinStmt>;

        Stmt() = default;
        Stmt(SourceLocation location, Node node);   // throws TooDeep

        SourceLocation location;
        Node node;
        int depth = 1;           // its levels of statements, its own among them
        int loops = 0;           // how many loops deep the loops in it nest, itself among them
        Stmt* next = nullptr;    // Release's
    };

    inline StmtPtr own(Stmt stmt)
    {
        return StmtPtr(new Stmt(std::move(stmt)));
    }

    // A parameter is a variable of the function's outermost block, as in C: assignable unless const. A prototype may
    // leave its name out (empty). A restrict pointer is C99's promise that, while the function runs, what it reaches
    // is reached through no other pointer, so the optimiser may keep it in registers and vectorise across it (LLVM's
    // noalias).
    struct Param
    {
        SourceLocation location;
        std::string name;
        Type type = Type::Float;
        bool isConst = false;      // the parameter's own, as DeclStmt's
        bool isRestrict = false;
        ExprPtr size;              // `float x[N]`'s N, which C checks and then ignores: x is a float*
    };

    // A definition, or a prototype (`float f(float x);`, no body). As in C, a prototype declares a function defined
    // later or elsewhere: one with no definition in the program is external, resolved when the code is linked (the
    // JIT looks in the process, so `float atanf(float x);` calls libm's).
    // A method is a function too: named `OnePole::tick`, with `module` set, and a first parameter the parser adds,
    // `this`, a pointer to the module (what C++ passes, and what a C++ host passes when it calls the method).
    struct Function
    {
        SourceLocation location;   // of its name
        std::string name;
        std::vector<Param> params;
        Type returnType = Type::Float;
        std::vector<Stmt> body;   // the outermost block's items: the same scope as the parameters
        bool isDefinition = true;
        std::vector<Attribute> attributes;
        const Module* module = nullptr;   // a method's
    };

    // A field of a module: a name and its type. It starts at 0, wherever the module is; a field cannot have an
    // initialiser or be const (the code generator says so), since nothing would run either.
    //
    // A parameter (`param float cutoff;`) is a field the host sets: its methods read it as `cutoff[i]`, its value at
    // sample i of the call. How it gets there is the host's choice when it compiles the program (ir::Options): a
    // stream (a buffer of samples, set before each call), a knob (one value, which may change between any two calls,
    // read once a call), or frozen (a constant, compiled in). Its attributes give the host a range and a default.
    // Any field may carry attributes for the host, a range, a unit or a label (Program::Module::Field::attributes).
    struct Field
    {
        SourceLocation location;
        std::string name;
        Type type = Type::Float;   // an array's count is 0 here: `size` gives it
        bool isConst = false;
        bool hasInitializer = false;
        bool isParam = false;
        std::vector<Attribute> attributes;   // after its name: `float level [[ui::unit("dB")]];`
        ExprPtr size;                        // an array's size as written, as DeclStmt's
        std::size_t enums = 0;               // how many of the module's enumerations come before it, which it sees
        ExprPtr rowSize = nullptr;           // a 2-D array's rows' size as written, as DeclStmt's
    };

    // `module OnePole { float y; float k; void init(float cutoff, float rate) { ... } float tick(float x) { ... } };`:
    // FMinus's class, C++'s struct with member functions. Its fields are laid out as a C struct's (the C++ host's
    // layout, too); its methods are Functions of the program, `OnePole::init` and `OnePole::tick`, which see the
    // fields by name (through `this`). Nothing runs when one is made: its fields start at 0, and a method such as
    // init sets them. The name is a type from the declaration on, as in C, so a module uses only modules declared
    // before it (and pointers to itself).
    struct Module
    {
        SourceLocation location;
        std::string name;
        std::vector<Field> fields;
        std::vector<std::string> methods;   // their names inside the module: tick for OnePole::tick
        std::size_t position = 0;           // how many of the program's functions come before it, for dump()
    };

    // `const float table[ROWS * COLS] = {...};` at the top level: a constant of the program, as a C file's const
    // object is, which every function and method declared after it reads (an #included file's, after the #include).
    // Its initialiser is constants: a number, an enumeration constant, sizeof, another top-level constant scalar, hash
    // or randf of them, and operators, casts and ?: on those, which the code generator works out once. An array's
    // missing elements are 0. FMinus has no variables at the top level: one that is not const is the code generator's
    // error.
    struct Constant
    {
        SourceLocation location;   // of its name
        DeclStmt declaration;
        // How many of the program's functions, modules and enumerations (the modules' too) come before it, which see
        // none of it.
        std::size_t position = 0;
        std::size_t modules = 0;
        std::size_t enums = 0;
    };

    // The modules are kept by pointer, which a Type holds: they stay where they are while the program is built.
    struct Program
    {
        std::vector<Function> functions;   // with the modules' methods, in source order
        std::vector<std::unique_ptr<Module>> modules;
        std::vector<Enum> enums;           // the top level's and the modules', in source order
        std::vector<Constant> constants;   // the top level's, in source order
    };

    // `expr` with its depth worked out from its parts'. Throws TooDeep.
    ExprPtr measured(ExprPtr expr);

    template <typename Node>
    ExprPtr makeExpr(SourceLocation location, Node node)
    {
        return measured(ExprPtr(new Expr{location, std::move(node)}));
    }

    // The type's name, as clang writes it in its messages: `float`, `poly float`, `const float *`.
    std::string typeName(Type type);

    // An attribute's argument as a number, as C writes one: an integer (0x1F, 010, 12, -3) or a floating constant
    // (1e3, 0.5f). Nothing for anything else, an integer too large for any of C's integer types among it.
    std::optional<double> attributeNumber(std::string spelling);

    // An attribute's argument as a number: nothing for a string, even "12".
    inline std::optional<double> attributeNumber(const AttributeArg& arg)
    {
        return arg.isString ? std::nullopt : attributeNumber(arg.text);
    }

    // Whether an attribute is one FMinus ignores, as clang ignores one it does not know: a name without a namespace
    // that is none of C23's standard attributes (deprecated, fallthrough, maybe_unused, nodiscard, noreturn,
    // reproducible and unsequenced, each also written __name__). C keeps the names without a namespace for its
    // standard, so none is a host's: the code generator warns of one, clang's -Wunknown-attributes, and the host never
    // sees it (fminus::Program::Attribute).
    bool isIgnoredAttribute(std::string_view name);

    // The tree as s-expressions, one function after another, for `fminus --emit ast` and tests:
    //     (function float gain ((float x) (const float g))
    //       (decl float y (* x g))
    //       (*= y 2)
    //       (return y))
    // A module, an enumeration and a constant at the top level are where they are among the functions:
    //     (enum Mode (SAW) (SQUARE 4))
    //     (decl const float[(* ROWS COLS)] table {1 2})
    std::string dump(const Program& program);
} // namespace fminus::ast
