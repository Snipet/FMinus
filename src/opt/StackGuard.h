// src/opt/StackGuard.h: the stack guard, the loop budget's other half (opt/LoopBudget.h). The budget stops a loop that
// never ends; a recursion that never ends, charged one a call, would run out of its thread's stack long before the
// budget, and so would a function whose local arrays are larger than what the stack has left: either ends the host. In
// a module compiled with the budget, a call that would run out of stack is stopped before it does, as one that spent
// its budget is: `stopped` is set, to kStoppedByStack, and every function of the program returns early
// (runtime/Runtime.h, fminus_rt_loop_budget_state).
//
// The guard is part of the loop budget's pass, which hands it one function after another: each with the pass's own
// changes in it, which put more in an unoptimised frame, and after those that it calls, since what they take must be
// known. It says of each whether it is to be guarded, as a guarded one may stop, which the pass must know when it comes
// to those that call it. The checks go in last. A module with no such function is what the loop budget alone makes of
// it.
#pragma once

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/DenseMap.h>

#include <cstdint>

namespace llvm
{
    class Function;
    class GlobalVariable;
    class Module;
    class TargetMachine;
} // namespace llvm

namespace fminus::opt
{
    // What follows a function's name in that of its body, when the check is a function of its own around it: "f.stack".
    inline constexpr const char* kStackBodySuffix = ".stack";

    class StackGuard
    {
    public:
        // For the functions of `module`, whose code is `machine`'s, made as at -O0 when it is not `optimised`, and at
        // any level when a function of the module was too long for the optimiser (opt/LongChains.h).
        StackGuard(const llvm::Module& module, const llvm::TargetMachine& machine, bool optimised);

        // Counts how much stack `function`, with the loop budget's changes in it, may use: its frame, as the code
        // generator will place its locals and spill its values, and the most that one of `calls` takes, the functions
        // its calls run. Those are counted before it, but for those that can call it back; one that is not counted at
        // all (the host's own, or one an earlier run of the pass has changed, which checks for itself) takes nothing.
        void count(const llvm::Function& function, llvm::ArrayRef<llvm::Function*> calls, bool recursive);

        // Whether `function`, which has been counted, is to be guarded: it is `recursive`, can call itself again, or
        // its frame and those of the functions it calls may take more than any thread is sure to have (kUnguarded,
        // StackGuard.cpp).
        bool guards(const llvm::Function& function) const;

        // Adds the check to a function that guards(), when every function has been counted. `budget` is the program's
        // (loopBudgetGlobal).
        void add(llvm::Function& function, llvm::ArrayRef<llvm::Function*> calls, llvm::GlobalVariable& budget) const;

    private:
        struct Use
        {
            std::uint64_t frame = 0;       // what the function's own code takes
            std::uint64_t unchecked = 0;   // what a call of it takes before a function has checked: all that it may
                                           // use, or a guarded one's frame, which its own prologue makes; a large
                                           // frame waits for its check (add)
            bool guarded = false;
        };

        // The most that one of `calls` takes before it, or a function that it calls, has checked.
        std::uint64_t below(llvm::ArrayRef<llvm::Function*> calls) const;

        const llvm::TargetMachine& machine_;
        bool plain_;       // whether a function of the module was left alone,
        bool optimised_;   // and whether the code generator optimises the module
        llvm::DenseMap<const llvm::Function*, Use> uses_;
    };
} // namespace fminus::opt
