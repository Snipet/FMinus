// src/opt/LongChains.cpp
#include "opt/LongChains.h"

#include <llvm/ADT/Any.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassInstrumentation.h>
#include <llvm/Target/TargetMachine.h>

#include <algorithm>

namespace fminus::opt
{
    namespace
    {
        // The mark of a function left alone.
        constexpr const char* kLeft = "fminus-long-chain";

        // Whether `function` has a value computed in more than kMostSteps steps, each from the one before.
        bool hasLongChain(const llvm::Function& function)
        {
            llvm::DenseMap<const llvm::Instruction*, unsigned> steps;   // to each value; none for one computed in 0
            for (const llvm::BasicBlock* block : llvm::ReversePostOrderTraversal(&function))
                for (const llvm::Instruction& instruction : *block)
                {
                    unsigned most = 0;
                    for (const llvm::Value* operand : instruction.operands())
                        if (const auto* from = llvm::dyn_cast<llvm::Instruction>(operand))
                            most = std::max(most, steps.lookup(from) + 1);
                    if (most > kMostSteps)
                        return true;
                    if (most > 0)
                        steps[&instruction] = most;
                }
            return false;
        }

        // Whether a block of `function` runs only after more than kMostSteps others, one after the other.
        bool hasLongRow(llvm::Function& function)
        {
            const llvm::DominatorTree tree(function);
            return llvm::any_of(function, [&](llvm::BasicBlock& block) {
                const auto* node = tree.getNode(&block);
                return node != nullptr && node->getLevel() > kMostSteps;
            });
        }

        bool isTooDeep(llvm::Function& function)
        {
            return (function.getInstructionCount() > kMostSteps && hasLongChain(function))
                   || (function.size() > kMostSteps && hasLongRow(function));
        }
    } // namespace

    void leaveLongChains(llvm::PassInstrumentationCallbacks& callbacks)
    {
        callbacks.registerShouldRunOptionalPassCallback([](llvm::StringRef pass, llvm::Any unit) {
            llvm::Function* function = nullptr;   // the pipeline's own, which LLVM hands over as const
            if (const auto* one = llvm::any_cast<const llvm::Function*>(&unit))
                function = const_cast<llvm::Function*>(*one);
            else if (const auto* loop = llvm::any_cast<const llvm::Loop*>(&unit))
                function = (*loop)->getHeader()->getParent();
            if (function == nullptr)
                return true;   // a pass over the module or the call graph
            if (leftAlone(*function))
                return false;
            if ((pass != "InstCombinePass" && pass != "JumpThreadingPass") || !isTooDeep(*function))
                return true;
            function->addFnAttr(kLeft);
            // optnone needs noinline, and LLVM's verifier takes one or the other beside none of these, which IR written
            // by hand may have.
            for (const llvm::Attribute::AttrKind other :
                 {llvm::Attribute::AlwaysInline, llvm::Attribute::OptimizeForSize, llvm::Attribute::MinSize,
                  llvm::Attribute::OptimizeForDebugging})
                function->removeFnAttr(other);
            function->addFnAttr(llvm::Attribute::NoInline);
            function->addFnAttr(llvm::Attribute::OptimizeNone);
            return false;
        });
    }

    bool leftAlone(const llvm::Function& function)
    {
        return function.hasFnAttribute(kLeft);
    }

    bool hasPlainCode(const llvm::Module& module)
    {
        return llvm::any_of(module, leftAlone);
    }

    PlainCode::PlainCode(const llvm::Module& module, llvm::TargetMachine& machine)
        : machine_(machine), level_(machine.getOptLevel()), options_(machine.Options)
    {
        if (hasPlainCode(module))
            machine.setOptLevel(llvm::CodeGenOptLevel::None);
    }

    PlainCode::~PlainCode()
    {
        machine_.setOptLevel(level_);
        machine_.Options = options_;   // -O0 chose its instruction selector there
    }
} // namespace fminus::opt
