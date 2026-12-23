// src/opt/StackGuard.cpp: the stack guard (StackGuard.h).
//
// Which functions. A function's frame is about its locals: its static allocas after the optimiser has inlined what it
// inlines, sharing what the code generator will let them share, and at -O0 what it spills (frameOf). What a call of it
// may use is that and the most that one of its own calls may, down the call graph. Up to kUnguarded, 128 KB, that is
// not checked: an audio thread has 512 KB on macOS, 1 MB on Windows and 8 MB on Linux, and a program that neither
// recurses nor keeps so much in local arrays, which is nearly every one, pays nothing. A function that may use more
// checks, and so does each function that can call itself again, whose use has no bound. A check covers the function's
// calls down to the next that checks for itself, so between two checks no more than kUnguarded goes unseen.
//
// The check. Where the function starts, before anything else in it (the budget's count too):
//
//   entry:
//     %stack = call ptr @llvm.stacksave.p0()          ; the stack pointer: the frame is already above it
//     %0 = ptrtoint ptr %stack to i64
//     %stack.deepest = sub i64 %0, 304                ; `below`: what its calls take before they check
//     %stack.window = load atomic i64, ptr getelementptr inbounds ({ i64, i32, i64 }, ptr @fminus_rt_loop_budget,
//                                                                  i32 0, i32 2) monotonic, align 8
//     %1 = sub i64 %stack.deepest, %stack.window
//     %stack.known = icmp ult i64 %1, 131072
//     br i1 %stack.known, label %stack.entered, label %stack.ask, !prof !likely
//   stack.ask:
//     %stack.left = call i32 @fminus_rt_stack_left(ptr getelementptr (...), i64 %stack.deepest)
//     %2 = icmp ne i32 %stack.left, 0
//     br i1 %2, label %stack.entered, label %stack.stop, !prof !likely
//   stack.stop:                                       ; as budget.stop, with 2 in `stopped`
//     store atomic i64 -1, ptr @fminus_rt_loop_budget monotonic, align 8
//     store atomic i32 2, ptr getelementptr (...) monotonic, align 4
//     ret float 0.000000e+00
//
// The window is one word of the program's, `stack`: the lowest address of kStackWindow bytes that a stack is known to
// have, which the host set just below its own frame (Linux) or the runtime when it last answered (runtime/Stack.cpp,
// which knows where the thread's stack ends). An address inside it needs no question, so a recursion pays a load, two
// subtractions and a compare, and asks once every 64 KB on its way down.
//
// One word serves every thread that runs the program, with no lock and nothing per thread for the code to find. Stacks
// do not overlap, so an address of one thread's never falls in a window of another's: the thread finds itself outside
// and asks, and then the window is its own. The window only ever saves a question; what stops a call is the runtime's
// answer, about the thread that asked. On Linux, where a host's thread should not ask, a parallel region's other
// threads leave the window to its caller and ask at every check. Two of the host's threads that run one program at once
// take it from each other, and ask more often, which costs time and never an answer. (A window left by a thread that
// has ended may cover the end of a later thread's stack in the same place: that recursion is then not stopped, as none
// is without the guard. A host that sets the budget before each call sets the window too.)
//
// A large frame. A function's prologue makes its frame before the function's first instruction, and on Windows touches
// every page of it as it does (__chkstk), so a check inside would come too late. A frame of more than kInPlace is made
// apart: the body becomes a function of its own, `f.stack`, never inlined, and `f` what checks, for the body's frame
// too, and then calls it. A smaller one is counted by whoever calls the function (`unchecked`).
#include "opt/StackGuard.h"

#include "opt/EarlyReturn.h"
#include "opt/LongChains.h"
#include "opt/LoopBudget.h"
#include "runtime/Runtime.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/StackLifetime.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/ModRef.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace fminus::opt
{
    namespace
    {
        // The most a call may use without a check (the top of this file).
        constexpr std::uint64_t kUnguarded = 128 * 1024;

        // The largest frame a function makes before its own check.
        constexpr std::uint64_t kInPlace = 16 * 1024;

        // What a frame takes beside its locals: the return address, the registers it saves and spills. A guess, for a
        // long chain of calls whose frames hold little else; what a frame spills beyond it (up to some tens of KB,
        // where many wide vectors are live at once) comes out of what the runtime keeps free (runtime/Stack.cpp,
        // kKept).
        constexpr std::uint64_t kPerFrame = 256;

        // Whether an unoptimised function has its values in its frame, not in registers, across `instruction`: a call,
        // or an intrinsic's that may become one; a float's remainder, a call of fmodf; and on x86-64 a choice between
        // two floats, vectors or bools, which the code generator branches around, and a division of ints, which wants
        // registers of its own.
        bool emptiesRegisters(const llvm::Instruction& instruction)
        {
            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
            {
                switch (call->getIntrinsicID())
                {
                case llvm::Intrinsic::fabs:
                case llvm::Intrinsic::sqrt:
                case llvm::Intrinsic::minnum:
                case llvm::Intrinsic::maxnum:
                case llvm::Intrinsic::smin:
                case llvm::Intrinsic::smax:
                case llvm::Intrinsic::umin:
                case llvm::Intrinsic::umax:
                    return false;   // an instruction, on every machine
                default:
                    return true;
                }
            }
            if (llvm::isa<llvm::SelectInst>(instruction))
                return !instruction.getType()->isIntOrPtrTy() || instruction.getType()->isIntegerTy(1);
            return instruction.getOpcode() == llvm::Instruction::FRem || instruction.isIntDivRem();
        }

        // What an unoptimised function spills. At -O0 the code generator gives each value that is live across a call,
        // or used in another block, a place of its own in the frame, which it shares with no other, and a phi one that
        // the blocks before it write; and once a block holds more values than there are registers, nearly every one it
        // makes has a place too. A poly float's is 16 to 256 bytes, so a few hundred statements of them make a frame
        // far larger than the locals' (`v = v * 0.5f + sinf(v) * w` has three across its sine); and a scalar's, 4 or 8
        // bytes, or a whole register's 16 for a float's, come to as much in a function as long as those that are left
        // unoptimised at every level (opt/LongChains.h). Around a vector's remainder the lanes move one at a time, in
        // about nine times its size. (An optimised function's values share places, and few are ever spilled.)
        std::uint64_t spillsOf(const llvm::Function& function)
        {
            constexpr unsigned kRegisters = 12;   // x86-64 has 15 for ints and 16 for floats
            struct Place
            {
                unsigned at;        // the instruction's number
                unsigned used;      // the stretch of code, of one block and with nothing in it that empties the
                unsigned defined;   // registers, that its operands are used in, and its value defined
            };
            llvm::DenseMap<const llvm::Instruction*, Place> places;
            unsigned stretch = 0;
            for (const llvm::BasicBlock& block : function)
            {
                ++stretch;
                for (const llvm::Instruction& instruction : block)
                {
                    const unsigned used = stretch;
                    if (emptiesRegisters(instruction))
                        ++stretch;
                    places.try_emplace(&instruction, Place{static_cast<unsigned>(places.size()), used, stretch});
                }
            }

            const llvm::DataLayout& layout = function.getParent()->getDataLayout();
            std::uint64_t bytes = 0;
            unsigned held = 0;                               // how many values are in registers
            std::vector<unsigned> lastUses(places.size());   // and how many each instruction is the last to use
            for (const llvm::Instruction& instruction : llvm::instructions(function))
            {
                const Place made = places.at(&instruction);
                held -= lastUses[made.at];
                llvm::Type* type = instruction.getType();
                if (instruction.use_empty() || llvm::isa<llvm::AllocaInst>(instruction))
                    continue;
                const std::uint64_t size = llvm::alignTo(layout.getTypeAllocSize(type).getKnownMinValue(), 4);
                const std::uint64_t whole = type->isFloatingPointTy() ? 16 : size;
                if (llvm::isa<llvm::PHINode>(instruction)
                    || (llvm::isa<llvm::SelectInst>(instruction) && emptiesRegisters(instruction)))
                    bytes += whole;
                if (type->isVectorTy() && instruction.getOpcode() == llvm::Instruction::FRem)
                    bytes += 9 * size;
                unsigned last = made.at;
                bool leaves = false;
                for (const llvm::Use& use : instruction.uses())
                {
                    const auto* user = llvm::cast<llvm::Instruction>(use.getUser());
                    if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(user))   // at the end of the block before it
                        user = phi->getIncomingBlock(use)->getTerminator();
                    const Place needed = places.at(user);
                    leaves = leaves || needed.used != made.defined;
                    last = std::max(last, needed.at);
                }
                if (leaves)
                {
                    bytes += whole;
                    continue;
                }
                if (held >= kRegisters)
                    bytes += size;
                ++held;
                ++lastUses[last];
            }
            return bytes + bytes / 3;   // at the least three quarters of what the frame spills, measured on x86-64
        }

        // `function`'s frame: its locals, those that are never live at once sharing a place, as the code generator's
        // stack colouring shares them (largest first, each in the first place it does not overlap: CodeGen's
        // StackColoring). The copies knob versioning makes of a method's local arrays are such
        // (opt/KnobVersioning.cpp), and so are the locals of functions inlined one after another. A local with no
        // lifetime marks lives throughout. At -O0 nothing colours the stack, so each local has a place, and what the
        // function spills one besides.
        std::uint64_t frameOf(const llvm::Function& function, bool optimised)
        {
            const llvm::DataLayout& layout = function.getParent()->getDataLayout();
            const std::uint64_t least = kPerFrame + (optimised ? 0 : spillsOf(function));
            std::vector<std::pair<std::uint64_t, const llvm::AllocaInst*>> locals;
            std::uint64_t all = least;
            for (const llvm::Instruction& instruction : function.getEntryBlock())
            {
                const auto* local = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (local == nullptr || !local->isStaticAlloca())
                    continue;
                const auto size = local->getAllocationSize(layout);
                if (!size || size->isScalable())
                    continue;
                locals.emplace_back(llvm::alignTo(size->getFixedValue(), local->getAlign()), local);
                all += locals.back().first;
            }
            if (!optimised || all <= kInPlace)
                return all;   // nothing shares a place, or it makes no difference

            llvm::stable_sort(locals, [](const auto& a, const auto& b) { return a.first > b.first; });
            llvm::SmallVector<const llvm::AllocaInst*, 16> allocas;
            for (const auto& [size, local] : locals)
                allocas.push_back(local);
            llvm::StackLifetime lifetimes(function, allocas, llvm::StackLifetime::LivenessType::May);
            lifetimes.run();
            std::uint64_t frame = least;
            llvm::SmallVector<llvm::StackLifetime::LiveRange, 16> places;
            for (const auto& [size, local] : locals)
            {
                const llvm::StackLifetime::LiveRange& range = lifetimes.getLiveRange(local);
                auto* free = llvm::find_if(places, [&](const auto& place) { return !place.overlaps(range); });
                if (free != places.end())
                {
                    free->join(range);
                    continue;
                }
                places.push_back(range);
                frame += size;
            }
            return frame;
        }

        // `function`'s body as a function of its own, `<name>.stack`, with its attributes but for those of a symbol
        // others may see, which an internal function has not; and `function` left with no code: the caller writes it.
        llvm::Function* moveBody(llvm::Function& function)
        {
            llvm::Function* body =
                llvm::Function::Create(function.getFunctionType(), llvm::GlobalValue::InternalLinkage,
                                       function.getAddressSpace(), function.getName() + kStackBodySuffix,
                                       function.getParent());
            body->copyAttributesFrom(&function);
            body->setVisibility(llvm::GlobalValue::DefaultVisibility);
            body->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
            body->setDSOLocal(true);   // the module's own, as every internal function is: called directly
            body->removeFnAttr(llvm::Attribute::AlwaysInline);
            body->addFnAttr(llvm::Attribute::NoInline);   // IR optimised again keeps the frame behind the check
            body->splice(body->begin(), &function);
            for (auto [from, to] : llvm::zip_equal(function.args(), body->args()))
            {
                to.setName(from.getName());
                from.replaceAllUsesWith(&to);
            }
            body->copyMetadata(&function, 0);
            function.clearMetadata();
            return body;
        }
    } // namespace

    StackGuard::StackGuard(llvm::ArrayRef<llvm::Function*> functions, bool optimised,
                           llvm::function_ref<llvm::ArrayRef<llvm::Function*>(llvm::Function&)> calls,
                           llvm::function_ref<bool(llvm::Function&)> recursive)
    {
        // A module with a function too long for the optimiser is given -O0's code at any level, and refused when a
        // frame of it is larger than mostFrame (opt/LongChains.h, PlainCode).
        const bool plain = !functions.empty() && hasPlainCode(*functions.front()->getParent());
        for (llvm::Function* function : functions)
        {
            Use& use = uses_[function];
            use.frame = frameOf(*function, optimised && !plain);
            if (plain)
                use.frame = std::min(use.frame, kPerFrame + mostFrame(*function));
            use.guarded = recursive(*function);
        }
        // Each function after those it calls. One still on the path when a call of it is met can call itself again, and
        // is guarded already: its use is known.
        for (llvm::Function* root : functions)
        {
            if (std::exchange(uses_[root].visited, true))
                continue;
            llvm::SmallVector<std::pair<llvm::Function*, std::size_t>, 16> path{{root, 0}};
            while (!path.empty())
            {
                llvm::Function* function = path.back().first;
                const llvm::ArrayRef<llvm::Function*> callees = calls(*function);
                if (path.back().second < callees.size())
                {
                    llvm::Function* callee = callees[path.back().second++];
                    const auto found = uses_.find(callee);
                    if (found != uses_.end() && !std::exchange(found->second.visited, true))
                        path.emplace_back(callee, 0);
                    continue;
                }
                std::uint64_t below = 0;
                for (const llvm::Function* callee : callees)
                    below = std::max(below, unchecked(*callee));
                Use& use = uses_[function];
                use.below = below;
                use.guarded = use.guarded || use.frame + below > kUnguarded;
                path.pop_back();
            }
        }
    }

    bool StackGuard::guards(const llvm::Function& function) const
    {
        const auto found = uses_.find(&function);
        return found != uses_.end() && found->second.guarded;
    }

    std::uint64_t StackGuard::unchecked(const llvm::Function& function) const
    {
        const auto found = uses_.find(&function);
        if (found == uses_.end())
            return 0;
        const Use& use = found->second;
        if (!use.guarded)
            return use.frame + use.below;
        return use.frame <= kInPlace ? use.frame : kPerFrame;
    }

    void StackGuard::add(llvm::Function& function, llvm::GlobalVariable& budget) const
    {
        const Use& use = uses_.find(&function)->second;
        llvm::LLVMContext& context = function.getContext();
        llvm::Type* i32 = llvm::Type::getInt32Ty(context);
        llvm::Type* i64 = llvm::Type::getInt64Ty(context);

        // Where the check goes, at the end of `entry`, and where the function goes on.
        llvm::BasicBlock* entry = nullptr;
        llvm::BasicBlock* entered = nullptr;
        std::uint64_t needs = use.below;
        if (use.frame <= kInPlace)
        {
            entry = &function.getEntryBlock();
            const llvm::BasicBlock::iterator first = entry->getFirstNonPHIOrDbgOrAlloca();
            // The allocas stay in the entry block, which is what makes them the frame's.
            for (llvm::Instruction& instruction :
                 llvm::make_early_inc_range(llvm::make_range(first, entry->end())))
            {
                if (auto* local = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                    local != nullptr && local->isStaticAlloca())
                    local->moveBefore(*entry, first);
            }
            entered = llvm::SplitBlock(entry, first, static_cast<llvm::DomTreeUpdater*>(nullptr), nullptr, nullptr,
                                       "stack.entered");
            entry->getTerminator()->eraseFromParent();
        }
        else
        {
            needs += use.frame;
            llvm::Function* body = moveBody(function);
            entry = llvm::BasicBlock::Create(context, "entry", &function);
            entered = llvm::BasicBlock::Create(context, "stack.entered", &function);
            llvm::IRBuilder<> at(entered);
            llvm::SmallVector<llvm::Value*, 8> arguments;
            llvm::SmallVector<llvm::AttributeSet, 8> parameters;
            for (llvm::Argument& argument : function.args())
            {
                arguments.push_back(&argument);
                parameters.push_back(body->getAttributes().getParamAttrs(argument.getArgNo()));
            }
            llvm::CallInst* call = at.CreateCall(body, arguments);
            call->setCallingConv(body->getCallingConv());
            call->setAttributes(llvm::AttributeList::get(context, llvm::AttributeSet(),
                                                         body->getAttributes().getRetAttrs(), parameters));
            call->setTailCall();
            if (call->getType()->isVoidTy())
                at.CreateRetVoid();
            else
                at.CreateRet(call);
        }

        llvm::StructType* state = loopBudgetType(context);
        const auto field = [&](unsigned index) {
            return llvm::ConstantExpr::getInBoundsGetElementPtr(
                state, &budget,
                llvm::ArrayRef<llvm::Constant*>{llvm::ConstantInt::get(i32, 0), llvm::ConstantInt::get(i32, index)});
        };
        const auto relaxed = [](auto* access) { access->setAtomic(llvm::AtomicOrdering::Monotonic); };
        llvm::MDNode* likely = llvm::MDBuilder(context).createLikelyBranchWeights();
        llvm::BasicBlock* ask = llvm::BasicBlock::Create(context, "stack.ask", &function, entered);
        llvm::BasicBlock* stop = llvm::BasicBlock::Create(context, "stack.stop", &function);

        llvm::IRBuilder<> at(entry);
        llvm::Value* deepest = at.CreateSub(at.CreatePtrToInt(at.CreateStackSave("stack"), i64),
                                            llvm::ConstantInt::get(i64, needs), "stack.deepest");
        llvm::LoadInst* window = at.CreateAlignedLoad(i64, field(2), llvm::Align(8), "stack.window");
        relaxed(window);
        llvm::Value* known =
            at.CreateICmpULT(at.CreateSub(deepest, window),
                             llvm::ConstantInt::get(i64, static_cast<std::uint64_t>(runtime::kStackWindow)),
                             "stack.known");
        at.CreateCondBr(known, entered, ask, likely);

        at.SetInsertPoint(ask);
        llvm::FunctionCallee left =
            function.getParent()->getOrInsertFunction("fminus_rt_stack_left", i32, budget.getType(), i64);
        if (auto* declared = llvm::dyn_cast<llvm::Function>(left.getCallee());
            declared != nullptr && declared->isDeclaration() && !declared->doesNotThrow())
        {
            declared->setDoesNotThrow();
            declared->setWillReturn();
            declared->addFnAttr(llvm::Attribute::Cold);
            // It writes the window. What it reads of the thread is nothing the program can see or change, so it need
            // not say so, and the functions that come to call it keep what they say of their memory: those that may
            // stop use the budget's already (opt/EarlyReturn.h, mayReturnEarly).
            declared->setMemoryEffects(llvm::MemoryEffects::argMemOnly());
            declared->addParamAttr(0, llvm::Attribute::getWithCaptureInfo(context, llvm::CaptureInfo::none()));
        }
        at.CreateCondBr(
            at.CreateICmpNE(at.CreateCall(left, {field(2), deepest}, "stack.left"), llvm::ConstantInt::get(i32, 0)),
            entered, stop, likely);

        at.SetInsertPoint(stop);
        relaxed(at.CreateAlignedStore(llvm::ConstantInt::getSigned(i64, -1), field(0), llvm::Align(8)));
        relaxed(at.CreateAlignedStore(llvm::ConstantInt::get(i32, runtime::kStoppedByStack), field(1),
                                      llvm::Align(4)));
        returnEarly(at, function);
    }
} // namespace fminus::opt
