// src/opt/LongChains.cpp
#include "opt/LongChains.h"

#include "opt/StackGuard.h"   // kStackBodySuffix

#include <llvm/ADT/Any.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassInstrumentation.h>
#include <llvm/Target/TargetMachine.h>

#include <algorithm>
#include <format>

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

    char TooMuchStack::ID = 0;

    // Of the arrays an inlined callee or a knob's copy brought, whose lifetimes are marked, the optimised code needs
    // one at a time, more or less, so only the largest counts: -O0's code gives each a place of its own, which is the
    // size that kMostFrame is there for.
    std::uint64_t mostFrame(const llvm::Function& function)
    {
        std::uint64_t always = 0;
        std::uint64_t marked = 0;
        for (const llvm::Instruction& instruction : function.getEntryBlock())
        {
            const auto* array = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
            if (array == nullptr)
                continue;
            const auto size = array->getAllocationSize(function.getDataLayout());
            if (!size || size->isScalable())
                continue;
            if (llvm::any_of(array->users(), [](const llvm::User* user) {
                    const auto* use = llvm::dyn_cast<llvm::Instruction>(user);
                    return use != nullptr && use->isLifetimeStartOrEnd();
                }))
                marked = std::max<std::uint64_t>(marked, size->getFixedValue());
            else
                always += size->getFixedValue();
        }
        return kMostFrame + always + marked;
    }

    // Takes the code generator's word of each frame larger than its function's "warn-stack-size", and hands anything
    // else on.
    class PlainCode::Frames final : public llvm::DiagnosticHandler
    {
    public:
        explicit Frames(llvm::DiagnosticHandler* before) : before_(before) {}

        bool handleDiagnostics(const llvm::DiagnosticInfo& info) override
        {
            const auto* frame = llvm::dyn_cast<llvm::DiagnosticInfoStackSize>(&info);
            if (frame == nullptr)
                return before_ != nullptr && before_->handleDiagnostics(info);
            if (bytes == 0)
            {
                llvm::StringRef name = frame->getFunction().getName();
                name.consume_back(kStackBodySuffix);   // a body the stack guard made apart is its function's
                function = name.str();
                bytes = frame->getStackSize();
            }
            return true;
        }

        std::string function;      // the first with too large a frame,
        std::uint64_t bytes = 0;   // and the frame

    private:
        llvm::DiagnosticHandler* before_;
    };

    PlainCode::PlainCode(llvm::Module& module, llvm::TargetMachine& machine)
        : context_(module.getContext()), machine_(machine), level_(machine.getOptLevel()), options_(machine.Options)
    {
        const auto left = llvm::find_if(module, leftAlone);
        if (left == module.end())
            return;
        left_ = left->getName().str();
        machine.setOptLevel(llvm::CodeGenOptLevel::None);
        for (llvm::Function& function : module)
        {
            if (!function.isDeclaration())
                function.addFnAttr("warn-stack-size", std::to_string(mostFrame(function)));
        }
        before_ = context_.getDiagnosticHandler();
        auto frames = std::make_unique<Frames>(before_.get());
        frames_ = frames.get();
        context_.setDiagnosticHandler(std::move(frames));
    }

    PlainCode::~PlainCode()
    {
        if (frames_ != nullptr)
            context_.setDiagnosticHandler(std::move(before_));
        machine_.setOptLevel(level_);
        machine_.Options = options_;   // -O0 chose its instruction selector there
    }

    llvm::Error PlainCode::error() const
    {
        if (frames_ == nullptr || frames_->bytes == 0)
            return llvm::Error::success();
        return llvm::make_error<TooMuchStack>(
            std::format("'{}' needs {} KB of stack: the program is not optimised, as '{}' has a chain of more than {} "
                        "steps, each from the one before",
                        frames_->function, (frames_->bytes + 1023) / 1024, left_, kMostSteps),
            llvm::inconvertibleErrorCode());
    }
} // namespace fminus::opt
