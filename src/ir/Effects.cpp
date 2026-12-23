// src/ir/Effects.cpp: clang's function effects, [[clang::nonallocating]] and [[clang::nonblocking]], after a function's
// parameter list (C23's attribute syntax), checked as clang's -Wfunction-effects checks them, but as errors. They are
// what keeps the heap off the audio thread: a kernel marked nonblocking can call no malloc, however far down.
//
//   nonallocating   the function allocates and frees nothing: it calls no malloc, calloc or free, and makes and
//                   frees no FFT plan (fft_create, fft_create_complex, fft_destroy; a transform is fine), nor any
//                   other builtin of the runtime that allocates (RuntimeEffect::Allocates, Calls.cpp).
//   nonblocking     and nothing else that might wait: no builtin that blocks (RuntimeEffect::Blocks, which a
//                   nonallocating function may call), and no external function (a prototype the program does not
//                   define) unless its own prototype is marked nonblocking too.
//
// A within block (Within.cpp) is recorded as a call of its own (kWithinCall): its begin allocates and its end waits,
// so both refuse it, a nonblocking function in the words it refuses http_wait in, a nonallocating one in clang's words
// for an allocation that is no call ("must not allocate or deallocate memory").
//
// So a builtin of the runtime is in one of three classes: it allocates (refused in both), it blocks (refused in a
// nonblocking function only), or it is wait-free (bytes_floats, fft_forward: allowed in both).
//
// A call is fine when it goes to a builtin of <math.h> (as clang trusts its own), to a function marked with the effect
// (or the stronger one: nonblocking includes nonallocating), or to a function of the program, unmarked, whose body is
// fine by the same rule: clang infers the effect through calls whose definitions it sees, and here every definition
// is seen. An external function must say so in its prototype. A call that is not fine is an error at the call, and
// notes follow the calls down to what is wrong, as clang's notes do.
//
// lowerCall records every call as it lowers it (calls_); checkEffects runs once every body is lowered.
#include "ir/Lowering.h"

namespace fminus::ir::detail
{
    namespace
    {
        const char* effectName(Lowering::Effect effect)
        {
            return effect == Lowering::Effect::NonBlocking ? "nonblocking" : "nonallocating";
        }

        // What a call of `callee` does that `effect` refuses, after "must not" (an error) or "because it" (a note): a
        // call of it, or for a within block (Within.cpp), the wait at its end, in http_wait's words, under
        // nonblocking, and its begin's allocation, in clang's words for one, under nonallocating.
        std::string refused(const std::string& callee, const std::string& effect, bool note)
        {
            if (callee == kWithinCall && effect == "nonallocating")
                return note ? "allocates or deallocates memory" : "allocate or deallocate memory";
            const std::string name = callee == kWithinCall ? "http_wait" : callee;
            return std::string(note ? "calls" : "call") + " non-'" + effect + "' function " + quoted(name);
        }
    } // namespace

    // The effect a declaration states: the strongest of its attributes. An attribute FMinus does not know is an
    // error, where clang only warns that it ignores it.
    Lowering::Effect Lowering::declaredEffect(const ast::Function& function)
    {
        Effect effect = Effect::None;
        for (const ast::Attribute& attribute : function.attributes)
        {
            if (attribute.name == "clang::nonblocking")
                effect = Effect::NonBlocking;
            else if (attribute.name == "clang::nonallocating")
                effect = std::max(effect, Effect::NonAllocating);
            else
                error(attribute.location, "unknown attribute " + quoted(attribute.name)
                                              + ": FMinus has clang::nonallocating and clang::nonblocking");
        }
        return effect;
    }

    Lowering::Effect Lowering::effectOf(const std::string& name) const
    {
        const auto found = effects_.find(name);
        return found == effects_.end() ? Effect::None : found->second;
    }

    // Why a call of `callee` breaks `required`: the notes that explain it (none for an allocation builtin, which needs
    // no explaining), or nothing when the call is fine. `looked` holds the functions looked into so far for the effect,
    // and one of them adds nothing: it is being looked into (recursion), or it was, and nothing was wrong with it,
    // since a look ends at the first call that is not fine. So each function is looked into once, however many calls
    // reach it.
    std::optional<std::vector<Diagnostic>> Lowering::unsafe(const std::string& callee, Effect required,
                                                             std::unordered_set<std::string>& looked)
    {
        if (allocates(callee) || callee == kWithinCall)   // a within allocates where it begins
            return std::vector<Diagnostic>{};
        if (blocks(callee))
            return required == Effect::NonBlocking ? std::optional(std::vector<Diagnostic>{}) : std::nullopt;
        const auto found = functions_.find(callee);
        if (found == functions_.end() || effectOf(callee) >= required)
            return std::nullopt;   // undeclared (an error of its own), or marked: its own definition is checked
        const std::string effect = effectName(required);
        const ast::Function& function = *found->second;
        if (!function.isDefinition)
            return std::vector<Diagnostic>{{function.location,
                                            "declaration cannot be inferred '" + effect
                                                + "' because it has no definition in this program",
                                            {}}};
        if (!looked.insert(callee).second)
            return std::nullopt;
        std::optional<std::vector<Diagnostic>> notes;
        for (const CallSite& call : calls_[callee])
        {
            if (auto inner = unsafe(call.callee, required, looked))
            {
                notes = std::vector<Diagnostic>{{call.location,
                                                 "function cannot be inferred '" + effect + "' because it "
                                                     + refused(call.callee, effect, true),
                                                 {}}};
                notes->insert(notes->end(), inner->begin(), inner->end());
                break;
            }
        }
        return notes;
    }

    // Every call of every function marked with an effect, checked against it: an error at each call that breaks it.
    void Lowering::checkEffects(const ast::Program& program)
    {
        std::map<Effect, std::unordered_set<std::string>> looked;
        for (const ast::Function& function : program.functions)
        {
            const auto found = functions_.find(function.name);
            if (!function.isDefinition || found == functions_.end() || found->second != &function)
                continue;
            const Effect effect = effectOf(function.name);
            if (effect == Effect::None)
                continue;
            for (const CallSite& call : calls_[function.name])
            {
                if (std::optional<std::vector<Diagnostic>> notes = unsafe(call.callee, effect, looked[effect]))
                {
                    looked[effect].clear();   // it holds what led to the error, which another call may reach
                    const std::string name = effectName(effect);
                    diagnostics_.error(call.location,
                                       "function with '" + name + "' attribute must not "
                                           + refused(call.callee, name, false),
                                       std::move(*notes));
                }
            }
        }
    }
} // namespace fminus::ir::detail
