// src/ir/Statements.cpp: statements. Blocks, declarations and return, and C's control flow: if, while, for, switch and
// its labels, break and continue, in blocks named as clang names them (if.then, while.cond, for.inc, sw.bb, ...). A
// loop whose condition is not a constant expression must make progress, as in C11 (llvm.loop.mustprogress), but in a
// program compiled with the loop budget, where any may run for ever; and where an int wraps, a for that counts up by a
// constant ends before its step would (endBeforeItWraps). And TS 25755's defer, a rewrite as the program is compiled:
// each exit of a block lowers the deferred statements of the blocks it leaves, where it leaves them.
#include "ir/Lowering.h"
#include "opt/LoopBudget.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <tuple>
#include <utility>

namespace fminus::ir::detail
{
    // Whether `expr` is a constant expression (C11 6.6): constants, enumeration constants, sizeof, and operators, casts
    // and ?: on constant expressions only, nothing the program computes as it runs. A variable is never one, const or
    // not, as in C (C++ differs), and neither is a parameter, whatever the host's binding: a frozen one folds to a
    // constant, but the program means the same as with a knob. `folding` also takes what reads a constant of the top
    // level (folds()).
    bool Lowering::isConstant(const ast::Expr& expr, bool folding) const
    {
        return std::visit(
            Overloaded{
                [](const ast::NumberExpr&) { return true; },
                [](const ast::BoolExpr&) { return true; },
                [](const ast::SizeofExpr&) { return true; },
                [](const ast::StringExpr&) { return false; },   // an error wherever it is not a builtin's argument
                [](const ast::JsonExpr&) { return false; },     // likewise, but as a reply's body
                [&](const ast::UnaryExpr& unary) {
                    switch (unary.op)
                    {
                    case ast::UnaryOp::Negate:
                    case ast::UnaryOp::Plus:
                    case ast::UnaryOp::Not:
                    case ast::UnaryOp::Complement:
                        return isConstant(*unary.operand, folding);
                    case ast::UnaryOp::Dereference:
                    case ast::UnaryOp::AddressOf:
                        return false;
                    }
                    return false;
                },
                [&](const ast::BinaryExpr& binary) {
                    return isConstant(*binary.lhs, folding) && isConstant(*binary.rhs, folding);
                },
                [&](const ast::LogicalExpr& logical) {
                    return isConstant(*logical.lhs, folding) && isConstant(*logical.rhs, folding);
                },
                [&](const ast::ConditionalExpr& conditional) {
                    return isConstant(*conditional.condition, folding) && isConstant(*conditional.thenValue, folding)
                           && isConstant(*conditional.elseValue, folding);
                },
                [&](const ast::CastExpr& cast) { return isConstant(*cast.operand, folding); },
                [&](const ast::ConstructExpr& construct) {
                    for (const ast::ExprPtr& arg : construct.args)
                    {
                        if (!isConstant(*arg, folding))
                            return false;
                    }
                    return true;
                },
                [&](const ast::MemberExpr& member) {
                    return !member.arrow && isConstant(*member.base, folding);   // v.x
                },
                [&](const ast::VariableExpr& variable) {
                    if (enumerator(variable.name))
                        return true;
                    // A constant of the top level that is no array: lower() reads it as its initialiser's value.
                    const Binding* binding = folding ? named(variable.name) : nullptr;
                    const auto* global =
                        binding != nullptr ? llvm::dyn_cast_if_present<llvm::GlobalVariable>(binding->slot) : nullptr;
                    return global != nullptr && !ast::isArray(binding->type) && global->hasInitializer();
                },
                [](const ast::IndexExpr&) { return false; },
                [](const ast::CallExpr&) { return false; },
                [](const ast::MethodCallExpr&) { return false; },
                [](const ast::ThisExpr&) { return false; },
                [](const ast::AssignExpr&) { return false; },
                [](const ast::IncrementExpr&) { return false; },
            },
            expr.node);
    }

    // Whether `expr` folds to a constant, as clang folds a condition where it decides what its flow analysis reaches
    // and whether a switch's value is a constant: a constant expression (isConstant), or one that also reads a
    // constant of the top level, `const int RUNNING = 1;`, which is its value wherever it is read (Expressions.cpp). On
    // the tree, never on the IR: a parameter is none, whatever the host binds it to, so that a program compiles the
    // same, with the same errors and warnings, with a knob, a stream or a frozen value (whose read lowers to a
    // constant).
    bool Lowering::folds(const ast::Expr& expr) const
    {
        return isConstant(expr, true);
    }

    // C11 6.8.5p6: a loop whose controlling expression is not a constant expression, and which does no I/O and
    // touches no volatile or atomic object, may be assumed to terminate. Clang tells LLVM so for C11 and later
    // (CodeGenFunction::checkIfLoopMustProgress), and so does FMinus, with the same metadata on the same branches:
    // every branch back to the loop's condition block, `header`, carries a loop ID that holds
    // llvm.loop.mustprogress. `entry`, the branch into the loop, does not. A loop that runs for ever without
    // effects is then undefined, and LLVM may delete a loop whose results go unused without proving that it
    // ends. (FMinus has no volatile objects; its atomics are knob reads, once a call, and I/O is in external
    // functions, which LLVM assumes may make progress.) A loop with a constant condition, `for (;;)` or
    // `while (1)`, may run for ever, as in C; and no function is marked mustprogress, which C does not imply.
    //
    // Compiled with the loop budget (opt/LoopBudget.h), no loop says so. A loop that never ends is what the budget is
    // there to stop, and the pass that counts runs once the optimiser is done: by then a loop it had proved endless,
    // `while (k < 8) sum += x;` with its ++k forgotten, would be gone, an `unreachable` in its place, and a call would
    // run on into whatever code follows the function.
    void mustProgress(llvm::BasicBlock* header, const llvm::Instruction* entry)
    {
        if (header->getModule()->getModuleFlag(opt::kLoopBudgetFlag) != nullptr)
            return;
        llvm::LLVMContext& context = header->getContext();
        llvm::Metadata* operands[] = {
            nullptr, llvm::MDNode::get(context, llvm::MDString::get(context, "llvm.loop.mustprogress"))};
        llvm::MDNode* loop = llvm::MDNode::getDistinct(context, operands);
        loop->replaceOperandWith(0, loop);   // a loop ID names itself, so that it is this loop's alone
        for (llvm::User* user : header->users())
        {
            auto* branch = llvm::dyn_cast<llvm::Instruction>(user);
            if (branch != nullptr && branch != entry && branch->isTerminator())
                branch->setMetadata(llvm::LLVMContext::MD_loop, loop);
        }
    }

    void Lowering::lowerStatements(const std::vector<ast::Stmt>& statements)
    {
        for (const ast::Stmt& stmt : statements)
            lowerStatement(stmt);
    }

    void Lowering::lowerStatement(const ast::Stmt& stmt)
    {
        // C accepts statements after a return, a break or a continue, and before a switch's first label. They still
        // lower, so their errors are found, into a block nothing branches to, which the optimiser deletes. A label
        // starts a block of its own, which the switch reaches, and a block's items each look for themselves. (Not
        // getTerminator(): since LLVM 23 it assumes a finished block.)
        const bool ownBlock = std::holds_alternative<ast::CaseStmt>(stmt.node)
                              || std::holds_alternative<ast::DefaultStmt>(stmt.node)
                              || std::holds_alternative<ast::BlockStmt>(stmt.node)
                              || std::holds_alternative<ast::EnumStmt>(stmt.node)     // no code
                              || std::holds_alternative<ast::DeferStmt>(stmt.node);   // none where it is
        if (builder_.GetInsertBlock()->hasTerminator() && !ownBlock)
        {
            llvm::Function* function = builder_.GetInsertBlock()->getParent();
            builder_.SetInsertPoint(llvm::BasicBlock::Create(module_.getContext(), "unreachable", function));
        }
        std::visit(Overloaded{
                       [&](const ast::DeclStmt& decl) { declareVariable(stmt.location, decl); },
                       [&](const ast::ExprStmt& statement) { lower(*statement.expr); },
                       [&](const ast::ReturnStmt& ret) {
                           ++returns_;
                           lowerReturn(stmt.location, ret);
                       },
                       [&](const ast::BlockStmt& block) { lowerBlock(block.items); },
                       [&](const ast::EmptyStmt&) {},
                       [&](const ast::IfStmt& branch) { lowerIf(branch); },
                       [&](const ast::WhileStmt& loop) { lowerWhile(loop); },
                       [&](const ast::ForStmt& loop) { lowerFor(loop); },
                       [&](const ast::BreakStmt&) {
                           // A deferred statement is no loop either, and no break leaves it (TS 25755); nor is a
                           // route, which a reply leaves (Serve.cpp).
                           const bool inLoop = std::ranges::any_of(breakables_, [](const Breakable& around) {
                               return around.kind != Breakable::Kind::Defer && around.kind != Breakable::Kind::Route;
                           });
                           if (!inLoop)
                               error(stmt.location, "'break' statement not in loop or switch statement");
                           else if (breakables_.back().kind == Breakable::Kind::Defer)
                               error(stmt.location, "cannot break out of a defer statement");
                           else if (breakables_.back().kind == Breakable::Kind::Route)
                               error(stmt.location, "'break' cannot leave a route: a route ends with a reply");
                           else if (breakables_.back().kind == Breakable::Kind::Region)   // its body (Parallel.cpp)
                               error(stmt.location, regions_.back().loop
                                                        ? "'break' cannot leave a parallel for: its iterations run "
                                                          "at once, and none can end the others"
                                                        : "'break' cannot leave a statement of a parallel block");
                           else
                           {
                               const Breakable target = breakables_.back();   // runDefers lowers code
                               runDefers(target.defers);
                               builder_.CreateBr(target.breakTarget);
                           }
                       },
                       [&](const ast::ContinueStmt&) {
                           // A switch is no loop: continue goes to the next iteration of the loop around it.
                           const auto loop = std::ranges::find_if(breakables_.rbegin(), breakables_.rend(),
                                                                  [](const Breakable& around) {
                                                                      return around.kind != Breakable::Kind::Switch;
                                                                  });
                           const bool inLoop = std::ranges::any_of(breakables_, [](const Breakable& around) {
                               return around.kind == Breakable::Kind::Loop || around.kind == Breakable::Kind::Region;
                           });
                           if (!inLoop)
                               error(stmt.location, "'continue' statement not in loop statement");
                           else if (loop->kind == Breakable::Kind::Defer)
                               error(stmt.location, "cannot continue loop outside of enclosing defer statement");
                           else if (loop->kind == Breakable::Kind::Route)
                               error(stmt.location, "'continue' cannot leave a route: a route ends with a reply");
                           else if (loop->continueTarget == nullptr)
                               error(stmt.location, "'continue' cannot leave a statement of a parallel block");
                           else
                           {
                               const Breakable target = *loop;   // runDefers lowers code
                               runDefers(target.defers);
                               builder_.CreateBr(target.continueTarget);
                           }
                       },
                       [&](const ast::SwitchStmt& branch) { lowerSwitch(branch); },
                       [&](const ast::CaseStmt& label) { lowerLabel(stmt.location, label.value.get(), label.body); },
                       [&](const ast::DefaultStmt& label) { lowerLabel(stmt.location, nullptr, label.body); },
                       [&](const ast::EnumStmt& statement) { declareEnum(statement.enumeration); },
                       [&](const ast::ParallelForStmt& loop) { lowerParallelFor(stmt.location, loop); },
                       [&](const ast::ParallelBlockStmt& block) { lowerParallelBlock(stmt.location, block); },
                       [&](const ast::DeferStmt& deferred) { reachDefer(stmt.location, deferred); },
                       [&](const ast::ServeStmt& serve) { lowerServe(stmt.location, serve); },
                       [&](const ast::ReplyStmt& reply) { lowerReply(stmt.location, reply); },
                       [&](const ast::WhenStmt& when) { lowerWhen(stmt.location, when); },
                       [&](const ast::WithinStmt& within) { lowerWithin(stmt.location, within); },
                   },
                   stmt.node);
    }

    // A sub-statement (a branch, a loop body) has a scope of its own, as in C, and is a block, C's secondary block: a
    // defer in it is its own, and its deferred statement runs when the sub-statement ends (each iteration, for a
    // loop's body).
    void Lowering::lowerScoped(const ast::Stmt& stmt)
    {
        scopes_.emplace_back();
        openDefers();
        lowerStatement(stmt);
        closeDefers();
        scopes_.pop_back();
    }

    // `{ ... }`: a scope, and a block whose defers run at its end.
    void Lowering::lowerBlock(const std::vector<ast::Stmt>& items)
    {
        scopes_.emplace_back();
        openDefers();
        lowerStatements(items);
        closeDefers();
        scopes_.pop_back();
    }

    // A block begins: the defers reached in it are its own.
    void Lowering::openDefers()
    {
        deferScopes_.emplace_back();
    }

    // A block ends: when control reaches its end, its deferred statements run there, the last reached first. A defer
    // whose deferred statement no exit lowered (its block ended in a return, a break or a continue that was an error,
    // or before any could reach it) is lowered once all the same, for its errors, in a block nothing reaches.
    void Lowering::closeDefers()
    {
        const std::size_t block = deferScopes_.size() - 1;
        if (!builder_.GetInsertBlock()->hasTerminator())
            runDefers(block);
        const std::vector<Deferred> reached = deferScopes_[block].reached;
        for (const Deferred& deferred : reached)
        {
            if (deferred.within != nullptr || deferLowered_.contains(deferred.statement))
                continue;   // a within's end has no errors of its own
            const llvm::IRBuilderBase::InsertPointGuard resume(builder_);
            builder_.SetInsertPoint(newBlock("defer.unreachable"));
            lowerDeferred(deferred);
            if (!builder_.GetInsertBlock()->hasTerminator())
                builder_.CreateUnreachable();
        }
        deferScopes_.pop_back();
    }

    // `defer s;` reached: nothing runs, and its block's exits run s. What s sees is what is in scope here (a later
    // declaration of its block is not), and the loops and switches around it.
    void Lowering::reachDefer(SourceLocation location, const ast::DeferStmt& statement)
    {
        deferScopes_.back().reached.push_back(Deferred{&statement, location, scopes_.size() - 1, scopes_.back(),
                                                       breakables_.size(), switches_.size()});
    }

    // An exit that leaves the blocks from `from` on, the innermost first, lowers each one's deferred statements, the
    // last reached first, where it leaves them (TS 25755): clang's way, no flag and no list at run time, the code of
    // each deferred statement at each exit. With no goto, every path to an exit has reached the same defers.
    void Lowering::runDefers(std::size_t from)
    {
        for (std::size_t block = deferScopes_.size(); block-- > from;)
        {
            const std::vector<Deferred> reached = deferScopes_[block].reached;   // lowering one opens blocks
            for (auto deferred = reached.rbegin(); deferred != reached.rend(); ++deferred)
                lowerDeferred(*deferred);
        }
        // A deferred statement that ended in an error's return (one it may not make) left nothing to go on from.
        if (builder_.GetInsertBlock()->hasTerminator())
            builder_.SetInsertPoint(newBlock("unreachable"));
    }

    // A deferred statement, lowered here, as a block of its own, in the code around its defer: the names in scope
    // there (Deferred::visible; a variable is read when the statement runs, nothing is captured), and its loops and
    // switches, which a break, a continue or a label in the statement may not reach past it (a Breakable of its own).
    // Lowered once, it reported its errors, and recorded its calls (Effects.cpp) and its literals for the host; lowered
    // again, at another exit, it does the same, and what it reported and recorded is dropped. A variable of the
    // function around a parallel region that the statement captured stays captured.
    void Lowering::lowerDeferred(const Deferred& deferred)
    {
        if (deferred.within != nullptr)
        {
            lowerWithinEnd(deferred);
            return;
        }
        const bool again = !deferLowered_.insert(deferred.statement).second;
        if (builder_.GetInsertBlock()->hasTerminator())   // after another's error (runDefers)
            builder_.SetInsertPoint(newBlock("unreachable"));
        const Diagnostics::Mark mark = diagnostics_.mark();
        const std::size_t calls = calls_[function_->name].size();
        if (again)
            ++relowering_;

        using Scope = std::unordered_map<std::string, Binding>;
        const auto at = [](auto& stack, std::size_t from) { return stack.begin() + static_cast<std::ptrdiff_t>(from); };
        std::vector<Scope> later(std::make_move_iterator(at(scopes_, deferred.scope)),
                                 std::make_move_iterator(scopes_.end()));
        scopes_.erase(at(scopes_, deferred.scope), scopes_.end());
        scopes_.push_back(deferred.visible);
        std::vector<Breakable> breakables(at(breakables_, deferred.breakables), breakables_.end());
        breakables_.erase(at(breakables_, deferred.breakables), breakables_.end());
        std::vector<Switch> switches(std::make_move_iterator(at(switches_, deferred.switches)),
                                     std::make_move_iterator(switches_.end()));
        switches_.erase(at(switches_, deferred.switches), switches_.end());

        breakables_.push_back({Breakable::Kind::Defer, nullptr, nullptr, deferScopes_.size(), deferred.location});
        lowerScoped(*deferred.statement->body);
        breakables_.pop_back();

        for (auto& [name, binding] : scopes_.back())
            later.front().try_emplace(name, binding);   // a capture (Parallel.cpp): the region's from now on
        scopes_.pop_back();
        scopes_.insert(scopes_.end(), std::make_move_iterator(later.begin()), std::make_move_iterator(later.end()));
        breakables_.insert(breakables_.end(), breakables.begin(), breakables.end());
        switches_.insert(switches_.end(), std::make_move_iterator(switches.begin()),
                         std::make_move_iterator(switches.end()));

        if (again)
        {
            --relowering_;
            diagnostics_.rewind(mark);
            std::vector<CallSite>& sites = calls_[function_->name];
            sites.erase(at(sites, calls), sites.end());
        }
    }

    // The deferred statement being lowered that the code being lowered is in, if any: what a return may not leave.
    const Lowering::Breakable* Lowering::deferAround() const
    {
        const auto found = std::ranges::find_if(breakables_, [](const Breakable& around) {
            return around.kind == Breakable::Kind::Defer;
        });
        return found != breakables_.end() ? &*found : nullptr;
    }

    // `return value;` converts the value to the function's result type; a void function's is `return;`, and each
    // kind of function refuses the other's, as C does.
    void Lowering::lowerReturn(SourceLocation location, const ast::ReturnStmt& ret)
    {
        const ast::Type result = function_->returnType;
        if (deferAround() != nullptr)   // TS 25755: a deferred statement runs on the way out, and cannot return
        {
            error(location, "cannot return from a defer statement");
            if (ret.value != nullptr)
                lower(*ret.value);   // for its own errors
            if (!regions_.empty() || result == ast::Type::Void)
                builder_.CreateRetVoid();
            else
                builder_.CreateRet(poison(result).ir);
            return;
        }
        // In a route, whose way out is a reply (Serve.cpp), unless a parallel region inside it is nearer.
        if (const Breakable* around = innermost({Breakable::Kind::Route, Breakable::Kind::Region});
            around != nullptr && around->kind == Breakable::Kind::Route)
        {
            error(location, "cannot return from a route: a route ends with a reply");
            if (ret.value != nullptr && !isString(*ret.value))
                lower(*ret.value);   // for its own errors
            builder_.CreateBr(routes_.back().next);
            return;
        }
        if (!regions_.empty())   // in a parallel region's body, a function of its own (Parallel.cpp)
        {
            error(location, regions_.back().loop
                                ? "cannot return from a parallel for: its iterations run at once, and none can end "
                                  "the function"
                                : "cannot return from a statement of a parallel block");
            if (ret.value != nullptr)
                lower(*ret.value);   // for its own errors
            builder_.CreateRetVoid();
            return;
        }
        // The value is computed, and converted, before the deferred statements of every block it leaves run (TS
        // 25755): a deferred statement that changes a variable the value read changes nothing it returns.
        const bool returnsVoid = result == ast::Type::Void;
        if (ret.value == nullptr)
        {
            if (!returnsVoid)
                error(location, "non-void function " + quoted(function_->name) + " should return a value");
            runDefers(0);
            if (returnsVoid)
                builder_.CreateRetVoid();
            else
                builder_.CreateRet(poison(result).ir);
            return;
        }
        const Value value = isString(*ret.value) ? refuseString(*ret.value, result, Use::Returning, ret.value->location)
                                                 : lowerAs(*ret.value, result);
        if (returnsVoid)
        {
            error(location, "void function " + quoted(function_->name) + " should not return a value");
            runDefers(0);
            builder_.CreateRetVoid();
            return;
        }
        llvm::Value* returned = convert(value, result, location, Use::Returning);
        runDefers(0);
        builder_.CreateRet(returned);
    }

    llvm::BasicBlock* Lowering::newBlock(const char* name)
    {
        return llvm::BasicBlock::Create(module_.getContext(), name, builder_.GetInsertBlock()->getParent());
    }

    // Branches to `target` unless the block already ends (a return, a break, a continue in it).
    void Lowering::fallThrough(llvm::BasicBlock* target)
    {
        if (!builder_.GetInsertBlock()->hasTerminator())
            builder_.CreateBr(target);
    }

    // A branch on `condition`, the test `test` lowered, to `whenTrue` or `whenFalse`; on a constant (`while (1)`,
    // `if (true)`), to the one it picks alone, as clang branches on one. Whether it is one is the tree's to say
    // (folds()), and its value the IR's, which folds a constant's test against 0 to a constant: what only the other
    // edge would reach is then reached by nothing, so after a `while (1)` without a break the end of a non-void
    // function needs no return (Functions.cpp), as clang's CFG finds. A frozen parameter's test is a constant in the
    // IR too, but no constant to the tree: the branch stays, and the program compiles as it does with a knob. The block
    // the branch does not take is still lowered, for its errors, and the optimiser deletes it.
    void Lowering::branchOn(const ast::Expr& test, llvm::Value* condition, llvm::BasicBlock* whenTrue,
                            llvm::BasicBlock* whenFalse)
    {
        const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(condition);
        if (constant != nullptr && folds(test))
            builder_.CreateBr(constant->isOne() ? whenTrue : whenFalse);
        else
            builder_.CreateCondBr(condition, whenTrue, whenFalse);
    }

    // if.then and if.else join at if.end. A branch that returns never gets there; when neither does, if.end
    // is unreachable, and so is what follows. A constant condition takes one branch (branchOn()). C2y's declarations
    // in its head are a scope around the whole statement, declared before the condition is computed.
    void Lowering::lowerIf(const ast::IfStmt& branch)
    {
        const bool declares = !branch.init.empty();
        if (declares)
        {
            scopes_.emplace_back();
            lowerStatements(branch.init);
        }
        llvm::Value* condition =
            convert(lower(*branch.condition), ast::Type::Bool, branch.condition->location, Use::Condition);
        llvm::BasicBlock* thenBlock = newBlock("if.then");
        llvm::BasicBlock* elseBlock = branch.elseBranch ? newBlock("if.else") : nullptr;
        llvm::BasicBlock* endBlock = newBlock("if.end");
        branchOn(*branch.condition, condition, thenBlock, elseBlock != nullptr ? elseBlock : endBlock);

        builder_.SetInsertPoint(thenBlock);
        lowerScoped(*branch.thenBranch);
        fallThrough(endBlock);
        if (elseBlock != nullptr)
        {
            builder_.SetInsertPoint(elseBlock);
            lowerScoped(*branch.elseBranch);
            fallThrough(endBlock);
        }
        builder_.SetInsertPoint(endBlock);
        if (declares)
            scopes_.pop_back();
    }

    // while.cond tests and branches to while.body or while.end; the body goes back to while.cond. break goes
    // to while.end, continue to while.cond. The branches back carry llvm.loop.mustprogress unless the condition is a
    // constant expression (mustProgress). A constant condition branches to one of the two (branchOn()): `while (1)`
    // reaches while.end only by a break.
    void Lowering::lowerWhile(const ast::WhileStmt& loop)
    {
        llvm::BasicBlock* condBlock = newBlock("while.cond");
        llvm::BasicBlock* bodyBlock = newBlock("while.body");
        llvm::BasicBlock* endBlock = newBlock("while.end");
        const llvm::Instruction* entry = builder_.CreateBr(condBlock);

        builder_.SetInsertPoint(condBlock);
        branchOn(*loop.condition,
                 convert(lower(*loop.condition), ast::Type::Bool, loop.condition->location, Use::Condition), bodyBlock,
                 endBlock);

        builder_.SetInsertPoint(bodyBlock);
        breakables_.push_back({Breakable::Kind::Loop, endBlock, condBlock, deferScopes_.size()});
        lowerScoped(*loop.body);
        breakables_.pop_back();
        fallThrough(condBlock);
        if (!isConstant(*loop.condition))
            mustProgress(condBlock, entry);

        builder_.SetInsertPoint(endBlock);
    }

    namespace
    {
        // Where an int wraps (wraps_, Lowering.h), a for that counts an int of its own up by a constant, `for (int i =
        // a; i < n; i += 2)`, ends where its next step would pass the greatest int: its end becomes the lesser of n and
        // the greatest int - 1 (llvm.smin). C has no such step; wrapped, i would go on below 0, for ever. What it buys
        // is the loop's count: an i + 2 that may wrap has none, and the loop would stay scalar, where nsw lets LLVM
        // vectorise it. It costs a minimum before the loop, and nothing for a step of 1 and `i < n`.
        //
        // `counter` is the int's stack slot, `condition` the loop's, lowered: `i < n`, `i <= n`, or either of i + a
        // constant (`i + poly_lanes() <= n`); and `step` the block of its step. A loop that sets its int anywhere else,
        // or takes its address, is left alone.
        void endBeforeItWraps(const llvm::AllocaInst* counter, llvm::Value* condition, const llvm::BasicBlock* step)
        {
            const auto counts = [&](const llvm::Value* value) {
                const auto* load = llvm::dyn_cast_if_present<llvm::LoadInst>(value);
                return load != nullptr && load->getPointerOperand() == counter;
            };
            // x of `x + k`, k a constant int above 0, and k; or null.
            const auto plus = [](const llvm::Value* value) -> std::pair<const llvm::Value*, std::int64_t> {
                const auto* sum = llvm::dyn_cast<llvm::BinaryOperator>(value);
                if (sum == nullptr || sum->getOpcode() != llvm::Instruction::Add)
                    return {nullptr, 0};
                for (const unsigned constant : {1U, 0U})
                {
                    if (const auto* k = llvm::dyn_cast<llvm::ConstantInt>(sum->getOperand(constant));
                        k != nullptr && k->getSExtValue() > 0)
                        return {sum->getOperand(1 - constant), k->getSExtValue()};
                }
                return {nullptr, 0};
            };
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(condition);
            if (test == nullptr
                || (test->getPredicate() != llvm::CmpInst::ICMP_SLT && test->getPredicate() != llvm::CmpInst::ICMP_SLE)
                || (!counts(test->getOperand(0)) && !counts(plus(test->getOperand(0)).first)))
                return;
            const llvm::StoreInst* stepped = nullptr;
            unsigned stores = 0;
            for (const llvm::User* user : counter->users())
            {
                if (llvm::isa<llvm::LoadInst>(user))
                    continue;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (store == nullptr || store->getPointerOperand() != counter)
                    return;
                ++stores;
                if (store->getParent() == step)
                    stepped = store;
            }
            if (stores != 2 || stepped == nullptr)   // where it starts, and the step
                return;
            const auto [from, by] = plus(stepped->getValueOperand());
            if (!counts(from))
                return;
            // The greatest end from whose last value of i, end - 1 for <, one more step stays an int.
            constexpr std::int64_t greatest = std::numeric_limits<std::int32_t>::max();
            const std::int64_t most = greatest - by + (test->getPredicate() == llvm::CmpInst::ICMP_SLT ? 1 : 0);
            llvm::Value* end = test->getOperand(1);
            const auto* known = llvm::dyn_cast<llvm::ConstantInt>(end);
            if (most == greatest || (known != nullptr && known->getSExtValue() <= most))
                return;
            llvm::IRBuilder<> at(test);
            test->setOperand(1, at.CreateBinaryIntrinsic(llvm::Intrinsic::smin, end,
                                                         at.getInt32(static_cast<std::uint32_t>(most)), {}, "end"));
        }
    } // namespace

    // for (init; cond; step) body: init, then for.cond -> for.body -> for.inc (the step) -> for.cond, until
    // for.end. continue goes to for.inc, so the step still runs. The init's declarations are the loop's. for.inc's
    // branch back carries llvm.loop.mustprogress when there is a condition and it is not a constant expression. With
    // no condition, or a constant one (branchOn()), only a break reaches for.end. Where an int wraps, a loop that no
    // break and no return leaves ends before its step wraps (endBeforeItWraps, above): each of its iterations takes the
    // step, so the ones it loses are ones C leaves undefined.
    void Lowering::lowerFor(const ast::ForStmt& loop)
    {
        scopes_.emplace_back();
        lowerStatements(loop.init);
        llvm::BasicBlock* condBlock = newBlock("for.cond");
        llvm::BasicBlock* bodyBlock = newBlock("for.body");
        llvm::BasicBlock* incBlock = newBlock("for.inc");
        llvm::BasicBlock* endBlock = newBlock("for.end");
        const llvm::Instruction* entry = builder_.CreateBr(condBlock);

        builder_.SetInsertPoint(condBlock);
        llvm::Value* condition = nullptr;
        if (loop.condition)
        {
            condition = convert(lower(*loop.condition), ast::Type::Bool, loop.condition->location, Use::Condition);
            branchOn(*loop.condition, condition, bodyBlock, endBlock);
        }
        else
            builder_.CreateBr(bodyBlock);   // no condition: until a break or a return
        const std::size_t returns = returns_;

        builder_.SetInsertPoint(bodyBlock);
        breakables_.push_back({Breakable::Kind::Loop, endBlock, incBlock, deferScopes_.size()});
        lowerScoped(*loop.body);
        breakables_.pop_back();
        fallThrough(incBlock);

        builder_.SetInsertPoint(incBlock);
        if (loop.step)
            lower(*loop.step);
        builder_.CreateBr(condBlock);
        if (loop.condition && !isConstant(*loop.condition))
            mustProgress(condBlock, entry);
        if (wraps_ && condition != nullptr && returns_ == returns && endBlock->hasNPredecessors(1))
        {
            for (const ast::Stmt& item : loop.init)
            {
                const auto* decl = std::get_if<ast::DeclStmt>(&item.node);
                const Binding* counter = decl != nullptr ? lookup(decl->name) : nullptr;
                if (counter == nullptr)
                    continue;
                if (const auto* slot = llvm::dyn_cast_if_present<llvm::AllocaInst>(counter->slot))
                    endBeforeItWraps(slot, condition, incBlock);
            }
        }

        builder_.SetInsertPoint(endBlock);
        scopes_.pop_back();
    }

    // switch (value) body, as clang lowers it: the value (an int, or a bool promoted to one) goes to LLVM's switch, to
    // which each label adds its value and its block as the body is lowered (lowerLabel), and whose default is the
    // end, sw.epilog, until a default label replaces it. break goes to sw.epilog, and continue to the loop around.
    // Nothing reaches what the body has before its first label (lowerStatement). An operand with an error of its own
    // gives the switch no second error (Value). A value of an enumerated type that does not fold to a constant
    // (folds(), as clang's check folds it: a constant of the top level is one), without a default, gets clang's
    // -Wswitch for the constants no case has (unhandled()). A switch on a string (WG14 N3895's, with lengths in place
    // of NULs) has no instruction: the block its value is computed in ends in a placeholder while the body is lowered,
    // its labels collect their literals, and then the placeholder gives way to their comparisons, in the labels'
    // order (Text.cpp, compareTexts).
    void Lowering::lowerSwitch(const ast::SwitchStmt& branch)
    {
        // C2y's declarations in its head, a scope around the whole statement (lowerIf), made before the jump: no
        // label's sw.zero zeroes them (bypass), since the scopes it zeroes are the body's.
        const bool declares = !branch.init.empty();
        if (declares)
        {
            scopes_.emplace_back();
            lowerStatements(branch.init);
        }
        const Value value = lower(*branch.value);
        const bool text = value.type == ast::Type::String;
        llvm::Value* condition = poison(ast::Type::Int).ir;
        if (ast::arithmeticOf(value.type) == ast::Type::Int)
            condition = convert(value, ast::Type::Int, branch.value->location, Use::Initializing);
        else if (!value.failed && !text)
            error(branch.value->location, "statement requires expression of integer type ("
                                              + quoted(ast::typeName(value.type)) + " invalid)");
        llvm::BasicBlock* endBlock = newBlock("sw.epilog");
        llvm::SwitchInst* instruction = text ? nullptr : builder_.CreateSwitch(condition, endBlock);
        breakables_.push_back({Breakable::Kind::Switch, endBlock, nullptr, deferScopes_.size()});
        switches_.push_back({instruction, scopes_.size(), {}, std::nullopt, false, deferScopes_.size()});
        if (text)
        {
            switches_.back().text = value.ir;
            switches_.back().compare = builder_.CreateUnreachable();
        }
        lowerScoped(*branch.body);
        Switch lowered = std::move(switches_.back());
        switches_.pop_back();
        breakables_.pop_back();
        fallThrough(endBlock);
        if (text)
            compareTexts(lowered, endBlock);
        if (llvm::BasicBlock* last = &endBlock->getParent()->back(); last != endBlock)
            endBlock->moveAfter(last);   // after the labels' blocks, as clang's
        builder_.SetInsertPoint(endBlock);
        if (!value.failed && ast::arithmeticOf(value.type) == ast::Type::Int && !folds(*branch.value))
            unhandled(begin(*branch.value), value.type.enumeration, lowered);
        if (declares)
            scopes_.pop_back();
    }

    // Where `expr` begins: its opening parenthesis when it has one (`(e)`), and its first operand's beginning for an
    // operator written after it (`m->mode`, `e = A`, `a[i]`), as clang places a diagnostic about a whole expression;
    // the tree places those at the operator. The rest begin where the tree places them.
    SourceLocation Lowering::begin(const ast::Expr& expr)
    {
        if (expr.opening)
            return *expr.opening;
        const SourceLocation here = expr.location;
        return std::visit(Overloaded{
                              [&](const ast::BinaryExpr& binary) { return begin(*binary.lhs); },
                              [&](const ast::LogicalExpr& logical) { return begin(*logical.lhs); },
                              [&](const ast::AssignExpr& assign) { return begin(*assign.target); },
                              [&](const ast::ConditionalExpr& conditional) { return begin(*conditional.condition); },
                              [&](const ast::MemberExpr& member) { return begin(*member.base); },
                              [&](const ast::MethodCallExpr& call) { return begin(*call.object); },
                              [&](const ast::IndexExpr& index) { return begin(*index.base); },
                              [&](const ast::IncrementExpr& increment) {
                                  const bool postfix = increment.op == ast::IncrementOp::PostIncrement
                                                       || increment.op == ast::IncrementOp::PostDecrement;
                                  return postfix ? begin(*increment.target) : here;
                              },
                              [&](const ast::NumberExpr&) { return here; },
                              [&](const ast::VariableExpr&) { return here; },
                              [&](const ast::BoolExpr&) { return here; },
                              [&](const ast::UnaryExpr&) { return here; },
                              [&](const ast::CallExpr&) { return here; },
                              [&](const ast::ConstructExpr&) { return here; },
                              [&](const ast::ThisExpr&) { return here; },
                              [&](const ast::CastExpr&) { return here; },
                              [&](const ast::SizeofExpr&) { return here; },
                              [&](const ast::StringExpr&) { return here; },
                              [&](const ast::JsonExpr&) { return here; },
                          },
                          expr.node);
    }

    // clang's -Wswitch, FMinus's one warning: a switch without a default over a value of an enumerated type (one that
    // does not fold to a constant), whose cases miss some of the enumeration's constants, names them, where the value
    // begins, in clang's words and with its note, each value by its first constant and in order of value, as clang
    // lists them: "enumeration value 'C' not handled in switch [-Wswitch]". Nothing when a case is in error, or when
    // the enumeration has no constants yet (C23 declares one ahead of them, `enum Mode : int;`, and a switch before
    // its list knows none). clang's other -Wswitch, a case value that is none of the enumeration's, is not FMinus's;
    // nor is its warning for a constant value that no case has, "no case matching constant switch condition '1'".
    void Lowering::unhandled(SourceLocation location, int enumeration, const Switch& lowered)
    {
        if (enumeration == 0 || lowered.defaultLabel || lowered.erroneous)
            return;
        const auto found = enumerations_.find(enumeration);
        if (found == enumerations_.end())
            return;
        std::vector<std::pair<std::int32_t, std::string>> constants = found->second;
        std::ranges::stable_sort(constants, {}, [](const auto& constant) { return constant.first; });
        std::vector<std::string> missing;
        for (std::size_t i = 0; i < constants.size(); ++i)
        {
            if (i > 0 && constants[i].first == constants[i - 1].first)
                continue;   // a value's first name stands for it
            if (!lowered.cases.contains(constants[i].first))
                missing.push_back(quoted(constants[i].second));
        }
        std::string message;
        switch (missing.size())
        {
        case 0:
            return;
        case 1:
            message = "enumeration value " + missing[0] + " not handled in switch";
            break;
        case 2:
            message = "enumeration values " + missing[0] + " and " + missing[1] + " not handled in switch";
            break;
        case 3:
            message = "enumeration values " + missing[0] + ", " + missing[1] + ", and " + missing[2]
                      + " not handled in switch";
            break;
        default:
            message = std::to_string(missing.size()) + " enumeration values not handled in switch: " + missing[0]
                      + ", " + missing[1] + ", " + missing[2] + "...";
            break;
        }
        diagnostics_.warning(location, message + " [-Wswitch]", {Diagnostic{location, "add missing switch cases", {}}});
    }

    namespace
    {
        // The name a case label's value is written as, `A` in `case A:` and `case (int)A:`, or none: clang names it so
        // in a duplicate's message.
        std::string labelName(const ast::Expr* value)
        {
            while (const auto* cast = std::get_if<ast::CastExpr>(&value->node))
                value = cast->operand.get();
            const auto* variable = std::get_if<ast::VariableExpr>(&value->node);
            return variable != nullptr ? variable->name : "";
        }
    } // namespace

    // A case label (`value`) or default (none), and the statement it labels, if any: a block of its own, sw.bb or
    // sw.default, into which the code before it falls, and which the innermost switch jumps to for its value. The
    // value is an integer constant expression (Constants.cpp). A label outside a switch, two of one value and two
    // defaults are clang's errors, the duplicates with a note at the label before. A switch cannot jump into a
    // parallel region inside it: the region's body is a function of its own (Parallel.cpp).
    void Lowering::lowerLabel(SourceLocation location, const ast::Expr* value, const ast::StmtPtr& body)
    {
        const std::string keyword = value != nullptr ? "'case'" : "'default'";
        const auto around = std::ranges::find_if(breakables_.rbegin(), breakables_.rend(), [](const Breakable& b) {
            return b.kind != Breakable::Kind::Loop;
        });
        const bool inSwitch = std::ranges::any_of(breakables_, [](const Breakable& b) {
            return b.kind == Breakable::Kind::Switch;
        });
        Switch* branch = nullptr;
        if (!inSwitch)
            error(location, keyword + " statement not in switch statement");
        else if (around->kind == Breakable::Kind::Region)
            error(location, keyword + (regions_.back().loop ? " cannot jump into a parallel for"
                                                             : " cannot jump into a statement of a parallel block"));
        else if (around->kind == Breakable::Kind::Defer)   // TS 25755: no switch jumps into a deferred statement
            diagnostics_.error(location, "cannot jump from switch statement to this case label",
                               {Diagnostic{around->location, "jump enters a defer statement", {}}});
        else if (around->kind == Breakable::Kind::Route)   // nor into a route, which only its serve enters
            diagnostics_.error(location, "cannot jump from switch statement to this case label",
                               {Diagnostic{around->location, "jump enters a route", {}}});
        else
            branch = &switches_.back();
        // Nor into a defer's scope, the rest of its block after it: past a defer reached in a block of the switch's
        // body that holds the label, clang's error, and a note at each defer, the last reached first. Nor into a
        // within block, past where its scope begins, whose end would end a scope the jump never began (Within.cpp).
        if (branch != nullptr)
        {
            std::vector<Diagnostic> bypassed;
            for (std::size_t block = deferScopes_.size(); block-- > branch->defers;)
            {
                const std::vector<Deferred>& reached = deferScopes_[block].reached;
                for (auto deferred = reached.rbegin(); deferred != reached.rend(); ++deferred)
                    bypassed.push_back(Diagnostic{deferred->location,
                                                  deferred->within != nullptr ? "jump enters a 'within' block"
                                                                              : "jump bypasses defer statement",
                                                  {}});
            }
            if (!bypassed.empty())
                diagnostics_.error(location, "cannot jump from switch statement to this case label",
                                   std::move(bypassed));
        }

        llvm::BasicBlock* block = newBlock(value != nullptr ? "sw.bb" : "sw.default");
        fallThrough(block);
        if (branch != nullptr && value != nullptr && branch->instruction == nullptr)
            textCase(*branch, *value, block);   // a switch on a string's (Text.cpp)
        else if (branch != nullptr && value != nullptr)
        {
            const std::optional<std::int32_t> constant = integerConstant(*value);
            if (!constant)
                branch->erroneous = true;
            else
            {
                const CaseLabel label{value->location, labelName(value)};
                const auto [previous, added] = branch->cases.try_emplace(*constant, label);
                if (added)
                    branch->instruction->addCase(builder_.getInt32(static_cast<std::uint32_t>(*constant)),
                                                 bypass(*branch, block));
                else
                {
                    branch->erroneous = true;
                    // clang's: the value's name when both are written as one, else both names (or the number)
                    const std::string number = std::to_string(*constant);
                    const std::string before = previous->second.name.empty() ? number : previous->second.name;
                    const std::string now = label.name.empty() ? number : label.name;
                    diagnostics_.error(label.location,
                                       before == now ? "duplicate case value " + quoted(now)
                                                     : "duplicate case value: " + quoted(before) + " and "
                                                           + quoted(now) + " both equal " + quoted(number),
                                       {Diagnostic{previous->second.location, "previous case defined here", {}}});
                    previous->second = label;   // clang compares each label with the one of its value before it
                }
            }
        }
        else if (branch != nullptr)
        {
            if (branch->defaultLabel)
                diagnostics_.error(location, "multiple default labels in one switch",
                                   {Diagnostic{*branch->defaultLabel, "previous case defined here", {}}});
            else
            {
                branch->defaultLabel = location;
                if (branch->instruction != nullptr)
                    branch->instruction->setDefaultDest(bypass(*branch, block));
                else
                    branch->otherwise = bypass(*branch, block);
            }
        }
        builder_.SetInsertPoint(block);
        if (body)
            lowerStatement(*body);
    }

    // Where the switch's jump to `label` lands: the label's block, or, when declarations of the switch's body are in
    // scope there (before the label in its block, or in a block or a loop around it), a block, sw.zero, that zeroes
    // each of their variables and goes on to the label's. C allows the jump and leaves such a variable indeterminate;
    // FMinus starts every variable at 0, so it is 0 there too, as if its declaration had run without an initialiser.
    // (An enumerator holds no memory, and a const table is a constant of the module, Memory.cpp: neither is zeroed.)
    llvm::BasicBlock* Lowering::bypass(const Switch& branch, llvm::BasicBlock* label)
    {
        std::vector<std::tuple<std::string, std::size_t, Binding>> passed;
        for (std::size_t scope = branch.base; scope < scopes_.size(); ++scope)
        {
            for (const auto& [name, binding] : scopes_[scope])
            {
                if (binding.slot != nullptr && !llvm::isa<llvm::GlobalVariable>(binding.slot))
                    passed.emplace_back(name, scope, binding);
            }
        }
        if (passed.empty())
            return label;
        std::ranges::sort(passed, {}, [](const auto& variable) {   // by name: the same IR every time
            return std::pair(std::get<0>(variable), std::get<1>(variable));
        });
        const llvm::IRBuilderBase::InsertPointGuard resume(builder_);
        llvm::BasicBlock* zeroes = newBlock("sw.zero");
        builder_.SetInsertPoint(zeroes);
        for (const auto& [name, scope, binding] : passed)
        {
            if (ast::isArray(binding.type) || ast::isModule(binding.type))
                zero(binding.slot, binding.type);
            else
                builder_.CreateStore(llvm::Constant::getNullValue(typeOf(binding.type)), binding.slot);
        }
        builder_.CreateBr(label);
        return zeroes;
    }

    // The initialiser is lowered before the name is bound, so `float x = x;` reads an outer x. Without one,
    // the variable starts at 0. An array's size is worked out first (sized, Constants.cpp: an integer constant
    // expression, or its list's length). An array or a module starts at 0 too (a memset), and then takes its
    // initialiser: an array its list's elements, a module a copy of another. A const array of constants is stored
    // once instead (declareConstArray, Memory.cpp).
    void Lowering::declareVariable(SourceLocation location, const ast::DeclStmt& decl)
    {
        refuseAttributes(decl);
        const auto declare = [&](llvm::Value* slot, bool isConst, ast::Type type) {
            if (!bind(decl.name, Binding{slot, isConst, type, location}))
                redefinition(location, decl.name, false, scopes_.back().at(decl.name));
        };
        ast::Type type = decl.type;
        if (ast::isArray(type))
            type = declaredArray(location, decl, type);   // its initialiser's error says why when it has `= expr`
        if (type == ast::Type::Void)
        {
            error(location, "variable has incomplete type 'void'");
            type = ast::Type::Float;   // so its uses report no more errors
        }
        if (!checkType(location, type) && type != ast::Type::Char)   // likewise (a char stays a byte)
            type = ast::isArray(type) ? floatsLike(type) : ast::Type::pointerTo(ast::Kind::Float, type.pointeeConst);
        if (decl.isConst && ast::isArray(type) && !decl.init && !ast::isModule(ast::elementOf(type)))
        {
            // A table: a constant of the module when its list is constants, a local otherwise (Memory.cpp).
            declare(declareConstArray(decl, type), true, type);
            return;
        }
        if (ast::isArray(type) || ast::isModule(type))
        {
            llvm::AllocaInst* slot = allocate(typeOf(type), decl.name);
            zero(slot, type);
            if (decl.init && isString(*decl.init) && ast::isArray(type) && !ast::hasRows(type)
                && ast::pointee(type) == ast::Type::Char)   // C's `char name[8] = "abc";` (Text.cpp)
                initializeChars(decl.init->location, slot, type, std::get<ast::StringExpr>(decl.init->node));
            else if (decl.init)
            {
                const Value value = lower(*decl.init);
                if (ast::isArray(type))
                    error(location, "array initializer must be an initializer list");
                else if (value.type == type)
                    copy(slot, value.ir, type);
                else if (!value.failed)   // else its own error says why (Value)
                    incompatible(location, Use::Initializing, value.type, type);
            }
            if (decl.hasList && ast::isArray(type))
                initializeArray(location, slot, type, decl);
            else if (decl.hasList)
                error(location, "a module takes no initializer list: its fields start at 0 (set them in a method, "
                                "such as init)");
            declare(slot, decl.isConst, type);
            return;
        }
        if (decl.hasList)
            error(location, "FMinus takes an initializer list for an array only");
        const auto initial = [&] {
            return isString(*decl.init) ? refuseString(*decl.init, type, Use::Initializing, location)
                                        : lowerAs(*decl.init, type);
        };
        llvm::Value* value = decl.init ? convert(initial(), type, location, Use::Initializing)
                                       : llvm::Constant::getNullValue(typeOf(type));
        llvm::AllocaInst* slot = allocate(typeOf(type), decl.name);
        builder_.CreateStore(value, slot);
        declare(slot, decl.isConst, type);
    }

    // `when (c) s`: c computed once, as an if's condition (a poly bool is the error it is there: a when is one
    // decision); `was`, the when's own bool in the instance of the method's module (whenFields_, after the declared
    // fields), loaded and then given c, before s runs; and s, in when.then, when c is true and `was` false. A compare,
    // a load, a store and a branch: in a loop over samples, a rising edge each time round. Outside a method it has no
    // instance to keep its state in, an error that says so; in a parallel region it would change the module from
    // several threads at once, which the region's checks refused (Parallel.cpp). Either way it is lowered as an if, for
    // its other errors.
    void Lowering::lowerWhen(SourceLocation location, const ast::WhenStmt& when)
    {
        const ast::Module* module = function_ != nullptr ? function_->module : nullptr;
        if (module == nullptr)
            error(location, "a 'when' keeps its state, one bool, in the instance of the module whose method it is in, "
                            "and " + quoted(function_ != nullptr ? function_->name : "this") + " is no method: move it "
                            "into a method of a module");
        llvm::Value* condition =
            convert(lower(*when.condition), ast::Type::Bool, when.condition->location, Use::Condition);
        const auto field = whenFields_.find(&when);
        if (module != nullptr && regions_.empty() && field != whenFields_.end())
        {
            llvm::Value* state =
                builder_.CreateStructGEP(structs_.at(module), self(), field->second, "when.was");
            llvm::LoadInst* was = builder_.CreateLoad(builder_.getInt1Ty(), state, "was");
            tag(was, ast::Type::Bool);
            tag(builder_.CreateStore(condition, state), ast::Type::Bool);
            condition = builder_.CreateAnd(condition, builder_.CreateNot(was, "armed"), "when.fires");
        }
        llvm::BasicBlock* thenBlock = newBlock("when.then");
        llvm::BasicBlock* endBlock = newBlock("when.end");
        builder_.CreateCondBr(condition, thenBlock, endBlock);
        builder_.SetInsertPoint(thenBlock);
        lowerScoped(*when.body);
        fallThrough(endBlock);
        builder_.SetInsertPoint(endBlock);
    }

    // A local's attributes, or a constant's of the top level: C23 lets a declarator have them, and FMinus gives them
    // to a module's fields and parameters only, for the host (checkAttributes). The first is the error, in clang's
    // words for an attribute on what it does not apply to.
    void Lowering::refuseAttributes(const ast::DeclStmt& decl)
    {
        if (!decl.attributes.empty())
            error(decl.attributes.front().location,
                  quoted(decl.attributes.front().name) + " attribute only applies to a module's fields and parameters");
    }

    // `name`, declared at `location` as an enumeration constant or a variable, where `previous` already has it in the
    // same scope: clang's words for each pair (two variables' without the note, as FMinus has always reported them).
    // Clang says "as different kind of symbol" only when the enumeration constant came first; a constant after a
    // variable, a parameter or a constant of the top level is a plain redefinition, with its note.
    void Lowering::redefinition(SourceLocation location, const std::string& name, bool enumerator,
                                const Binding& previous)
    {
        const std::vector<Diagnostic> before{Diagnostic{previous.location, "previous definition is here", {}}};
        if (enumerator && previous.enumerator)
            diagnostics_.error(location, "redefinition of enumerator " + quoted(name), before);
        else if (enumerator)
            diagnostics_.error(location, "redefinition of " + quoted(name), before);
        else if (previous.enumerator)
            diagnostics_.error(location, "redefinition of " + quoted(name) + " as different kind of symbol", before);
        else
            error(location, "redefinition of " + quoted(name));
    }
} // namespace fminus::ir::detail
