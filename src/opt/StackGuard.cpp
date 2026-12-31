// src/opt/StackGuard.cpp: the stack guard (StackGuard.h).
//
// Which functions. A function's frame is about its locals: its static allocas after the optimiser has inlined what it
// inlines, sharing what the code generator will let them share (localsOf); what its calls take for vectors (callsOf);
// and at -O0 what it spills (spillsOf), which the loop budget's changes add to, so a frame is counted with them made.
// What a call of it may use is that and the most that one of its own calls may, down the call graph. Up to kUnguarded,
// 128 KB, that is not checked: an audio thread has 512 KB on macOS, 1 MB on Windows and 8 MB on Linux, and a program
// that neither recurses nor keeps so much in local arrays, which is nearly every one, pays nothing. A function that
// may use more checks, and so does each function that can call itself again, whose use has no bound. A check covers
// the function's calls down to the next that checks for itself, so between two checks no more than kUnguarded goes
// unseen.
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

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/ModRef.h>
#include <llvm/Target/TargetMachine.h>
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

        // What a frame takes beside what is counted: the return address, the registers it saves and spills. A guess,
        // for a long chain of calls whose frames hold little else; what an optimised frame spills beyond it (up to
        // some tens of KB, where many wide vectors are live at once) comes out of what the runtime keeps free
        // (runtime/Stack.cpp, kKept).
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

        // The bytes of one of the machine's vector registers: 16 on arm64 and on x86-64 without AVX, 32 with AVX. With
        // AVX-512, which has 64, LLVM's cost model mostly says 32 too: a frame is then counted larger than it is.
        std::uint64_t vectorBytes(const llvm::TargetTransformInfo& costs)
        {
            const llvm::TypeSize bits = costs.getRegisterBitWidth(llvm::TargetTransformInfo::RGK_FixedWidthVector);
            return std::max<std::uint64_t>(16, bits.getFixedValue() / 8);
        }

        // What a frame has for the vectors its calls take and give, at every level: a place for each result that needs
        // more than four registers, which the callee writes through a pointer, and on Windows for each argument, which
        // it is handed by reference. No two calls share one. The part of the arguments that goes on the stack they do
        // share, so there the largest counts.
        std::uint64_t callsOf(const llvm::Function& function, const llvm::TargetTransformInfo& costs)
        {
            const llvm::Module& module = *function.getParent();
            const llvm::DataLayout& layout = module.getDataLayout();
            const bool byReference = module.getTargetTriple().isOSWindows();
            const std::uint64_t inRegisters = 4 * vectorBytes(costs);
            std::uint64_t bytes = 0;
            std::uint64_t most = 128;   // of arguments, for one call: as much as goes in eight registers
            for (const llvm::Instruction& instruction : llvm::instructions(function))
            {
                const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                if (call == nullptr || llvm::isa<llvm::IntrinsicInst>(call))
                    continue;
                if (call->getType()->isVectorTy())
                {
                    const std::uint64_t size = layout.getTypeAllocSize(call->getType()).getKnownMinValue();
                    bytes += size > inRegisters ? size : 0;
                }
                std::uint64_t handed = 0;
                for (const llvm::Use& argument : call->args())
                {
                    const std::uint64_t size = layout.getTypeAllocSize(argument->getType()).getKnownMinValue();
                    handed += llvm::alignTo(size, 8);
                    if (byReference && argument->getType()->isVectorTy())
                        bytes += llvm::alignTo(size, 16);
                }
                most = std::max(most, handed);
            }
            return bytes + most - 128;
        }

        // Whether the machine has no instruction for `instruction` and calls a function, for a vector once a lane: a
        // remainder, and an intrinsic such as the fast math mode's sine, or floor on an x86-64 without SSE4.1.
        bool isCalled(const llvm::Instruction& instruction, const llvm::TargetTransformInfo& costs)
        {
            if (instruction.getOpcode() == llvm::Instruction::FRem)
                return true;
            const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
            if (intrinsic == nullptr || !intrinsic->getType()->isFPOrFPVectorTy() || !emptiesRegisters(instruction))
                return false;
            const auto* vector = llvm::dyn_cast<llvm::FixedVectorType>(intrinsic->getType());
            const llvm::IntrinsicCostAttributes call(intrinsic->getIntrinsicID(), *intrinsic);
            return costs.getIntrinsicInstrCost(call, llvm::TargetTransformInfo::TCK_RecipThroughput)
                   >= llvm::InstructionCost(vector != nullptr ? 4 * vector->getNumElements() : 4);
        }

        // Whether an unoptimised function keeps an address across `call`: on arm64 that of the budget's flag, or the
        // bounds checks', which it reads after one that may stop; and on Windows that of the arguments on the stack,
        // where those after the fourth go.
        bool keepsAddress(const llvm::CallBase& call)
        {
            const auto* flag = llvm::dyn_cast_or_null<llvm::LoadInst>(call.getNextNode());
            return call.arg_size() > 4 || (flag != nullptr && flag->isAtomic());
        }

        // What an unoptimised function spills. At -O0 the code generator gives each value that is live across a call,
        // or used in another block, a place of its own in the frame, which it shares with no other, and a phi one that
        // the blocks before it write; and once a block holds more values than there are registers, nearly every one it
        // makes has a place too. A poly float's is 16 to 256 bytes, so a few hundred statements of them make a frame
        // far larger than the locals' (`v = v * 0.5f + sinf(v) * w` has three across its sine); and a scalar's, 4 or 8
        // bytes, or a whole register's 16 for a float's, come to as much in a function as long as those that are left
        // unoptimised at every level (opt/LongChains.h). The loop budget is what gives many values such a place: the
        // block of each call that may stop ends after it, so its result is used in the next (`v = v * 0.5f + g(v)`),
        // and a loop counted a branch back at a time has a count and its phi. (An optimised function's values share
        // places, and few are ever spilled.)
        std::uint64_t spillsOf(const llvm::Function& function, const llvm::TargetTransformInfo& costs)
        {
            constexpr std::uint64_t kRegisters = 12;   // x86-64 has 15 for ints and 16 for floats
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
            const auto sizeOf = [&](llvm::Type* type) {
                return llvm::alignTo(layout.getTypeAllocSize(type).getKnownMinValue(), 4);
            };
            const std::uint64_t registerBytes = vectorBytes(costs);
            std::uint64_t bytes = 0;
            for (const llvm::Argument& argument : function.args())   // used in the block after the check
                bytes += sizeOf(argument.getType());
            std::uint64_t held = 0;                               // how many registers have a value
            std::vector<std::uint64_t> lastUses(places.size());   // and how many each instruction is the last to use
            for (const llvm::Instruction& instruction : llvm::instructions(function))
            {
                const Place made = places.at(&instruction);
                held -= lastUses[made.at];
                const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                if (call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call) && keepsAddress(*call))
                    bytes += 16;   // 8, and as many lost beside a vector's place
                llvm::Type* type = instruction.getType();
                if (instruction.use_empty() || llvm::isa<llvm::AllocaInst>(instruction))
                    continue;
                const std::uint64_t size = sizeOf(type);
                const std::uint64_t whole = type->isFloatingPointTy() ? 16 : size;
                if (llvm::isa<llvm::PHINode>(instruction)
                    || (llvm::isa<llvm::SelectInst>(instruction) && emptiesRegisters(instruction)))
                    bytes += whole;
                if (isCalled(instruction, costs))
                    bytes += type->isVectorTy() ? 9 * size : 16;   // the lanes move one at a time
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
                const std::uint64_t registers = type->isVectorTy() ? llvm::divideCeil(size, registerBytes) : 1;
                if (held + registers > kRegisters || 2 * registers > kRegisters)   // its operands had as many
                    bytes += size;
                held += registers;
                lastUses[last] += registers;
            }
            return bytes;
        }

        // What `function`'s locals take in its frame, sharing a place as the code generator's stack colouring has them
        // share one (CodeGen's StackColoring): largest first, each in the first place that has no local alive where
        // its lifetime starts, and none whose own starts where it is alive. The copies knob versioning makes of a
        // method's local arrays share one so (opt/KnobVersioning.cpp), and so do the locals of functions inlined one
        // after another; that two may both be alive in a block where the call returns early does not part them. A
        // local with no lifetime marks lives throughout; and at -O0 nothing colours the stack, so each has a place.
        std::uint64_t localsOf(const llvm::Function& function, bool optimised)
        {
            const llvm::DataLayout& layout = function.getParent()->getDataLayout();
            std::vector<std::pair<std::uint64_t, const llvm::AllocaInst*>> locals;
            std::uint64_t all = 0;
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
            const auto count = static_cast<unsigned>(locals.size());
            llvm::DenseMap<const llvm::Value*, unsigned> numbers;
            for (unsigned i = 0; i < count; ++i)
                numbers[locals[i].second] = i;

            // The locals that may be alive where `block` ends, from those where each block before it does; `starts` is
            // called with each local whose lifetime starts in it, and those alive there.
            llvm::DenseMap<const llvm::BasicBlock*, llvm::BitVector> aliveAfter;
            const auto through = [&](const llvm::BasicBlock& block, auto starts) {
                llvm::BitVector alive(count);
                for (const llvm::BasicBlock* before : llvm::predecessors(&block))
                {
                    if (const auto found = aliveAfter.find(before); found != aliveAfter.end())
                        alive |= found->second;
                }
                for (const llvm::Instruction& instruction : block)
                {
                    const auto* mark = llvm::dyn_cast<llvm::LifetimeIntrinsic>(&instruction);
                    const auto local = mark != nullptr ? numbers.find(mark->getArgOperand(0)) : numbers.end();
                    if (local == numbers.end())
                        continue;
                    if (mark->getIntrinsicID() == llvm::Intrinsic::lifetime_end)
                    {
                        alive.reset(local->second);
                        continue;
                    }
                    starts(local->second, alive);
                    alive.set(local->second);
                }
                return alive;
            };
            const llvm::ReversePostOrderTraversal<const llvm::Function*> blocks(&function);
            for (bool grew = true; grew;)
            {
                grew = false;
                for (const llvm::BasicBlock* block : blocks)
                {
                    llvm::BitVector alive = through(*block, [](unsigned, const llvm::BitVector&) {});
                    llvm::BitVector& known = aliveAfter[block];
                    if (alive == known)
                        continue;
                    known = std::move(alive);
                    grew = true;
                }
            }
            llvm::BitVector marked(count);
            std::vector<llvm::BitVector> met(count, llvm::BitVector(count));   // those alive where each starts
            for (const llvm::BasicBlock* block : blocks)
            {
                through(*block, [&](unsigned local, const llvm::BitVector& alive) {
                    marked.set(local);
                    met[local] |= alive;
                });
            }

            struct Place
            {
                llvm::BitVector locals;
                llvm::BitVector met;
            };
            std::vector<Place> places;
            std::uint64_t bytes = 0;
            for (unsigned i = 0; i < count; ++i)
            {
                const auto free = llvm::find_if(places, [&](const Place& place) {
                    return marked.test(i) && !place.met.test(i) && !place.locals.anyCommon(met[i]);
                });
                if (free != places.end())
                {
                    free->locals.set(i);
                    free->met |= met[i];
                    continue;
                }
                bytes += locals[i].first;
                if (!marked.test(i))
                    continue;
                places.push_back({llvm::BitVector(count), met[i]});
                places.back().locals.set(i);
            }
            return bytes;
        }

        // The frame of a function that only checks, its body being one of its own (add): the arguments it hands on and
        // the result it hands back, each in up to three places.
        std::uint64_t frameOfCheck(const llvm::Function& function)
        {
            const llvm::DataLayout& layout = function.getParent()->getDataLayout();
            std::uint64_t bytes = 0;
            for (llvm::Type* type : function.getFunctionType()->params())
                bytes += llvm::alignTo(layout.getTypeAllocSize(type).getKnownMinValue(), 8);
            if (!function.getReturnType()->isVoidTy())
                bytes += layout.getTypeAllocSize(function.getReturnType()).getKnownMinValue();
            return kPerFrame + 3 * bytes;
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

    StackGuard::StackGuard(const llvm::Module& module, const llvm::TargetMachine& machine, bool optimised)
        : machine_(machine), plain_(hasPlainCode(module)), optimised_(optimised && !plain_)
    {
    }

    void StackGuard::count(const llvm::Function& function, llvm::ArrayRef<llvm::Function*> calls, bool recursive)
    {
        const llvm::TargetTransformInfo costs = machine_.getTargetTransformInfo(function);
        Use use;
        std::uint64_t values = callsOf(function, costs);
        if (!optimised_)
        {
            // More than three quarters of what the frame has for them, measured on x86-64 (Linux's and Windows') and on
            // arm64: alignment loses some between them.
            values += spillsOf(function, costs);
            values += values / 3;
        }
        use.frame = kPerFrame + localsOf(function, optimised_) + values;
        // A module with a function too long for the optimiser is refused when a frame of it is larger (PlainCode).
        if (plain_)
            use.frame = std::min(use.frame, kPerFrame + mostFrame(function));
        use.unchecked = use.frame + below(calls);
        use.guarded = recursive || use.unchecked > kUnguarded;
        if (use.guarded)
            use.unchecked = use.frame <= kInPlace ? use.frame : frameOfCheck(function);
        uses_[&function] = use;
    }

    bool StackGuard::guards(const llvm::Function& function) const
    {
        return uses_.lookup(&function).guarded;
    }

    std::uint64_t StackGuard::below(llvm::ArrayRef<llvm::Function*> calls) const
    {
        std::uint64_t most = 0;
        for (const llvm::Function* callee : calls)
            most = std::max(most, uses_.lookup(callee).unchecked);
        return most;
    }

    void StackGuard::add(llvm::Function& function, llvm::ArrayRef<llvm::Function*> calls,
                         llvm::GlobalVariable& budget) const
    {
        const Use use = uses_.lookup(&function);
        llvm::LLVMContext& context = function.getContext();
        llvm::Type* i32 = llvm::Type::getInt32Ty(context);
        llvm::Type* i64 = llvm::Type::getInt64Ty(context);

        // Where the check goes, at the end of `entry`, and where the function goes on.
        llvm::BasicBlock* entry = nullptr;
        llvm::BasicBlock* entered = nullptr;
        std::uint64_t needs = below(calls);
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
