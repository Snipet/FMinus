# Testing and debugging

The layers of tests, how to write each, and how to look at what the compiler did when something is off.

## The layers

| Layer | Where | Tests | Write one when |
|---|---|---|---|
| unit (Catch2) | `tests/unit/*.cpp` | the parser through `ast::dump`; the code generator by running JIT'd functions; error messages | you change the language |
| library (Catch2) | `tests/library/*.cpp` | the public API (`fminus/FMinus.h`), in C++17 against `FMinus::FMinus` alone, as a host builds | you change the public API |
| smoke (Catch2) | `tests/smoke/` | the toolchain itself: LLJIT and O3 on the host, an AOT executable, Bison and Flex (the calculator) | rarely: they guard the integration |
| lit + FileCheck | `tests/lit/**` | the tools end to end: `fminus` IR, assembly, runs and errors; `fminus-build`; LLVM's tools | you change output a tool prints |
| examples | `examples/<name>/` (`--check`); `tests/lit/fminus/examples.test` | a real kernel against C++, bit for bit or within a tolerance; the `.fm` examples' results | you change what a kernel or an example computes, or how fast |
| install | `tests/install/InstallTest.cmake` (the ctest test `install`) | the build installed into a directory of its own, the prefix moved, and the installed `fminus` run from there: `--version`, `--print-runtime` (the moved install's runtime, not the build tree's), `--run`, an executable made and run | you change what is installed (`packaging/CMakeLists.txt`) or how `fminus` finds it (`support/Aot.h`) |

```bash
cmake --build --preset dev --target check-fminus   # build what the tests need, then ctest
ctest --preset dev                                 # everything
ctest --preset dev -R calculator                   # tests whose name matches
build-dev/bin/fminus-tests "[codegen]"             # one Catch2 tag
build-dev/bin/fminus-tests "builtins*" -s          # matching test cases, printing every assertion
build-dev/bin/fminus-lit -v tests/lit/fminus       # part of the lit suite; -a prints every test's output
                                                   #   (on Windows: python build-dev\bin\fminus-lit ...)
build-dev/bin/example-biquad --check               # one example's comparison
```

`ctest --preset asan` and `ctest --preset tsan` run the same tests under the sanitizers, after building those
presets. Run them through the preset, not with `ctest --test-dir build-asan`: the preset sets
`ASAN_OPTIONS=detect_container_overflow=0`. FMinus is instrumented and LLVM isn't, and they share `std::vector`
instantiations (LLVM's `df_iterator`, and the `PassConcept` vector a pass callback's `addPass` grows), so without it
the JIT and AOT smoke tests abort with a false "container-overflow" inside LLVM's passes. Running `fminus-tests` by
hand from `build-asan/`, set it yourself. Under tsan, one test skips itself: `ZeroInitTest.cpp`'s check that its dirty
stack reaches a JIT'd function's locals, since ThreadSanitizer's runtime writes the frames in between (below). The
wait-free proofs run under both: their count of the heap's calls only warns there, and their child under seccomp's
strict mode proves as in any build (below, "A wait-free proof").

On Windows `fminus-tests` and `fminus-library-tests` run in UTF-8 (`tests/utf8.manifest`, their active code page;
Windows 10 1903 or later), so ctest's filter, a test's whole name, reaches Catch2 as the `TEST_CASE` spells it: without
it a name that is not ASCII (`§9.2 reproduced, ...`) arrives in the console's code page, matches no test case ("No test
cases matched"), and fails without running.

## Unit tests (Catch2)

Each file states what it tests in its first line, then has a few helpers and the `TEST_CASE`s. The helpers in
`tests/unit/` are the place to start:

- `parsed(source)` (`FrontendTest.cpp`) returns the dump of the parsed program, or its errors. Compare whole
  strings, so a parser test reads as input → tree.
- `compile(source, &errors)` (`Compile.h`, which the code generator's tests share: `CodeGenTest.cpp`,
  `ControlFlowTest.cpp`, `SwitchTest.cpp`, `EnumTest.cpp`, `IntTest.cpp`, `BitwiseTest.cpp`, `PointerTest.cpp`,
  `HeapTest.cpp`, `EffectTest.cpp`, `ArrayTest.cpp`, `TableTest.cpp`, `TopLevelTest.cpp`, `ModuleTest.cpp`,
  `FftTest.cpp`, `HashTest.cpp`, `ParamTest.cpp`, `VectorTest.cpp`, `PolyTest.cpp`, `ParallelTest.cpp`,
  `RecoveryTest.cpp`, `DoubleTest.cpp`, `Array2DTest.cpp`, `FieldAttributeTest.cpp`, `StringTest.cpp`, `BytesTest.cpp`,
  `JsonTest.cpp`, `XmlTest.cpp` (with `HeapCalls.h`, which counts a thread's calls of the C heap), `HandleTest.cpp`,
  `DeferTest.cpp`, `SelectionDeclarationTest.cpp`, `ServeTest.cpp`'s errors, `StringTypeTest.cpp`,
  `WhenTest.cpp`, `WithinTest.cpp`'s errors, `JsonReadTest.cpp`, `JsonLiteralTest.cpp`, `HoleTest.cpp`'s and
  `DocumentTextTest.cpp`'s, and the
  compiler's own: `VersionTest.cpp`, `TbaaTest.cpp`, `ZeroInitTest.cpp`, `AttributeTest.cpp`, `DenormalTest.cpp`,
  `LoopBudgetTest.cpp`, whose `compileAt` compiles at any level with the budget on or off, `StackGuardTest.cpp`, whose
  `onStack` runs a call on a thread with a stack of a chosen size, `BoundsCheckTest.cpp`,
  whose `compileAt` does the same with the bounds checks and keeps the checks' descriptions, and `CallThunkTest.cpp`,
  which makes thunks for its functions with `jit::callThunk`)
  parses, lowers and JIT-compiles at -O2, and returns the `Jit`, or null with the formatted errors; a program that
  compiles with warnings (`-Wswitch`) has them in `errors`, which a test of one compares as a whole.
  `lookup<float(float)>(*jit, "f")` gives a callable function, and `lookup<void(const float*, float*, int)>(*jit, "g")`
  one that takes a test's buffers (`std::array::data()`). A third parameter, the `ir::Options`, compiles at a chosen
  `poly float` width, `compile(source, &errors, {.polyLanes = 16})`, in another math mode
  (`{.math = fminus::ir::Math::Fast}`), or with the parameters bound
  (`options.parameters["Amp::gain"] = {Kind::Stream, 0.0}`, `ParamTest.cpp`); the tests of knob versioning, TBAA and
  denormals set `knobVersions`, `strictAliasing` and `denormals` the same way, to compare a program with itself under
  both settings (`TableTest.cpp` compares a const table with the same array on the stack so, and `TopLevelTest.cpp` a
  top-level one). `MathTest.cpp` compiles through `fminus::Program`, as a host does, at each level, width and binding
  (and `HashTest.cpp` at each level and math mode, flushed or not), and its test of the names the runtime reserves for
  the math builtins (extending.md, recipe 15) through `ir::lower` alone too, as `fminus --emit obj` meets a program: the
  JIT would refuse a program's definition of a runtime symbol's name anyway.
- `errorsOf(source)` returns the errors of a program that must fail.
- A test of a deep program (`NestingTest.cpp`) runs what a host's thread runs on a small stack: `onSmallStack(work)`
  (`tests/library/DeepProgramTest.cpp`) calls it on a thread with 512 KB. A stack overrun ends the test executable, so
  try a new kind of nesting by hand first, with `bin/fminus` under `ulimit -s 512`.

```cpp
TEST_CASE("operators have C's precedence and associativity", "[frontend]")
{
    CHECK(parsed("float f(float a, float b) { return -a * -(a + b) + +b; }")
          == "(function float f ((float a) (float b))\n  (return (+ (* (- a) (- (+ a b))) (+ b))))\n");
}

TEST_CASE("functions compute what they say", "[codegen]")
{
    auto jit = compile("float half(float x) { return x / 2; }");
    REQUIRE(jit);
    CHECK(lookup<float(float)>(*jit, "half")(3.0f) == 1.5f);
}
```

- **Compare floats exactly** where the arithmetic is exact or IEEE-deterministic; FMinus fuses and reorders nothing.
  That includes the math builtins: in the default math mode, compare `sinf`, `expf`, ... with `fminus::math::sin`,
  `exp`, ..., which compute them as a program does, bit for bit; in the libm mode, with `std::` (but not a `std::sin`
  and `std::cos` of one argument, which clang pairs into one `__sincosf_stret` from `-O1`). Use a tolerance only in
  the fast mode, around LLVM's intrinsics.
- **Error tests compare the whole formatted text**, locations included. A moved column is a real change.
- **Tags**: `[frontend]`, `[codegen]`, `[smoke]`, `[jit]`, `[aot]` (the AOT smoke test, and `AotTest.cpp`'s checks
  of an executable's entry), `[grammar]`, `[simd]` (vectors and the vector math library), `[poly]`, `[int]`,
  `[pointer]`, `[heap]`, `[effects]`, `[math]` (the math modes and their kernels), `[versions]` (knob versioning and
  flat streams), `[tbaa]`, `[zeroinit]`, `[attributes]` and `[progress]` (the runtime's and libm's attributes, and loop
  progress), `[denormals]`, `[parallel]` (parallel regions, and `[runtime]` among them for the pool on its own),
  `[strict]` (the helpers of the wait-free proofs, `StrictModeTest.cpp`: below, "A wait-free proof"),
  `[ir]` (`Program::Options::keepIr`'s texts), `[budget]` (the loop budget: `LoopBudgetTest.cpp`, in the unit tests and
  the library's), `[stack]` (what stops a call before its stack runs out: `StackGuardTest.cpp`, and a case in the
  library's `LoopBudgetTest.cpp`), `[bounds]` (bounds checks: `BoundsCheckTest.cpp`, in both too), `[call]` (calls by
  name:
  `CallThunkTest.cpp`'s thunks in the unit tests, and `CallTest.cpp`'s `Program::call` in the library's), `[profile]`
  (where the machine code is, for a sampling profiler: `CodeRangesTest.cpp`'s `Jit::code` through both linkers in the
  unit tests, and `ProfileTest.cpp`'s `Program::codeRanges` and a reference sampler in the library's), `[include]`
  (`#include`: `IncludeTest.cpp`, in both), `[conditional]` (`#if`, `#ifdef` and macros, with a host's defines:
  `ConditionalTest.cpp`, in both, whose `parsed` takes the defines and `condition` an `#if`'s expression), `[strings]`
  (string literals as builtins' arguments, formats, the effects' blocking class and the build options of builtins:
  `StringTest.cpp`), `[string-type]` (the type `string`, its builtins and `char` arrays: `StringTypeTest.cpp`, in both,
  the unit tests' with `HeapCalls.h`; and the text a document and a listing give, `json_string`, `xml_string` and
  `file_name`: `DocumentTextTest.cpp`), `[holes]` (an address's `{name}` holes: `HoleTest.cpp`, `scanHoles` and the
  errors in every build, and with `FMINUS_FILES` files read, listed and written by names with holes in a directory it
  makes, with `FMINUS_WEB_SERVER` a URL's strings percent-encoded byte by byte, one program asking another on
  loopback), `[when]` (`when`: `WhenTest.cpp`, in both), `[bytes]` (`bytes_floats` and
  `bytes_pcm16`: `BytesTest.cpp`), `[json-read]` (`json_read`, a module's table and the `json::` attributes:
  `JsonReadTest.cpp`, whose program tests only a build with `FMINUS_JSON` has, and whose test of the name passes in
  both; its proofs as `[json]`'s), the JSON literal's values and sinks (`[json]` too: `JsonLiteralTest.cpp`, every kind
  of value written as a file and read back, `json (value)`, `json_slice`, a module's names and parameters, JSON Lines,
  the size limit, the errors, with `FMINUS_FILES_WRITE` and `FMINUS_JSON`, and in a build without either the error
  that names it; `JsonFileTest.cpp` (`[runtime][files][json]`), `fminus_rt_file_write_json` and `_append_json` from
  C++; `JsonServeTest.cpp`, with the web server, a reply's modules, `http_reply_json`, the wait-free proof of a reply's
  module, and the research's data work against a loopback server of the test's own), `[numbers]` (the runtime's reader
  of numbers on fast_float: `NumbersTest.cpp`, compiled only with `FMINUS_JSON` or `FMINUS_XML`, whose tests a build
  without both lacks; a test of what a build has compares with `fminus/Config.h`, so it passes either way), `[json]`
  (the JSON parser and its builtins: `JsonTest.cpp`, whose tests of the parser itself only a build with `FMINUS_JSON`
  has, and whose test of the builtins' names passes in both: each call compiles, or is the error that names the
  option; its proof that a read allocates nothing counts the C heap's calls through `HeapCalls.h`, on Linux with glibc
  and no sanitizer only, and that it makes no system call runs the reads in a child under seccomp's strict mode, on
  Linux; its locale test needs a German or French locale and skips without one: `localedef -i de_DE -f UTF-8
  <dir>/de_DE.UTF-8` and `LOCPATH=<dir>` make one without root), `[xml]` (the XML parser and its builtins:
  `XmlTest.cpp`, made as `JsonTest.cpp` is, in both builds the same way, with its heap count, its strict-mode child and
  its locale test; and its proof that a document's entities are inert, which parses them in a child under a seccomp
  filter that kills it if it opens a file or a socket, on Linux), `[web]` (the web library, docs/web.md: `HttpTest.cpp`,
  in every build, its builtins' effects, names and errors, and with `FMINUS_WEB` the status codes, `webRequests()` and
  `Options::web` through `fminus::Program`; and `WebTest.cpp`, compiled only with `FMINUS_WEB`, the library against a
  loopback HTTP and HTTPS server the test starts on an ephemeral port, then programs fetching from it through the JIT
  and as executables. No test makes a request or a DNS lookup beyond the loopback interface, ever; their network part
  is not compiled on Windows), `[server]` (the web library's server, docs/web.md, "The server": `HttpServerTest.cpp`,
  in every build, its builtins' effects, the off build's errors, the route, format and name checks at their columns,
  the route table and the declarations' attributes, `webRoutes()` and `Options::web.server` through `fminus::Program`;
  `WebServerTest.cpp`, compiled only with `FMINUS_WEB_SERVER`, the engine from C++ before any builtin, against raw
  sockets and the library's own client: the policy and its classifiers (what a listen that is not loopback would do
  is judged by them, never bound), each of the nine rules, keep-alive, the limits and timeouts, dropped clients,
  threads taking at once, closing with threads waiting, the replies closing sends first (and a client that does not
  read them held to the bound), and the wait-free proof, `HeapCalls` and a child under
  seccomp's strict mode; and `WebServeTest.cpp`, programs that serve through the JIT and as an executable, and
  `readServerRoot`, a directory swapped for a link to elsewhere while it reads (Linux, `renameat2`) among them, and
  the wait-free proof of a JIT'd `[[clang::nonblocking]]` handler; and `ServeTest.cpp` (`[serve]`), `serve`, `route`
  and `reply` through the JIT over raw loopback requests (each parameter's 404 and 400, each reply's form, a JSON
  literal's text, a refused reply's 500, two serves on two threads, `webRoutes()` with parameters, the wait-free proof
  of a serve, and their errors; and where they meet `when`, `string` and `char`: a route's `when`s and a `switch` on a
  string in a nonblocking method, the missing reply through both, and the errors; a route's `string` parameters, a
  request's header, path and query as text, a JSON literal's strings and `%s`; and where they meet `json_read`
  (`[json-read]`): a route's body read into a module and stored by a file name with a hole in a directory the test
  makes beside `bin/`, and the one rule of a field's and a route parameter's defaults); and `WithinTest.cpp`
  (`[within]`), `within` through the JIT against a small HTTP/1.1 server of its own (the promise at the brace, the
  deadline, nesting, each way out, `stopWeb()`, a reply and a serve in a block, URLs with holes (`[holes]`), the
  report's script, and where it meets `json_read` (`[json-read]`): a module filled from each document a block fetched,
  after the block and inside one through `this`), a block the loop budget
  (`[budget]`) or a bounds check (`[bounds]`) stops, the library's abandon with threads racing it and its wait-free
  proof, and the errors (in a build without the library, the one error). Every socket they bind is on 127.0.0.1, and every connection they make is to it; this machine's
  kernel has no IPv6, so the `localhost` and `[::1]` cases take their no-IPv6 branch. A test that must know a thread
  is inside one of the library's waits, or a request published, taken or given up, before it acts waits for the
  library's own counts, `fminus::web::waitingThreads` (`Web.h`; a `Program`'s context is the handle its module's
  global `fminus_web_context` holds) and `fminus::web::serverCounts` (`Server.h`), never for a sleep: a sleep is a
  guess, which a loaded machine loses, and destroying a context before a thread is counted in its wait frees what that
  thread is about to read. A sleep stays where it is the thing tested (a deadline's length, a client's pace). Their
  timeouts make them timing-sensitive: run them when nothing else is building), `[files]` (the file interface,
  docs/files.md:
  `FileBuiltinsTest.cpp`, in every build, its builtins' effects (directly and through a called function), the off
  builds' errors, the status codes against the runtime's values, a name's errors at their columns, `scanFileName` given
  other builds' ceilings, `files()`, `Options::files` through `fminus::Program`, the reserved names and the JIT's
  symbols, then programs that list, load, play and write tables through the JIT and as an executable, absolute names,
  the wait-free proof through a JIT'd `[[clang::nonblocking]]` function, and a `Program`'s destructor; `FilesTest.cpp`
  (`[runtime][files]`), compiled only with `FMINUS_FILES` and not on Windows, the runtime from C++ before any builtin,
  every trap built for real: links of every kind and place, hard links, a FIFO (which must not hang), a file that grows
  while it is read, a folder renamed, the deny-list reached by another spelling, through a link and made afterwards, a
  directory made at a denied path afterwards and renamed, or exchanged in and out of it while names are walked, a
  second name a file system answers to (checked on every name here through a test hook, since no FAT or NTFS volume can
  be mounted), handles read and closed again after their close, writes failed at each step through a test hook (the
  tests run as root, so permissions cannot fail them) and writers killed half way, whose temporary files the next
  write sweeps once they are an hour old, two contexts writing one file, a directory swapped for a link while names are
  walked (Linux, `renameat2`), `FILE_DENIED` from a forked child that gives up root, and the wait-free proof,
  `HeapCalls` and a child under seccomp's strict mode; and `tests/library/FilesPolicyTest.cpp`, the host's API in
  C++17. Each test makes its directory beside `bin/` (`files-test/` and `file-builtins-test/`, `t<pid>-<n>` each) and
  removes it, and the shared parent with it when it is the last (a test that finds the parent gone between making it
  and making its own makes it again: ctest runs the cases at once, each a process); nothing outside it is read or
  written, but `/dev/null` and `/proc` named as what must be refused. An executable's temporary object goes where
  `TMPDIR` says, which the tests point inside their directory too. In a build with `FMINUS_FILES_TYPES`, a case whose
  files are of a type the build leaves out is skipped (`fixtures()`), and the library test names a type the build
  has; the ceiling's own refusals are tested in every build),
  `[circuit]` (the circuit compiler: `CircuitTest.cpp` its netlists,
  plans, equations (an OTA's against report §7.2's hand derivation; an inductor's, an E's and a G's stamps by hand, and
  RL and RLC responses as the bilinear map), the DC operating point by hand and its errors, the offset form (a biased
  netlist's module the unbiased one's), the diode forms (a string as one diode of n N, an asymmetric pair's K and law,
  RS as its resistor, the built-in models), laws (each one's antiderivative, bracket and carry), switches (parsing,
  planning, their errors), BDF2's blocks as the BDF2 map, the matched design (`src/circuit/Linear.h`: its poles and
  magnitudes, the region a block it cannot serve joins, the eigenvalues), prewarp, halfbands, reference and analysis,
  and the probes' nodes (their first-mention order, DC volts and which a probe can read, `Options::probes` changing
  nothing but the text, the probe fields' names refused), and the language's words refused as a pot's, a switch's, an
  input's or the module's name: every word the scanner makes a token of, read from the parser's tokens and the handle
  types, is in `isFMinusKeyword`, so a keyword added to `Lexer.l` fails here until the circuit compiler has it;
  `CircuitEmitTest.cpp` its emitted text, compiled through `fminus::Program`, the coefficients (the Woodbury form's
  against the double derivation all in set), an OTA's in 48 configurations and Phase 1's elements and diode laws in
  40, the carry of a pot's move for one diode and an asymmetric pair, its ADAA mean against the double one over a
  saturating sweep, an OTA driven hard against the reference, BDF2 against its double reference, a switch's ramp, its
  block splits and its ADAA point, a matched block's float coefficients and response, the probes (their fields after
  the module's own, every method nonblocking in one and two channels, init, clear, the rings, the slots, prn_'s wrap,
  an ADAA input only a probe reads, the output's bits probed or not in other configurations and in every math mode),
  and nodes and parts named as the language's words (`within`, `string`, `char`, ...) compiling;
  `CircuitSearchTest.cpp` its
  self-test: both rows' candidates' order, the synth's stress matrix and a law input's arguments over its scale,
  switch positions as axes, the method check (its flag, its measure, its warning and the BDF2 twins), the search, the
  gates' reduction and the no-configuration choice on stub measures, the key, a `Choice`'s text, and the self-test
  itself on a small stress shape, `selfTestWith` in `src/api/CircuitSelfTest.h`: T1 on the region's own input, its
  answer the same on any number of threads, a job's exception carried back to the caller, and unchanged by
  `Options::probes`). Add new ones freely.
- **A hidden test** carries the tags `[.]` and a name: ctest never runs it, and `fminus-tests "[name]"` does.
  `[exhaustive]` runs every float through every math kernel, on every core, against its error bound, in every lane, and
  under flush-to-zero (extending.md, recipe 23): about ten minutes, for after a change to a kernel.
- **A test that something reads 0** must not run on a fresh stack, which is 0 already. `ZeroInitTest.cpp` calls each
  function on a dirty one: `dirtyStack()` fills 64 KB below the caller with 1e6, and `padded()` calls the function
  from below a kilobyte of padding, so a wrongly removed zeroing reads 1e6. A test of a hand-written local that
  nothing zeroes checks the harness itself (all 256 of its elements read 1e6); it is skipped under tsan.
- **Vector functions** are called from C++ through clang's `ext_vector_type`
  (`using float4 = float __attribute__((ext_vector_type(4)));`), which matches FMinus's `float2` and `float4` at the C
  boundary ([simd.md](simd.md)).
- `INFO(errors)` before a `REQUIRE(jit)` prints the compiler's errors when the compile fails, and saves a debugging
  round-trip.
- **Parallel regions** run alone, on the calling thread, unless the pool is started: `ParallelTest.cpp`'s `Pool`
  starts it for a test, as `Program::compile` does for a host. A region's result is checked against the same program
  compiled with `threads = 1`, bit for bit, and a test that a region used several threads tries a few times, since a
  busy machine (ctest's `-j`) may not run a pool thread before the caller has done the work. What the pool's threads
  cost is their CPU time, which POSIX's clocks give whatever else the machine runs (the process's less the caller's:
  `CLOCK_PROCESS_CPUTIME_ID`, `CLOCK_THREAD_CPUTIME_ID`), where wall time would not. Run them under `tsan` too: the
  pool is what it checks.
- **The loop budget** counts the optimised code's loops, which change with the level, the target's vector width and
  LLVM's version. A test of an exact count compiles at `-O0`, where each `while` and `for` branches back once an
  iteration and each call of a recursive function counts one (`fib(10)` takes 177); at `-O1` and up a test checks what
  holds everywhere: a loop that never ends stops, a counted loop runs whole or not at all, a caller returns after a
  callee that ran out, and the output is the same bit for bit within the budget. One test pins an optimiser choice on
  purpose: a stopped oscillator whose `phase` LICM kept in a register, never stored, which is the case the docs warn a
  host of. The budget is the program's global, `fminus_rt_loop_budget`: `lookup<fminus_rt_loop_budget_state>(*jit,
  ...)` reads and writes it as a host does (`left` -1 or more, as `setLoopBudget` keeps it). A test of the stack makes
  the stack: the main thread's differs by system (8 MB, or 1 MB on Windows), a frame's size by level and machine, so it
  runs its call on a thread of its own, on a stack far larger or far smaller than what the call takes.
- **Bounds checks** are a trap to the optimiser until the pass at the end makes them returns, so what a test of one can
  rely on at every level is what a trap gives: the call returns early, 0, the record holds the first failed check and
  its index, and nothing the source does after the failed access has happened (a write after the call,
  `BoundsCheckTest.cpp` shows at each level). That a caller unwinds after its call is visible at `-O0`, where calls stay
  calls; from `-O1` the inliner makes most of them one function. A test of a check's message compares it whole, file,
  line and column included (the column is the subscript's `[`, a pointer's `+` or `-`, a dereference's `*`, a field's
  `->`, a method call's name). A loop the check bounds may be unrolled whole, with no loop left to count, so a test of
  the checks and the loop budget together indexes by what the optimiser cannot bound. A parallel region's failing part
  is whichever ran first: a test checks the index is one of theirs. The record is the program's global,
  `fminus_rt_bounds`: `lookup<fminus_rt_bounds_state>(*jit, ...)` reads and clears it as a host does;
  `opt::boundsSites(module)`, read before the JIT takes the module, says what each number means.
- **A wait-free proof** (that a runtime function, a builtin's code through the JIT, or the web library's audio-thread
  half allocates nothing and makes no system call) has two halves, and every proof in the tree is written with the same
  two helpers. `HeapCalls` (`HeapCalls.h`) counts the C heap's calls this thread makes: a hundred or a thousand rounds
  of the calls, counted, make none. It counts on Linux with glibc and no sanitizer only; elsewhere, and under a
  sanitizer, whose heap is its own, the half warns and checks nothing. `inStrictMode(body)` (`StrictMode.h`) runs the
  calls in a child process under seccomp's strict mode, in which any system call but `read`, `write`, `exit` and
  `sigreturn` kills the thread that makes it, and gives back what `body` returned there:
  `if (const auto sum = inStrictMode(readAll)) CHECK(*sum == expected);`. The child writes its result to a pipe and
  leaves with the raw `exit`; the parent waits for the result up to a limit (`kStrictLimit`, 30 seconds), then kills
  the child and reaps it. It never waits for the child to end by itself: under ThreadSanitizer a child forked from a
  process with one thread has a thread of the sanitizer's, which strict mode (set with `prctl`, on the calling thread
  alone) does not bind and the raw `exit`, which ends one thread, leaves running, so a proof that waited for the child
  stalled there for ever. The result arriving is the proof, and the caller checks it is the one expected. A child whose
  thread ended without it (strict mode killed it) fails a check at once, in words that say so, whether its process
  ended or another thread kept it alive (the kernel clears a word the parent shares when the thread ends,
  `set_tid_address(2)`); one that sent nothing within the limit fails saying its body hung; where strict mode is not
  there (another system, or a kernel that refuses it) the proof warns and checks nothing. A proof that takes a request
  published before the fork calls it again until the child finds one, and `REQUIRE`s each child's result. Strict mode
  sees system calls, not allocations (a malloc the heap serves from what it holds makes none), which is why a proof has
  both halves. `StrictModeTest.cpp` (`[strict]`) proves the helpers can fail: a body that calls `getpid`, one that
  allocates 64 MiB (an `mmap`) and one that spins are each a failure that says which, in a child alone, in one a thread
  of the test's keeps alive as ThreadSanitizer's does (not under ThreadSanitizer, which has its own there), and in one
  forked beside a thread of the parent's; two proofs written with `inStrictMode`, tagged `[!shouldfail]`, must fail
  their test case; and `HeapCalls` counts a body's malloc and free.

## lit and FileCheck

A lit test is a file with `RUN:` lines. lit runs each line in its own shell (pipes, `not`, `env`), and a test
passes when every line exits 0. FileCheck reads the test file itself for `CHECK:` lines and matches them, in order,
against its input. FMinus files put both in `//` comments.

```c
// The code generator's IR, as written and optimised.
// RUN: fminus %s -O0 | FileCheck %s
// RUN: fminus %s -O2 | FileCheck %s --check-prefix=OPT
// RUN: not fminus %s --run gain 1 2>&1 | FileCheck %s --check-prefix=ARITY

float gain(float x, float g)
{
    return x * g;
}

// CHECK-LABEL: define float @gain(float %x, float %g){{.*}} {
// CHECK:         [[X:%.*]] = load float, ptr %x.addr
// CHECK-NEXT:    [[G:%.*]] = load float, ptr %g.addr
// CHECK-NEXT:    [[P:%.*]] = fmul float [[X]], [[G]]
// CHECK-NEXT:    ret float [[P]]
// OPT-NOT:     alloca
// ARITY: fminus: --run: 'gain' takes 2 arguments, not 1
```

| Directive | Meaning |
|---|---|
| `CHECK: text` | `text` appears, after the previous match |
| `CHECK-NEXT:` | on the very next line |
| `CHECK-SAME:` | on the same line as the previous match |
| `CHECK-LABEL:` | a section boundary: later checks match only up to the next label, so one function's checks can't match in another |
| `CHECK-NOT:` | does not appear between the surrounding matches |
| `CHECK-DAG:` | these lines appear, in any order |
| `{{regex}}` | a regular expression inside a literal line |
| `[[NAME:regex]]`, `[[NAME]]` | capture, then reuse: value names like `%0` change, so capture them |
| `--check-prefix=X` | use `X:` lines instead of `CHECK:`, so one file can check several runs |

| Substitution | |
|---|---|
| `%s` | this test file |
| `%t` | a temporary path for this test (`%t.o`, `%t.ll`, ...) |
| `%S` | this test's directory |
| `%host_triple` | the JIT's target triple |

| Feature | |
|---|---|
| `REQUIRES: arm64` (or `x86_64`) | the host architecture, for assembly checks, and IR checks that hang on its cost model (`slp.fm`) (Windows names them `ARM64` and `AMD64`, so these skip there) |
| `REQUIRES: asserts` | LLVM built with assertions |
| `REQUIRES: asan`, `ubsan`, `tsan` | the sanitizer build |
| `REQUIRES: system-darwin` (or `system-linux`) | the host's system (`veclib.fm`, which runs `--math fast`, needs Apple's vector math library) |
| `REQUIRES: json` (or `UNSUPPORTED: json`) | a build with the JSON parser, `FMINUS_JSON`, as the build tree's `fminus/Config.h` says (`json.fm`, `json-errors.fm`; `json-off.fm` runs only without it) |
| `REQUIRES: xml` (or `UNSUPPORTED: xml`) | a build with the XML parser, `FMINUS_XML`, the same way (`xml.fm`, `xml-errors.fm`; `xml-off.fm` runs only without it) |
| `REQUIRES: web` (or `UNSUPPORTED: web`) | a build with the web library, `FMINUS_WEB`, the same way (`web.fm`, `web-errors.fm`, which make no request; `web-off.fm` runs only without it) |
| `REQUIRES: web-server` (or `UNSUPPORTED: web-server`) | a build with its server, `FMINUS_WEB_SERVER`, the same way (`web-server.fm`, `serve.fm` and `serve-strings.fm`, which listen on 127.0.0.1 and ask themselves, the last two answering with JSON literals, so `REQUIRES: web-server, json`; and `web-server-errors.fm`, `serve-errors.fm` and `serve-when.fm`, a route's `when` and `switch` on a string; `web-server-off.fm` runs only without it) |
| `REQUIRES: files` (or `UNSUPPORTED: files`) | a build with the file interface, `FMINUS_FILES`, the same way (`files.fm`, `files-errors.fm`, which read and write only in `%t`; `files-off.fm` runs only without it) |
| `REQUIRES: files-write`, `files-anywhere` (or `UNSUPPORTED:`) | a build with its writing, `FMINUS_FILES_WRITE`, or its absolute names, `FMINUS_FILES_ANYWHERE` (`files-write.fm`, `files-anywhere.fm`; `files-write-off.fm` and `files-anywhere-off.fm` only without them) |
| `REQUIRES: files-types` (or `UNSUPPORTED: files-types`) | a build whose `FMINUS_FILES_TYPES` lists the types it can touch, which `%files_types` substitutes (`files-types.fm`; `files.fm`, which reads a `.json`, only without it) |
| `%if arm64 %{ ... %}` | a RUN line only on arm64, so the rest of the file still runs elsewhere (`simd.fm`, `poly.fm`); `%if system-darwin && arm64 %{ ... %}` for Apple's assembly (`math.fm`) |
| `%if avx %{ ... %}` | an x86-64 host whose JIT targets AVX, as `fminus-hostinfo --features` lists it (`lit.cfg.py` asks it): x86-64's vector machine code (`math-large.fm`) |

On PATH: `fminus`, `fminus-build`, `fminus-hostinfo`, then `FileCheck`, `not`, `count`, `opt`, `llc`, `llvm-mca`,
`llvm-objdump`, ... from the LLVM flavor. To check an error, send stderr to FileCheck and expect failure:
`not fminus %s 2>&1 | FileCheck %s`. To check a program, build it and run it (`tests/lit/fminus/main.fm`):

```c
// RUN: fminus %s --emit exe -o %t
// RUN: %t 3 4 | FileCheck %s --check-prefix=RESULT
// RUN: not %t 3 2>&1 | FileCheck %s --check-prefix=ARITY
```

A check prefix can't be `RUN` (FileCheck refuses it), and lit's `%t` names a file per test, so several executables
take suffixes: `%t.none`, `%t.note`.

A test that needs files of its own keeps them in an `Inputs/` directory beside it, which `lit.cfg.py` excludes, so lit
never runs them as tests. RUN lines name them through `%S`: `include.fm` runs `fminus %s -I %S/Inputs/include/lib` and
includes `"Inputs/include/pole.fm"`, beside itself.

**Writing IR checks that last:**

- Match the stable parts: names you gave (`%doubled`), opcodes, types, constants.
- Capture the unstable ones (`[[V:%.*]]`) rather than writing `%0`.
- End a `define` line with `{{.*}}`, since attributes come and go.
- Don't match a load or store to the end of its line, nor a metadata number: every load, and every store but those
  that start a parameter's or a declaration's stack slot (Tbaa.cpp), carries `!tbaa`, before `!alias.scope` and
  `!noalias` (`params.fm` accepts `!tbaa {{![0-9]+}}`), and every module has two flags, `!0` and `!1`
  (`fminus.knob-versions` and `fminus.math`), so the rest of its metadata starts at `!2`.
- Use one `CHECK-LABEL` per function.
- Prefer `CHECK-NOT: call` and similar properties over transcribing the whole function.
- Check loop metadata at `-O0`, where the lowering wrote it: passes that duplicate a latch do not always copy it
  (`progress.fm`).

## Builds that leave features out

A build option that leaves a feature out (`FMINUS_JSON`, `FMINUS_XML`, `FMINUS_FILES`, `FMINUS_FILES_WRITE`,
`FMINUS_WEB`, `FMINUS_WEB_SERVER`) changes what compiles: a unit test's `#if FMINUS_HAS_...` branch, a helper only
the feature's tests use (an unused one is an error under `-Werror`), a lit test's `REQUIRES:` or `UNSUPPORTED:`, and
an example's `#ifdef __FMINUS_...__`. A change to a feature is tested in these trees, each the `release` preset in a
directory of its own (`-B`), configured once and then built and tested as any other:

| Tree | Options beside the preset's | What only it runs |
|---|---|---|
| `build-release` | none: JSON, XML and files on, writing and the web off | `files-write-off.fm`, `web-off.fm`, `within-off.fm`, `web-server-off.fm`, the unit tests' branches without the web library |
| `build-release-web` | `-DFMINUS_WEB=ON -DFMINUS_WEB_SERVER=ON -DFMINUS_FILES_WRITE=ON -DFMINUS_FILES_ANYWHERE=ON` | every feature: the server's tests, which listen on 127.0.0.1 and ask themselves; files written in `%t` |
| `build-release-off` | `-DFMINUS_JSON=OFF -DFMINUS_XML=OFF -DFMINUS_FILES=OFF` | every parser and the file interface left out: `json-off.fm`, `json-literal-off.fm`, `xml-off.fm`, `files-off.fm` |
| `build-release-webonly` | `-DFMINUS_WEB=ON` | the client without the server: `web-server-off.fm` beside `within` and a URL's holes working |
| `build-release-nojson` | `-DFMINUS_WEB=ON -DFMINUS_WEB_SERVER=ON -DFMINUS_FILES_WRITE=ON -DFMINUS_FILES_ANYWHERE=ON -DFMINUS_JSON=OFF -DFMINUS_XML=OFF` | the server without the JSON writer: every sink's JSON literal (a reply's, `http_reply_json`'s, `http_post`'s, `file_write`'s and `file_append`'s) is the "leaves out" error (`json-literal-sinks-off.fm`, `serve-errors.fm`'s `NOJSON` lines, `ServeTest.cpp`, `JsonLiteralTest.cpp`), and `examples/presets/` and `examples/remote/` compile to nothing |

```bash
cmake --preset release -B build-release-off -DFMINUS_JSON=OFF -DFMINUS_XML=OFF -DFMINUS_FILES=OFF
cmake --build build-release-off
ctest --test-dir build-release-off --output-on-failure
```

The trees share the release flavor of LLVM in the dependency cache, and the web library's dependencies once one tree
has built them, so a new tree compiles FMinus alone. In each, every test passes but those a machine cannot run.
`examples-every-build.test` compiles each example that uses a feature a build may leave out, so an example missing
its `#ifdef` fails in the tree that leaves the feature out. A lit test whose output differs by feature takes check
prefixes by it, `--check-prefixes=CHECK,%if json %{JSON%} %else %{NOJSON%}` (`serve-errors.fm`), rather than leaving
the other trees untested.

## Example harnesses

An example's `--check` compares the FMinus kernel against a C++ version of the same computation and fails beyond
`--tolerance`. ctest runs it. When a change alters what the kernel computes on purpose, through new math or
fast-math flags, change the C++ reference in the same commit. A tolerance is a statement about accuracy, so keep it
as tight as the change allows.

A reference's `sinf`, `expf` and `tanhf` are `fminus::math`'s, which compute what the default math mode does, so the
outputs agree bit for bit where they used to differ in their last bits. The biquad's is C++'s at every optimisation
level (its tolerance stays); the saturator's four kernels must give the same output as each other in any blocks and
at any width, and C++'s; the parameters example's frozen filter must be the knobs' at the same values, bit for bit;
the convolver and the echo, their fields now indexed in their loops (TBAA), are still C++'s bit for bit. The harnesses
that take `--math` (`example-biquad`, `-saturator`, `-parameters`) time the other modes; the saturator's and the
parameters' `--check` expect the default.

A harness calls FMinus once for a whole run, so the loop over the samples is the kernel's, as `examples/biquad/`
does. The kernel is a module's method that processes a block, on an instance the harness allocates:

```c
module Biquad
{
    param float cutoff;   // ... and q, and the rate: the host's
    float s1;
    float s2;
    void process(const float* restrict input, float* restrict output, int n) [[clang::nonblocking]];
};
```

Its state is the instance's fields, which carry over from one call to the next, so `--block N` can call it a block at a
time, as a plugin would, and `--check` compares calls of 64 and 61 samples with one call (they must be bit-identical). A
harness sets the parameters to values other than their `fminus::default`s, at least in `--check`, so a parameter that
never reaches its slot fails it. (`examples/delay/delay.fm` has the same shape in plain C: a function, its state the
caller's, through a pointer.) A call per sample measures the call more than the kernel: the biquad took 3.88 ns a sample
at one call a sample, and 2.66, level with C++, at one call for all of them, before the vector math mode (extending.md,
recipe 15: about 4.6 there, and 2.9 in the libm mode). When the state's size is the program's to decide, the program
allocates it, in functions the harness calls before and after the run, and marks the kernel `[[clang::nonblocking]]` so
it can't allocate (`examples/delay/`).

Write the C++ reference as the kernel is written, on raw pointers. The examples compile with LLVM's definitions,
which turn on libc++'s hardening, so a `std::vector`'s `operator[]` in the reference's loop checks every index: the
delay's first reference was 35 % slower than FMinus for that alone.

`example-circuits` (`examples/circuits/`) checks generated code another way: its references are the double simulation
of the same circuit (`src/circuit/Reference.h`), solved to convergence, and a converged one at 64x, and its measures are
the research's (in-band error, inharmonic energy, H1 and H3; `src/circuit/Analysis.h`). `--check` (ctest's
`example.circuits`) gates on the research's targets and prints each worst value beside the research's figure, and
runs the self-test on the full stress matrix (it must choose the configurations the examples ship, the same on 1 and 8
threads), and checks Phase 1's coefficients, switches, matched designs, linear-only region, BDF2 and method check
(section p), and the probes (section q: the same output bits probed or not on every netlist, each ring against a double
reference of its node in the module's configuration, the stats, the DC volts); `--tables` reprints the research's
accuracy tables from emitted code (minutes), and with no flags it prints generate()'s and the self-test's times,
`set()`'s cycles in both forms, the probes' cost in a host's process loop (`--only probes` alone) and the cost table,
which nothing asserts. The unit tests run the self-test on
a smaller stress shape only; `tests/lit/circuit/selftest.test` runs it through `fminus --self-test`, and
`tests/lit/circuit/op.test` prints DC points through `.op` (and compares a biased netlist's module with its unbiased
twin's), and `tests/lit/circuit/probes.test` the nodes a probe sees (`fminus --nodes`, diodetone.cir's pinned) and
the text `--probes` adds.
`tests/lit/circuit/equiv-ex1c.fm` and `equiv-ts2.fm` compile the research's hand-written modules
(`docs/research/analog-circuits/experiments/ex1c.fm`, `ts2.fm`) beside the generated ones and require their outputs to
agree within 2e-5 of their peak.

## Looking at what the compiler did

| Question | Command |
|---|---|
| Did it parse the way I think? | `fminus x.fm --emit ast` |
| What did my lowering write? | `fminus x.fm -O0` |
| What did LLVM make of it? | `fminus x.fm` (-O2), `-O3` |
| What did a host's program become? | `Program::Options::keepIr`: `loweredIr()` and `optimisedIr()`, the second what `fminus x.fm --emit ll` prints with the host's options |
| What does the CPU run? | `fminus x.fm --emit asm -o -` |
| What does it return? | `fminus x.fm --run f 1 2` |
| What did knob versioning do? | `fminus x.fm` against `fminus x.fm --knob-versions 0` |
| Which of LLVM's passes changed what? | `fminus x.fm -O0 -o x.ll` then `opt -passes='default<O2>' -print-changed=quiet -disable-output x.ll` (without FMinus's own passes: below) |
| Which passes ran? | `opt -passes='default<O2>' -debug-pass-manager -disable-output x.ll` |
| The IR after one pass | `opt -passes='default<O2>' -print-after=loop-vectorize -disable-output x.ll` |
| Why didn't the loop vectorise? | `opt -passes='default<O2>' -pass-remarks-missed=loop-vectorize -disable-output x.ll` |
| How fast is the machine code? | `llc -O3 -mcpu=apple-m5 x-o2.ll -o x.s`, then `llvm-mca -mcpu=apple-m5` on the kernel's instructions |
| What is this CPU? | `fminus-hostinfo --features` |
| Is the parser's grammar what I think? | `build-dev/src/generated/frontend/Parser.output` (every state, and the conflicts) |

`opt`, `llc`, `llvm-mca` and `llvm-objdump` are in the flavor's `bin/`
(`.deps/install/llvm-23.1.3-Release-assert-*/bin`), and on lit's PATH. `-O0` IR is the input for `opt`: it's what the
code generator wrote, every memset included, since FMinus's own passes, knob versioning and zero-init elision
(extending.md, recipes 16 and 18), run from `-O1`. The exceptions are the math builtins': the fast math mode's vector
library, which on Apple systems replaces a `float4`'s `llvm.sin.v4f32` with `_simd_sin_f4` at `-O0` too (simd.md,
recipe 8), and the default mode's math intrinsics, which every level replaces (extending.md, recipe 24): at `-O0` with
calls of the runtime's functions, which carry no vector variant, so `opt` cannot vectorise a loop of them.
`opt -passes='default<O2>'` runs LLVM's pipeline without FMinus's passes, and without what `fminus` gives the pipeline:
the host's CPU (`opt` builds a generic target machine for the IR's triple), and in the fast math mode the vector
library. So it reproduces `fminus -O2` closely only where those passes find nothing: it makes no copies of a method
whose loop a knob steers or reads a stream (no `"fminus-knob-versions"` attribute; a stream's loop that vectorises does
so behind the loop vectoriser's check that the stream's stride is 1, `ident.check`), keeps the memsets of local
arrays that `fminus` removes, and calls the math builtins' runtime functions where `fminus` has their kernels inline.
Add `-mtriple=$(fminus-hostinfo | sed -n 's/^triple: //p') -mcpu=apple-m5` for the same cost model.

For `llvm-mca`, keep only the kernel's instructions: cut the function body out of the assembly and leave out calls
and branches. It reports the throughput of one iteration (IPC, the block's reciprocal throughput) on the CPU's
model.

**In a debugger.** `lldb build-debug/bin/fminus -- x.fm -O0` steps through the front end and the code generator.
Break in `Lowering::lower` to watch an expression lower. `value->dump()` and `module.dump()` print IR from inside
lldb (`expr value->dump()`); LLVM is built with `LLVM_ENABLE_DUMP`, so they work without assertions too. To step
into LLVM itself, use the `inline` preset, which builds LLVM with debug information in the tree.

**When the verifier complains** ("internal error: the IR of 'f' is invalid: ..."), the message names the rule
broken. The module is discarded, so `fminus` prints no IR. To see it, print the function just before the check in
`Lowering::define` (`llvmFunction->print(llvm::errs())`), or break there in lldb and `expr llvmFunction->dump()`. A
missing terminator, a phi that doesn't match its predecessors, and a use of a value that doesn't dominate it are
the usual three (extending.md, the pitfalls).

**When the JIT can't find a symbol**, the error lists the missing names. A builtin's math function is the runtime's
in the default and libm math modes, and in the fast mode libm's or libsystem_m's, which resolve from the process. A
runtime function needs its `RuntimeSymbols.def` line. An FMinus function needs the exact name, with
no mangling: `jit->lookup("gain")`.
