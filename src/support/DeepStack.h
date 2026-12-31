// src/support/DeepStack.h: the stack the compiler works on. The code generator, dump(), LLVM's passes and its
// instruction selection walk a program by recursion: a few hundred bytes to two kilobytes of stack for each level of
// its syntax tree (a sum of a thousand terms is a thousand levels deep), and up to half a kilobyte for each step of a
// chain of values, however flat the source that computes it (`y = y * 3 + n;` a thousand times over). The thread that
// compiles is the host's, whose stack may be 512 KB (a thread of macOS's but its first) or 1 MB (Windows' first), and a
// stack overrun is no error a compiler can report: it ends the process. So what recurses runs on a thread made for it,
// whose stack is kDeepStackBytes, while the caller waits:
//
//     std::unique_ptr<llvm::Module> module = onDeepStack([&] { return lowerOn(program); });
//
// ir::lower(), ast::dump(), optimiseModule(), aot::emitFile() and the JIT's code generation each do it themselves, so
// their callers need not know. The parser does not recurse (Bison's stack is on the heap, and a tree is destroyed
// without recursion: frontend/Ast.h), so it runs on the caller's thread, and with it every #include resolver of a
// host's.
//
// What bounds the recursion: a syntax tree is at most ast::kMaxDepth levels deep (frontend/Ast.h), which take less than
// a quarter of the stack; and a function with a chain of values longer than opt::kMostSteps, which would take an eighth
// of it, is not optimised, nor asked how often its loops run (opt/LongChains.h). docs/architecture.md, "How deep a
// program may be", has the measurements.
//
// No LLVM here: llvm::thread takes a stack size too, but ends the process when it cannot start a thread.
#pragma once

#include <cstddef>
#include <optional>
#include <type_traits>
#include <utility>

namespace fminus
{
    // Address space, of which a compile touches what it uses: 50 KB or so for a program of ordinary depth.
    inline constexpr std::size_t kDeepStackBytes = std::size_t{256} << 20;

    namespace detail
    {
        void runOnDeepStack(void (*work)(void*), void* context);
    }

    // Calls `work` on a thread of its own with that stack, and returns what it returned once it has; an exception it
    // threw is thrown again here. The thread has what the caller's has of its own and a compile could tell apart: the
    // floating-point mode (rounding, flush-to-zero: LLVM folds constants in it), the locale, and the priority (macOS's
    // quality of service). The caller waits, so `work` may use its locals and whatever it holds; it must not take a
    // lock the caller has. Called from inside `work`, it calls its own where it is. In a process whose address space
    // is limited (ulimit -v, on Linux) the stack is smaller, a quarter of what is left at most. When the system has no
    // thread to give, or too little is left, `work` runs on the caller's, as deep as that one goes. Never on an audio
    // thread, like everything that compiles.
    template <typename Work>
    std::invoke_result_t<Work&> onDeepStack(Work work)
    {
        using Result = std::invoke_result_t<Work&>;
        if constexpr (std::is_void_v<Result>)
            detail::runOnDeepStack([](void* context) { (*static_cast<Work*>(context))(); }, &work);
        else
        {
            struct Call
            {
                Work& work;
                std::optional<Result> result = std::nullopt;
            } call{work};
            detail::runOnDeepStack(
                [](void* context) {
                    auto& on = *static_cast<Call*>(context);
                    on.result.emplace(on.work());
                },
                &call);
            return std::move(*call.result);
        }
    }
} // namespace fminus
