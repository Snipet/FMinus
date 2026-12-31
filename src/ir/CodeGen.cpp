// src/ir/CodeGen.cpp: FMinus's syntax tree to LLVM IR (CodeGen.h), where the code generator's parts combine.
//
// Two passes over the program. The first declares every function, from its prototypes and its definition, so calls
// may come before definitions (C needs a prototype for that; FMinus does not). A function with prototypes and no
// definition is external. The second pass lowers each body with an IRBuilder.
//
// Variables have C's semantics: every parameter and local is a stack slot (an alloca in the entry block), read with a
// load and written with a store. The pipeline's mem2reg (-O1 and up) turns the slots back into SSA values, as for
// clang's output, so `fminus -O0` looks like `clang -O0`. Scopes nest as C's do: parameters and the body's
// declarations share the outermost scope, and a block may shadow an outer name. After an error the lowering goes on
// with a poison value, so one run reports every error; the wording follows clang's.
//
// The parts are one class, Lowering (Lowering.h), whose members are defined by what they lower: types and conversions
// (Types.cpp), functions (Functions.cpp), statements (Statements.cpp), expressions (Expressions.cpp), calls and
// builtins (Calls.cpp), the math builtins' modes (Math.cpp), vectors (Vectors.cpp), memory (Memory.cpp), modules
// (Modules.cpp). This file runs them, and then what needs every body: the check of the functions' effects (Effects.cpp),
// where an int wraps the ends of the loops that count one up (Wraps.cpp), and under Denormals::Flush the entry points'
// wrappers (Denormals.cpp).
#include "ir/CodeGen.h"

#include "ir/Lowering.h"
#include "opt/BoundsCheck.h"
#include "opt/KnobVersioning.h"
#include "opt/LoopBudget.h"
#include "support/DeepStack.h"
#include "support/HostTarget.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <memory>
#include <string>

namespace fminus::ir
{
    namespace detail
    {
        Lowering::Lowering(llvm::Module& module, Diagnostics& diagnostics, const Options& options)
            : module_(module)
            , diagnostics_(diagnostics)
            , builder_(module.getContext(), DenormalFolder(options.denormals == Denormals::Flush))
            , polyLanes_(options.polyLanes)
            , math_(options.math)
            , bindings_(options.parameters)
            , strictAliasing_(options.strictAliasing)
            , denormals_(options.denormals)
            , targetTriple_(options.targetTriple)
            , arm64_(llvm::Triple(targetTriple_.empty() ? llvm::sys::getProcessTriple() : targetTriple_).isAArch64())
            , threads_(options.threads)
            , boundsCheck_(options.boundsCheck)
            , wraps_(options.loopBudget || options.boundsCheck)
        {
        }

        // Pass 1 declares every function (a module's methods among them), so calls may come before definitions; pass
        // 2 goes through the file in order, as C's file scope does, so that each declaration sees what is declared
        // before it: the enumerations of the top level and the modules (Constants.cpp), the modules, each laid out
        // where it is (Modules.cpp: a field's array may be sized by an enumeration constant before it), the top
        // level's constants (Constants.cpp), and the functions, whose bodies it lowers there. A prototype that no
        // definition followed and that names libm's function then gets what libm's does (describeLibm), and every
        // function marked nonallocating or nonblocking is checked against its calls. Where an int wraps, the loops
        // that count one up then end before it does (endBeforeWraps), which needs every body, and the calls in it.
        // Under Denormals::Flush, last, every definition is marked flushing and the entry points are wrapped, which
        // needs every call known (Denormals.cpp).
        void Lowering::lower(const ast::Program& program)
        {
            program_ = &program;
            prepareModules(program);
            for (const ast::Function& function : program.functions)
                declare(function);
            // A function the program declares and never defines is a C function of the process, which C's ABI passes
            // a struct to by rules of each platform's own: a string is no parameter or result of one, for now.
            for (const ast::Function& function : program.functions)
            {
                const auto found = functions_.find(function.name);
                const bool text = function.returnType == ast::Type::String
                                  || std::ranges::any_of(function.params, [](const ast::Param& param) {
                                         return param.type == ast::Type::String;
                                     });
                if (text && found != functions_.end() && found->second == &function && !function.isDefinition)
                    error(function.location, "an external function cannot take or return a 'string' yet: C passes a "
                                             "struct by each platform's own rules; define " + quoted(function.name)
                                             + " in the program, or pass string_data(s) and string_size(s)");
            }
            // The next enumeration, constant and module, each in source order; between them, a constant before the
            // enumerations and the modules declared after it, an enumeration of the top level before the modules
            // after it, a module's own inside it (layOut). Each before the functions after it.
            std::size_t enums = 0;
            std::size_t constants = 0;
            std::size_t modules = 0;
            const auto declareBefore = [&](std::size_t position) {
                for (;;)
                {
                    function_ = nullptr;   // at the file's scope: no function's names, no module's fields
                    scopes_.clear();
                    const ast::Enum* enumeration = enums < program.enums.size() ? &program.enums[enums] : nullptr;
                    const ast::Constant* constant =
                        constants < program.constants.size() ? &program.constants[constants] : nullptr;
                    const ast::Module* module = modules < program.modules.size() ? program.modules[modules].get()
                                                                                 : nullptr;
                    if (constant != nullptr && constant->position <= position && constant->enums <= enums
                        && constant->modules <= modules)
                    {
                        defineConstant(*constant);
                        ++constants;
                    }
                    else if (enumeration != nullptr && enumeration->module == nullptr
                             && enumeration->position <= position && enumeration->modules <= modules)
                    {
                        declareEnum(*enumeration);
                        ++enums;
                    }
                    else if (module != nullptr && module->position <= position)
                    {
                        layOut(*module, enums);
                        ++modules;
                    }
                    else
                        return;
                }
            };
            for (std::size_t f = 0; f < program.functions.size(); ++f)
            {
                declareBefore(f);
                const ast::Function& function = program.functions[f];
                checkSizes(function);
                const auto found = functions_.find(function.name);
                if (function.isDefinition && found != functions_.end() && found->second == &function)
                    define(function);   // the accepted definition, not a rejected duplicate
            }
            declareBefore(program.functions.size());
            checkRouteOverlaps();   // every route is known now: no two one request could match (WebServer.cpp)
            finishWebRoutes();      // and the table http_listen hands the library
            describeLibm();
            checkEffects(program);
            if (wraps_ && !diagnostics_.hasErrors())
                endBeforeWraps();
            if (denormals_ == Denormals::Flush && !diagnostics_.hasErrors())
                flushDenormals(program);
        }
    } // namespace detail

    std::unique_ptr<llvm::Module> lower(const ast::Program& program, llvm::LLVMContext& context,
                                        Diagnostics& diagnostics, const Options& options)
    {
        auto module = std::make_unique<llvm::Module>(diagnostics.fileName(), context);
        module->setSourceFileName(diagnostics.fileName());
        if (!options.dataLayout.empty())
            module->setDataLayout(options.dataLayout);
        // Knob versioning's budget goes with the module: the JIT optimises it later, where only the module arrives.
        module->addModuleFlag(llvm::Module::Min, opt::kVersionsFlag, options.knobVersions);
        // How its math builtins were lowered, for optimiseModule (support/HostTarget.h), which gives the fast mode's
        // pipeline the vector math library and the others none. Two modules lowered in different modes cannot be
        // linked into one.
        const char* math = options.math == Math::Vector ? "vector" : options.math == Math::Libm ? "libm" : "fast";
        module->addModuleFlag(llvm::Module::Error, kMathFlag, llvm::MDString::get(context, math));
        // The loop budget's flag, for the pass at the end of the pipeline, and the budget itself, defined before any
        // function; and the bounds checks' flag and record, the same way. The JIT learns a module's symbols when it is
        // added, before it is optimised, so each is there from the start. A function of its name would be a second
        // symbol of that name: an error, and then no global, so that the rest lowers as it would and reports what else
        // is wrong.
        const auto reserved = [&](const char* symbol, const std::string& who, const std::string& what) {
            for (const ast::Function& function : program.functions)
            {
                if (function.module == nullptr && function.name == symbol)
                {
                    diagnostics.error(function.location, who + " '" + symbol + "' for " + what
                                                             + ", and this program declares a function of that name: "
                                                               "rename it");
                    return true;
                }
            }
            return false;
        };
        if (options.loopBudget)
        {
            module->addModuleFlag(llvm::Module::Max, opt::kLoopBudgetFlag, 1);
            if (!reserved(opt::kLoopBudgetSymbol, "the loop budget reserves", "its counter"))
                opt::loopBudgetGlobal(*module);
        }
        if (options.boundsCheck)
        {
            module->addModuleFlag(llvm::Module::Max, opt::kBoundsCheckFlag, 1);
            if (!reserved(opt::kBoundsSymbol, "the bounds checks reserve", "their record"))
                opt::boundsGlobal(*module);
        }
        onDeepStack([&] { detail::Lowering(*module, diagnostics, options).lower(program); });   // it recurses
        if (diagnostics.hasErrors())
            return nullptr;
        return module;
    }
} // namespace fminus::ir
