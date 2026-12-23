// src/ir/Wraps.cpp: where an int wraps (wraps_, Lowering.h), a loop that counts one up by a constant, `for (int i = a;
// i < n; i += 2)`, ends where its next step would pass the greatest int: its end becomes the lesser of n and the
// greatest int - 1 (llvm.smin). C has no such step; wrapped, i would go on below 0, for ever. What it buys is the
// loop's count: an i + 2 that may wrap has none, and the loop would stay scalar, where nsw lets LLVM vectorise it. It
// costs a minimum before the loop, and nothing for a step of 1 and `i < n`.
//
// What the loop loses is an iteration after which C's own step overflows, or the i + k of its next test. So it has to
// be one that C's program would run to that end: every iteration that begins takes the step and comes to the test
// again. That is what the rules below ask, of a for or a while alike:
//   - the test is the loop's only way out: no break, no return, no reply (a bounds check that fails is none: an access
//     past its array is as undefined);
//   - the step is the one place in the loop that sets the int, every iteration passes it, and nothing has the int's
//     address;
//   - nothing in the loop may stay for ever, as C allows it to: no loop inside it whose condition is a constant (C lets
//     any other be taken to end), and no call that might not come back (staying(), below).
//
// It runs once every body is lowered (CodeGen.cpp), on the IR: where the loop's ways out are the edges out of it,
// whatever statement made them, and every use of the int is known, also one after the loop. The IR is as the code
// generator writes it, a variable a stack slot that is loaded where the source reads it.
#include "ir/Lowering.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Instructions.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace fminus::ir::detail
{
    namespace
    {
        constexpr std::int64_t kGreatest = std::numeric_limits<std::int32_t>::max();

        // The int variable `value` is read from, as its stack slot, or null.
        const llvm::AllocaInst* variableOf(const llvm::Value* value)
        {
            const auto* load = llvm::dyn_cast_if_present<llvm::LoadInst>(value);
            const auto* slot = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
            return slot != nullptr && slot->getAllocatedType()->isIntegerTy(32) ? slot : nullptr;
        }

        // Where a variable is set; nothing when something has its address, and may set it anywhere.
        std::optional<std::vector<const llvm::StoreInst*>> storesOf(const llvm::AllocaInst& slot)
        {
            std::vector<const llvm::StoreInst*> stores;
            for (const llvm::User* user : slot.users())
            {
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getPointerOperand() == &slot)
                    stores.push_back(store);
                else if (!llvm::isa<llvm::LoadInst>(user))
                    return std::nullopt;
            }
            return stores;
        }

        // An int that is one constant wherever it is read: a constant, or a variable set in one place, to a constant
        // (`const int step = 2;`, `const int lanes = poly_lanes();`).
        std::optional<std::int64_t> constantOf(const llvm::Value* value)
        {
            if (const llvm::AllocaInst* slot = variableOf(value))
            {
                const auto stores = storesOf(*slot);
                if (!stores || stores->size() != 1)
                    return std::nullopt;
                value = stores->front()->getValueOperand();
            }
            const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value);
            return constant != nullptr ? std::optional(constant->getSExtValue()) : std::nullopt;
        }

        // `variable + by`, `by` a constant above 0, on either side of the +; or no variable, of any other value.
        struct Sum
        {
            const llvm::AllocaInst* variable = nullptr;
            std::int64_t by = 0;
        };

        Sum sumOf(const llvm::Value* value)
        {
            const auto* add = llvm::dyn_cast<llvm::BinaryOperator>(value);
            if (add == nullptr || add->getOpcode() != llvm::Instruction::Add)
                return {};
            for (const unsigned constant : {1U, 0U})
            {
                const std::optional<std::int64_t> by = constantOf(add->getOperand(constant));
                const llvm::AllocaInst* variable = variableOf(add->getOperand(1 - constant));
                if (by && *by > 0 && variable != nullptr)
                    return {variable, *by};
            }
            return {};
        }

        // What each iteration of `loop` adds to `counter`, a constant above 0; or 0, when that is not so.
        std::int64_t stepOf(const llvm::AllocaInst& counter, const llvm::Loop& loop,
                            const llvm::DominatorTree& dominators)
        {
            const auto stores = storesOf(counter);
            if (!stores)
                return 0;
            const llvm::StoreInst* step = nullptr;
            for (const llvm::StoreInst* store : *stores)
            {
                if (!loop.contains(store))
                    continue;
                if (step != nullptr)
                    return 0;
                step = store;
            }
            if (step == nullptr || !dominators.dominates(step->getParent(), loop.getLoopLatch()))
                return 0;
            const Sum sum = sumOf(step->getValueOperand());
            return sum.variable == &counter ? sum.by : 0;
        }

        // The block `loop` ends from, or null when there is more than one, or none. (A bounds check's failure ends the
        // call, in an unreachable: Bounds.cpp, failBounds.)
        const llvm::BasicBlock* endOf(const llvm::Loop& loop)
        {
            const llvm::BasicBlock* out = nullptr;
            for (const llvm::BasicBlock* block : loop.blocks())
            {
                for (const llvm::BasicBlock* next : llvm::successors(block))
                {
                    if (loop.contains(next) || llvm::isa<llvm::UnreachableInst>(next->getTerminator()))
                        continue;
                    if (out != nullptr && out != block)
                        return nullptr;
                    out = block;
                }
            }
            return out;
        }

        // Whether C lets the loop of this header run for ever, as it does one whose condition is a constant:
        // `while (1)` and `for (;;)`, which branch one way (Statements.cpp, branchOn), and `while (1 && 1)`, which
        // branches on a constant.
        bool mayBeEndless(const llvm::BasicBlock& header)
        {
            const auto* branch = llvm::dyn_cast<llvm::CondBrInst>(header.getTerminator());
            return branch == nullptr || llvm::isa<llvm::Constant>(branch->getCondition());
        }

        // A loop that is to end before its int wraps.
        struct Counted
        {
            llvm::ICmpInst* test = nullptr;             // `i < n`, by which it goes on
            unsigned end = 0;                           // which operand of it n is
            std::int64_t most = kGreatest;              // the greatest n whose last i steps to an int
            std::vector<const llvm::Function*> calls;   // what the loop calls, or hands the runtime to call
        };

        // `loop`, by the rules above but for its calls; or nothing. The test is `i < n`, `i <= n`, either with i + a
        // constant for i (`i + poly_lanes() <= n`), or the same turned round (`n > i`).
        std::optional<Counted> countedLoop(const llvm::Loop& loop, const llvm::LoopInfo& loops,
                                           const llvm::DominatorTree& dominators)
        {
            const llvm::BasicBlock* out = endOf(loop);
            if (out == nullptr || loop.getLoopLatch() == nullptr || !dominators.dominates(out, loop.getLoopLatch()))
                return std::nullopt;
            const auto* branch = llvm::dyn_cast<llvm::CondBrInst>(out->getTerminator());
            if (branch == nullptr || !loop.contains(branch->getSuccessor(0)))
                return std::nullopt;
            Counted counted;
            counted.test = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
            if (counted.test == nullptr)
                return std::nullopt;
            for (const unsigned side : {0U, 1U})
            {
                const llvm::CmpInst::Predicate predicate =
                    side == 0 ? counted.test->getPredicate() : counted.test->getSwappedPredicate();
                if (predicate != llvm::CmpInst::ICMP_SLT && predicate != llvm::CmpInst::ICMP_SLE)
                    continue;
                const llvm::Value* tested = counted.test->getOperand(side);
                const llvm::AllocaInst* counter = variableOf(tested);
                if (counter == nullptr)
                    counter = sumOf(tested).variable;
                const std::int64_t by = counter != nullptr ? stepOf(*counter, loop, dominators) : 0;
                if (by == 0)
                    continue;
                counted.end = 1 - side;
                counted.most = kGreatest - by + (predicate == llvm::CmpInst::ICMP_SLT ? 1 : 0);
                break;
            }
            if (counted.most == kGreatest)   // no such test, or one no int fails too late: `i < n; ++i`
                return std::nullopt;
            if (const auto end = constantOf(counted.test->getOperand(counted.end)); end && *end <= counted.most)
                return std::nullopt;
            for (const llvm::BasicBlock* block : loop.blocks())
            {
                if (block != loop.getHeader() && loops.isLoopHeader(block) && mayBeEndless(*block))
                    return std::nullopt;
                for (const llvm::Instruction& instruction : *block)
                {
                    for (const llvm::Use& operand : instruction.operands())
                    {
                        if (const auto* function = llvm::dyn_cast<llvm::Function>(operand))
                            counted.calls.push_back(function);
                    }
                }
            }
            return counted;
        }

        // The functions of `candidates` a call of which might not come back: one the program only declares (exit), one
        // with an `endless` loop (mayBeEndless), one that can call itself again, and any that calls one of these, or
        // hands one to the runtime (a parallel region's body). Found the other way round: a function comes back once
        // every one it uses does, so each waits for its uses, and those in a circle for ever.
        llvm::DenseSet<const llvm::Function*> staying(const std::vector<llvm::Function*>& candidates,
                                                      const llvm::DenseSet<const llvm::Function*>& endless)
        {
            const auto users = [](const llvm::Function& function, auto&& each) {
                for (const llvm::User* user : function.users())
                {
                    if (const auto* instruction = llvm::dyn_cast<llvm::Instruction>(user))
                        each(instruction->getFunction());
                }
            };
            llvm::DenseMap<const llvm::Function*, unsigned> waits;
            for (const llvm::Function* function : candidates)
                users(*function, [&](const llvm::Function* user) { ++waits[user]; });
            llvm::DenseSet<const llvm::Function*> stay;
            std::vector<const llvm::Function*> back;
            for (const llvm::Function* function : candidates)
            {
                if (function->isDeclaration() || endless.contains(function) || waits.lookup(function) != 0)
                    stay.insert(function);
                else
                    back.push_back(function);
            }
            while (!back.empty())
            {
                const llvm::Function* function = back.back();
                back.pop_back();
                users(*function, [&](const llvm::Function* user) {
                    if (--waits[user] == 0 && !endless.contains(user) && stay.erase(user))
                        back.push_back(user);
                });
            }
            return stay;
        }
    } // namespace

    // Every loop of the program that counts an int up by a constant, ended before its step wraps.
    void Lowering::endBeforeWraps()
    {
        std::vector<Counted> found;
        std::vector<llvm::Function*> functions;   // the program's: every definition, and what it only declares
        llvm::DenseSet<const llvm::Function*> endless;
        for (llvm::Function& function : module_)
        {
            const auto declared = functions_.find(function.getName().str());
            if (!function.isDeclaration() || (declared != functions_.end() && !declared->second->isDefinition))
                functions.push_back(&function);
            if (function.isDeclaration())
                continue;
            const llvm::DominatorTree dominators(function);
            const llvm::LoopInfo loops(dominators);
            for (const llvm::Loop* loop : loops.getLoopsInPreorder())
            {
                if (mayBeEndless(*loop->getHeader()))
                    endless.insert(&function);
                if (std::optional<Counted> counted = countedLoop(*loop, loops, dominators))
                    found.push_back(std::move(*counted));
            }
        }
        if (found.empty())
            return;
        const llvm::DenseSet<const llvm::Function*> stay = staying(functions, endless);
        for (const Counted& loop : found)
        {
            if (std::ranges::any_of(loop.calls, [&](const llvm::Function* called) { return stay.contains(called); }))
                continue;
            llvm::IRBuilder<> at(loop.test);
            loop.test->setOperand(
                loop.end, at.CreateBinaryIntrinsic(llvm::Intrinsic::smin, loop.test->getOperand(loop.end),
                                                   at.getInt32(static_cast<std::uint32_t>(loop.most)), {}, "end"));
        }
    }
} // namespace fminus::ir::detail
