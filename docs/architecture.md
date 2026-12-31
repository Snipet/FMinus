# Architecture

How FMinus turns source text into machine code: every stage, the file that implements it, and what passes from one
stage to the next. [extending.md](extending.md) builds on this to show how to add to each stage.

## Layout

```
CMakeLists.txt          the project; cmake/ holds the parts
CMakePresets.json       dev, debug, release, asan, tsan, inline, python, web, files, xcode
pyproject.toml          pip install .: the Python package, built by this CMake build
cmake/
  FMinusPins.cmake        every dependency: version, URL, SHA-256
  FMinusClangCl.cmake     Windows: clang-cl, found before project() (Visual Studio's, PATH's, LLVM's)
  FMinusOptions.cmake     options, the deps cache, ccache, fminus_target_defaults()
  FMinusLLVM.cmake        LLVM (cache | inline | system) -> FMinus::LLVM
  FMinusParserTools.cmake Bison and Flex (fetch | system; WinFlexBison on Windows) -> fminus_add_grammar()
  FMinusFastFloat.cmake   fast_float, the numbers of the parsers, the web server and string_float (every build)
                          -> fminus_fast_float
  FMinusJson.cmake        yyjson, the JSON parser, compiled into the runtime (FMINUS_JSON) -> fminus_yyjson
  FMinusXml.cmake         pugixml, the XML parser, compiled into the runtime (FMINUS_XML) -> fminus_pugixml
  FMinusWeb.cmake         libcurl and Mbed TLS, built at configure time into the deps cache, for the web library
                          (FMINUS_WEB) -> fminus_web_curl, fminus_web_mbedtls
  FMinusLlhttp.cmake      llhttp, the web server's request parser, compiled into fminus_web (FMINUS_WEB_SERVER)
                          -> fminus_llhttp
  FMinusCLI11.cmake       CLI11 -> CLI11::CLI11, linked into every tool
  FMinusTesting.cmake     Catch2 and lit
  FMinusPython.cmake      Python and pybind11, for the Python package (FMINUS_BUILD_PYTHON)
  templates/Config.h.in   -> <build>/include/fminus/Config.h
include/fminus/         the library's public API ("fminus/..."): FMinus.h, fminus::Program (library.md); Circuit.h,
                        fminus::circuit::generate (SPICE-style netlists to FMinus source) and its self-test,
                        fminus::circuit::selfTest (docs/circuits.md)
src/                    the fminus library: every .cpp is a source, every grammar is generated in
  api/                  the public API (include/fminus/FMinus.h) on the pipeline; CircuitSelfTest.cpp, the circuit
                        compiler's self-test (it compiles candidates through fminus::Program)
  support/              integration helpers that came with the skeleton: LLVMInit, HostTarget (the host's
                        TargetMachine and the O0-O3 pipeline, with FMinus's passes, and the vector math library in
                        the fast math mode), JitRuntime (the runtime, defined in an LLJIT), Aot (object and
                        assembly files, linked executables); and DeepStack (the stack that what recurses runs on)
  runtime/              the FMinus runtime: its own library, libfminus_runtime.a, with no LLVM in it; the C
                        functions generated code calls, listed in RuntimeSymbols.def (a placeholder ABI version,
                        an executable's command line and result, the heap, the FFT, Fft.cpp, on PFFFT's objects,
                        which the library holds, the math builtins' functions, Math.cpp, on FMinus's math
                        kernels, MathKernels.h, bytes to numbers, Bytes.cpp, with a format's text, Format.h, the
                        JSON parser, Json.cpp, on yyjson's objects, and the XML parser, Xml.cpp, on pugixml's,
                        which the library holds too, the paths they read, Tables.h, numbers from text,
                        Numbers.cpp, on fast_float, and the file interface (FMINUS_FILES; docs/files.md): Files.h,
                        the host's half (the policy, its check, the context), Files.cpp (names, quotas, handles,
                        reach, every operation's one way in, an executable's context), FilesSystem.h, what it asks
                        of the system, FilesPosix.cpp and FilesWindows.cpp)
  frontend/             FMinus v0's front end: Lexer.l, Parser.y, Ast.h (the syntax tree), Diagnostics.h,
                        Frontend.h (parse), Scanner.h (the glue between scanner and parser), Preprocessor.h (macros,
                        and the expressions of #if)
  ir/                   the syntax tree to LLVM IR: CodeGen.h (ir::lower), Lowering.h (the code generator's class
                        and its parts' map), CodeGen.cpp (the passes), Types, Functions, Statements, Expressions,
                        Constants (integer constant expressions, array sizes, enumerations, the top level's
                        constants), Calls, Strings (string literals as builtins' arguments, and formats), Text (the
                        type string: a literal as one, ==, a switch on one, the string_* builtins), Paths
                        (JSON Pointers and XML paths, prepared into tables of steps), Shapes (a type's shape, what
                        the runtime's JSON functions walk: json_read's table of a module, and a JSON literal's
                        description), Web (a URL literal's checks, the program's web context, the status codes'
                        names), WebServer (a route literal's checks, the route table, a reply's format), Serve (serve,
                        route and reply), Within (a deadline for a block's requests), Files (a file's name checked against the rules and the
                        build's ceilings, the program's file context, the status codes' names), Math
                        (the math modes), Hash (hash and randf), Vectors, Memory, Modules, Effects, Tbaa (strict aliasing's tags),
                        Denormals (flush-to-zero; with Denormals.h) and Bounds (bounds checks) .cpp
  jit/                  Jit: LLJIT for FMinus modules (host CPU, pipeline, runtime); Call: the thunks that call a
                        function by its signature (Program::call, fminus --run)
  opt/                  FMinus's own LLVM passes: KnobVersioning (a method's copies for its knobs' values),
                        ZeroInitElision (a local's zeroing, removed where nothing reads it), MathKernels (the
                        math builtins' kernels, inline), BoundsCheck (a failed bounds check made a return) and
                        LoopBudget (runaway-loop protection), with StackGuard, which stops a call before its stack
                        runs out, and EarlyReturn, what the last two passes share; and LongChains (no pass: what
                        keeps LLVM's from recursing too deep)
  web/                  the web library (FMINUS_WEB; docs/web.md): its own library, libfminus_web.a, with no LLVM in
                        it: the C functions the http_ builtins call (Web.h, WebSymbols.def), one I/O thread on
                        libcurl's multi interface, the host's policy (Policy.cpp: the patterns, the URL rules, the
                        address check), the system's root certificates (Roots*.cpp), an executable's context (Main.cpp);
                        and its server (FMINUS_WEB_SERVER): Server.cpp (the slots, the connections on llhttp, the
                        rules a request meets), ServerPolicy.cpp, ServerRoot.cpp (a directory as static files),
                        Sockets*.cpp (a file a system), Handle.h (the kind every handle carries)
  circuit/              the circuit compiler: its own library, libfminus_circuit.a, with no LLVM in it (Netlist,
                        Plan, Dc (the DC operating point), Mna, Laws, Linear (matched designs, the method check),
                        Emit, Halfbands, Generate; Reference and Analysis, the double reference and the measurements
                        its checks use; Search, the self-test's arithmetic, and Runners, the FMinus that drives a
                        module over buffers); docs/circuits.md
tools/<name>/           one executable per directory, with CLI11 for its command line: fminus (the driver),
                        fminus-build and fminus-hostinfo
examples/<name>/        one example per directory: an FMinus program, and a harness if it has .cpp files
                        (bin/example-<name>):
  biquad/               a biquad module with per-sample coefficients, its cutoff a stream, against C++, compared
                        and timed; a plan to grow it
  note/                 a whole program with a main: a MIDI note's frequency (docs/programs.md)
  comparison/           a main that returns a bool: whether its two arguments are equal
  waveforms/            band-limited sawtooth and square waves by additive synthesis: for, while, if, break,
                        continue, a switch on an enumeration, and a constant of the top level
  noise/                white noise from a count of samples (randf), and a voice's source of its own (hash)
  chord/                a chord's four notes in a float4: one vector expf, literals, swizzles, reductions
  unison/               detuned sawtooth voices, one a lane of a poly float: a strip-mined loop with a mask
  delay/                a feedback delay whose line the program allocates, run by a [[clang::nonblocking]] kernel:
                        as plain C functions, and as a module with knobs
  saturator/            tanh(drive * x), a loop over samples against one over poly floats (poly_load, poly_store);
                        the drive a knob
  meter/                a block's peak and RMS, by plain loops and by poly floats' reductions; a meter module whose
                        held peak falls by a knob
  voices/               eight synth voices in modules, in memory a host of the public API allocates, its controls
                        knobs, against C++
  convolver/            a long FIR filter by FFT (overlap-add), against C++ and a direct convolution
  parameters/           a filter's cutoff swept by an LFO through a knob or a stream, or frozen, against C++
  wavetable/            a wavetable oscillator whose tables, gain and interpolation come in a JSON or an XML
                        document its host hands it (json_floats, json_base64_floats, xml_floats, the choices),
                        against C++
  fetch/                the wavetable's pack fetched from a loopback server its host allows (http_get, http_wait,
                        Options::web; a build with FMINUS_WEB), packs fetched at once in a within, and a table
                        swapped in by a when on the block it arrives in
  remote/               a synthesiser a browser controls: its gain, pitch and meter served from its nonblocking
                        process (http_listen, http_next, http_is, the replies), its page static content the host
                        hands over; driven over loopback by the library's own client (a build with
                        FMINUS_WEB_SERVER)
  presets/              a store of named presets kept over HTTP as files: a route's string parameter filled into a
                        file's name by a hole, each body read into a module with json_read, its fields' ranges and
                        an enumeration by name checked, and the module stored as JSON, json (preset) (a build with
                        FMINUS_WEB_SERVER and FMINUS_FILES_WRITE)
  kit/                  a drum kit whose sounds are files: a folder its host grants listed and loaded off the audio
                        thread, played from a nonblocking process, and a take saved (file_list, file_read_nth,
                        file_write, Options::files)
  trigger/              an envelope a gate triggers, its note-on found by `when` across the host's blocks, against an
                        if that runs on every sample the gate is high
  settings/             a synth's settings read from a JSON document in one call (json_read): ranges, defaults, an
                        enumeration by name, an array of modules, a json::name and a json::skip
  hello/                FMinus as a library at its smallest: a main that JIT-compiles a program from a string
  plugin/               FMinus Filter, a JUCE plugin (AU, VST3, Standalone) whose DSP is an FMinus program: its
                        own CMake project, built apart from FMinus's (cmake -S examples/plugin -B build-plugin)
  circuits/             the circuit compiler's netlists (.cir): the research's examples and Phase 1's (switches,
                        matched linear blocks, a linear-only region, a block that rings), checked against their
                        targets, the accuracy tables and the costs reprinted from emitted code (--check, --tables)
python/                 the Python package, `import fminus` (FMINUS_BUILD_PYTHON; docs/python.md): src/, its
                        extension module, on the public API alone (pybind11, C++17); fminus/, the Python around it
                        (compile, load); tests/ (unittest) and examples/
tests/
  unit/                 your Catch2 tests
  library/              the public API as a host uses it: in C++17, against FMinus::FMinus alone (loader/ is a
                        library that one of its tests loads, on Linux)
  smoke/                the toolchain's checks: LLJIT + O3 on the host, Bison + Flex (smoke/calc/)
  lit/                  lit + FileCheck tests (*.test, *.fm, *.ll); lit/circuit/ the circuit compiler's
editors/vscode/         a VSCode extension: syntax highlighting for .fm files (its README installs it)
Scripts/pin-llvm.sh     the pin lines for another LLVM release
Scripts/pin-web.sh      the pin lines for other libcurl, Mbed TLS and llhttp releases (the web library's)
docs/                   the manual: architecture, programs, extending, SIMD, building, testing; recipes/ as patches
```

Adding a source, a header, a grammar, a tool or a test edits no CMake: the globs pick it up when you build again.

## The pipeline

```
 source text
     │  frontend/Lexer.l      Flex, reentrant: characters -> tokens with locations
     ▼
 tokens
     │  frontend/Parser.y     Bison, LALR(1) C++ with variants: tokens -> syntax tree
     ▼
 ast::Program                 frontend/Ast.h: functions, statements, expressions (no LLVM in it)
     │  ir/                   ir::lower: syntax tree -> LLVM IR, reporting every semantic error
     ▼
 llvm::Module                 one function per FMinus function, C calling convention
     │  support/HostTarget    prepareModule (triple, data layout) + optimiseModule (LLVM's O0-O3 pipeline + FMinus's)
     ├──────────────────────────────┐
     ▼                              ▼
 jit/Jit (ORC LLJIT)            support/Aot
 lookup("f") -> address         addEntryPoint -> a C main that runs the program's main
 in this process                emitFile -> object or assembly
                                linkExecutable -> a native executable
```

Each arrow is one function call with a plain value in between, so each stage can be tested on its own and the
stages can be recombined freely. `tools/fminus/main.cpp` strings them together; reading it is the quickest way to
see the whole flow. For a host, the public API strings parse, lower and the JIT together behind one class,
`fminus::Program` (`include/fminus/FMinus.h`, implemented in `src/api/FMinus.cpp`; below).

| Stage | Entry point | Input | Output | Errors |
|---|---|---|---|---|
| parse | `frontend::parse` (`Frontend.h`) | `std::string_view`, and an `IncludeResolver` for its `#include`s | `std::optional<ast::Program>` | `Diagnostics`; stops at the first syntax error, and at an `#include` that finds no file |
| lower | `ir::lower` (`CodeGen.h`) | `const ast::Program&`, `llvm::LLVMContext&` | `std::unique_ptr<llvm::Module>` (null on error) | `Diagnostics`; every error in one run |
| optimise | `prepareModule`, `optimiseModule` (`HostTarget.h`) | `llvm::Module&`, `llvm::TargetMachine&`, level | the module, rewritten | none (the module is valid by now) |
| JIT | `jit::Jit::create`, `add`, `lookup` (`Jit.h`) | module + its context | `llvm::orc::ExecutorAddr` | `llvm::Error` |
| AOT | `aot::addEntryPoint`, `emitFile`, `linkExecutable`, `emitExecutable` (`Aot.h`) | module, target machine | files | `llvm::Error` |

## Diagnostics and locations

`frontend/Diagnostics.h` holds what every stage reports into.

- `SourceLocation` is a line and a column, both counted from 1 (the column counts bytes), and a file: an index into
  the compilation's files, 0 for the program's own.
- `Diagnostics` belongs to one compilation: the program's file, and the files its `#include`s read, each added by the
  scanner (`addFile(name, includedFrom)`) with the location of the `#include` that read it. `error(location, message,
  notes)` records an error, with the notes that explain it (clang's: `[[clang::nonblocking]]`'s errors have one for each
  call down to the `malloc`), and `warning(location, message, notes)` a warning, whose message ends with its flag
  (`[-Wswitch]` or `[-Wunknown-attributes]`, FMinus's two), kept apart so that `errors()` counts errors only.
  `hasErrors()` tells a stage whether to hand over a result: a warning does not stop one. `format()` renders
  `file:line:column: error: message` and `...: warning: message` lines together, sorted into source order, each followed
  by its `file:line:column: note: message` lines, wherever they point. A line in an included file comes after clang's
  include stack, `In file included from main.fm:2:` for each `#include` on the way to it, when the line before it was in
  another file.
- The sort matters because the code generator reports in two passes (declarations, then bodies), so its errors
  arrive out of order. Source order is the order the text is read in: an included file's lines sort where its
  `#include` is. `errors()` keeps the order of reporting, for tests that care about it.
- `mark()` and `rewind(mark)` drop what was reported since a point: the code generator lowers a deferred statement
  again at each exit of its block (`defer`, below), and its errors, reported the first time, are reported once.

Errors are values, not exceptions. The parser stops at the first syntax error (Bison has no error recovery rules
yet), but the code generator carries on after each error with a placeholder value (below). So one run of `fminus`
lists everything wrong with a program that parses, each mistake once. `fminus` prints a compiled program's warnings
and goes on; `Program::warnings()` gives them to a host, and a failed compile's `errors` has them among its errors.

## How deep a program may be: `support/DeepStack.h`

The code generator, `dump()`, LLVM's passes and its instruction selection walk a program by recursion. The thread that
compiles is the host's, whose stack may be 512 KB (a thread's of macOS's) or 1 MB (Windows' first), and a stack overrun
is no error a compiler can report: it ends the process. 512 KB hold a sum of 730 terms, a chain of 390 `?:`, or about
700 statements that each compute the next one's index, and Linux's 8 MB a sum of 11,000 terms. So:

- **What recurses runs on a stack made for it.** `onDeepStack(work)` calls `work` on a thread of its own, whose stack
  is 256 MB of address space (it takes the memory it touches, about 50 KB for most programs), waits, and gives its
  result, or throws what it threw. The thread takes its caller's floating-point mode, locale and priority; one inside
  another is where it is. `ir::lower`, `ast::dump`, `optimiseModule`, `aot::emitFile` and the JIT's code generation
  call it themselves, so none of their callers need to know, and a stage added beside them that recurses calls it too.
  It costs 0.1 ms or so each time, three times for a program compiled and looked up.
- **In a process that locks its memory** (`mlockall` with `MCL_FUTURE`, as a real-time audio host does) Linux reads in
  every page of a mapping that may be written, as it is made: 256 MB and some 100 ms for a stack that `pthread_create`
  maps. So on Linux FMinus maps it, with no access, unlocks it, and only then lets it be written: it stays the size of
  what is touched.
- **In a process whose address space is limited** (`ulimit -v`, `RLIMIT_AS`; Linux) the stack takes a quarter of what is
  left at most: 256 MB where 1 GB is, 64 MB where 256 MB is, and below that the compiler runs on the caller's. LLVM
  ends the process when it is refused memory, so the memory every compile needs comes before the depth few do.
- **What does not recurse stays on the caller's thread**: the parser, whose stack Bison keeps on the heap, and with it
  the host's `#include` resolver, which may expect its own thread; the JIT's linker, which asks the dynamic loader for
  the process's symbols, whose lock the caller may hold (a static object of a library, made as the library loads:
  another thread's `dlsym` would wait for it, and the caller for that thread); and the destruction of a tree
  (`ast::Release`: 32 calls deep, and the rest from a list).
- **A tree has an end.** `ast::kMaxDepth`, 16384 levels of an expression, and as many of statements in statements, for
  what nests without brackets: a chain of operators, `?:`, an assignment's targets, prefix operators and casts, else
  ifs. `makeExpr` and `Stmt`'s constructor work out each node's depth from its parts' and throw `ast::TooDeep`, which
  `frontend::parse` reports where the node is. The parser's own stack is bounded too (`nextWithin`, `Parser.y`), as a
  run of prefix operators makes no node until its end. Brackets nest 256 deep, each kind, clang's limit and its words
  (`nest`, `Lexer.l`), and loops 256 deep (`ast::kMaxLoops`), as LLVM's time grows with the cube of their nesting: 0.3 s
  at 100, 35 s at 400.
- **What a level takes**, measured on x86-64 (LLVM 23; the same from `-O0` to `-O3`, as the code generator's frames are
  the largest): 0.75 KB for an operator, 1.4 KB for a `?:` or a cast, 2.2 KB for a subscript in a subscript or a
  `p->next->next`, 0.7 KB for an else if, 1.3 KB for a label's statement or a deferred one. The deepest tree, 16384
  levels of statements over 16384 of an expression, so takes under 60 MB of the 256, which leaves room for other
  machines' frames and a sanitizer's.
- **A flat program can be deep to LLVM**: `y = y * 3 + n;` 3000 times is a chain of 6000 values, and InstCombine asks of
  its end whether the whole of it could be computed in 64 bits, 160 bytes a step. Other passes follow chains of their
  own: JumpThreading one of conditions (`b = b || x > y;`, 0.5 KB, the most measured), Reassociate a sum it negates,
  CodeGenPrepare one it moves a sign extension up, loop strength reduction a loop's, and dead store elimination one of
  blocks, a row of `if`s (0.3 KB each). The text need not be long: 28500 calls of a function of 60 operations, each
  inlined, are 1.7 million steps in 285 KB, more than 256 MB holds, and InstCombine comes to them within seconds.
- **So a chain has an end too, but no error**, as such a program works. `opt/LongChains.h` counts a function's longest
  in the pipeline, and leaves a function with one of more than 65536 steps (`opt::kMostSteps`; 32 MB, half of the
  smaller stack) as it is from there on: marked `optnone` and `"fminus-long-chain"`, which `--emit ll` shows, and its
  module's code generated as at `-O0`. It gives the same results, more slowly, and it compiles sooner: LLVM took 50 s
  over 80,000 steps and now takes 2 s, and the 285 KB above take 17 s (all on a busy machine). FMinus's own passes that
  LLVM may not skip run on such a function too, and the loop budget's asks ScalarEvolution nothing of it, which goes
  down the chain a loop's end is worked out by.
- **And such a program's code may not take the stack instead**, the calling thread's this time. `-O0`'s code gives each
  value that a later block or a call finds alive, and each array of an inlined callee, a place of its own, where
  optimised code has them share a few: 13,200 inlined calls of a function of five `if`s took a frame of 516 KB, and a
  thread may have 512. So the code generator measures each frame of a program with such a function (`PlainCode`, by
  LLVM's `warn-stack-size`), and one of more than 64 KB beside the function's own arrays (`opt::kMostFrame`) is an
  error, the JIT's look-up's and `emitFile`'s: "'f' needs 516 KB of stack: the program is not optimised, as 'f' has a
  chain of more than 65536 steps, each from the one before". (At `-O0` from the start, where nothing is inlined and
  each local has one place, the same program's frames take under 1 KB.)

Three more limits keep a few lines from multiplying into more than a machine has:

- A type holds 2^40 bytes at most (`kMaxTypeBytes`, `Lowering.h`), so that no size wraps.
- A deferred statement is lowered at each exit of its block, so defers inside defers, each block with several exits,
  multiply: three exits each, eight deep, are 6561 copies of the innermost, whose loops keep LLVM for half a minute, and
  nine deep for more than a quarter of an hour. `Lowering::DeferCopies` counts what a function's copies hold: 2^20
  statements and expressions at most (`kMaxDeferNodes`), for the memory they take, and 2048 loops (`kMaxDeferLoops`),
  each counted once for every deferred statement around it that is a copy, for LLVM's time. Copies in copies so take
  LLVM two seconds or so. What does not nest is as slow as its code written out: 30 deferred statements before
  2000 returns, 60,000 copies, take 11 s, and the most the first limit lets through about a minute.
- A JSON table has a module's fields once for each place the module is, so modules of modules multiply: 2^20 words at
  most (`kMostShapeWords`, `Shapes.cpp`).

## Scanning: `frontend/Lexer.l`

Flex generates `Lexer.yy.cpp` and `Lexer.yy.hpp` into `build-*/src/generated/frontend/`. The tokens are C's.

- **Reentrant, prefixed, from memory.** `%option reentrant` keeps all state in a `yyscan_t` handle, so two
  compilations can run at once. `prefix="fminus"` renames Flex's API (`fminuslex_init_extra`, `fminus_scan_bytes`,
  ...), so it can't clash with another scanner in the same binary. `Frontend.cpp` scans a string with
  `fminus_scan_bytes`, never a file or stdin, and so does an `#include`, whose file's text the resolver gives.
- **Locations.** `%option extra-type` gives every scanner a `ScannerState` (`Scanner.h`), which holds Bison's
  `location`. `YY_USER_ACTION` advances it by each match's length. The block at the top of the rules section calls
  `step()` at the start of every token, and newlines call `lines()`.
- **Comments.** `// ...` is skipped by one rule. A block comment switches to the exclusive start condition
  `BLOCK_COMMENT` (`%x`), whose rules skip text and count lines until `*/`. At end of file, it reports clang's
  "unterminated /* comment" at the location where the comment started.
- **Constants.** C's floating constants (`1.5`, `1.`, `.5`, `2e3`, `1.5e-3f`, hex floats like `0x1.8p1`) and integer
  constants (`2`, `010`, `0x1F`) are all one `NUMBER` token. The token keeps its spelling, `f` suffix included, and the
  code generator reads which it is from that: no point and no exponent make an integer constant, an `int`. A floating
  one is rounded once, to `float`. `2f` is clang's "invalid suffix 'f' on integer constant", as in C; in `0x1F`, the
  `F` is a hex digit.
- **Rules.** Flex takes the longest match, and between matches of equal length, the earlier rule. That makes
  `+=` and `++` beat `+`, `&&` beat `&`, and `/*` beat `/`, so `i+++j` is `i++ + j`, as in C. Keywords (`float`,
  `int`, `if`, `restrict`, ...) therefore come before `{IDENTIFIER}`: `float` is a keyword and `floaty` an
  identifier.
- **Strings.** A string literal is C's, one `STRING` token whose value is its characters and where in the token each
  is spelt: `stringValue` resolves C's escapes (simple, octal and hex bytes, and universal character names, in UTF-8),
  and an unknown escape, a byte past 255 or a line that ends inside one is clang's error, at the escape. The parser
  takes a literal, adjacent ones joined, as an attribute's argument and as an expression (`ast::StringExpr`, its bytes
  and each byte's location), which the code generator takes as a builtin's argument (`Strings.cpp`) or as a value of
  type `string` where one is wanted (`Text.cpp`). In a skipped
  group literals are read as strings, so a `/*` in one opens no comment.
- **Errors.** An unexpected character throws `Parser::syntax_error`. The parser catches it and reports it through
  `Parser::error`, like any syntax error.
- **Directives.** A line whose first character after spaces is `#` is one rule, `^[ \t]*"#"[^\n]*`, which
  `directive()` (at the end of Lexer.l) reads by hand: `#include "file"` asks the front end's `IncludeResolver`
  (`Frontend.h`) for the file, `#pragma` is ignored, and anything else is an error. An included file is read from a
  buffer of its own (`yy_scan_bytes`, which switches to it); `ScannerState::open` keeps the buffer it interrupted and
  the location at the `#include`, and at the buffer's end `<<EOF>>` switches back, so the parser sees one stream of
  tokens. Each file is read once: `ScannerState::read` holds the names of the files read, the program's own first, and
  an `#include` of one of them reads nothing. Bison's positions carry the file (`api.filename.type` is
  `const SourceFile`, which holds its index in the `Diagnostics`; null is the program's own file), and the parser's
  `at()` turns a location into a `SourceLocation` with `sourceLocation` (`Scanner.h`). Recipe 21 has the details.
- **Conditionals.** `#if`, `#ifdef`, `#ifndef`, `#elif`, `#else` and `#endif` (and C23's `#elifdef` and `#elifndef`)
  choose the groups the scanner reads, on macros `#define` and `#undef` make and the host gives (`Frontend.h`'s
  `Defines`, `Program::Options::defines`). `ScannerState::conditionals` is a stack of `Conditional`s, each ending in
  its own file; a skipped group is the exclusive start condition `SKIPPED`, whose rules only count lines and read
  comments and the conditionals' lines, so its text never reaches the parser. An `#if`'s expression is evaluated by
  `Preprocessor.cpp`, C's integer constant expression of the preprocessor in 64-bit integers; a macro is read only
  there and by `#ifdef` and `defined`, and its name in code is an error (`{IDENTIFIER}`'s check), so no text is
  substituted before the parser reads it. A directive is one line, which its `#` begins: the scanner refuses a `#`
  after a comment that begins its line (`ScannerState::lineStart`) and a `/*` that runs past a directive's line, in
  any group, rather than read either otherwise than C. Recipe 31 has the details.

`Scanner.h` is the glue between the scanner and the parser:

- the scanner's function is declared under a name of its own, `nextToken`, and Flex defines it through `YY_DECL`;
- the `yylex` that the parser calls is an inline function that forwards to it (through `Parser.y`'s macro of that name,
  which first looks at how much the parser has waiting).

The indirection exists because the prefixed scanner `#define`s `yylex` to `fminuslex` inside its own files. A
function actually named `yylex` would then be defined under one name and called under another.

## Parsing: `frontend/Parser.y`

Bison generates `Parser.tab.cpp`, `Parser.tab.hpp`, `location.hh` and the report `Parser.output`. The grammar, a
subset of C's, is written out as EBNF in the file's header comment.

- **C++ with variants.** `api.value.type variant` lets each symbol carry a real C++ type (`%token <std::string>
  IDENTIFIER`, `%nterm <ast::ExprPtr> expr`). `api.value.automove` moves `$1`, `$2`, ... into the action, which is
  what lets move-only types such as `std::unique_ptr` pass through. As a consequence, an action may use each `$n` only
  once. `api.token.constructor` gives the scanner `Parser::make_FLOAT(location)` and friends.
- **C's precedence.** The `%right`, `%left` and `%precedence` lines give the operators C's precedence and associativity,
  from the loosest at the top to the tightest at the bottom: assignment (right to left), `?:` (right to left), `||`,
  `&&`, `|`, `^`, `&`, equality, relational, the shifts (`<<` and `>>`), additive, multiplicative (`*`, `/` and `%`),
  unary (`%prec UNARY`: `-`, `!`, `~`, `*p`, `&x`, a prefix `++`, a cast), and the postfix operators, `.` (a swizzle or
  a field), `->`, `[`, and `++` and `--` after their operand. `*` and `&` are binary or unary by where they stand, as
  in C's grammar: after an expression `*` is a product and `&` a bitwise and, at the start of one they are `*p` and
  `&x`. The small helpers in the `%code` block, `binary()`, `logical()`, `assign()` and
  `increment()`, keep each operator's rule to one line. The dangling `else` is resolved with `%precedence THEN` below
  `"else"`: an `else` closes the nearest `if`, as in C.
- **Assignment is an expression.** `expr "=" expr` (and `+=`, `++` ...) accepts any expression as its target, as C's
  grammar does in effect. The code generator rejects what isn't an lvalue (a variable, an element `p[i]` or `*p`,
  components of either) with clang's "expression is not assignable". Struct fields can join the check later without
  touching the grammar.
- **Declarations.** `const float a = 1, *p;` is a qualifier, a type and a list of declarators. As in C, a declarator
  carries its own `*` and the qualifiers after it (`* const restrict`), so `float *p, x;` declares a pointer and a
  float. A declarator (`Declarator`, defined in `%code requires`) doesn't know the declaration's type when it
  reduces, so the declaration rule makes one `DeclStmt` per declarator, and `declared()` works out each one's type:
  with a `*`, the first `const` is the pointee's (`const float* p` points to read-only floats), and one after the `*`
  the pointer's own (`float* const p`). That is also why a block item is a *list* of statements. An array's size is
  an expression, `"[" expr? "]"` (`array_size`), kept as written in the `DeclStmt` (or `Field`, or `Param`), whose
  array type the parser leaves with a count of 0: the size is an integer constant expression, which only the code
  generator can work out, since only it knows the enumeration constants' values. A 2-D array has two
  (`array_sizes`), the rows' in `rowSize`, and its list may brace its rows: the list keeps its values in order, and
  the braces among them beside it (`ast::Brace`), which the code generator places as C does (`placeList`). At the top
  level, a declaration declares constants, `Program::constants`, each with how many functions, modules and
  enumerations come before it. C23's attributes after a declarator's name, `float level [[ui::unit("dB")]];`, go into
  its `DeclStmt` and from there into a field's `Field`; the declarator's alternatives each spell out
  `pointer IDENTIFIER attributes`, so that no rule ends between the attributes and the sizes after them, whose `[`
  either could begin. An attribute's namespace and name are each an `attribute_word`: an identifier, a module's name
  (`MODULE_NAME`) or a keyword, as C23 reads a keyword there. Their arguments are numbers and strings (`attribute_arg`;
  adjacent literals are joined, as C joins them).
- **Labels and enumerations.** `case 1:` and `default:` are C23's labels: a block item of their own (so a declaration
  may follow one), or, where a statement is expected, the start of a labelled statement (`statement: label statement
  | unlabeled`). An enumeration is declared at the top level, in a module or in a block, with the names of its type
  after its list, as C's (`enum Mode { A } m;`: the declaration's DeclStmts after it, fields in a module, constants at
  the top level); it starts with `qualifier`, as a declaration does, so `enum Mode {` and `enum Mode m;` part at the
  next token. Its tag goes into `ParseContext::tags` at its closing brace, a scope for each block being parsed (the
  rule `block` opens one at its `{`), where `enum Mode` names its enumerated type: `int`, with the enumeration's id
  (`Type::enumeration`), or C23's fixed underlying type, `enum Mode : bool`, which declares a tag ahead of its list
  too (`enum Mode : int;`, a `Tag` with no constants yet). Its constants stay identifiers, for the code generator's
  scopes.
- **Functions** are a definition (`type name(params) { ... }`) or a prototype (`type name(params);`, in which
  parameter names may be omitted). Both build an `ast::Function`, with `isDefinition` telling them apart. A result or
  a parameter may be a pointer, and `(void)` is C's empty parameter list: the `params` rule turns a single unnamed
  `void` parameter into none.
- **Locations.** `%locations` gives every symbol an `@n`. `at(@n)` turns Bison's `location` into a `SourceLocation`.
  Expressions take the location of their operator or first token, declarations that of their name (as clang points
  at the name), and functions that of their name.
- **Results.** The parser builds into a `ParseContext` (`ParseContext.h`), which holds the program and the
  `Diagnostics`. `Parser::error` (at the end of the file) reports syntax errors with `parse.error detailed`, as
  "syntax error, unexpected X, expecting Y or Z". The expected list appears only when it has at most four tokens.
  LAC (`parse.lac full`) keeps that list accurate.
- **Running it.** `frontend::parse` (`Frontend.cpp`) creates the scanner through an RAII `ScannerHandle` and runs
  `Parser::parse()`. It returns the program, or `std::nullopt` once anything has been reported. The handle also
  deletes the buffers of the `#include`s still being read when a syntax error stopped the parser.

Bison's own diagnostics run at build time: `-Wall -Wcounterexamples` (`FMINUS_BISON_FLAGS`). A conflict fails
nothing, but Bison prints it with an example input, and `Parser.output` lists every state.

## The syntax tree: `frontend/Ast.h`

The tree is plain data. It has no LLVM in it, so other passes (a type checker, a formatter, an interpreter) can work
on it without the code generator.

- **Nodes.** `Expr` and `Stmt` each pair a `SourceLocation` with a `std::variant` of node kinds:
  - expressions: `NumberExpr`, `VariableExpr`, `BoolExpr`, `UnaryExpr` (with `*p` and `&x`), `BinaryExpr`,
    `LogicalExpr`, `CallExpr`, `AssignExpr`, `IncrementExpr`, `CastExpr`, `IndexExpr` (`p[i]`), `ConditionalExpr`,
    `ConstructExpr` (a vector literal), `MemberExpr` (a swizzle, `v.xy`, or a module's field, `m.y` and `p->y`),
    `MethodCallExpr` (`m.tick(x)`), `ThisExpr`, `SizeofExpr`, `StringExpr` (a string literal), `JsonExpr` (a JSON
    literal, `json { ... }`, a `JsonValue` of nested objects, arrays and expressions);
  - statements: `DeclStmt`, `ExprStmt`, `ReturnStmt`, `BlockStmt`, `EmptyStmt`, `IfStmt`, `WhileStmt`, `ForStmt`,
    `BreakStmt`, `ContinueStmt`, `SwitchStmt`, `CaseStmt` and `DefaultStmt` (a label, with a body only as a labelled
    statement), `EnumStmt` (an `Enum` in a block), `ParallelForStmt`, `ParallelBlockStmt`, `DeferStmt` (TS 25755's
    `defer s`), `ServeStmt` (its server and timeout, and its `Route`s: a literal, `RouteParam`s and a block),
    `ReplyStmt`, `WhenStmt` (FMinus's `when (c) s`) and `WithinStmt` (FMinus's `within (ms) { ... }`: its
    milliseconds and a `BlockStmt`). An `IfStmt`'s and a `SwitchStmt`'s `init` are C2y's declarations in their head,
    none without.
- **Depth.** Each node knows how many levels it has (`Expr::depth`, `Stmt::depth`, and `Stmt::loops`), worked out as
  it is made, and no tree has more than `kMaxDepth` ("How deep a program may be", above). `ExprPtr`'s and `StmtPtr`'s
  deleter, `Release`, destroys a tree of any depth without as many calls.
- **Enumerations.** An `Enum` is a tag (or none) and its `Enumerator`s, a name and a value as written (or none). The
  program holds the top level's and the modules' in `Program::enums`, in source order, each with how many functions
  and modules come before it and the module it is in. A module's `Field` records how many of its module's
  enumerations come before it.
- **Constants.** A `Constant` is a top-level declaration, a `DeclStmt`, with how many functions, modules and
  enumerations come before it (`Program::constants`, in source order): `dump` prints each where it is, and the code
  generator defines each there, so the functions and methods after it see it, as C's file scope has it.
- **Types.** A `Type` is a `Kind` and, for a pointer, what it points to and whether that is `const`; for an array,
  its elements and how many; for a module, which (a pointer to its `Module`). The kinds are `void`, `float`, `bool`,
  `int`, the vectors `float2`, `float4`, `float8`, their lane masks `bool2`, `bool4`, `bool8`, `poly float` and
  `poly bool`, whose width the target decides, `Pointer`, `Module`, `Array` and `Handle`, one of the runtime's
  objects, which `handle` says (`http_response`, `json_doc`, ...: C's opaque handles, each a ptr in LLVM; a pointer
  or an array whose elements are handles carries it too), `Char`, a byte, only an array's element or a pointer's
  pointee, and `String`, a read-only view of bytes, {ptr, i32} in LLVM. `Type::Float` and the rest name the
  types that are only a kind, and a `Kind` converts to its `Type`, so `type == Type::Float` reads as it says;
  `Type::pointerTo(Kind::Float, true)` is `const float*`, `Type::arrayOf(Kind::Float, 16)` is `float[16]` (in the
  tree an array's count is 0, its declaration's size the expression that gives it). A 2-D array's elements are rows:
  its pointee is `Array`, and `rowKind` and `rowCount` say what a row is, so `float[4][16]` is an array of 4 rows of
  16 floats, and the pointer its name stands for, `float (*)[16]`, a pointer to rows. Helpers answer the questions the
  rules ask: `lanes`, `isVector`, `isMask`, `isPoly`, `isPointer`, `isModule`, `isArray`, `isHandle`, `pointee` (a
  row, for a 2-D array's), `hasRows`, `elementOf`, `samePointee`, `canPointTo`, `canBeElement`, `pointsToView`,
  `isArithmetic`,
  `vectorOf`, `maskOf`, `arithmeticOf`
  ([simd.md](simd.md)).
- **Modules.** A `Module` is a name, its `Field`s (a name, a type and attributes each, `AttributeArg`s the numbers and
  strings of each; a parameter's, `param float cutoff;`, is marked) and its methods' names. Its methods are `Function`s
  of the program, named `OnePole::tick`, with `module` set and a first parameter, `this`, that the parser adds. The
  program holds its modules by `std::unique_ptr`, so a `Type` may point to one. A module's name is a type from its
  declaration on: the scanner returns it as `MODULE_NAME` (`ParseContext.h`), as a C compiler does a typedef's, so
  `OnePole* p;` is a declaration and `a * b;` a product.
- **Ownership.** Children are owned: `ExprPtr = std::unique_ptr<Expr, Release>`, `StmtPtr` likewise, and a `BlockStmt`
  holds a `std::vector<Stmt>`. `Param`, `Function` (definition or prototype) and `Program` are aggregates of those.
- **Exhaustive walks.** Code that walks the tree uses `std::visit` with an `Overloaded{...}` set of lambdas and no
  catch-all. Enums (`UnaryOp`, `BinaryOp`, `AssignOp`, `IncrementOp`, `Kind`) are walked with `switch` and no
  `default:`; a switch over a type is a switch over `type.kind`. So adding a
  node kind or an enumerator breaks the build at every walk that doesn't handle it, through `std::visit`'s
  exhaustiveness and `-Wswitch` under `-Werror`. Keep it that way.
- **`ast::dump`** prints the tree as s-expressions, one statement per line (`fminus --emit ast`). It is the parser's
  test oracle.

## Code generation: `src/ir/`

`ir::lower(program, context, diagnostics, options)` (`CodeGen.h`) creates a module named after the file.
`options.polyLanes` is a `poly float`'s width, which the driver gets from the target machine (`polyLanes`, below), and
`options.parameters` the host's binding of each module parameter: a knob, a stream or a frozen constant. The rest are
the host's choices too: `math`, how the transcendental builtins compute; `strictAliasing`, whether loads and stores
carry TBAA tags; `knobVersions`, knob versioning's budget; `denormals`, subnormals kept or flushed to zero, and
`targetTriple`, which says what register an entry point sets then; `threads`, the most threads a parallel region runs
on; `loopBudget`, runaway-loop protection; `boundsCheck`, bounds checks for development builds. `ir::lower` writes two
module flags, `fminus.math` (the mode) and `fminus.knob-versions` (the budget), for the optimiser, where only the module
arrives, and with `loopBudget` a third, `fminus.loop-budget`, and the budget's global, `fminus_rt_loop_budget`, which
the JIT must see when the module is added (extending.md, recipe 29); with `boundsCheck` likewise `fminus.bounds-check`
and the record's global, `fminus_rt_bounds`, and the description of each check in the named metadata
`fminus.bounds.sites` (recipe 30). A `Lowering` object then runs two passes over the program, the second through
the file in source order, and checks the functions' effects after them; with either option it then ends the loops that
count an `int` up before it wraps (`endBeforeWraps`), and under `Denormals::Flush` it marks every definition flushing
and wraps the entry points (`flushDenormals`), which need every call known. `Lowering` is one class
(`Lowering.h`, internal to `src/ir/`, in `fminus::ir::detail`), but its members are defined across the directory by what
they lower:

| File | Lowering's members for |
|---|---|
| `CodeGen.cpp` | `ir::lower()`, the constructor, and the passes: where the parts combine, the file's declarations in source order |
| `Types.cpp` | FMinus's types as LLVM's (`typeOf`, `lanes`), the conversions (`convert`, `convertPointer`, `commonType`), errors and poison values (`poison`, and `recovery` after an error) |
| `Functions.cpp` | declarations and prototypes (`declare`), a method's `this` once its module is laid out (`describeThis`), libm's prototypes' attributes (`describeLibm`), bodies and parameters (`define`), stack slots and scopes (`find`, which captures a variable for a parallel region, `lookup`, which does not, and `named`, C++'s lookup in a method: the blocks', the module's members, the file's) |
| `Statements.cpp` | blocks, declarations, `return`, `if`, `while`, `for`, `switch` and its labels (`lowerSwitch`, `lowerLabel`; a jump past a declaration zeroes it, `bypass`), C2y's declarations in an `if`'s or a `switch`'s head, `break` and `continue` (`Breakable`: loops, switches, parallel regions and deferred statements, none of which a jump leaves or enters); `when` (`lowerWhen`: its state, a bool of the method's module after the declared fields, loaded and given the condition before the statement runs); `defer` (`reachDefer`, `runDefers`, `lowerDeferred`: each block's defers reached so far, `DeferScope`, whose deferred statements each exit lowers where it leaves the block, the first lowering reporting their errors and the others none); a loop's `llvm.loop.mustprogress` when its condition is not a constant expression (`isConstant`, `mustProgress`); a condition that folds to a constant branches one way (`folds`, `branchOn`); a redefinition's error by the kinds of the two names (`redefinition`); a local's or a constant's attributes refused (`refuseAttributes`) |
| `Constants.cpp` | C's integer constant expressions, folded over the tree as FMinus computes (`integerConstant`, `fold`): a case's value, an enumerator's, an array's size (`sized`; a parameter's, `checkSizes`); enumerations (`declareEnum`), their constants bound in the block's scope or the file's (`fileScope_`), and a name's lookup as one (`enumerator`); the top level's constants (`defineConstant`), constant globals of the file's scope, their initialisers lowered as a function's would be (`atTopLevel`); a name of the file's that is a function's or a module's too (`fileNameClash`) |
| `Expressions.cpp` | the expression `std::visit` (`lower`), constants, operators (`binary`, `arithmetic`; the bitwise ones on ints, `isBitwise`), `&&` and `\|\|`, `?:`, casts, assignment, `++` and `--` |
| `Calls.cpp` | the builtin tables, calls, the runtime's other builtins (`kRuntimeBuiltins`, `lowerRuntimeBuiltin`: `bytes_floats`, `bytes_pcm16`, those that take strings, a build option's: the JSON and XML parsers', and the web library's `http_*`, which call `fminus_web` rather than the runtime), reductions, `poly_lanes` and `poly_index`, `poly_load` and `poly_store`, the heap's `malloc`, `calloc` and `free`, the FFT's `fft_*` (`lowerFft`, on the runtime's), `hash` and `randf` (to `Hash.cpp`), and `ir::builtins()`; the JSON forms of `http_post`, `file_write` and `file_append` (`findJsonForm`) and `http_reply_json`, a JSON literal's argument (`Param::Json`; the writer's address for a POST, `jsonWriter`), and `json_slice` anywhere but a literal refused; the heap's and the FFT's runtime calls through `callRuntime`, whose declaration says what the function does (`kRuntimeFacts`, `describeRuntime`); an address's holes filled (`lowerHoles`), its strings passed in two arrays to the `_s` function (`formatTexts`); a builtin that gives a string from the runtime, its pointer and the length it writes, a fallback chosen when there is none (`textResult`) |
| `Math.cpp` | `sinf`, `cosf`, `tanf`, `expf`, `tanhf` and `logf` in the vector and libm math modes: calls of the vector mode's math intrinsics (`fminus.sin.f32`, `fminus.sin.v2f32`, `fminus.sin.v4f32`) or the libm mode's runtime function, a float's or four lanes' (`lowerMath`), declared with their attributes and vector variant (`mathFunction`), and the names the runtime keeps for them, which a program that calls one may not declare (`checkMathNames`) |
| `Strings.cpp` | string literals: a builtin's argument, a private constant passed as its address and length (`stringConstant`); a format's places for ints, checked as clang checks `printf`'s (`scanFormat`, `formatArguments`); an address's holes, `{name}`, and its braces (`scanHoles`); a literal anywhere else, an error at it (`refuseString`, `notAValue`) |
| `Text.cpp` | the type `string`, a pointer and a length: a literal as a value (`stringValue`), loaded and stored as its two members (`loadString`, `storeString`, `store`), `==` and `!=` by content (`stringsEqual`, `stringOperands`, a literal beside a string, `lowerLiteralOperand`), a switch on a string's comparisons in its labels' order (`textCase`, `compareTexts`), a `char` array from a literal (`initializeChars`), and the `string_*` builtins made inline (`lowerText`); the rest are the runtime's (`runtime/Text.cpp`) |
| `Paths.cpp` | a JSON Pointer literal, a path into a document (`json_float`'s and the others'), prepared into a private constant table of its steps, each a key's bytes and the places of its ints (`scanPath`, `preparedPath`), so the runtime never reads a path's text; an XML path (`xml_float`'s and the others': child steps by name, an index from 0, a last attribute) into a table of the same layout (`scanXmlPath`, `preparedXmlPath`); json_choice's and xml_choice's literals into another table (`preparedChoices`) |
| `Shapes.cpp` | shapes, the runtime's description of a value in memory that its JSON functions walk (`Runtime.h`, "shapes"): a type made into words, a float `1`, an array its count, stride and element, an enumeration its constants as written, a module its fields' records, each its JSON name, offset, range, default and shape (`appendShape`, `appendField`; a parameter, a `json::skip` field, a pointer, a handle, a poly type and, for reading, a string left out, `leftOut`), laid out as a path's table (`shapeConstant`); `json_read`'s table of a module type, one private constant a type, `json.shape.Preset` (`moduleShape`), and its argument (`lowerFilled`); the `json::` attributes' checks (`checkJsonAttribute`, and two fields under one JSON name, `checkJsonNames`); a JSON literal, from the same shapes, its description a private constant (`.json`) of its bytes (keys escaped, `jsonKey`) and its values' operations, each value lowered in the order written into 8-byte slots of the frame (`lowerJsonLiteral`, `describeJson`, `describeJsonValue`, `addJsonShape`, `JsonPlan`): a number, a bool, an enumeration's value, a string or a vector in its slots, an array or a module by its address and a pointer shape, `json_slice` an address and a count with a span shape (`describeJsonSlice`), `*this` of a module with parameters field by field, each parameter as its method reads it (`describeJsonThis`, `parameterIn`) |
| `Web.cpp` | the web library's builtins' own part (`http_get`, `http_post`: a build with `FMINUS_WEB`; [web.md](web.md)): a URL literal checked beyond its format, printable ASCII, http or https, no credentials (`checkUrl`), its holes in its port, path, query and fragment only (`checkUrlHoles`), and a content type (`checkContentType`); each call's URL as a pattern in the module's named metadata `fminus.web.requests` (`recordWebRequest`, read by `ir::webRequests` for `Program::webRequests`); the program's web context, the module's global `fminus_web_context` the host sets, loaded where a request starts (`webContext`); the status codes' names, `HTTP_REFUSED` and the rest, constants outside the file's scope (`webStatus`, which `named` falls back to) |
| `WebServer.cpp` | the web server's builtins' own part (`http_listen`, `http_is`, the replies: a build with `FMINUS_WEB_SERVER`; [web.md](web.md), "The server"): a route literal checked where it is written (`scanRoute`, `checkRoute`), a query's name (`checkQueryName`), a header's (`checkHeaderName`), a reply's format and its values, checked as clang checks `printf`'s and passed as doubles, a `%s`'s strings beside them (`scanReplyFormat`, `replyArguments`, `replyValues`); each route in the module's named metadata `fminus.web.routes` (`recordWebRoute`, read by `ir::webRoutes` for `Program::webRoutes`), and the program's route table, each literal once, `fminus.web.routes` and `fminus.web.route.lengths`, which every `http_listen` passes with the web context (`listenArguments`), filled in once every function is lowered (`finishWebRoutes`, from `lower`), after the check that no two route literals one request could match are neither more specific than the other (`checkRouteOverlaps`) |
| `Serve.cpp` | `serve`, `route` and `reply` ([web.md](web.md), "serve, route and reply"): a serve's routes checked (`scanRouteHoles` for the literal, `checkRouteParameters`) and in the route table, its route set a constant of the program, the loop over `fminus_web_http_next_in` (or `_accept_in`) and the `switch` on `fminus_web_http_route` (`lowerServe`), each route's parameters filled and checked, a 400 when one does not fit (`lowerRoute`, `fillParameter`), the missing reply at a route's closing brace; a reply in the form its values say, a refusal answered 500, the deferred statements of the route's blocks, the jump to the next request (`lowerReply`); a route's `string` parameters, a whole segment's or a query's bytes; and a reply of a JSON literal (`Shapes.cpp`'s), a call of `http_reply_json`, which the runtime's writer writes into the request's reply buffer, published as `application/json` (`replyJson`) |
| `Within.cpp` | `within (ms) { ... }` ([web.md](web.md), "within"): its milliseconds, the thread's deadline scope begun (`fminus_web_http_within_begin`), and its end a `Deferred` of a block of its own around the braces (`Deferred::within`, the slot that says whether the scope was begun), which `lowerDeferred` lowers at each way out as a call of `fminus_web_http_within_end` (`lowerWithin`, `lowerWithinEnd`); its effects are `Effects.cpp`'s (`kWithinCall`), a switch's jump into it `lowerLabel`'s; and in a build without the library, the error `http_wait`'s is |
| `Files.cpp` | the file interface's builtins' own part (`file_read`, `file_list`, `file_write`, `file_append`: a build with `FMINUS_FILES`; [files.md](files.md)): a file's name or a listing's pattern checked where it is written (its holes too, none in the folder or the extension) against the rules the runtime keeps and the build's ceilings, `FMINUS_FILES_TYPES`, `FMINUS_FILES_ANYWHERE` and the target's form of an absolute name (`scanFileName`, `checkFileName`); each call's name as a pattern in the module's named metadata `fminus.files` (`recordFileUse`, read by `ir::files` for `Program::files`); the program's file context, the module's global `fminus_rt_files_context` the host sets, loaded where a name is used (`filesContext`); the status codes' names, `FILE_REFUSED` and the rest (`fileStatus`, which `named` falls back to after `webStatus`) |
| `Hash.cpp` | `hash` and `randf`: lowbias32's integer instructions inline (`mixBits`), and the hash's top 24 bits over 2^23 (`lowerHash`) |
| `Vectors.cpp` | vector literals in both forms, swizzles, `?:` with a vector condition |
| `Memory.cpp` | lvalues (`lvalue`, `read`, `write`): variables (a top-level constant too), elements (`p[i]`, `*p`; a 2-D array's row, which decays in turn), fields, components of any of them; arrays (a name that stands for a pointer, a list placed as C places it, `placeList`; a `const` one of constants a private constant global, `declareConstArray`, its contents in clang's shapes, `tableContents` and, row by row, `tableOf`); `&x`; pointer arithmetic |
| `Modules.cpp` | each module's struct type (`prepareModules`, opaque; `layOut`, its body, where the module is, and a bool for each `when` of its methods after the declared fields), fields (`field`, `fieldType`) and their attributes (`checkAttributes`: FMinus's own checked, the `json::` ones in `Shapes.cpp`, one without a namespace that C23 does not have ignored with clang's `-Wunknown-attributes`, the host's passed on), `this`, method calls (`callMethod`), copies; parameters, read by their binding (`lowerParameter`, `atEntry`), a stream's null test, value, base and stride (a flat call, read with no branch; the stride's `opaqueUnit`), their domains for knob versioning (`tagDomain`), and their streams' alias scope (`scopeStreams`) |
| `Effects.cpp` | `[[clang::nonallocating]]` and `[[clang::nonblocking]]`: each function's calls (recorded by `lowerCall`), checked once every body is lowered |
| `Parallel.cpp` | `parallel for` and `parallel { }`: what would race refused (`Walker`, `checkParallelFor`, `checkParallelBlock`, and whether a method changes its module, `changesModule`), each region's body a function of the runtime's task type (`beginRegion`, `endRegion`), and what the body uses of the function around it captured into a context, by value or by reference (`capture`, `captured`, `capturedParameter`, `outerValue`; a const table, a constant of the module, is read where it is) |
| `Tbaa.cpp` | C's strict aliasing, told to LLVM: FMinus's tree of six types and each access's tag (`accessTag`, `tag`), which every load and store calls |
| `Denormals.cpp` | `Denormals::Flush`: `DenormalFolder` (`Denormals.h`, the builder's constant folder, which flushes as the mode does), every definition marked `denormal_fpenv(preservesign)`, and each entry point wrapped to set the mode and call its body through an address LLVM cannot see into (`flushDenormals`, `wrapEntry`) |
| `Bounds.cpp` | `Options::boundsCheck`: the extent a pointer into an array carries (`Extent`, made where an array decays, `arrayExtent`, and moved by pointer arithmetic and `&p[i]`, `movedExtent`), each check of an element, a pointer formed or a `poly_load`'s lanes against it (`checkBounds`, `checkLanes`, `failBounds`: a compare, a branch, and a call of `fminus.bounds.stop` that never returns, with the check's number, its description in the module's metadata), and how the source names the array (`spelled`) |
| `Wraps.cpp` | with the loop budget or bounds checks, where an `int` wraps: the loops that count one up by a constant found in the IR once every body is lowered (`countedLoop`: their test, their step, no other way out), those that nothing in them may keep (a loop with a constant condition, `endlessLoops_`; a call that may not come back or that a loop may wait by, `staying`, `mayWait`) given an end from which the step is still an `int` (`endBeforeWraps`; extending.md, recipe 29) |

The header declares every member under the name of its file, so it doubles as the map. A new node goes in the file its
kind belongs to, and the compiler finds the rest: `lower`'s `std::visit` in `Expressions.cpp` and the statement visit in
`Statements.cpp` fail to compile until they handle it.

**The modules.** `prepareModules` gives every module an opaque LLVM struct type before pass 1, so a field or a parameter
may point to any module, and `layOut` its body in pass 2, where the module is among the file's declarations, of its
fields, in order, laid out as a C struct (`%OnePole = type { float, float }`): a field may hold a module declared before
it, and an array field's size be an integer constant expression of the enumeration constants declared before it (the
file's, and its module's own before the field). A module's `sizeof` and alignment are the data layout's,
`options.dataLayout` (the driver's and the API's come from the target machine). A parameter's element is its slot,
`{ ptr, float }` (or `i32`, or a `bool`'s `i8`): the stream's pointer and the value, the same under every binding, so
one instance runs under programs that bind it differently. A method reads a knob's value, or a stream's pointer, once,
in its entry block, so both are registers through its loops (extending.md, recipe 14). With a stream's pointer it
reads the slot's value and whether the pointer is null, a flat call, and picks where the samples are, a base and a
stride: the pointer and 1, or, flat, the slot's value field and 0. `cutoff[i]` loads from `base + i * stride` and
selects the value when the stream is flat, with no branch, so a loop over a stream vectorises even where knob
versioning makes it no copy: LLVM's loop vectoriser checks that the stride is 1, and a flat call runs the scalar loop,
a load and a select a sample. The 1 is an empty inline asm's result (`opaqueUnit`), so that LLVM keeps the
multiplication: given a stride it can see is 0 or 1, InstCombine makes `i * stride` a select, and the loop stays
scalar. A bool knob's read, an int knob's when its `fminus::range` has integer ends and holds at most 8 values, and the
stream's test carry the values they can take (`!fminus.domain`), for knob versioning (recipe 16), which makes the stride
a constant again in each copy. Any other int knob is left untagged, and no method is versioned on it.

**Pass 1, declare.** Every function name gets one `llvm::Function`, with external linkage, its C name and the C calling
convention (`float` is `float`, `double` is `double`, `int` is `i32`, a pointer is `ptr`, a `void` result is `void`).
C++ therefore calls JIT'd code as `float(float, ...)` or `void(const float*, float*, int)`, and functions may call each
other in any order. The attributes are clang's: a `bool` is `zeroext`, and a `restrict` pointer `noalias`. The rules for
a name's prototypes and definition are C's:

- a prototype and a definition must agree ("conflicting types for 'f'");
- a second definition is "redefinition of 'f'";
- a prototype of a builtin, as `<math.h>` has, declares nothing new, but a definition of a builtin is refused;
- a function with prototypes and no definition stays external, and is resolved when the code is linked. The JIT
  looks in the process, so `float atanf(float x);` calls libm's. On Darwin, whose libm sets no `errno`, such a
  prototype of a math function of libm's gets LLVM's attributes for it without `errno` (`memory(none)` for `atanf`),
  after pass 2 (`describeLibm`; extending.md, recipe 19).

**Pass 2, the file in order.** The file's declarations are taken in source order, as C's file scope has them, each
before the functions after it: an enumeration's constants (`declareEnum`), a module's layout (`layOut`, which
declares its enumerations among its fields, and then gives its methods' `this` its attributes), a constant of the
top level (`defineConstant`: a private LLVM constant global of its name, its initialiser lowered into a function of
no use, then deleted, and refused unless every value is a constant), and each function, whose parameters' array sizes
are checked (`checkSizes`) and whose body, a definition's, is lowered. A body is lowered with an
`llvm::IRBuilder<DenormalFolder>`, which folds constants as `ConstantFolder` does, and under `Denormals::Flush` as
flushing hardware computes them:

- **Variables are C's.** Every parameter and local gets a stack slot: an `alloca` at the top of the entry block
  (`allocate`), which is where mem2reg looks. Reads are loads, writes are stores, and a parameter's incoming value is
  stored to its slot (`x.addr`, as clang names it). So `fminus -O0` reads like `clang -O0`, and from `-O1` mem2reg
  promotes the slots back into SSA values. A declaration without an initialiser stores 0 (a pointer, null). C leaves
  such a variable indeterminate, and reading it undefined.
- **Scopes are C's.** `scopes_` is a stack of name-to-slot maps. Parameters and the body's own declarations share the
  outermost scope, so redeclaring a parameter is an error. Each `{ ... }` pushes a scope, in which an outer name may
  be shadowed. A name is looked up innermost first. An enumeration constant is a binding too, with its value and no
  slot, since C gives constants and variables one name space; the top level's and the modules' are the file's,
  `fileScope_`, which pass 2 fills in its place among the definitions, so a body sees the constants declared before
  it, and so are the top level's constants, each bound to its global. In a method, the module's fields come between
  the blocks' scopes and the file's, as in C++.
- **Lvalues** (`Memory.cpp`) are what a program reads, assigns and takes the address of: a variable (its slot), an
  element a pointer reaches (`p[i]`, a `getelementptr inbounds` on the index sign-extended to 64 bits, as clang's;
  `*p`, the pointer itself), a module's field (`m.y`, `p->y`, or `y` in a method: a struct GEP from the module's
  address), or components of any of them (`v.x`, `p[i].zw`). `lvalue()` finds one, `read()` loads it and `write()`
  stores to it (for components: load the vector, insert the lanes, store it back). A variable's value is a `read`, and
  so is `p[i]`'s; so a new kind of lvalue joins every use at once. Two kinds are never loaded whole: an array's `read`
  is a pointer to its first element (C's decay), and a module's is its address, which `write()` and a declaration copy
  with a memcpy, as clang copies a struct. Every load and store of a value carries its type's TBAA tag (`Tbaa.cpp`);
  the copies and a declaration's zeroing, bytes of any type, carry none, nor do the stores that start a parameter's or
  a declaration's slot, which mem2reg removes.
- **Assignment** (`lowerAssign`) checks its target: it must be an lvalue ("expression is not assignable") that isn't
  `const` ("cannot assign to variable 'k' with const-qualified type 'const float'"; an element of a const array it
  names, "cannot assign to variable 't' with const-qualified type 'const float[4]'"; through a `const float*`,
  "read-only variable is not assignable"). It stores the value, and returns it as the expression's value, so `a = b = 0`
  works. A compound assignment reads, combines and writes, and `++` and `--` are `+= 1` and `-= 1`.
- **Statements after a `return`** are accepted, as C accepts them. They still lower, so their errors are found, into
  a fresh block named `unreachable` that nothing branches to, and the optimiser deletes it. The terminator check is
  `hasTerminator()`, not `getTerminator()`; see extending.md's pitfalls.
- **The function's end.** A `void` function that reaches its end returns there (`ret void`), as `return;` does. In any
  other, if the last block can still be reached from the entry (`reachable`, a depth-first walk: having predecessors
  isn't enough, because dead code can branch), the function falls off its end. That is "non-void function 'g' does
  not return a value", an error as in C++. Otherwise the block gets an `unreachable` terminator. A statement's
  constant condition branches one way (`branchOn`), as clang's does, so the end after `while (1)` without a `break`, or
  after `if (1) return x;`, is not reached. Whether a condition is one is the tree's to say (`folds`: a constant
  expression, or one that reads a constant of the top level), never the IR's, where a frozen parameter is a constant
  too: a program compiles the same whatever the host binds its parameters to.
- **Verification.** `llvm::verifyFunction` checks each function, and anything it rejects is reported as an internal
  error, because the IR is wrong rather than the program.

Expressions lower recursively. `lower(const ast::Expr&)` returns a `Value`: the IR and the expression's FMinus type.
The rules read the FMinus type, never the IR's, because two FMinus types can share an LLVM type (a `poly float` is
`<4 x float>` on NEON, as a `float4` is). `convert(value, type, location, use)` applies C's implicit conversions and
OpenCL C's (a scalar broadcasts to a vector), and reports clang's message for the place a value meets its type
(`Use`: initialising, assigning, returning, passing, a condition, a logical operand, a cast). Between scalars they are
C's: `sitofp` from `int` to `float`, `truncated` back (toward zero, and defined out of an `int`'s range and for a NaN
too: extending.md, recipe 10), `zext` from `bool`, `!= 0` to `bool`. A pointer converts only to `bool` and to the same
pointer with `const` added (`convertPointer`).

A `Value` also says whether its expression reported an error (`failed`, which `lower` sets by counting the errors, as
clang's "contains errors"): an operator, a subscript, `*`, `&`, `->` and a conversion given a failed value say nothing
more, and give a poison of the type they would have had (`recovery`, failed in turn), so each mistake is one error. A
value is failed only where an error is behind it: a plain `poison` is not, so a stand-in with no error behind it (a
`?:` of two `void` calls) still has each of its uses checked. An enumerated type is the type
`int` (or `bool`) with its enumeration's id beside it (`Type::enumeration`, which `==` ignores): a value keeps it where
C keeps the enumerated type, and `lowerSwitch` reads it for clang's `-Wswitch`, FMinus's first warning.

- **Constants**: an integer constant is an `i32`, read in its base (`010` is octal) and refused when it doesn't fit
  in an `int`. A floating one goes through `llvm::APFloat::convertFromString`, after the `f` suffix is dropped,
  straight to IEEE single, so it is rounded once. Hex floats are exact. A constant too large for `float` is clang's
  "magnitude of floating-point constant too large for type 'float'".
- **Arithmetic** (`binary`, then `arithmetic`) works in the type C's usual arithmetic conversions give the operands
  (`commonType`): `int` when both are integers (a `bool` computes as an `int`), `float` when either is a float, a
  vector when either is one. On `float`s it is `fneg`, `fadd`, `fsub`, `fmul`, `fdiv` and `frem` with no fast-math
  flags, so it is IEEE exact, as clang does with `-ffp-contract=off`. `frem` is `%`, with `fmodf`'s semantics; AArch64
  has no instruction for it, so it becomes a call to `fmodf`. On `int`s it is clang's: `add nsw`, `sub nsw`, `mul
  nsw` (signed overflow is undefined, which lets LLVM widen a loop counter; with the loop budget or bounds checks an
  `int` wraps, and they carry no flag: `wraps_`), `sdiv` and `srem` (with selects around them for a divisor of 0 or -1,
  so that they are defined for every operand: `divided`), and signed `icmp`s; `&`, `|`, `^` and `~` are `and`, `or`,
  `xor` and an `xor` with -1, and the shifts a `shl` (no `nsw`) or an `ashr` of the count's low five bits (`and 31`,
  OpenCL C's definition), so that no shift is poison. The bitwise operators take ints only: a float, a vector or a
  pointer is clang's "invalid operands to binary expression".
  With a pointer, it is pointer arithmetic (`pointerArithmetic`): `p + i` is a `getelementptr` (its `i`, like an
  index, an `i64`: `widened`, which works out the `+`, `-` and `*` it is written with in 64 bits where an `int` wraps),
  `p - q` LLVM's `CreatePtrDiff` (the addresses' difference divided by the element's size), and comparisons are unsigned
  `icmp`s of the addresses.
- **Calls** first try a method of the module, then the runtime's other builtins (`kRuntimeBuiltins`: `bytes_floats`,
  `bytes_pcm16`, and those that take a string literal, a parameter of their own kind, `Param::String` or
  `Param::Format`), whose arguments are lowered as their parameters say: a literal is a private constant, passed as
  its address and length, and a format's ints go in an array of the frame; a builtin of a build option this build
  leaves out is an error that names the option. Then the reductions (`reduce_add`, `reduce_min`, `reduce_max`),
  `poly_lanes` and `poly_index`, and
  `poly_load` and `poly_store` (vector loads and stores at a float's alignment, masked with a `poly bool`), then
  `kBuiltins`, a table from `<math.h>`'s float names to LLVM intrinsics (`fabsf` to `llvm.fabs`, `sinf` to
  `llvm.sin`, ...), declared with `Intrinsic::getOrInsertDeclaration` at the arguments' type, so `sinf` of a `float4`
  is `llvm.sin.v4f32`. That is the fast math mode's lowering, and the exact builtins' (`fabsf`, `sqrtf`, `floorf`,
  `fminf`, `fmaxf`) in every mode; in the vector and libm modes `sinf`, `cosf`, `tanf`, `expf`, `tanhf` and `logf` are
  calls of functions LLVM does not know (`Math.cpp`), which it can neither fold nor pair, so a float gets one result
  wherever it is computed (extending.md, recipe 15): the vector mode's math intrinsics, which become FMinus's kernels
  at the end of the pipeline (below), or the libm mode's. Then `kAllocations`, C's `malloc`, `calloc` and `free`,
  which call the runtime's functions (below) with 64-bit sizes and give back a `void*`, the FFT's builtins, and `hash`
  and `randf`, integer instructions inline (`Hash.cpp`). Then they try the program's functions. Argument counts are
  checked with clang's "too many/too few arguments to function call". Every call of the heap or of a program function is
  recorded for the effects' check. The heap's and the FFT's runtime functions are declared through `callRuntime`, with
  the attributes that say what each does (an allocator of zeroed memory, a transform that reads one buffer and writes
  another; recipe 19), unless the program declares a function of that name itself. The math builtins' names are kept: a
  program that calls `sinf` may not declare a function named `fminus_rt_sinf`, `fminus_rt_sin_f4` or
  `fminus_rt_libm_sinf` (each builtin has its three), in any math mode, the fast one's too, so that whether a program
  compiles does not depend on the mode. `checkMathNames` reports it at the call, with a note at the declaration, so no
  function of the program gets a runtime function's attributes or becomes a vector variant.
- **Effects** (`Effects.cpp`) run after every body: a function marked `[[clang::nonallocating]]` or
  `[[clang::nonblocking]]` (C23's syntax, after its parameters) is checked call by call, as clang's
  `-Wfunction-effects` checks it, down through the program's unmarked functions; a call that could reach the heap
  (or, nonblocking, an unmarked external function, or a builtin that blocks) is an error, with a note for each step
  down. A builtin of the runtime is in one of three classes (`RuntimeEffect`): it allocates (refused in both), blocks
  (refused in a nonblocking function), or is wait-free.
- **Parallel regions** (`Parallel.cpp`) are checked, then lowered into a function of their own each,
  `<function>.parallel.<n>`, `void(ptr context, i32 begin, i32 end)`, which runs a loop's iterations or a block's
  statements from `begin` to `end - 1`. Where the statement was, the function fills the context, a frame of its own,
  with what the body found of it (a variable it only reads, copied; one it changes, an array or a module, its address;
  what a method read of its parameters where it started), and calls `fminus_rt_parallel_for` (extending.md, recipe
  22).
- **Control flow** is blocks named as clang names them: `land.rhs` and `lor.rhs` for `&&` and `||`, `cond.true`,
  `cond.false` and `cond.end` for `?:`, `if.then`, `while.cond`, `for.inc`, `sw.bb`, `sw.default` and `sw.epilog`
  for a `switch`, LLVM's instruction, ... A `?:` with a vector condition is a `select` instead, lane by lane. A loop
  whose condition is not a constant expression carries clang's `llvm.loop.mustprogress` on its branches back, as C11
  allows (recipe 19), but not with the loop budget, which has to find the loop there (recipe 29).
- **On an error**, the lowering reports it, in clang's words, and returns `llvm::PoisonValue`. The IR stays
  well-formed, the next error is still found, and the module is thrown away at the end: `lower` returns null when
  `diagnostics.hasErrors()`.

## Optimisation: `support/HostTarget.h`

- **`hostTargetMachine(level)`** returns a `TargetMachine` for this CPU and its features
  (`JITTargetMachineBuilder::detectHost`). On Apple silicon, that means a CPU model such as `apple-m5`, whose features
  the model implies; `fminus-hostinfo --features` lists them. It also registers the host target the first time
  (`support/LLVMInit.h`). It has the target's defaults for a JIT, and the pipeline runs with it, the JIT's and
  `fminus`'s alike.
- **`hostFileTargetMachine(level)`** is the machine that writes an object or assembly file (below, "Ahead of time"):
  on an ELF system (Linux) the same, but small and position-independent, the code model and relocation model LLJIT
  gives JITLink there, so that the file holds the JIT's own code and the system's linker takes it into an executable
  (a PIE) with no text relocations (the target's JIT defaults there, the large code model and static relocations, put
  relocations in an object's text: `.ltext`). On macOS and Windows it is `hostTargetMachine`'s.
- **`prepareModule(module, machine)`** sets the module's triple and data layout. Do it before optimising: the passes
  read both.
- **`optimiseModule(module, machine, level)`** runs `PassBuilder::buildPerModuleDefaultPipeline(level)`, which is
  clang's `-O<n>` pipeline, with loop and SLP vectorisation on. It passes the target machine, so the cost models know
  the host's vector width and instruction costs. SLP's cost threshold is 10 rather than LLVM's 0 (LLVM's
  `-slp-threshold`, set once for the process unless the host set it), so that it packs independent recurrences, a
  stereo filter's channels, into one vector only where that pays, a math builtin's two-lane kernel ([simd.md](simd.md),
  "The auto-vectorisers"). It is also
  where FMinus's own passes (`src/opt/`) join the pipeline,
  through its extension points, each in a block of its own:
  - **Knob versioning** (`KnobVersioningPass`, extending.md recipe 16), at the early simplification point
    (`registerPipelineEarlySimplificationEPCallback`), from `-O1`: after the first SimplifyCFG, SROA and EarlyCSE,
    before IPSCCP and the inliner, so each method is versioned on its own knobs. Its budget is the module flag
    `fminus.knob-versions` (8 when there is none), spent on the streams' tests first. Each copy gets locals of its
    own, their lifetimes marked, so the frame does not grow with the copies. A function it has versioned carries the
    attribute `fminus-knob-versions`, and the pass leaves it alone when it runs again (`fminus-build -O3` on FMinus's
    optimised IR, say).
  - **Zero-init elision** (`ZeroInitElisionPass`, recipe 18), at the end of each function's simplification
    (`registerScalarOptimizerLateEPCallback`): after the inliner and the loop passes, before the loop vectoriser. From
    `-O1`: LLVM's `-O0` pipeline calls this point's callback too, and the pass stays out of it, so `fminus -O0` shows
    every memset the lowering wrote.
  - **The vector math library**, only for a module whose flag `fminus.math` is `"fast"`, or that has none (IR written
    by hand): on Apple systems, libsystem_m's table in the target library analysis, and `ReplaceWithVeclib` last, so
    `sinf` of a `float4` is one call to `_simd_sin_f4` ([simd.md](simd.md), recipe 8). The vector and libm modes'
    calls are of functions neither knows.
  - **The math kernels** (`MathKernelsPass`, `src/opt/MathKernels.h`, extending.md recipe 24), last
    (`registerOptimizerLastEPCallback`), after the vectorisers, at every level: each call of a math intrinsic
    (`fminus.sin.f32`, `.v2f32`, `.v4f32`, the vector mode's) becomes FMinus's kernel, inline, built from the template
    the runtime's functions instantiate (`runtime/MathKernels.h`), from `-O1`; at `-O0` a call of the runtime's
    function. Then EarlyCSE, InstSimplify and SimplifyCFG tidy the functions it changed: sine and cosine of one angle
    share their reduction, and a constant's kernel folds, flushing as the function does (`DenormalFolder`). An
    argument of sin, cos or tan past 2^16 takes an unlikely branch to the runtime's function, through a
    `preserve_allcc` wrapper (`fminus.large.sin`) so that the loop around it spills nothing. On x86-64 with AVX the
    wrapper takes the machine's features less `vzeroupper`, and clears the upper halves itself before its call:
    LLVM's own `vzeroupper` before its return zeroed the halves it had just restored (extending.md, recipe 24).
  - **Bounds checks** (`BoundsCheckPass`, `src/opt/BoundsCheck.h`, extending.md recipe 30), after the math kernels, at
    every level, for a module whose flag `fminus.bounds-check` is 1: each failed check, a trap to the optimiser until
    now (a call of `fminus.bounds.stop`, which never returns), becomes a branch to its function's stop block, which
    records the check's number and the index in the program's record, `fminus_rt_bounds`, unless it holds one
    already, and returns; and each function that called one that may stop reads the record after the call and returns
    if it is set. A function it changed carries the attribute `fminus-bounds-check`. Before the loop budget, so that
    the budget's count is written back on these returns too; both share `src/opt/EarlyReturn.h` (which calls run which
    functions, what a function that may now return early no longer promises, and its return: in a function that begins
    a `within` block's deadline scope, after a call of `fminus_web_http_within_abandon`, so that a stopped call leaves
    its thread no scope).
  - **The loop budget** (`LoopBudgetPass`, `src/opt/LoopBudget.h`, extending.md recipe 29), after the bounds checks, at
    every level, for a module whose flag `fminus.loop-budget` is 1: each function that loops, or can call itself
    again, counts down the program's budget, a loop whose count ScalarEvolution knows charged it in its preheader and
    any other cycle (`CycleInfo`'s, irreducible ones too) one at each branch back; when the count goes below zero the
    function writes -1 to it, sets the flag and returns, and each function that called it returns after the call (a
    function a parallel region's threads run writes its count back with an atomic min, so it never goes up during a
    call). A function that can call itself again, or whose locals and calls may take more than 128 KB, first checks that
    its thread's stack has room, and stops the same way when it has not (`src/opt/StackGuard.h`; one with a large frame
    becomes a check and a body, `f.stack`). Last, so it changes no decision the pipeline makes: within its budget a call
    computes what it did, bit for bit. What the pipeline may assume, the code generator settles as it writes the module:
    with the option no loop is said to end, and an `int` wraps, so that the counts are the machine's (a loop that counts
    up by a constant, and leaves by its test alone, ends before its step would, so that it keeps its count:
    `Wraps.cpp`). A function it changed carries the attribute `fminus-loop-budget` (`"counts"` or `"returns"`), and the
    pass leaves it alone when it runs again; an executable's C main, the host there, carries `fminus-loop-budget-host`,
    is never changed, and calls the program's `main` through a laundered address, so that nothing the optimiser finds of
    `main` before the pass changes the code after the call.

  The flags travel with the module, so the JIT, `fminus` and executables get them without a new argument. Recipe 6
  adds a pass the same way.
- **`polyLanes(machine)`** asks the machine's cost model how many floats its vector registers hold, the width LLVM's
  vectorisers use: a `poly float`'s lanes (4 on NEON).
- **`codeGenLevel(level)`** maps an optimisation level to the code generator's level.

## The JIT: `jit/Jit.h`

`jit::Jit` wraps ORC's `LLJIT`:

- **`create(level, modules, linker)`** builds an LLJIT for the host CPU, defines the FMinus runtime in it, and installs
  an IR transform layer that runs `optimiseModule` on each module before code generation. LLJIT optimises nothing by
  itself. With `Modules::Optimised` it installs none, and generates code from each module as it comes: one optimised
  already, at the JIT's level (below, "The IR as text"). The linker is LLJIT's for the target (JITLink on macOS and
  Linux, RuntimeDyld on Windows), or with `Linker::RuntimeDyld` RuntimeDyld on any, for the tests of `code()`.
- **`add(module, context)`** sets the module up for the JIT's target and hands it over, with the `LLVMContext` it
  lives in, as a `ThreadSafeModule`. Nothing is compiled yet.
- **`lookup(name)`** compiles what the symbol needs, while the caller waits, and returns its address. The caller casts
  the address to a function pointer (`address.toPtr<float (*)(float)>()`).
- **Symbol resolution.** JIT'd code finds the FMinus runtime's functions by address (`defineRuntimeSymbols`), the
  math builtins' among them in the vector and libm modes, and process symbols through LLJIT's default process-symbol
  link order. These include libm's `sinf` and libsystem_m's `_simd_sin_f4` behind the `sinf` builtin in the fast mode,
  and any external function a prototype declares (`float atanf(float x);`).
- **`code()`** is where each function's machine code is, for a host's sampling profiler: its name as the module has
  it, its address and size, and the module's functions the optimiser inlined into it, sorted by address (below,
  "Where the code is").
- **Lifetimes.** The `Jit` owns its `TargetMachine` and `LLJIT` (destroyed in reverse order), and the `LLJIT` owns
  every module added. Function pointers stay valid as long as the `Jit` lives, and the code stays where it was linked.

Compilation is lazy: it runs the first time a symbol is looked up. In a plugin, look up on a background thread and
hand the pointer to the audio thread.

**Calls by signature** (`jit/Call.h`). A function whose signature the caller learns only as it runs is called through
a thunk: `callThunk(jit, name, result, parameters)` adds a module of one function, `fminus.call.<name>`, of the C++
type `void(const CallSlot* arguments, CallSlot* result)`, which loads each argument from its 8-byte slot as the
function's parameter type (a `CallType`: bool, int, float, double or pointer), calls the function as C does, and
stores the result. LLVM lowers the call, so every target's calling convention is its own to get right, and the
program's module is untouched. `callType` maps FMinus's types to what a thunk passes, its `switch` over every `Kind`
with no `default:`. `Program::callable` and `call` (the public API, below) and `fminus --run` call through thunks
([extending.md](extending.md), recipe 36).

**Where the code is** (`Jit::code`). As each object links, the JIT writes down its functions: a JITLink plugin
(`LinkedCode`) reads each named symbol of an executable section from the link graph once its fix-ups are applied, and
keeps them when the link is emitted (before the graph is pruned, it keeps the names of the code the link keeps, which an
ELF object's calls of local functions, through their section's symbol, would lose); under RuntimeDyld, a
`JITEventListener` (`LoadedCode`) reads the loaded object's symbol table, sized by `object::computeSymbolSizes`, at each
section's load address. Names lose the target's global prefix (macOS's `_`), and the assembler's labels are dropped. The
transform layer also reads each module's direct calls before and after `optimiseModule` (`directCalls`, counted), and
`inlinedCalls` works out from the two which functions each function now holds. `Program::codeRanges` adds which of the
program's functions each symbol is the code of: a function's, an entry point's and its body (`f.body`), a parallel
region's (`f.parallel.n`), a thunk (`fminus.call.f`), or FMinus's own ([extending.md](extending.md), recipe 37).

**The IR as text** (`Program::Options::keepIr`). A host that shows what FMinus made of a program asks `Program::compile`
to keep its IR, printed as LLVM prints a module: as `ir::lower` wrote it, after `prepareModule` (`loweredIr()`), and
optimised (`optimisedIr()`). To print the optimised module, `compile` makes the calls `fminus --emit ll` makes,
`prepareModule` and `optimiseModule`, on a machine made as the JIT's is, and creates its `Jit` with
`Modules::Optimised`: the text is the module the JIT generates code from, and the same as `fminus --emit ll` prints for
the same source, options and file name (`tests/unit/KeepIrTest.cpp` runs the driver and compares). The optimiser then
runs in `compile`, which reads the module's calls around it and hands the JIT what was inlined (`recordInlining`), as
the transform layer would have, and the first look-up runs only the code generator. Off, the default, nothing is printed
and the module goes to the JIT unoptimised, as before. The lowered IR is not what `fminus -O0` prints: `-O0`'s pipeline
still makes the vector math mode's intrinsics (`fminus.exp.f32`) calls of the runtime's functions (`fminus_rt_expf`),
and in the fast mode, on Apple systems, a `float4`'s `llvm.sin.v4f32` a call of the vector library's `_simd_sin_f4`.

## Ahead of time: `support/Aot.h`

The same module can be written to disk instead: what `fminus prog.fm -o prog`, `-c` and `-S` do, in a build tree and
installed ([building.md](building.md), "Installing").

- **`emitFile(module, machine, path, Object | Assembly)`** runs the code generator (still the legacy pass manager's
  `addPassesToEmitFile`), with the machine `hostFileTargetMachine` makes (above). The path `-` means stdout. Object
  writers seek, so a non-seekable stream is buffered.
- **`findToolchain()`** finds what an executable is linked with and through, as `fminus --print-runtime` prints it:
  the runtime's archives in `$FMINUS_RUNTIME_DIR`, else beside the running executable as an install lays them out
  (`../lib/fminus`, the relative path compiled in: `FMINUS_INSTALL_RUNTIME_RELATIVE`), else in the build tree it was
  built in; and the C++ compiler driver `$FMINUS_LINK_DRIVER` names, else the one the build was configured with if it is
  there, else `c++` or `clang++` on `PATH` (`clang-cl` on Windows).
- **`linkExecutable(options)`** runs that driver with the objects, the runtime's archive, the web library's archives
  when the module calls it, and, under `asan` or `tsan`, the sanitizer runtimes; it fails, naming where it looked, when
  either is missing.
- **`emitExecutable(module, machine, options)`** combines the two through a temporary object file.
- **`addEntryPoint(module)`** makes a program's `float main(float, ...)` or `bool main(float, ...)` the executable's
  entry. C's entry is `int main(int, char**)`, so it renames the program's `main` to `fminus.main` (internal, so the
  inliner can fold it) and adds a C `main` that reads the arguments through `fminus_rt_main_args`, calls it, and prints
  the result through `fminus_rt_main_result` (or `fminus_rt_main_bool_result`, as `true` or `false`); a program with a
  parallel region gets the runtime's pool around the call (`fminus_rt_parallel_start`, `_stop`). With a loop budget
  (`fminus --emit exe --loop-budget n`, for a module compiled with it) the C main is the host: it sets the program's
  budget before the call and, when main runs out of it, says so (`fminus_rt_main_loop_budget`, or `fminus_rt_main_stack`
  when it was the stack that ran out) and exits with 3. With
  bounds checks (a module compiled with them, its flag) it reads the program's record after the call and, when main
  failed a check, says where (`fminus_rt_main_bounds`, from two tables of the checks' messages) and exits with 4. It
  runs before `prepareModule` and `optimiseModule`, so the entry is optimised with the rest. [programs.md](programs.md)
  shows the IR.

The `fminus` driver emits objects, assembly and executables (`-o prog` or `--emit exe`, which adds the entry;
`--entry` adds it to the other outputs). `fminus-build` takes hand-written LLVM IR, which brings its own `main`, to an
executable.

## The runtime: `src/runtime/`

The runtime is a separate static library, `libfminus_runtime.a` (`FMinus::Runtime`), of plain C functions that
generated code calls. It contains no LLVM, and it holds the FFT: PFFFT's objects (`cmake/FMinusFft.cmake`) are in it.

- `Runtime.h` declares the functions as `extern "C"`: a placeholder ABI version, the command line and result of an
  executable (`fminus_rt_main_args`, `fminus_rt_main_result`, `fminus_rt_main_loop_budget` for one that ran past its
  loop budget, `fminus_rt_main_stack` for one that would have run out of stack, and `fminus_rt_main_bounds` for one that
  failed a bounds check), where the calling thread's stack ends (`fminus_rt_stack_left`, `Stack.cpp`, for the stack
  guard), and the heap that `malloc`, `calloc` and
  `free` call (`fminus_rt_malloc`, `fminus_rt_calloc`, `fminus_rt_free`: 64-byte aligned, zeroed, on C's
  `aligned_alloc`, or on Windows, which has none, `_aligned_malloc`), the FFT behind the `fft_*` builtins
  (`fminus_rt_fft_create`, ..., `Fft.cpp`: a plan holds PFFFT's setup and buffers of its own, so a transform never
  allocates), and the math builtins' functions (`Math.cpp`). Those are the vector mode's `fminus_rt_sinf` ...
  `fminus_rt_logf` and their four lanes, `fminus_rt_sin_f4` ... `fminus_rt_log_f4`, whose lanes are each the scalar
  function of that lane: FMinus's own kernels (`MathKernels.h`, extending.md recipe 23), one sequence of IEEE operations
  each, written once as a template that the scalar and the four-lane function both instantiate and `MathKernelsPass`
  builds as IR, the same on every target (a program calls the functions at `-O0`, and for sin, cos or tan past 2^16);
  and the libm mode's `fminus_rt_libm_sinf` and its kin. `fminus::math` in the public header calls the vector mode's.
  And the pool behind `parallel for` and `parallel { }` (`Parallel.cpp`): `fminus_rt_parallel_for` runs a region's body
  over its iterations on the pool's threads and the caller's, one region at a time (a region that finds the pool held,
  or that a chunk of another starts, runs on its caller's thread alone), in the caller's floating-point mode, allocating
  nothing and taking no lock; `fminus_rt_parallel_start` and `fminus_rt_parallel_stop` count its users, the first making
  a thread for each core but one, the last joining them. And bytes to numbers (`Bytes.cpp`): `fminus_rt_bytes_floats`
  and `fminus_rt_bytes_pcm16`, raw little-endian float32 or 16-bit PCM into floats, wait-free; and the scaffolding of
  string literals as builtins' arguments, `fminus_rt_string_hash`, on `Format.h`, which makes a format's text from its
  ints for any function that takes one.
  And the JSON parser (`Json.cpp`, on yyjson's objects, `cmake/FMinusJson.cmake`; only in a build with `FMINUS_JSON`,
  and so are its lines in `RuntimeSymbols.def`): `fminus_rt_json_parse` and `fminus_rt_json_free`, which allocate,
  and the reads, `fminus_rt_json_float` and its kin, wait-free, which take a document, a path the code generator
  prepared (`ir/Paths.cpp`: a private constant of its steps, whose layout `Runtime.h` gives) and its ints; among them
  `fminus_rt_json_module`, `json_read`'s, which fills a module from an object by a table of the module's shape the
  code generator made (`ir/Shapes.cpp`; `JsonShapes.h` checks one before a byte is read by it), and
  `fminus_rt_json_text`, `json_string`'s, a view of a string's bytes as the parser holds them. yyjson is
  known to that file alone: it leaves every number as its text, and the reads convert it with `Numbers.h`. Beside it,
  the writer (`JsonWrite.cpp`, no yyjson), `fminus_rt_json_write`, wait-free, which writes a JSON literal's text from a
  description the code generator made (`ir/Shapes.cpp`) and its values' slots: into a reply's buffer, and, measured
  first, into the buffer `Files.cpp`'s `fminus_rt_file_write_json` and `_append_json` make for a file's bytes, and the
  web library's `fminus_web_http_post_json` for a POST's body (which calls it by the address the program passes: the
  web library does not link the runtime).
  And the XML parser, made the same way (`Xml.cpp`, on pugixml's objects, `cmake/FMinusXml.cmake`; only in a build
  with `FMINUS_XML`): `fminus_rt_xml_parse` and `fminus_rt_xml_free`, which allocate, and the reads,
  `fminus_rt_xml_float` and its kin, wait-free, which take a document, an XML path the code generator prepared into a
  table of the same layout, and its ints. pugixml is known to that file alone; the reads give an attribute's value or an element's text
  to `Numbers.h`. Both read the prepared tables through `Tables.h`.
  And the file interface (`Files.cpp`, `FilesPosix.cpp`, `FilesWindows.cpp`; only in a build with `FMINUS_FILES`, its
  writing only with `FMINUS_FILES_WRITE`, and so are their lines in `RuntimeSymbols.def`; [files.md](files.md)):
  `fminus_rt_file_read`, `_list`, `_read_nth`, `_close`, `_write` and `_append`, which allocate and wait on the disk,
  and the reads, `fminus_rt_file_status`, `_size`, `_data` and `_count`, wait-free, which take a handle that knows its
  kind. Every operation goes through one function, `Context::State::reach`, which checks the name in full and walks it
  a directory at a time beneath the folder's handle (`FilesSystem.h`, the system's part), comparing each directory with
  the denied ones by identity. `Files.h` is its host's half, in C++: the policy (`fminus::files::Policy`), its check
  against the build's ceilings, and the context a program's names run under, which `fminus_lib` makes from
  `Program::Options::files`; an executable's C main makes one from its environment (`fminus_rt_files_main_start` and
  `_stop`, which the list names through `FMINUS_FILES_MAIN_SYMBOL`, so that a JIT never defines them). A program that
  names a file defines `fminus_rt_files_context`, a global its host sets to its context, as it defines the loop budget.
- `Numbers.h` is no C function of generated code's: the parsers' reader of numbers, `readFloat`, `readDouble` and
  `readInt`, on fast_float (`cmake/FMinusFastFloat.cmake`), compiled only into a build with `FMINUS_JSON` or
  `FMINUS_XML`.
- `RuntimeSymbols.def` lists them, one `FMINUS_RUNTIME_SYMBOL(name)` each.
- It also declares `fminus_rt_loop_budget_state`, the layout of a program's loop budget, `{ int64_t left; int32_t
  stopped; int64_t stack; }`: not the runtime's, but the global a program compiled with the budget defines,
  `fminus_rt_loop_budget`, which its host reads and writes (`left` -1 or more, which keeps the program's counts from
  wrapping; `stack`, what is known of the thread's stack, it may leave alone; extending.md, recipe 29); and
  `fminus_rt_bounds_state`, `{ int32_t site; int32_t reserved; int64_t index; }`, the record of a failed bounds check
  that a program compiled with the checks defines, `fminus_rt_bounds`, which its host reads and clears (recipe 30).
- `support/JitRuntime.cpp` expands that list into absolute symbols in a JIT (`defineRuntimeSymbols`).
- An executable gets the same functions by linking the archive.
- **The web library is not the runtime**: `fminus_web` (`src/web/`, only with `FMINUS_WEB`; [web.md](web.md)) is a
  static library of its own, on libcurl and its TLS library, so that a host that wants no network, threads of it or
  TLS stack links a FMinus with none of them. Its C functions, `fminus_web_http_get` and its kin, are listed in
  `src/web/WebSymbols.def`, which `defineRuntimeSymbols` also defines in a build with it; an executable whose module
  calls one links `libfminus_web.a`, libcurl's and Mbed TLS's archives and the system libraries they need
  (`support/Aot.cpp`, from the list `src/CMakeLists.txt` generates), and one whose module calls none links none of
  them. A program that calls `http_get`, `http_post` or `http_listen` defines `fminus_web_context`, a global its host
  sets to its context (`Program::Options::web`; an executable's C main, from `FMINUS_WEB_ALLOW` and, with the server,
  `FMINUS_WEB_LISTEN`), as it defines the loop budget. The server (`FMINUS_WEB_SERVER`) is part of the same library,
  with llhttp's three C files compiled into it, and has no thread of its own: its sockets wait in the library's one
  I/O thread, beside libcurl's, and a program takes its requests from a fixed table of slots, wait-free. Its C
  functions are in `WebSymbols.def` under `FMINUS_HAS_WEB_SERVER`.

Because the JIT and executables share one runtime, the two compile the same program to the same behaviour.

## Tools, examples, tests

| Target | Source | Uses |
|---|---|---|
| `fminus` | `tools/fminus/main.cpp` | parse, lower, then `--emit ast/ll/bc/asm/obj/exe` (or what `-o`'s name, `-c`, `-S` and `-emit-llvm` ask for, as a C compiler reads them) or `--run` in the JIT (through a thunk of the function's signature, `jit/Call.h`); `--version`, and `--print-runtime` (`aot::findToolchain`); a `.cir` input, or an `#include` of one, is the text `fminus::circuit::generate` writes (`--emit fm` prints it; `--self-test` runs `fminus::circuit::selfTest` first, on `--threads` threads); FMinus's messages on that text are re-cited at the netlist's lines |
| `fminus-build` | `tools/fminus-build/main.cpp` | LLVM IR to exe/obj/asm/ll (HostTarget + Aot) |
| `fminus-hostinfo` | `tools/fminus-hostinfo/main.cpp` | the triple, CPU, features and data layout the JIT targets |
| `example-biquad` | `examples/biquad/bench.cpp` | biquad.fm's module, its cutoff a stream, against C++, compared and timed, through `fminus::Program` |
| `example-delay` | `examples/delay/bench.cpp` | delay.fm's functions and echo.fm's module, their lines allocated by the program, against C++, through `fminus::Program` |
| `example-saturator` | `examples/saturator/bench.cpp` | saturator.fm's tanh, plain and `poly float` loops, against C++, through `fminus::Program` |
| `example-meter` | `examples/meter/bench.cpp` | meter.fm's peak and RMS, plain and `poly float` loops, against C++, through `fminus::Program` |
| `example-voices` | `examples/voices/bench.cpp` | voices.fm's synth, in memory the host allocates, against a C++ mirror of its modules, through `fminus::Program` |
| `example-convolver` | `examples/convolver/bench.cpp` | convolver.fm's FIR by FFT, against C++ and a direct convolution, through `fminus::Program` |
| `example-parameters` | `examples/parameters/bench.cpp` | parameters.fm's filter, its cutoff a knob, a stream or frozen, against C++, through `fminus::Program` |
| `example-hello` | `examples/hello/main.cpp` | FMinus as a library at its smallest: a program compiled from a string, through `fminus::Program` |
| `example-wavetable` | `examples/wavetable/bench.cpp` | wavetable.fm's oscillator, its tables from a JSON or an XML document, against C++, through `fminus::Program` |
| `example-fetch` | `examples/fetch/fetch.cpp` | fetch.fm: the wavetable's pack fetched from a loopback server its host allows (`Options::web`), through `fminus::Program`; a message in a build without the web library |
| `example-remote` | `examples/remote/remote.cpp` | remote.fm: a synthesiser whose gain, pitch and meter are served from its nonblocking `process`, its page static content the host hands over (`Options::web.server`), driven over loopback by the library's own client; a message in a build without the web server or the JSON parser |
| `example-kit` | `examples/kit/kit.cpp` | kit.fm: a drum kit whose tables are files in a folder its host grants (`Options::files`), listed and loaded off the audio thread and played from a nonblocking `process`, against C++; a denied subfolder, a type not allowed and the default policy read nothing; with writing, a take saved; a message in a build without the file interface |
| `example-circuits` | `examples/circuits/*.cpp` | the circuit compiler's modules through `fminus::Program` against the double reference and a 64x one: the research's targets, the self-test and the guard (`--check`), its accuracy tables (`--tables`) and its cost table, with the self-test's times |
| (not built here) | `examples/plugin/` | FMinus Filter, a JUCE plugin, and its check `fminus-plugin-check`: a CMake project of its own, which `examples/CMakeLists.txt` skips, built with `cmake -S examples/plugin -B build-plugin` ([building.md](building.md)) |
| `fminus-tests` | `tests/unit/`, `tests/smoke/` | Catch2 |
| `fminus-library-tests` | `tests/library/` | Catch2, in C++17, against `FMinus::FMinus` alone: the public API as a host uses it |
| lit suite | `tests/lit/` | `fminus`, `fminus-build`, FileCheck, LLVM's tools |
| ctest `install` | `tests/install/InstallTest.cmake` | the build installed (`packaging/CMakeLists.txt`), the prefix moved, and the installed `fminus` run from there |

## Libraries and include roots

| Target | What | Include roots it gives |
|---|---|---|
| `fminus_runtime` (`FMinus::Runtime`) | `src/runtime/**` (the file interface's sources among them, which compile to nothing without `FMINUS_FILES`), and PFFFT's objects (`fminus_pffft`); yyjson's objects (`fminus_yyjson`) with `FMINUS_JSON`; pugixml's objects (`fminus_pugixml`) with `FMINUS_XML`; fast_float's headers (`fminus_fast_float`) with `FMINUS_JSON` or `FMINUS_XML` | none (generated code calls it by name) |
| `fminus_web` (`FMinus::Web`, `libfminus_web.a`; `FMINUS_WEB` only) | `src/web/**`: the web library, linking libcurl and its TLS library (`cmake/FMinusWeb.cmake`) privately; with `FMINUS_WEB_SERVER`, its server too, llhttp's objects inside it (`cmake/FMinusLlhttp.cmake`) and fast_float's headers read by `Server.cpp` | none (generated code calls it by name; this tree's tests include `"web/Web.h"` through `src/`); no LLVM; `fminus_lib` links it publicly |
| `fminus_circuit` (`FMinus::Circuit`, `libfminus_circuit.a`) | `src/circuit/**`: the circuit compiler | `include/` (`"fminus/Circuit.h"`); C++17; no LLVM; `-ffp-contract=off`, so its double folding prints the same text on every target; `fminus_lib` links it publicly |
| `fminus_lib` (`FMinus::FMinus`, `libfminus.a`) | every other `.cpp` under `src/`, and the generated scanner and parser; among them `src/api/CircuitSelfTest.cpp`, the circuit compiler's self-test, which compiles its candidates through `fminus::Program` | `include/` (`"fminus/FMinus.h"`), `<build>/include` (`fminus/Config.h`); C++17; LLVM linked, not included |
| `FMinus::Internal` | `fminus_lib` for this tree's tools, examples and tests | also `src/` (`"frontend/Ast.h"`, ...), `<build>/src/generated/` (`"frontend/Parser.tab.hpp"`), LLVM's headers; C++23 |
| `FMinus::LLVM` | LLVM's headers (as system headers) and the libraries of `FMINUS_LLVM_COMPONENTS` | LLVM's |

`include/fminus/FMinus.h` is the public API: `fminus::Program` compiles a source (parse, lower for the machine's
`poly float` width, add the module to a `jit::Jit`), looks its functions up as C function pointers, and says which are
marked `nonblocking` or `nonallocating`; it calls a function by name, its signature as values, its arguments checked
and its errors values (`callable`, `call`: a thunk from `jit/Call.h`); it lists where its machine code is, for a host's
sampling profiler (`codeRanges`, `codeRangeAt`: from `Jit::code`); it describes each module, its fields'
attributes among them, and its parameters, sets a parameter's value or stream in an instance, and keeps the program's
IR as text when the host asks (`Options::keepIr`). `fminus::math`
gives C++ the math builtins as the default math mode computes them. It has no LLVM in it and needs C++17, so
`FMinus::FMinus` gives its users neither LLVM's include directories and definitions nor FMinus's C++23
(`fminus_target_defaults` makes a target's standard its own), only the libraries to link. The tree's tools, examples
and tests use the stages directly, through `FMinus::Internal`.

## Circuits: `src/circuit/`

The circuit compiler ([circuits.md](circuits.md)) is a front end to FMinus, not a part of its pipeline: it turns a
SPICE-style netlist into FMinus source, which then goes through the stages above like any other text. It is its own
library, with no LLVM in it, so a host's include resolver (or `tools/fminus`'s) can call it.

| Stage | Entry point | Input | Output |
|---|---|---|---|
| parse | `circuit::parse` (`Netlist.h`) | the netlist's text | `Netlist`: its elements, models, pots, switches and directives, as written, with their lines and columns |
| plan | `circuit::plan` (`Plan.h`) | `Netlist`, `Options` | `Plan`: diodes (one, strings, pairs, asymmetric pairs; RS written in as a resistor) and OTAs as ports, pots and switches as variable branches, DC sources, E and G sources, law inputs, the checks, a chain of blocks cut at ideal op amps and grounded E sources, the DC operating point, the configuration (the integrator: TR or BDF2), each linear block's form (trapezoidal, or a matched design at 1x), the oversampled region, the method check's notes |
| DC point | `dcPoint`, `solveDc` (`Dc.h`) | the plan's blocks | each node's DC voltage (the offsets' origin), the output's DC (tick's constant), `.op`'s notes; a biased port's error |
| equations | `assemble`, `choosePivots` (`Mna.h`) | a block of the plan | `System` (its stamps, sources and readouts, in the offsets from the DC point, or with the DC sources' constants; trapezoidal or BDF2 companions; a diode's port in the v-form, an OTA's in the i-form) and `Pivots` (the elimination order, checked over a grid of rates, pots and switch positions; the variable branches last first, for the Woodbury form) |
| derivation | `solve<T>`, `derive<T>` (`Mna.h`) | `System`, `Pivots`, the symbols as `T` | each readout as a linear form in the sources, then the module's coefficients |
| linear | `matchedDesign<T>`, `matchedCheck`, `ringingCheck` (`Linear.h`) | a linear block's trapezoidal form; a port block's linearised A | the matched design (a one-pole or a biquad at 1x) and its gate; the eigenvalues near -1 the method check flags |
| text | `deriveBlock`, `emit` (`Emit.h`) | the plan and each block's derivation on `Val`s | the module's FMinus text, in the Woodbury form where it shortens `b<N>_set` (what the rate alone moves in init); each law's part of a step is `Laws.h`'s, beside its double twin |

`generate()` (`Generate.cpp`) runs them; any error stops it before the text. `Messages` (`Netlist.h`) collects every
stage's errors, warnings and notes and formats them as clang does. `Reference.h` and `Analysis.h` are the double
reference and the measurements that the self-test, `examples/circuits` and the tests check the emitted code with.

The plan leaves a dimension of the configuration (oversampling, ADAA, the solver, the integrator) open when neither the
`Options` nor the netlist name it; `generate()` then emits a provisional configuration at once, and the self-test,
`selfTest()`, chooses. It is the one part of the circuit compiler that needs the JIT, so it is split in two:
`Search.h` (in `fminus_circuit`) holds its arithmetic, the stress matrix, the double references, the gates, the
candidates in the cost model's order, the method check's measure and its BDF2 twins, the ordered search and the
budget; `src/api/CircuitSelfTest.cpp` (in
`fminus_lib`) generates each candidate with `Options::chosen`, compiles it through `fminus::Program` with
`Runners.h`'s functions appended, and runs it on the host's threads (`SelfTestOptions::parallel`). FMinus owns no
threads and no cache for it: the host stores the answer and generates again with it.

The invariant: every emitted coefficient is `derive<Val>` of the same derivation the reference runs as
`derive<double>` (and a linear block's analog response as `solve<std::complex<double>>`), over the same system and
pivots, so the float code computes what the reference computes, operation for operation.

## Invariants worth keeping

- **The syntax tree stays free of LLVM.** Lowering is the only place the two meet.
- **Walks stay exhaustive.** Never add a `default:` or a catch-all lambda to a walk over the tree: they turn "the
  compiler lists what to update" into silent bugs.
- **Lowering reports and continues.** Return a poison value of the expected type, never a null pointer, and let
  `lower` discard the module at the end. A check of an operand tests `failed` first: an operand with an error of its
  own gets no second one. Only an error makes a value failed (`lower`'s count, or `recovery` for an operand's): a
  failed value with none behind it would let an invalid program compile.
- **Every variable lives in an entry-block `alloca`.** Allocate through `allocate()`, whatever block the builder is
  in, and let mem2reg do the SSA construction.
- **Every function is verified.** An invalid function is the compiler's bug: it is reported as an internal error
  instead of crashing in a later pass.
- **Modules are prepared before they are optimised.** The pipeline's decisions depend on the triple and the data
  layout, and on the module flags the code generator writes (`fminus.math`, `fminus.knob-versions`,
  `fminus.loop-budget`, `fminus.bounds-check`).
- **The loop budget's pass is the pipeline's last.** It sees the loops the machine code will run, and nothing the
  optimiser decides may depend on it; a pass added after it would run on code that counts and returns early, and see
  the attributes it changed (extending.md, recipe 29).
- **Bounds checks go in first and become returns last.** The code generator puts each where its access is, as a trap
  the optimiser must respect (nothing after it runs); the pass before the loop budget's makes each a return. A pass
  in between sees `fminus.bounds.stop`, a `noreturn` call of memory the program cannot reach (recipe 30).
- **Every load and store of a value is tagged with its type** (`tag`, `Tbaa.cpp`), unless strict aliasing is off. An
  untagged access is safe, since it may alias anything, but a lowering that forgets the tag slows the loops around it;
  `TbaaTest.cpp` walks a program that makes every kind of access and fails on one untagged. A tag that is wrong is a
  miscompile.
- **The runtime's declarations say only what is true of its code.** A runtime function that a builtin calls goes in
  `RuntimeSymbols.def`, and its facts in `kRuntimeFacts` (`Calls.cpp`, through `callRuntime`: the heap's, the
  FFT's and the bytes') or in `mathFunction` (`Math.cpp`: the math builtins'). They change with its code: an attribute that is not
  true is a miscompile (extending.md, recipes 15 and 19).
- **Generated functions have the C calling convention, C names and external linkage.** That is the contract with C++
  callers, the JIT's `lookup` and the linker. A method's name is C++'s qualified one, `OnePole::tick`, with `this` as
  its first parameter: a symbol no C function can have, and what a host looks it up by. A new type at the boundary needs
  its C ABI attributes (extending.md, recipe 3: `bool` is `zeroext`; recipe 10: a `restrict` pointer is `noalias`;
  simd.md: `float8` goes through memory). The one exception is an executable's `main`, which `addEntryPoint` renames and
  makes internal. (Under `Denormals::Flush` an entry point's definition becomes the internal `<name>.body`, behind a
  wrapper that keeps the name, the type and the C ABI attributes. The wrapper calls the body through its address
  passed through an empty inline asm, so that no pass can move the call across the writes of the control register;
  with its address taken, the body keeps the C calling convention too. The call is indirect: under branch-target
  enforcement (Arm BTI, x86 CET IBT) the body would need a landing pad, and neither the JIT's pages nor a binary linked
  from FMinus's objects, which carry no BTI or IBT property, is enforced today; a link that forces the property on
  (`-z force-bti`, say) would be.)
- **Semantics follow C unless a deviation is documented.** [language.md](language.md#where-fminus-differs-from-c) lists
  the deviations: `float` and `int` are the only arithmetic types, an unsuffixed `1.5` is a `float`, pointers point to
  seven types and convert only through `void*` or by adding `const`, a handle type is a keyword, `string` is FMinus's
  view of bytes and `char` only an element, `when` and `within` are FMinus's, `serve`, `route` and `reply` are FMinus's
  and a JSON literal only a reply's body, an address names its values in holes, `{name}`, `defer` is TS 25755's and an
  `if`'s declaration C2y's, the heap's memory is aligned and zeroed, `%` works on floats, calls may precede definitions,
  uninitialised variables are 0 (one a switch's jump passes too), an enumerated type is `int` (or its fixed type), the
  top level holds constants and no variables, falling off a non-void function's end is an error, a broken function
  effect is an error, C's strict aliasing is a little stricter (allocated memory keeps one type, `char` aliases nothing
  else, a vector is its elements' type), the math builtins' results are their math mode's (by default one result for a
  float wherever it is computed), subnormals are flushed if the host asks, threads are `parallel` regions, structured
  and checked for what would race, and `main` returns a `float` or a `bool` and takes floats. As in C11 under clang, a
  loop whose condition is not a constant may be assumed to end, and a heap block the program never uses may be removed.
- **The runtime stays free of LLVM and real-time safe.** It runs inside the audio thread's call tree. The pool's
  `fminus_rt_parallel_for` is too: it waits for nothing but the chunks it handed out, never for the pool, and its
  system calls, one for each sleeping thread the region has a seat for, wake threads without blocking; making and
  joining threads is `fminus_rt_parallel_start`'s and `_stop`'s, off the audio thread.
