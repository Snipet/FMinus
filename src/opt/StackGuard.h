// src/opt/StackGuard.h: the stack guard, the loop budget's other half (opt/LoopBudget.h). The budget stops a loop that
// never ends; a recursion that never ends, charged one a call, would run out of its thread's stack long before the
// budget, and so would a function whose local arrays are larger than what the stack has left: either ends the host. In
// a module compiled with the budget, a call that would run out of stack is stopped before it does, as one that spent
// its budget is: `stopped` is set, to kStoppedByStack, and every function of the program returns early
// (runtime/Runtime.h, fminus_rt_loop_budget_state).
//
// The guard is part of the loop budget's pass, which hands it the call graph it has made: it says which functions are
// to be guarded, before the pass works out which may stop, and adds its check to each when the pass has made its own
// changes. A module with no such function is what the loop budget alone makes of it.
#pragma once

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLFunctionalExtras.h>

#include <cstdint>

namespace llvm
{
    class Function;
    class GlobalVariable;
} // namespace llvm

namespace fminus::opt
{
    // What follows a function's name in that of its body, when the check is a function of its own around it: "f.stack".
    inline constexpr const char* kStackBodySuffix = ".stack";

    class StackGuard
    {
    public:
        // Works out how much stack each of `functions`, of one module, may use, as the code generator will place its
        // locals and spill its values: as at -O0 when it is not `optimised`, and at any level when a function of the
        // module was too long for the optimiser (opt/LongChains.h). `calls` gives the functions one's calls run, with
        // repeats, and `recursive` whether one can call itself again. A function that is not among them (the host's
        // own, or one an earlier run of the pass has changed, which checks for itself) takes nothing.
        StackGuard(llvm::ArrayRef<llvm::Function*> functions, bool optimised,
                   llvm::function_ref<llvm::ArrayRef<llvm::Function*>(llvm::Function&)> calls,
                   llvm::function_ref<bool(llvm::Function&)> recursive);

        // Whether `function` is to be guarded: it can call itself again, or its frame and those of the functions it
        // calls may take more than any thread is sure to have (kUnguarded, StackGuard.cpp).
        bool guards(const llvm::Function& function) const;

        // Adds the check to a function that guards(), once the loop budget has made its changes. `budget` is the
        // program's (loopBudgetGlobal).
        void add(llvm::Function& function, llvm::GlobalVariable& budget) const;

    private:
        struct Use
        {
            std::uint64_t frame = 0;   // the function's own locals
            std::uint64_t below = 0;   // the most its calls take before a function that checks for itself has checked
            bool guarded = false;
            bool visited = false;
        };

        // What a call of `function` takes before it has checked: all that it may use, or a guarded one's frame, which
        // its own prologue makes; a large frame waits for its check (add).
        std::uint64_t unchecked(const llvm::Function& function) const;

        llvm::DenseMap<const llvm::Function*, Use> uses_;
    };
} // namespace fminus::opt
