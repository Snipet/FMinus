// src/opt/LongChains.h: keeps LLVM's recursion within the compiler's stack (support/DeepStack.h) on a function that
// works out one value from the last a hundred thousand times over, however flat its source. LLVM follows such a chain
// by recursion, up to half a kilobyte of stack a step, and sets it no end: InstCombine asks of an index whether all it
// is computed from could be in 64 bits, JumpThreading what each of a chain of conditions is worth in the block before,
// Reassociate negates a sum of sums; before instruction selection, CodeGenPrepare moves a sign extension up a chain,
// and loop strength reduction asks ScalarEvolution for a loop's whole one. Dead store elimination goes down a chain of
// blocks, each run only after the one before (a row of ifs). The text need not be long: 28500 calls of a function of
// 60 operations, each inlined, are 1.7 million steps in 285 KB, and InstCombine comes to them within seconds.
//
// A syntax tree's depth has a limit where it is parsed (ast::kMaxDepth), but a chain is known only in the optimiser,
// once SROA has made values of the variables and the inliner has brought the callees in; and it is no error, as such a
// program works. So a function with a chain past kMostSteps is left as it is from there on, as clang leaves one marked
// optnone, and its module's code is what -O0 generates, whose passes follow no chain. It computes the same, more
// slowly, and compiles in seconds where LLVM's time grew with the square of the chain.
//
// But -O0's code keeps each value that a later block or a call finds alive in a place of its own on the stack, where
// the optimised code shares a few: a chain through 13200 inlined calls of a function of five ifs, 185 KB of text, had a
// frame of 516 KB, and calling it ended a process whose threads have 512 KB. So a module of such code compiles only if
// no function's frame is larger than kMostFrame beside its arrays (PlainCode), and is refused in words otherwise.
#pragma once

#include <llvm/IR/DiagnosticHandler.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Target/TargetOptions.h>

#include <cstdint>
#include <memory>
#include <string>

namespace llvm
{
    class Function;
    class LLVMContext;
    class Module;
    class PassInstrumentationCallbacks;
    class TargetMachine;
} // namespace llvm

namespace fminus::opt
{
    // The longest chain LLVM is given. At half a kilobyte a step it takes 32 MB, half of the smaller stack that
    // onDeepStack may have to do with; and LLVM takes tens of seconds over it.
    inline constexpr unsigned kMostSteps = 65536;

    // The most stack, in bytes, that a function's code may take beside its arrays in a module with a function left
    // alone: an eighth of the 512 KB that a thread of macOS's has, which may be a host's audio thread.
    inline constexpr std::uint64_t kMostFrame = std::uint64_t{64} << 10;

    // Has the pipeline whose PassBuilder is made with `callbacks` leave functions with longer chains alone, and mark
    // them (optnone, and "fminus-long-chain", which tells them from a function that came optnone, in LLVM IR written by
    // hand: its passes run as before). It counts before each run of InstCombine and of JumpThreading, the first to
    // recurse after anything that makes a chain longer, and only in a function of more than kMostSteps instructions or
    // blocks, so it costs any other nothing. A loop's chain counts once, from its phi to its end.
    void leaveLongChains(llvm::PassInstrumentationCallbacks& callbacks);

    // Whether `function` was left alone so: ScalarEvolution, which recurses, is not to be asked of it either.
    bool leftAlone(const llvm::Function& function);

    // Whether `module` has a function left alone, and so is given -O0's machine code (PlainCode).
    bool hasPlainCode(const llvm::Module& module);

    // The largest frame, in bytes, that `function`'s code may have in a module that hasPlainCode(): kMostFrame and what
    // its arrays take.
    std::uint64_t mostFrame(const llvm::Function& function);

    // The error of a module whose code would take too much stack (mostFrame), in words.
    class TooMuchStack final : public llvm::ErrorInfo<TooMuchStack, llvm::StringError>
    {
    public:
        using ErrorInfo::ErrorInfo;
        static char ID;
    };

    // While it lives, `machine` generates code at -O0 if `module` hasPlainCode() (optnone does not keep the code
    // generator from every analysis that recurses, and at a higher level its time grows with the square of a block's
    // length), and each function's frame is measured as its code is made.
    class PlainCode
    {
    public:
        PlainCode(llvm::Module& module, llvm::TargetMachine& machine);
        ~PlainCode();

        PlainCode(const PlainCode&) = delete;
        PlainCode& operator=(const PlainCode&) = delete;

        // Once the module's code is made: a TooMuchStack if a function of it, the first, has too large a frame, and the
        // code is not to be used.
        llvm::Error error() const;

    private:
        class Frames;

        llvm::LLVMContext& context_;
        llvm::TargetMachine& machine_;
        llvm::CodeGenOptLevel level_;
        llvm::TargetOptions options_;
        Frames* frames_ = nullptr;   // the context's diagnostic handler meanwhile, in the place of before_
        std::unique_ptr<llvm::DiagnosticHandler> before_;
        std::string left_;           // the first function left alone
    };
} // namespace fminus::opt
