/* src/frontend/Lexer.l: the scanner of FMinus v0, C's tokens (Flex 2.6; reentrant, prefixed "fminus", read from
 * memory). It returns Bison's symbols (Parser.y) with their locations, which it keeps in the scanner's state
 * (Scanner.h).
 *
 * Comments are C's: // to the end of the line, and block comments, which do not nest. String literals are C's, with C's
 * escapes, and FMinus has them as an attribute's arguments, a builtin's and values of its type string (Parser.y): the
 * token's value is the string's characters, its escapes resolved, and where in the token each one is spelt
 * (stringValue). Constants are C's:
 * floating ones (1.5, 1., .5, 2e3, 1.5e-3f, hex
 * floats such as 0x1.8p1 and 0x1p-3f) and integer ones (2, 010 in octal, 0x1F in hex), one token whose spelling tells
 * the code generator which. The f or F suffix is allowed only where C allows it
 * (not on 2; in 0x1F the F is a digit), and is kept in the spelling. A floating constant without one is a float or a
 * double by where it is used, which the code generator decides (ir/Expressions.cpp, lowerAs).
 * To add a token: a rule here, its %token in Parser.y. Keywords come before {IDENTIFIER}: with equal lengths, Flex
 * picks the earlier rule. A keyword's rule is all macroNameError needs to refuse it as a macro's name: it reads the name
 * with this scanner. An identifier that names a module declared so far is a type, MODULE_NAME (ParseContext.h).
 *
 * A line that starts with # (after spaces) is a directive, C's preprocessor's. `#include "file"` reads the file there,
 * as C does (through the IncludeResolver the front end was given), and `#pragma ...` is ignored, as C ignores the
 * pragmas it does not know. Each file is read once: an #include of a file read already (the program's own too) reads
 * nothing, as if every file began with #pragma once. The scanner reads an included file from a buffer of its own and
 * goes back to the one it interrupted at the file's end; its locations point at the file (SourceFile), whose index in
 * the Diagnostics names it in the messages.
 * The conditionals are C's: #if, #ifdef, #ifndef, #elif, #else and #endif, and C23's #elifdef and #elifndef, on
 * macros that #define and #undef define and the host gives (Frontend.h's Defines). A group that is skipped is the
 * start condition SKIPPED, in which the scanner reads only comments, string literals (whose text is no comment), line
 * ends and the conditionals' lines: its text is never scanned, so it need not be FMinus. A macro is read only in
 * conditions (Preprocessor.h): its name in code is an error. A directive is one line, which its # begins (after
 * spaces): a # after a comment that begins its line is an error, where C reads a directive (ScannerState::lineStart),
 * and a block comment in a directive's line, in any group, must end on it.
 */
%option reentrant noyywrap nounput noinput nounistd never-interactive batch
%option prefix="fminus"
%option extra-type="fminus::frontend::ScannerState*"

%x BLOCK_COMMENT SKIPPED

%top{
// Before anything Flex generates: the parser's types, the scanner's state type and YY_DECL.
#include "frontend/Scanner.h"
}

%{
#include <algorithm>
#include <climits>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using Parser = fminus::frontend::Parser;

namespace
{
    // The directive on one line, `text` (its first # after spaces), at the scanner's location: the file an #include
    // reads, registered with the Diagnostics and the scanner's files, or nothing (a #pragma, an #include of a file
    // read already, C's empty directive #, a macro's definition, a conditional, any line of a skipped group). Throws
    // the directive's error.
    std::optional<fminus::frontend::IncludedFile> directive(fminus::frontend::ScannerState& state,
                                                            std::string_view text);

    // The error of a macro's name in code.
    std::string macroInCode(const std::string& name);

    // A string literal's characters, `literal` its token at `where`, quotes and all: C's escapes resolved, and each
    // byte's offset in the token (its character's, or its escape's backslash's). Throws an escape's error.
    fminus::frontend::StringToken stringValue(const fminus::frontend::location& where, std::string_view literal);

    // A handle type's word (Ast.h's Handle): a type, as a vector type's is.
    Parser::symbol_type handleType(fminus::ast::Handle handle, const fminus::frontend::location& where)
    {
        return Parser::make_HANDLE_TYPE(fminus::ast::Type::handleType(handle), where);
    }

    // One more bracket open, of the kind `open` counts, at `where`: clang's limit and its error. (A closing one takes
    // it back; one that closes none is the parser's error.)
    void nest(const fminus::frontend::location& where, int& open)
    {
        constexpr int kMost = 256;   // clang's -fbracket-depth
        if (++open > kMost)
            throw Parser::syntax_error(where, "bracket nesting level exceeded maximum of " + std::to_string(kMost));
    }

    // The error of a # after a comment that begins its line, where C reads a directive.
    constexpr const char* kCommentBeforeDirective = "a comment before a directive's '#' is not supported: a directive "
                                                    "begins its line, after spaces only";
} // namespace

// Every match advances the location by its length; rules call step() to start the next token there.
#define YY_USER_ACTION yyextra->where.columns(static_cast<int>(yyleng));
%}

DIGITS      [0-9]+
HEXDIGITS   [0-9a-fA-F]+
EXPONENT    [eE][+-]?{DIGITS}
BINEXPONENT [pP][+-]?{DIGITS}
IDENTIFIER  [A-Za-z_][A-Za-z0-9_]*

%%

%{
    // A call after the first follows a token the parser took: its line has text before the scanner.
    if (yyextra->started)
        yyextra->lineStart = false;
    yyextra->started = true;
    yyextra->where.step();
%}

[ \t\r]+                    { yyextra->where.step(); }
\n+                         {
                                yyextra->where.lines(static_cast<int>(yyleng));
                                yyextra->where.step();
                                yyextra->lineStart = true;
                            }
"//".*                      { yyextra->where.step(); }

<INITIAL,SKIPPED>^[ \t]*"#"[^\n]*  {
                                std::optional<fminus::frontend::IncludedFile> file
                                    = directive(*yyextra, std::string_view(yytext, static_cast<std::size_t>(yyleng)));
                                if (!file)
                                {
                                    // A conditional begins or ends a skipped group.
                                    yyextra->where.step();
                                    BEGIN(yyextra->skipping() ? SKIPPED : INITIAL);
                                }
                                else
                                {
                                    // Read the file from here (Flex copies its text), then come back after the
                                    // #include (<<EOF>>).
                                    yyextra->open.push_back({nullptr, YY_CURRENT_BUFFER, yyextra->where});
                                    yyextra->open.back().buffer = yy_scan_bytes(
                                        file->text.data(), static_cast<int>(file->text.size()), yyscanner);
                                    yyextra->where.initialize(&yyextra->files.back());
                                    yyextra->lineStart = true;
                                }
                            }

<SKIPPED>[ \t\r\f\v]+        { yyextra->where.step(); }
<SKIPPED>[^\n/#" \t\r\f\v][^\n/#"]*  { yyextra->lineStart = false; yyextra->where.step(); }
<SKIPPED>\"([^"\\\n]|\\.)*\"?  { yyextra->lineStart = false; yyextra->where.step(); }
<SKIPPED>"/"                { yyextra->lineStart = false; yyextra->where.step(); }
<SKIPPED>"#"                {
                                // Not at a line's start: text, unless only comments come before it, where C reads
                                // a directive.
                                if (yyextra->lineStart)
                                    throw Parser::syntax_error(yyextra->where, kCommentBeforeDirective);
                                yyextra->where.step();
                            }
<SKIPPED>"//"[^\n]*         { yyextra->where.step(); }
<SKIPPED>\n+                {
                                yyextra->where.lines(static_cast<int>(yyleng));
                                yyextra->where.step();
                                yyextra->lineStart = true;
                            }
<SKIPPED><<EOF>>            { throw Parser::syntax_error(yyextra->conditionals.back().where,
                                                         "unterminated conditional directive"); }

<INITIAL,SKIPPED>"/*"       { yyextra->commentStart = yyextra->where; BEGIN(BLOCK_COMMENT); }
<BLOCK_COMMENT>"*/"         { yyextra->where.step(); BEGIN(yyextra->skipping() ? SKIPPED : INITIAL); }
<BLOCK_COMMENT>[^*\n]+      { }
<BLOCK_COMMENT>"*"          { }
<BLOCK_COMMENT>\n           { yyextra->where.lines(1); }
<BLOCK_COMMENT><<EOF>>      { throw Parser::syntax_error(yyextra->commentStart, "unterminated /* comment"); }

"float"                     { return Parser::make_FLOAT(yyextra->where); }
"double"                    { return Parser::make_DOUBLE(yyextra->where); }
"const"                     { return Parser::make_CONST(yyextra->where); }
"return"                    { return Parser::make_RETURN(yyextra->where); }
"bool"                      { return Parser::make_BOOL(yyextra->where); }
"int"                       { return Parser::make_INT(yyextra->where); }
"void"                      { return Parser::make_VOID(yyextra->where); }
"restrict"                  { return Parser::make_RESTRICT(yyextra->where); }
"sizeof"                    { return Parser::make_SIZEOF(yyextra->where); }
"float2"                    { return Parser::make_VECTOR_TYPE(fminus::ast::Type::Float2, yyextra->where); }
"float4"                    { return Parser::make_VECTOR_TYPE(fminus::ast::Type::Float4, yyextra->where); }
"float8"                    { return Parser::make_VECTOR_TYPE(fminus::ast::Type::Float8, yyextra->where); }
"poly"                      { return Parser::make_POLY(yyextra->where); }
"http_response"             { return handleType(fminus::ast::Handle::HttpResponse, yyextra->where); }
"http_request"              { return handleType(fminus::ast::Handle::HttpRequest, yyextra->where); }
"http_server"               { return handleType(fminus::ast::Handle::HttpServer, yyextra->where); }
"json_doc"                  { return handleType(fminus::ast::Handle::JsonDoc, yyextra->where); }
"xml_doc"                   { return handleType(fminus::ast::Handle::XmlDoc, yyextra->where); }
"file_content"              { return handleType(fminus::ast::Handle::FileContent, yyextra->where); }
"file_listing"              { return handleType(fminus::ast::Handle::FileListing, yyextra->where); }
"fft_plan"                  { return handleType(fminus::ast::Handle::FftPlan, yyextra->where); }
"char"                      { return Parser::make_CHAR(yyextra->where); }
"string"                    { return Parser::make_STRING_TYPE(yyextra->where); }
"true"                      { return Parser::make_TRUE(yyextra->where); }
"false"                     { return Parser::make_FALSE(yyextra->where); }
"if"                        { return Parser::make_IF(yyextra->where); }
"else"                      { return Parser::make_ELSE(yyextra->where); }
"while"                     { return Parser::make_WHILE(yyextra->where); }
"for"                       { return Parser::make_FOR(yyextra->where); }
"break"                     { return Parser::make_BREAK(yyextra->where); }
"continue"                  { return Parser::make_CONTINUE(yyextra->where); }
"switch"                    { return Parser::make_SWITCH(yyextra->where); }
"case"                      { return Parser::make_CASE(yyextra->where); }
"default"                   { return Parser::make_DEFAULT(yyextra->where); }
"enum"                      { return Parser::make_ENUM(yyextra->where); }
"parallel"                  { return Parser::make_PARALLEL(yyextra->where); }
"module"                    { return Parser::make_MODULE(yyextra->where); }
"this"                      { return Parser::make_THIS(yyextra->where); }
"param"                     { return Parser::make_PARAM(yyextra->where); }
"defer"                     { return Parser::make_DEFER(yyextra->where); }
"_Defer"                    { return Parser::make_DEFER_TS(yyextra->where); }
"serve"                     { return Parser::make_SERVE(yyextra->where); }
"route"                     { return Parser::make_ROUTE(yyextra->where); }
"reply"                     { return Parser::make_REPLY(yyextra->where); }
"json"                      { return Parser::make_JSON(yyextra->where); }
"when"                      { return Parser::make_WHEN(yyextra->where); }
"within"                    { return Parser::make_WITHIN(yyextra->where); }

{DIGITS}"."[0-9]*{EXPONENT}?[fF]?   |
"."{DIGITS}{EXPONENT}?[fF]?         |
{DIGITS}{EXPONENT}[fF]?             |
{DIGITS}                            |
0[xX]{HEXDIGITS}                    |
0[xX]({HEXDIGITS}("."[0-9a-fA-F]*)?|"."{HEXDIGITS}){BINEXPONENT}[fF]? {
                                return Parser::make_NUMBER(std::string(yytext, yyleng), yyextra->where);
                            }
{DIGITS}[fF]                {
                                const std::string suffix(1, yytext[yyleng - 1]);
                                throw Parser::syntax_error(yyextra->where,
                                                           "invalid suffix '" + suffix + "' on integer constant");
                            }
\"([^"\\\n]|\\.)*\"         {
                                const std::string_view literal(yytext, static_cast<std::size_t>(yyleng));
                                return Parser::make_STRING(stringValue(yyextra->where, literal), yyextra->where);
                            }
\"([^"\\\n]|\\.)*\\?        {
                                fminus::frontend::location at = yyextra->where;
                                at.end = at.begin;
                                at.end.column += 1;
                                throw Parser::syntax_error(at, "missing terminating '\"' character");
                            }
{IDENTIFIER}                {
                                std::string name(yytext, yyleng);
                                if (yyextra->macros.contains(name))
                                    throw Parser::syntax_error(yyextra->where, macroInCode(name));
                                if (const fminus::ast::Module* module = yyextra->context->moduleNamed(name))
                                    return Parser::make_MODULE_NAME(fminus::ast::Type::moduleType(module),
                                                                    yyextra->where);
                                return Parser::make_IDENTIFIER(std::move(name), yyextra->where);
                            }

"++"                        { return Parser::make_INCREMENT(yyextra->where); }
"--"                        { return Parser::make_DECREMENT(yyextra->where); }
"+="                        { return Parser::make_PLUS_ASSIGN(yyextra->where); }
"-="                        { return Parser::make_MINUS_ASSIGN(yyextra->where); }
"*="                        { return Parser::make_STAR_ASSIGN(yyextra->where); }
"/="                        { return Parser::make_SLASH_ASSIGN(yyextra->where); }
"%="                        { return Parser::make_PERCENT_ASSIGN(yyextra->where); }
"&="                        { return Parser::make_AND_ASSIGN(yyextra->where); }
"|="                        { return Parser::make_OR_ASSIGN(yyextra->where); }
"^="                        { return Parser::make_XOR_ASSIGN(yyextra->where); }
"<<="                       { return Parser::make_SHL_ASSIGN(yyextra->where); }
">>="                       { return Parser::make_SHR_ASSIGN(yyextra->where); }
"<<"                        { return Parser::make_SHL(yyextra->where); }
">>"                        { return Parser::make_SHR(yyextra->where); }
"->"                        { return Parser::make_ARROW(yyextra->where); }
"+"                         { return Parser::make_PLUS(yyextra->where); }
"<="                        { return Parser::make_LE(yyextra->where); }
">="                        { return Parser::make_GE(yyextra->where); }
"=="                        { return Parser::make_EQ(yyextra->where); }
"!="                        { return Parser::make_NE(yyextra->where); }
"&&"                        { return Parser::make_AND(yyextra->where); }
"||"                        { return Parser::make_OR(yyextra->where); }
"<"                         { return Parser::make_LT(yyextra->where); }
">"                         { return Parser::make_GT(yyextra->where); }
"!"                         { return Parser::make_NOT(yyextra->where); }
"&"                         { return Parser::make_AMPERSAND(yyextra->where); }
"|"                         { return Parser::make_PIPE(yyextra->where); }
"^"                         { return Parser::make_CARET(yyextra->where); }
"~"                         { return Parser::make_TILDE(yyextra->where); }
"?"                         { return Parser::make_QUESTION(yyextra->where); }
"."                         { return Parser::make_DOT(yyextra->where); }
"::"                        { return Parser::make_COLONCOLON(yyextra->where); }
":"                         { return Parser::make_COLON(yyextra->where); }
"-"                         { return Parser::make_MINUS(yyextra->where); }
"*"                         { return Parser::make_STAR(yyextra->where); }
"/"                         { return Parser::make_SLASH(yyextra->where); }
"%"                        { return Parser::make_PERCENT(yyextra->where); }
"="                         { return Parser::make_ASSIGN(yyextra->where); }
"("                         { nest(yyextra->where, yyextra->parentheses); return Parser::make_LPAREN(yyextra->where); }
")"                         { --yyextra->parentheses; return Parser::make_RPAREN(yyextra->where); }
"["                         { nest(yyextra->where, yyextra->squares); return Parser::make_LBRACKET(yyextra->where); }
"]"                         { --yyextra->squares; return Parser::make_RBRACKET(yyextra->where); }
"{"                         { nest(yyextra->where, yyextra->braces); return Parser::make_LBRACE(yyextra->where); }
"}"                         { --yyextra->braces; return Parser::make_RBRACE(yyextra->where); }
","                         { return Parser::make_COMMA(yyextra->where); }
";"                         { return Parser::make_SEMI(yyextra->where); }

"#"                         {
                                if (yyextra->lineStart)
                                    throw Parser::syntax_error(yyextra->where, kCommentBeforeDirective);
                                throw Parser::syntax_error(yyextra->where, "unexpected character '#'");
                            }
.                           {
                                const std::string character(yytext, yyleng);
                                throw Parser::syntax_error(yyextra->where, "unexpected character '" + character + "'");
                            }
<<EOF>>                     {
                                // A file's conditionals end in it.
                                const std::vector<fminus::frontend::Conditional>& conditionals
                                    = yyextra->conditionals;
                                if (!conditionals.empty() && conditionals.back().file == yyextra->open.size())
                                    throw Parser::syntax_error(conditionals.back().where,
                                                               "unterminated conditional directive");
                                if (yyextra->open.empty())
                                    return Parser::make_YYEOF(yyextra->where);
                                // The end of an included file: back to the file it interrupted, after its #include.
                                const fminus::frontend::OpenInclude done = yyextra->open.back();
                                yyextra->open.pop_back();
                                yy_delete_buffer(YY_CURRENT_BUFFER, yyscanner);
                                yy_switch_to_buffer(static_cast<YY_BUFFER_STATE>(done.outer), yyscanner);
                                yyextra->where = done.where;
                                yyextra->where.step();
                            }

%%

namespace
{
    using fminus::frontend::location;

    using fminus::frontend::PreprocessorError;

    constexpr std::size_t kMaxIncludeDepth = 200;   // clang's

    // C's directives FMinus does not have.
    constexpr std::string_view kDirectivesOfC[] = {"line", "error", "warning", "embed"};

    // The conditionals' directives, C23's #elifdef and #elifndef among them.
    constexpr std::string_view kConditionals[] = {"if",   "ifdef",   "ifndef",   "elif",
                                                  "elifdef", "elifndef", "else", "endif"};

    bool isSpace(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
    }

    bool isIdentifierStart(char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    }

    bool isIdentifierChar(char c)
    {
        return isIdentifierStart(c) || (c >= '0' && c <= '9');
    }

    bool isConditional(std::string_view name)
    {
        return std::ranges::find(kConditionals, name) != std::end(kConditionals);
    }

    // The `length` bytes at `offset` in the token at `where`, a line's.
    location within(const location& where, std::size_t offset, std::size_t length)
    {
        location at = where;
        at.begin.column += static_cast<int>(offset);
        at.end = at.begin;
        at.end.column += static_cast<int>(length);
        return at;
    }

    // The first byte at or after `i` in `line` that is no space (the line's size if none is).
    std::size_t afterSpaces(std::string_view line, std::size_t i)
    {
        while (i < line.size() && isSpace(line[i]))
            ++i;
        return i;
    }

    // Throws unless `line` holds only spaces from `i` on (comments made spaces): `#endif X`.
    void endOfDirective(std::string_view line, std::size_t i, std::string_view name)
    {
        while (i < line.size() && isSpace(line[i]))
            ++i;
        if (i < line.size())
            throw PreprocessorError{i, line.size() - i, "extra tokens at end of #" + std::string(name) + " directive"};
    }

    // The name of a macro at `i` in `line` (after spaces), with `i` left after it and `start` at it: clang's errors
    // when there is none, and when it is no identifier.
    std::string macroName(std::string_view line, std::size_t& i, std::size_t& start)
    {
        while (i < line.size() && isSpace(line[i]))
            ++i;
        start = i;
        if (i == line.size())
            throw PreprocessorError{i, 1, "macro name missing"};
        if (!isIdentifierStart(line[i]))
            throw PreprocessorError{i, 1, "macro name must be an identifier"};
        while (i < line.size() && isIdentifierChar(line[i]))
            ++i;
        return std::string(line.substr(start, i - start));
    }

    // A conditional's directive, `name` at `nameAt` in `line` (its comments made spaces) and what follows it from
    // `rest`, in a skipped group too: C's rules for which group is read, and its errors.
    void conditional(fminus::frontend::ScannerState& state, const std::string& name, std::string_view line,
                     std::size_t nameAt, std::size_t rest)
    {
        std::vector<fminus::frontend::Conditional>& conditionals = state.conditionals;
        const auto evaluate = [&] {
            return fminus::frontend::evaluate(line, rest, state.macros, state.expanded) != 0;
        };
        // #ifdef NAME and #elifdef NAME: whether NAME is a macro; #ifndef and #elifndef: whether it isn't.
        const auto isDefined = [&](const std::string& directive) {
            std::size_t i = rest;
            std::size_t start = 0;
            const std::string macro = macroName(line, i, start);
            endOfDirective(line, i, directive);
            return state.macros.contains(macro) == !directive.ends_with("ndef");
        };
        if (name == "if" || name == "ifdef" || name == "ifndef")
        {
            fminus::frontend::Conditional opened{within(state.where, nameAt, name.size()), state.open.size()};
            if (state.skipping())
                opened.inert = opened.taken = opened.skipping = true;   // in a skipped group: none of it is read
            else
            {
                opened.taken = name == "if" ? evaluate() : isDefined(name);
                opened.skipping = !opened.taken;
            }
            conditionals.push_back(opened);
            return;
        }

        // #elif, #else and #endif belong to the innermost conditional, which must be the file's own.
        if (conditionals.empty() || conditionals.back().file != state.open.size())
            throw PreprocessorError{nameAt, name.size(), "#" + name + " without #if"};
        fminus::frontend::Conditional& innermost = conditionals.back();
        if (name.starts_with("elif"))
        {
            if (innermost.sawElse)
                throw PreprocessorError{nameAt, name.size(), "#" + name + " after #else"};
            if (innermost.taken)
                innermost.skipping = true;   // a group was read: this one is skipped, its condition never computed
            else
                innermost.skipping = !(innermost.taken = name == "elif" ? evaluate() : isDefined(name));
            return;
        }
        if (name == "else")
        {
            if (innermost.sawElse)
                throw PreprocessorError{nameAt, name.size(), "#else after #else"};
            if (!innermost.inert)
                endOfDirective(line, rest, name);
            innermost.sawElse = true;
            innermost.skipping = innermost.taken;
            innermost.taken = true;
            return;
        }
        if (!innermost.inert)
            endOfDirective(line, rest, name);
        conditionals.pop_back();
    }

    // #define NAME value and #undef NAME, the line `line` (its comments made spaces) from `rest` on.
    void define(fminus::frontend::ScannerState& state, const std::string& name, std::string_view line,
                std::size_t rest)
    {
        std::size_t i = rest;
        std::size_t start = 0;
        const std::string macro = macroName(line, i, start);
        if (name == "undef")
        {
            if (macro == "defined")
                throw PreprocessorError{start, macro.size(), "'defined' cannot be used as a macro name"};
            if (const std::optional<std::string> predefined = fminus::frontend::predefinedMacroError(macro))
                throw PreprocessorError{start, macro.size(), *predefined};
            endOfDirective(line, i, name);
            state.macros.erase(macro);
            return;
        }
        if (const std::optional<std::string> wrong = fminus::frontend::macroNameError(macro))
            throw PreprocessorError{start, macro.size(), *wrong};
        if (i < line.size() && line[i] == '(')
            throw PreprocessorError{i, 1, "function-like macros are not supported: a macro in FMinus is a name and a "
                                          "value, for #if"};
        std::string value = fminus::frontend::normalisedValue(line.substr(i));
        const auto [defined, added] = state.macros.try_emplace(macro, value);
        if (!added && defined->second != value)
            throw PreprocessorError{start, macro.size(), "'" + macro + "' macro redefined"};
    }

    std::string macroInCode(const std::string& name)
    {
        return "macro expansion is not supported: '" + name + "' is a macro, which FMinus reads only in #if, #elif, "
               "#ifdef and #ifndef (for a constant, declare an enum or a const)";
    }

    bool isHexDigit(char c)
    {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    unsigned hexValue(char c)
    {
        return c <= '9' ? static_cast<unsigned>(c - '0') : static_cast<unsigned>((c | 0x20) - 'a' + 10);
    }

    // `code`, a Unicode scalar value, in UTF-8: what clang makes of a universal character name in a string literal.
    void appendUtf8(std::string& text, std::uint32_t code)
    {
        const auto byte = [&](std::uint32_t value) { text += static_cast<char>(static_cast<unsigned char>(value)); };
        if (code < 0x80)
            byte(code);
        else if (code < 0x800)
        {
            byte(0xC0 | (code >> 6));
            byte(0x80 | (code & 0x3F));
        }
        else if (code < 0x10000)
        {
            byte(0xE0 | (code >> 12));
            byte(0x80 | ((code >> 6) & 0x3F));
            byte(0x80 | (code & 0x3F));
        }
        else
        {
            byte(0xF0 | (code >> 18));
            byte(0x80 | ((code >> 12) & 0x3F));
            byte(0x80 | ((code >> 6) & 0x3F));
            byte(0x80 | (code & 0x3F));
        }
    }

    // C's escapes (C23 6.4.4.4): the simple ones, octal (one to three digits) and hex (any number of digits) ones of
    // a byte each, and universal character names, \u and four hex digits or \U and eight, a character in UTF-8. Any
    // other is an error, in clang's words, where clang only warns of an unknown one; a byte's value past 255 too.
    fminus::frontend::StringToken stringValue(const location& where, std::string_view literal)
    {
        const std::string_view body = literal.substr(1, literal.size() - 2);   // the quotes
        fminus::frontend::StringToken token;
        std::string& text = token.value;
        for (std::size_t i = 0; i < body.size(); ++i)
        {
            if (body[i] != '\\')
            {
                text += body[i];
                token.offsets.push_back(static_cast<int>(1 + i));
                continue;
            }
            const std::size_t start = i;   // the backslash's
            const auto fail = [&](std::size_t length, const std::string& message) {
                return Parser::syntax_error(within(where, 1 + start, length), message);
            };
            const char c = body[++i];   // the lexer's pattern puts a character after every backslash
            constexpr std::string_view kSimple = "'\"?\\abfnrtv";
            constexpr std::string_view kSimpleValues = "'\"?\\\a\b\f\n\r\t\v";
            if (const std::size_t simple = kSimple.find(c); simple != std::string_view::npos)
                text += kSimpleValues[simple];
            else if (c >= '0' && c <= '7')
            {
                unsigned value = 0;
                std::size_t digits = 0;
                for (; digits < 3 && i < body.size() && body[i] >= '0' && body[i] <= '7'; ++digits, ++i)
                    value = value * 8 + static_cast<unsigned>(body[i] - '0');
                --i;
                if (value > 0xFF)
                    throw fail(1 + digits, "octal escape sequence out of range");
                text += static_cast<char>(static_cast<unsigned char>(value));
            }
            else if (c == 'x')
            {
                std::uint64_t value = 0;
                std::size_t end = i + 1;
                for (; end < body.size() && isHexDigit(body[end]); ++end)
                    value = std::min<std::uint64_t>(value * 16 + hexValue(body[end]), 0x100);
                if (end == i + 1)
                    throw fail(2, "\\x used with no following hex digits");
                if (value > 0xFF)
                    throw fail(end - start, "hex escape sequence out of range");
                text += static_cast<char>(static_cast<unsigned char>(value));
                i = end - 1;
            }
            else if (c == 'u' || c == 'U')
            {
                const std::size_t digits = c == 'u' ? 4 : 8;
                std::uint32_t code = 0;
                std::size_t read = 0;
                for (; read < digits && i + 1 + read < body.size() && isHexDigit(body[i + 1 + read]); ++read)
                    code = code * 16 + hexValue(body[i + 1 + read]);
                if (read < digits)
                    throw fail(2 + read, "incomplete universal character name");
                if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
                    throw fail(2 + digits, "invalid universal character");
                appendUtf8(text, code);
                i += digits;
            }
            else
            {
                // A byte of a character past ASCII is shown with the rest of it, as clang shows the character.
                std::size_t length = 1;
                while (i + length < body.size() && (static_cast<unsigned char>(body[i + length]) & 0xC0) == 0x80)
                    ++length;
                throw fail(1 + length, "unknown escape sequence '\\" + std::string(body.substr(i, length)) + "'");
            }
            token.offsets.resize(text.size(), static_cast<int>(1 + start));   // the escape's bytes, at its backslash
        }
        return token;
    }

    std::optional<fminus::frontend::IncludedFile> directive(fminus::frontend::ScannerState& state,
                                                            std::string_view text)
    {
        const location& where = state.where;
        const auto syntaxError = [&](const PreprocessorError& error) {
            return Parser::syntax_error(within(where, error.offset, error.length), error.message);
        };
        const std::size_t hash = afterSpaces(text, 0);
        // The line after the #, its comments made spaces, as C reads it before the directive. A directive is one line,
        // so a /* comment in it must end there, in any group and whatever the directive: C would carry the line on to
        // the comment's end, and read the lines between as the comment.
        std::string line;
        try
        {
            line = fminus::frontend::withoutComments(text, hash + 1);
        }
        catch (const PreprocessorError& error)
        {
            throw syntaxError(error);
        }
        const std::size_t nameStart = afterSpaces(line, hash + 1);
        std::size_t i = nameStart;
        while (i < line.size() && isIdentifierChar(line[i]))
            ++i;
        const std::string name = line.substr(nameStart, i - nameStart);
        const bool conditionalName = isConditional(name);
        if (state.skipping() && !conditionalName)
            return std::nullopt;   // a skipped group's other lines are text, whatever they say, as in C
        if (conditionalName || name == "define" || name == "undef")
        {
            try
            {
                if (conditionalName)
                    conditional(state, name, line, nameStart, i);
                else
                    define(state, name, line, i);
            }
            catch (const PreprocessorError& error)
            {
                throw syntaxError(error);
            }
            return std::nullopt;
        }
        if (name.empty() && afterSpaces(line, i) == line.size())
            return std::nullopt;   // C's null directive
        if (name == "pragma")
            return std::nullopt;   // C ignores the pragmas it does not know; once is what FMinus does for every file
        if (name != "include")
        {
            for (const std::string_view other : kDirectivesOfC)
                if (name == other)
                    throw Parser::syntax_error(within(where, nameStart, name.size()),
                                               "#" + name + " is not supported: FMinus's directives are #include, "
                                                            "#pragma, #define, #undef and the conditionals (#if, "
                                                            "#ifdef, #ifndef, #elif, #elifdef, #elifndef, #else, "
                                                            "#endif)");
            throw Parser::syntax_error(within(where, nameStart, std::max<std::size_t>(name.size(), 1)),
                                       "invalid preprocessing directive");
        }

        i = afterSpaces(line, i);
        if (i < line.size() && line[i] == '<')
            throw Parser::syntax_error(within(where, i, 1), "#include <...> is not supported: FMinus has no system "
                                                            "headers (write #include \"file\")");
        const std::size_t close = i < line.size() && line[i] == '"' ? line.find('"', i + 1) : std::string::npos;
        if (close == std::string::npos)
            throw Parser::syntax_error(within(where, i, 1), "expected \"FILENAME\" or <FILENAME>");
        const location quoted = within(where, i, close - i + 1);
        const std::string file = line.substr(i + 1, close - i - 1);
        if (file.empty())
            throw Parser::syntax_error(quoted, "empty filename");
        if (const std::size_t extra = afterSpaces(line, close + 1); extra < line.size())
            throw Parser::syntax_error(within(where, extra, line.size() - extra),
                                       "extra tokens at end of #include directive");

        // The file: found, not read yet, and not too deep.
        const fminus::SourceLocation from = fminus::frontend::sourceLocation(within(where, hash, 1));
        if (state.open.size() >= kMaxIncludeDepth)
            throw Parser::syntax_error(quoted, "#include nested too deeply");
        std::optional<fminus::frontend::IncludedFile> found;
        if (state.include != nullptr)
            found = (*state.include)(file, state.diagnostics->file(from.file).name);
        if (!found)
            throw Parser::syntax_error(quoted, "'" + file + "' file not found");
        if (found->text.size() > static_cast<std::size_t>(INT_MAX))
            throw Parser::syntax_error(quoted, "'" + file + "' is too long");
        if (!state.read.insert(found->name).second)
            return std::nullopt;   // read once
        state.files.push_back({state.diagnostics->addFile(found->name, from)});
        return found;
    }

    // Whether this scanner reads `name`, an identifier's spelling, as one of FMinus's keywords or type words: whether
    // a rule above {IDENTIFIER} matches it whole. A scanner of its own reads it, with no module and no macro, so the
    // keywords are the rules themselves, a new one's too, and no list of them can fall behind.
    bool isKeyword(std::string_view name)
    {
        if (name.size() > static_cast<std::size_t>(INT_MAX))
            return false;   // no keyword is as long, and the scanner reads no more
        fminus::Diagnostics diagnostics("");
        fminus::frontend::ParseContext context{{}, diagnostics};
        fminus::frontend::ScannerState state;
        state.context = &context;
        yyscan_t scanner = nullptr;
        if (yylex_init_extra(&state, &scanner) != 0)
            throw std::bad_alloc();
        const std::unique_ptr<void, decltype(&yylex_destroy)> owner(scanner, &yylex_destroy);   // and its buffer
        yy_scan_bytes(name.data(), static_cast<int>(name.size()), scanner);
        return fminus::frontend::nextToken(scanner).kind() != Parser::symbol_kind::S_IDENTIFIER;
    }
} // namespace

std::optional<std::string> fminus::frontend::macroNameError(std::string_view name)
{
    if (name.empty())
        return "macro name missing";
    if (!isIdentifierStart(name.front()) || !std::ranges::all_of(name, isIdentifierChar))
        return "macro name must be an identifier";
    if (name == "defined")
        return "'defined' cannot be used as a macro name";
    if (std::optional<std::string> predefined = predefinedMacroError(name))
        return predefined;
    if (isKeyword(name))
        return "'" + std::string(name) + "' cannot be used as a macro name: it is one of FMinus's keywords";
    return std::nullopt;
}
