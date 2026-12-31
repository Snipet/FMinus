// src/frontend/Frontend.cpp
#include "frontend/Frontend.h"

#include "frontend/Scanner.h"

#include "frontend/Lexer.yy.hpp"   // the reentrant scanner's API: fminuslex_init_extra, fminus_scan_bytes, ...

#include <climits>
#include <stdexcept>

namespace fminus::frontend
{
    namespace
    {
        // A reentrant scanner reading `source` from memory, released however parsing ends: with it, the buffers of
        // the #includes still being read when a syntax error stopped the parser.
        class ScannerHandle
        {
        public:
            ScannerHandle(std::string_view source, ScannerState& state)
                : state_(state)
            {
                if (fminuslex_init_extra(&state, &scanner_) != 0)
                    throw std::runtime_error("fminus: cannot create the scanner");
                buffer_ = fminus_scan_bytes(source.data(), static_cast<int>(source.size()), scanner_);
            }
            ~ScannerHandle()
            {
                // The innermost first: it is the current buffer, which Flex then forgets.
                for (auto open = state_.open.rbegin(); open != state_.open.rend(); ++open)
                    fminus_delete_buffer(static_cast<YY_BUFFER_STATE>(open->buffer), scanner_);
                fminus_delete_buffer(buffer_, scanner_);
                fminuslex_destroy(scanner_);
            }
            ScannerHandle(const ScannerHandle&) = delete;
            ScannerHandle& operator=(const ScannerHandle&) = delete;

            yyscan_t get() const
            {
                return scanner_;
            }

        private:
            ScannerState& state_;
            yyscan_t scanner_ = nullptr;
            YY_BUFFER_STATE buffer_ = nullptr;
        };
    } // namespace

    std::optional<ast::Program> parse(std::string_view source, Diagnostics& diagnostics, const IncludeResolver& include,
                                      const Defines& defines)
    {
        if (source.size() > static_cast<std::size_t>(INT_MAX))
        {
            diagnostics.error({}, "the source is too long");
            return std::nullopt;
        }
        ParseContext context{{}, diagnostics};
        ScannerState state;
        state.context = &context;
        state.diagnostics = &diagnostics;
        state.include = include ? &include : nullptr;
        state.read.insert(diagnostics.fileName());
        for (const auto& [name, value] : defines)
        {
            if (const std::optional<std::string> wrong = macroNameError(name))
            {
                diagnostics.error({}, "invalid macro definition '" + name + "': " + *wrong);
                return std::nullopt;
            }
            state.macros.emplace(name, normalisedValue(value));
        }
        for (const PredefinedMacro& macro : predefinedMacros())   // after the host's, which may not name one
        {
            if (macro.defined)
                state.macros.emplace(std::string(macro.name), "1");
        }
        ScannerHandle scanner(source, state);
        Parser parser(scanner.get(), context);
        try
        {
            if (parser.parse() != 0 || diagnostics.hasErrors())
                return std::nullopt;
        }
        catch (const ast::TooDeep& deep)   // from a rule's node: the parser has let go of what it held
        {
            diagnostics.error(deep.location, deep.message);
            return std::nullopt;
        }
        return std::move(context.program);
    }
} // namespace fminus::frontend
