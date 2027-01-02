cmake_minimum_required(VERSION 3.20)
project(kex LANGUAGES CXX)

include(GNUInstallDirs)

# ── Sanitizers ──────────────────────────────────────────────────────────
# -DKEX_SANITIZE=address,undefined builds every target (the vendored ones
# too) with those sanitizers, for `make test-sanitize` and the sanitize job
# in CI. A use-after-end the optimized build tolerated, or that crashed it
# only sometimes, is reported where it happens (kexhq/kex#709). Frame
# pointers stay so the reports name their callers.
set(KEX_SANITIZE "" CACHE STRING "Sanitizers to build with, e.g. address,undefined")
if(KEX_SANITIZE)
    add_compile_options(-fsanitize=${KEX_SANITIZE} -fno-omit-frame-pointer
                        -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${KEX_SANITIZE})
    # Wall-clock budgets (a compile-time template scan) stretched to fit:
    # the sanitizers make the interpreter several times slower.
    add_compile_definitions(KEX_SANITIZED=1)
    # ASan and UBSan do not see a read of an uninitialized local. Filled
    # with a pattern instead of whatever the stack held, one shows up as the
    # same wrong value on every run, where the tests and fuzzers catch it;
    # Valgrind's memcheck would too, but not on macOS and at 20-50x the cost.
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag(-ftrivial-auto-var-init=pattern KEX_HAS_AUTO_VAR_INIT)
    if(KEX_HAS_AUTO_VAR_INIT)
        add_compile_options(-ftrivial-auto-var-init=pattern)
    endif()
    # The interpreter's fibers announce their stack switches to ASan
    # themselves (src/interpreter/fiber.cxx): Boost.Context's own support
    # (BOOST_USE_ASAN) covers only its ucontext variant, not the fcontext
    # one used here.
    # That file alone keeps its locals on the real stack, not on ASan's fake
    # one (detect_stack_use_after_return). Boost's frames compiled there
    # (fiber_entry, fiber_record::run) start before a fiber's first switch is
    # finished and run on after its last one has begun: on a fake stack they
    # were left on one no longer current, or already freed. What the fibers
    # run is compiled elsewhere and keeps the check.
    if(KEX_SANITIZE MATCHES "address")
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            set(KEX_FIBER_NO_FAKE_STACK --param=asan-use-after-return=0)
        else()
            set(KEX_FIBER_NO_FAKE_STACK -fsanitize-address-use-after-return=never)
        endif()
        set_source_files_properties(src/interpreter/fiber.cxx PROPERTIES
            COMPILE_OPTIONS "${KEX_FIBER_NO_FAKE_STACK}")
    endif()
endif()

# ── Build revision ──────────────────────────────────────────────────────
# The commit a build came from, so `kex --version`, the REPL banner and
# `Kex.VERSION` can all report it. Resolved at CONFIGURE time, with
# .git/HEAD as a dependency so switching branches or committing re-runs this
# rather than leaving a stale hash baked in. A source archive has no .git at
# all; that is a normal state and leaves the revision empty (`None` in Kex).
# The version NUMBERS are not here at all — they come from the VERSION file
# below.
#
# -DKEX_GIT_REVISION=<hash> supplies it when there is no .git to ask: a
# container build copies the source without the repository, and a release
# image that cannot name its commit is harder to trace than it needs to be.
if(NOT DEFINED KEX_GIT_REVISION)
    set(KEX_GIT_REVISION "")
endif()
if(NOT KEX_GIT_REVISION AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            OUTPUT_VARIABLE KEX_GIT_REVISION
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${CMAKE_SOURCE_DIR}/.git/HEAD")
    endif()
endif()

# The version comes from the repository's VERSION file: one line,
# `MAJOR.MINOR.PATCH` with an optional `-prerelease`. It is baked into the
# binary below rather than written in a header, so a release bump touches one
# plain file that the release workflow and any packaging can read too.
file(READ "${CMAKE_SOURCE_DIR}/VERSION" KEX_VERSION_RAW)
string(STRIP "${KEX_VERSION_RAW}" KEX_VERSION_FULL)
if(NOT KEX_VERSION_FULL MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)(-([0-9A-Za-z.-]+))?$")
    message(FATAL_ERROR
        "VERSION must read MAJOR.MINOR.PATCH[-prerelease], got '${KEX_VERSION_FULL}'")
endif()
set(KEX_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(KEX_VERSION_MINOR "${CMAKE_MATCH_2}")
set(KEX_VERSION_PATCH "${CMAKE_MATCH_3}")
set(KEX_VERSION_PRERELEASE "${CMAKE_MATCH_5}")

# Re-configure when the version changes, the same way the git HEAD is watched.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/VERSION")
if(KEX_GIT_REVISION)
    message(STATUS "kex ${KEX_VERSION_FULL} (${KEX_GIT_REVISION})")
else()
    message(STATUS "kex ${KEX_VERSION_MAJOR}.${KEX_VERSION_MINOR}.${KEX_VERSION_PATCH} (no git revision)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# An unoptimized (default/empty CMAKE_BUILD_TYPE) Asyncify build is not
# just slower than Release — it's practically unusable. Confirmed
# empirically: the full interpreter test suite (145 cases, including
# process/fiber-heavy ones) went from timing out past 280s and even
# outright failing a wall-clock-timing-sensitive test at the default build
# type, to completing entirely in well under a second at -O3. Asyncify's
# instrumentation overhead is apparently dominated by what optimization
# removes, not added by it, for this code — so default to Release for the
# wasm target specifically rather than requiring everyone building it to
# know to pass -DCMAKE_BUILD_TYPE=Release themselves. Native is unaffected
# (still whatever CMAKE_BUILD_TYPE the caller passes, empty by default,
# matching prior behavior).
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten" AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" --version
        OUTPUT_VARIABLE KEX_EMSCRIPTEN_VERSION_OUTPUT
        ERROR_VARIABLE KEX_EMSCRIPTEN_VERSION_ERROR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_STRIP_TRAILING_WHITESPACE)
    if(NOT KEX_EMSCRIPTEN_VERSION_OUTPUT MATCHES
            "Emscripten.* 5\\.0\\.7([ -]|$)")
        string(REGEX MATCH "^[^\r\n]*" KEX_EMSCRIPTEN_VERSION_LINE
            "${KEX_EMSCRIPTEN_VERSION_OUTPUT}")
        message(FATAL_ERROR
            "Kex's WASM fiber backend requires Emscripten 5.0.7; detected: "
            "${KEX_EMSCRIPTEN_VERSION_LINE}\n"
            "Activate emsdk 5.0.7 and configure a fresh WASM build directory. "
            "See third_party/gmp-wasm/README.md.")
    endif()
endif()

# Must come before add_library(kex_lib ...) below, not just before the
# executables that link it — add_compile_options()/add_link_options() only
# affect targets declared AFTER they're called. Placing these after
# add_library(kex_lib ...) (where they lived originally) meant kex_lib's
# own object files never got -sNO_DISABLE_EXCEPTION_CATCHING at compile
# time — only the final executables got it, at link time, which doesn't
# retroactively fix exception codegen already baked into kex_lib's already-
# compiled .o files. Confirmed the hard way: every try/catch inside
# kex_lib's sources (i.e. everywhere that matters — this is where the
# entire interpreter lives) silently failed to catch anything on wasm,
# while a hand-written reproduction of the same fiber+exception pattern in
# a single translation unit (compiled with the flag correctly applied)
# worked fine. Cost real time to find because the failure mode (a specific
# try/catch just doesn't fire) looks identical to a genuine Asyncify/EH
# interaction bug, which is what an actual Emscripten 6.0.2 regression
# (see third_party/gmp-wasm/README.md) had already trained us to suspect.
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # Default wasm heap (16MB) is far smaller than what a native process
    # gets for free, and every process's fiber (see src/interpreter/fiber.cxx)
    # allocates its own 8MB C stack + 8MB asyncify stack — a single fiber
    # alone can exceed the default budget. -sALLOW_MEMORY_GROWTH lets the
    # heap grow on demand instead of hard-capping and aborting.
    add_link_options(-sALLOW_MEMORY_GROWTH=1)

    # emscripten_fiber_swap (src/interpreter/fiber.cxx's wasm backend)
    # requires Asyncify at link time — confirmed empirically, matching
    # Emscripten's own docs: fibers are built ON TOP OF Asyncify, not an
    # alternative to it, so this cost is unavoidable for the wasm target regardless of
    # which fiber API is used.
    add_link_options(-sASYNCIFY)
    # Default ASYNCIFY_STACK_SIZE (4KB) is nowhere near enough for this
    # tree-walking interpreter's recursion depth — eval()/callFunction()
    # nest many C++ frames deep per one level of Kex-level recursion, and
    # Asyncify needs scratch space to unwind/rewind through all of them on
    # every emscripten_fiber_swap. Confirmed empirically ("unreachable"
    # trap with a direct "may be due to ASYNCIFY_STACK_SIZE" hint).
    add_link_options(-sASYNCIFY_STACK_SIZE=16777216)

    # The interpreter uses C++ exceptions as its core control-flow/error
    # mechanism (RuntimeError, ReturnException, ...) — Emscripten disables
    # exception catching by default (smaller/faster output for code that
    # doesn't need it). Needed at both compile and link time (see the
    # comment above this whole block for why compile-time matters here).
    add_compile_options(-sNO_DISABLE_EXCEPTION_CATCHING)
    add_link_options(-sNO_DISABLE_EXCEPTION_CATCHING)
endif()

# The runtimes `kex --emit-js` and `--emit-llvm` write beside a program.
set(KEX_JS_RUNTIME "${CMAKE_SOURCE_DIR}/runtime/js/kex_runtime.mjs")
set(KEX_NATIVE_RUNTIME "${CMAKE_SOURCE_DIR}/runtime/native/kex_runtime.cxx")
set(KEX_BACKEND_RUNTIMES "${CMAKE_BINARY_DIR}/generated/generated_runtimes.hxx")
add_custom_command(
    OUTPUT "${KEX_BACKEND_RUNTIMES}"
    COMMAND ${CMAKE_COMMAND}
            "-DOUT=${KEX_BACKEND_RUNTIMES}"
            "-DJS=${KEX_JS_RUNTIME}"
            "-DNATIVE=${KEX_NATIVE_RUNTIME}"
            -P "${CMAKE_SOURCE_DIR}/src/backend/embed.cmake"
    DEPENDS "${KEX_JS_RUNTIME}" "${KEX_NATIVE_RUNTIME}" "${CMAKE_SOURCE_DIR}/src/backend/embed.cmake"
    VERBATIM
)

# The guide `kex --skill` prints, built into the binary from the Markdown of
# the Claude Code plugin in plugins/kex. One set of files is both: the skill
# people install and the text the compiler carries, so the two cannot differ.
# SKILL.md is the guide itself and goes first; the rest are its topics.
set(KEX_SKILL_DIR "${CMAKE_SOURCE_DIR}/plugins/kex/skills/kex")
file(GLOB KEX_SKILL_TOPICS CONFIGURE_DEPENDS "${KEX_SKILL_DIR}/*.md")
list(REMOVE_ITEM KEX_SKILL_TOPICS "${KEX_SKILL_DIR}/SKILL.md")
list(SORT KEX_SKILL_TOPICS)
list(PREPEND KEX_SKILL_TOPICS "${KEX_SKILL_DIR}/SKILL.md")
list(JOIN KEX_SKILL_TOPICS "|" KEX_SKILL_TOPIC_ARGUMENT)
set(KEX_SKILL_SOURCE "${CMAKE_BINARY_DIR}/generated/skill_topics.cxx")
add_custom_command(
    OUTPUT "${KEX_SKILL_SOURCE}"
    COMMAND ${CMAKE_COMMAND}
            "-DOUT=${KEX_SKILL_SOURCE}"
            "-DHEADER=${CMAKE_SOURCE_DIR}/src/skill/skill.hxx"
            "-DSOURCES=${KEX_SKILL_TOPIC_ARGUMENT}"
            -P "${CMAKE_SOURCE_DIR}/src/skill/embed.cmake"
    DEPENDS ${KEX_SKILL_TOPICS} "${CMAKE_SOURCE_DIR}/src/skill/embed.cmake"
    VERBATIM)

add_library(kex_lib
    src/driver/dependencies.cxx
    src/hir/call_targets.cxx
    src/hir/compile_time.cxx
    src/hir/hir.cxx
    src/hir/repl_input.cxx
    src/hir/persist.cxx
    src/ir/lower.cxx
    src/ir/lowering_body.cxx
    src/ir/lowering_calls.cxx
    src/ir/lowering_control.cxx
    src/ir/lowering_core.cxx
    src/ir/lowering_expr.cxx
    src/ir/lowering_function.cxx
    src/ir/lowering_helpers.cxx
    src/ir/lowering_make.cxx
    src/ir/lowering_dot_call.cxx
    src/ir/lowering_pattern.cxx
    src/ir/lowering_record.cxx
    src/ir/emit_core.cxx
    src/ir/module_passes.cxx
    src/pass/options.cxx
    src/pass/pass_registry.cxx
    src/pass/standard_instrumentation.cxx
    src/ir/passes/clause_tests.cxx
    src/ir/passes/guards.cxx
    src/ir/passes/hoist_arith_checks.cxx
    src/ir/passes/verify.cxx
    src/ir/passes/upgrade.cxx
    src/ir/passes/simplify.cxx
    src/ir/passes/call_rewrites.cxx
    src/ir/passes/specialize.cxx
    src/ir/passes/fuse.cxx
    src/ir/passes/unpack_state.cxx
    src/ir/passes/bool_conditions.cxx
    src/ir/passes/tail_returns.cxx
    src/ir/clone.cxx
    src/ir/verify.cxx
    src/ir/erlang_operations.cxx
    src/ir/runtime_modules.cxx
    src/ir/serialize.cxx
    src/ir/erlang_import.cxx
    src/lexer/token.cxx
    src/lexer/lexer.cxx
    src/parser/parser.cxx
    src/semantic/analyzer.cxx
    src/semantic/module_reach.cxx
    src/semantic/backend_table.cxx
    src/semantic/declaration_validator.cxx
    src/semantic/receiver_conflicts.cxx
    src/semantic/alias_cycles.cxx
    src/semantic/constructors.cxx
    src/semantic/make_bounds.cxx
    src/semantic/make_owners.cxx
    src/semantic/make_value_test.cxx
    src/semantic/types.cxx
    src/semantic/undefined_codes.cxx
    src/semantic/traits.cxx
    src/semantic/imported_capability.cxx
    src/semantic/typechecker.cxx
    src/semantic/typechecker_unify.cxx
    src/semantic/typechecker_expect.cxx
    src/semantic/exhaustiveness.cxx
    src/semantic/typechecker_call.cxx
    src/semantic/typechecker_call_candidates.cxx
    src/semantic/typechecker_call_chosen.cxx
    src/semantic/typechecker_call_match.cxx
    src/semantic/typechecker_call_mismatch.cxx
    src/semantic/typechecker_clause.cxx
    src/semantic/typechecker_definition.cxx
    src/semantic/typechecker_program.cxx
    src/semantic/typechecker_expr.cxx
    src/semantic/typechecker_infer_bindings.cxx
    src/semantic/typechecker_infer_collections.cxx
    src/semantic/typechecker_infer_control.cxx
    src/semantic/typechecker_infer_dot_call.cxx
    src/semantic/typechecker_infer_functions.cxx
    src/semantic/typechecker_infer_names.cxx
    src/semantic/typechecker_infer_operators.cxx
    src/semantic/typechecker_intrinsics.cxx
    src/lsp/expanded_files.cxx
    src/lsp/workspace.cxx
    src/semantic/symbol_queries.cxx
    src/semantic/completion_at.cxx
    src/semantic/collect_pass.cxx
    src/semantic/name_index.cxx
    src/semantic/module_rules.cxx
    src/semantic/type_unions.cxx
    src/semantic/resolve_core.cxx
    src/ast/call_form.cxx
    src/ast/clone.cxx
    src/help/api_help.cxx
    src/help/describe.cxx
    src/skill/skill.cxx
    "${KEX_SKILL_SOURCE}"
    src/backend/backend.cxx
    src/backend/whole_program.cxx
    src/backend/waiting.cxx
    src/backend/conversions.cxx
    src/backend/block_returns.cxx
    src/backend/inner_loops.cxx
    src/backend/list_loops.cxx
    src/backend/javascript.cxx
    src/backend/llvm.cxx
    "${KEX_BACKEND_RUNTIMES}"
    src/ast/function_groups.cxx
    src/ast/pattern_names.cxx
    src/ast/type_text.cxx
    src/compiled/expand.cxx
    src/compiled/reify.cxx
    src/module/resolver.cxx
    src/module/discovery.cxx
    src/module/shadowing.cxx
    src/module/parts.cxx
    src/module/package_metadata.cxx
    src/validation/tag_validator.cxx
    src/interpreter/value.cxx
    src/interpreter/environment.cxx
    src/interpreter/fiber.cxx
    src/interpreter/scheduler.cxx
    src/interpreter/evaluator.cxx
    src/interpreter/stdlib/adt.cxx
    src/interpreter/stdlib/io.cxx
    src/interpreter/stdlib/file.cxx
    src/interpreter/stdlib/list.cxx
    src/interpreter/stdlib/string.cxx
    src/interpreter/stdlib/binary.cxx
    src/interpreter/stdlib/number.cxx
    src/interpreter/stdlib/regex.cxx
    src/interpreter/stdlib/stream.cxx
    src/interpreter/stdlib/feed.cxx
    src/interpreter/stdlib/map.cxx
    src/interpreter/stdlib/process.cxx
    src/interpreter/stdlib/digest.cxx
    src/interpreter/stdlib/node.cxx
    src/interpreter/stdlib/env.cxx
    src/interpreter/stdlib/math.cxx
    src/interpreter/stdlib/time.cxx
    src/interpreter/stdlib/type.cxx
    src/interpreter/stdlib/bits.cxx
    src/interpreter/stdlib/console.cxx
    src/interpreter/stdlib/test.cxx
    src/interpreter/stdlib/parser.cxx
    src/interpreter/stdlib/eval.cxx
    src/interpreter/stdlib/net.cxx
    src/interpreter/stdlib/kex.cxx
    src/beam/beam_file.cxx
    src/beam/etf.cxx
    src/beam/kexi.cxx
    src/beam/interface_cache.cxx
    src/beam/collect_metadata.cxx
    src/beam/kexi_registry.cxx
    src/cache/cache.cxx
    src/cache/separate_unit.cxx
    src/common/digest.cxx
    src/common/runtime_dir.cxx
    src/common/backend_tables.cxx
    src/common/process.cxx
    src/common/diagnostics.cxx
    src/common/build_info.cxx
    src/common/diagnostic_codes.cxx
    src/common/crash_report.cxx
    src/common/stack_guard.cxx
)

target_include_directories(kex_lib PUBLIC src)

target_compile_definitions(kex_lib PUBLIC
    KEX_VERSION_MAJOR=${KEX_VERSION_MAJOR}
    KEX_VERSION_MINOR=${KEX_VERSION_MINOR}
    KEX_VERSION_PATCH=${KEX_VERSION_PATCH}
    KEX_VERSION_PRERELEASE="${KEX_VERSION_PRERELEASE}")

# The revision and the date below go to build_info.cxx only. On every file
# they would change each compile command with each commit and each day, and a
# compiler cache (CI uses ccache) could then reuse nothing.
if(KEX_GIT_REVISION)
    set_property(SOURCE src/common/build_info.cxx APPEND PROPERTY
        COMPILE_DEFINITIONS KEX_GIT_REVISION="${KEX_GIT_REVISION}")
endif()

# The build date, shown by `kex --version`. A DATE, not a timestamp, so two
# builds of the same source on the same day still match; pass
# -DKEX_BUILD_DATE=YYYY-MM-DD (the release workflow uses the tagged commit's
# date) to pin it exactly.
if(NOT DEFINED KEX_BUILD_DATE)
    string(TIMESTAMP KEX_BUILD_DATE "%Y-%m-%d" UTC)
endif()
set_property(SOURCE src/common/build_info.cxx APPEND PROPERTY
    COMPILE_DEFINITIONS KEX_BUILD_DATE="${KEX_BUILD_DATE}")

# Wasm can't discover the prelude via executableDirectory() (no /proc/self/exe,
# no _NSGetExecutablePath) so bake the source path in at compile time.
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_compile_definitions(kex_lib PUBLIC
        KEX_STDLIB_DIR="${CMAKE_SOURCE_DIR}/src/stdlib")

    # The COMPILED standard-library unit (kex_prelude.beam plus its Kex.*
    # companions). Without it the checker falls back to extracting interfaces
    # from .kex source, which cannot recover inferred result types or the
    # trait bounds behind `make T, implement: ...` — so the same program
    # type-checks differently under wasm than natively. The unit is produced
    # by running the NATIVE kex (`--build-prelude`, which needs erlc), so a
    # wasm-only build cannot make it: point this at a native build tree.
    # Loading it is pure parsing — no Erlang is involved at runtime, and wasm
    # never executes the code half of these files.
    set(KEX_PREBUILT_RUNTIME_DIR "" CACHE PATH
        "Native build's runtime/beam directory, holding the compiled stdlib unit")
    if(KEX_PREBUILT_RUNTIME_DIR AND
       EXISTS "${KEX_PREBUILT_RUNTIME_DIR}/kex_prelude.beam")
        target_compile_definitions(kex_lib PUBLIC
            KEX_RUNTIME_BEAM_DIR="${KEX_PREBUILT_RUNTIME_DIR}")
        set(KEX_WASM_RUNTIME_UNIT "${KEX_PREBUILT_RUNTIME_DIR}")
        message(STATUS "wasm: using compiled stdlib unit from ${KEX_PREBUILT_RUNTIME_DIR}")
    else()
        message(STATUS
            "wasm: no compiled stdlib unit — the checker will derive interfaces "
            "from source (set KEX_PREBUILT_RUNTIME_DIR to a native build's "
            "runtime/beam to match native behaviour)")
    endif()
endif()

# GMP backs the arbitrary-precision `Integer` default (see
# docs/types.md's Runtime representation section). Required,
# not optional like readline below.
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # Wasm has no meaningful dynamic-linking story here, so this is a
    # deliberate, scoped exception to the native build's dynamic-only
    # policy below: statically linking GMP (dual-licensed LGPLv3/GPLv2)
    # into the wasm output is only permissible under LGPLv3's static-
    # linking allowance (relinkability — this repo, including this
    # third_party/gmp-wasm build recipe, provides everything needed to
    # rebuild and relink a modified GMP). No prebuilt wasm GMP exists via
    # Emscripten's port system or Homebrew — see third_party/gmp-wasm/
    # README.md for how this was built from source.
    set(GMP_WASM_DIR "${CMAKE_SOURCE_DIR}/third_party/gmp-wasm")
    set(GMP_LIB "${GMP_WASM_DIR}/lib/libgmp.a")
    set(GMPXX_LIB "${GMP_WASM_DIR}/lib/libgmpxx.a")
    set(GMP_INCLUDE "${GMP_WASM_DIR}/include")

    if(NOT EXISTS "${GMP_LIB}" OR NOT EXISTS "${GMPXX_LIB}" OR NOT EXISTS "${GMP_INCLUDE}/gmpxx.h")
        message(FATAL_ERROR
            "Prebuilt wasm GMP not found under ${GMP_WASM_DIR} — see "
            "third_party/gmp-wasm/README.md to rebuild it.")
    endif()
else()
    # Dynamic linking only: GMP is dual-licensed LGPLv3/GPLv2, fine to
    # depend on under LGPL terms when dynamically linked, but statically
    # linking it into the `kex` binary would pull the GPL's stricter terms
    # onto that binary. Force shared-only resolution rather than letting
    # find_library silently pick up the .a Homebrew also installs
    # alongside the .dylib.
    set(_kex_saved_lib_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    if(APPLE)
        set(CMAKE_FIND_LIBRARY_SUFFIXES .dylib)
    else()
        set(CMAKE_FIND_LIBRARY_SUFFIXES .so)
    endif()
    find_library(GMP_LIB gmp HINTS /opt/homebrew/lib /usr/local/lib)
    find_library(GMPXX_LIB gmpxx HINTS /opt/homebrew/lib /usr/local/lib)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_kex_saved_lib_suffixes})
    find_path(GMP_INCLUDE gmpxx.h HINTS /opt/homebrew/include /usr/local/include)

    if(NOT GMP_LIB OR NOT GMPXX_LIB OR NOT GMP_INCLUDE)
        message(FATAL_ERROR
            "GMP (libgmp + libgmpxx, shared) not found — required for the "
            "arbitrary-precision Integer runtime. Install it (e.g. `brew "
            "install gmp`) and re-run cmake.")
    endif()
endif()

target_include_directories(kex_lib SYSTEM PUBLIC ${GMP_INCLUDE})
target_link_libraries(kex_lib PUBLIC ${GMPXX_LIB} ${GMP_LIB})

# PCRE2 backs the `Regex` module (src/stdlib/regex.kex). PCRE2 specifically,
# not RE2 or std::regex: Erlang's `re` is built on PCRE, so this is the only
# engine that gives the BEAM backend the same pattern *language* — see
# the same pattern language. BSD-licensed, so unlike GMP above
# there is no static/dynamic linking constraint here.
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # Static build from third_party/pcre2-wasm (gitignored, not vendored —
    # same arrangement as gmp-wasm above; that directory's README.md has the
    # recipe). No Emscripten port exists for PCRE2, and unlike GMP its BSD
    # licence puts no constraint on linking it statically.
    set(PCRE2_WASM_DIR "${CMAKE_SOURCE_DIR}/third_party/pcre2-wasm")
    set(PCRE2_LIB "${PCRE2_WASM_DIR}/lib/libpcre2-8.a")
    set(PCRE2_INCLUDE "${PCRE2_WASM_DIR}/include")

    if(NOT EXISTS "${PCRE2_LIB}" OR NOT EXISTS "${PCRE2_INCLUDE}/pcre2.h")
        message(FATAL_ERROR
            "Prebuilt wasm PCRE2 not found under ${PCRE2_WASM_DIR} — see "
            "third_party/pcre2-wasm/README.md to rebuild it.")
    endif()
else()
    find_library(PCRE2_LIB pcre2-8 HINTS /opt/homebrew/lib /usr/local/lib)
    find_path(PCRE2_INCLUDE pcre2.h HINTS /opt/homebrew/include /usr/local/include)

    if(NOT PCRE2_LIB OR NOT PCRE2_INCLUDE)
        message(FATAL_ERROR
            "PCRE2 (libpcre2-8) not found — required for the Regex module. "
            "Install it (e.g. `brew install pcre2`) and re-run cmake.")
    endif()
endif()

# PCRE2 requires the code-unit width to be chosen by the including
# translation unit; 8 means UTF-8 subjects, matching Kex's String
# representation and Erlang `re`'s binary subjects. No KEX_HAVE_PCRE2 guard
# any more: every platform, wasm included, now fails to configure without
# PCRE2 rather than building a Regex-less interpreter.
target_compile_definitions(kex_lib PRIVATE PCRE2_CODE_UNIT_WIDTH=8)
target_include_directories(kex_lib SYSTEM PUBLIC ${PCRE2_INCLUDE})
target_link_libraries(kex_lib PUBLIC ${PCRE2_LIB})
target_include_directories(kex_lib PRIVATE "${CMAKE_BINARY_DIR}/generated")

# Boost.Context backs the native (non-Emscripten) fiber/coroutine primitive
# used for Kex's process model (see src/interpreter/fiber.cxx). Plain
# ucontext was tried first and rejected —
# on Apple Silicon macOS, swapcontext doesn't reliably save/restore FP/NEON
# register state across a context switch, causing heap corruption. Boost's
# fcontext backend is the well-tested primitive purpose-built for this.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # Released archives link it STATICALLY (-DKEX_BOOST_STATIC=ON in
    # release.yml). Boost.Context is the one dependency whose Linux soname
    # carries the upstream version — libboost_context.so.1.83.0 for the
    # Ubuntu runner that builds the archive — so it can never be satisfied by
    # the copy a package manager installed: Homebrew's boost is a different
    # 1.x and its soname says so. That is what broke `brew install tey` on
    # Linux for 0.3.1, with the formula's `depends_on "boost"` satisfied and
    # useless. Every other dependency (gmp, pcre2, readline) has a
    # stable ABI-versioned soname that any of them provides, so only this one
    # has to come along in the binary. It is a few tens of KB of assembly.
    option(KEX_BOOST_STATIC "Link Boost.Context statically" OFF)
    if(KEX_BOOST_STATIC)
        set(Boost_USE_STATIC_LIBS ON)
    endif()
    find_package(Boost REQUIRED COMPONENTS context)
    target_link_libraries(kex_lib PUBLIC Boost::context)

    # The language server is part of the kex executable. Keep its protocol
    # implementation vendored so configuring a source checkout stays offline.
    set(LSP_INSTALL OFF CACHE BOOL "" FORCE)
    set(LSP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/lsp-framework EXCLUDE_FROM_ALL)
endif()

# Optional readline support
find_library(READLINE_LIB readline HINTS /opt/homebrew/opt/readline/lib /usr/local/opt/readline/lib)
find_path(READLINE_INCLUDE readline/readline.h HINTS /opt/homebrew/opt/readline/include /usr/local/opt/readline/include)

# ── Erlang runtime beams ────────────────────────────────────────────────
# Pre-compile runtime/src/*.erl into the build tree so that BEAM runs don't
# pay an erlc spawn (~0.15s per module) on every invocation.
# Missing artifacts are diagnosed; user operations never compile runtime
# source implicitly.
find_program(ERLC_EXECUTABLE erlc)
set(KEX_RUNTIME_BEAM_DIR "${CMAKE_BINARY_DIR}/runtime/beam")
file(GLOB KEX_RUNTIME_ERL CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/runtime/src/*.erl")
set(KEX_RUNTIME_BEAMS "")
foreach(erl IN LISTS KEX_RUNTIME_ERL)
    cmake_path(GET erl STEM stem)
    list(APPEND KEX_RUNTIME_BEAMS "${KEX_RUNTIME_BEAM_DIR}/${stem}.beam")
endforeach()

# The OTP release of the erlc above, baked into the binary. A .beam cannot be
# loaded by a runtime older than the one that produced it (OTP 28 changed the
# atom table encoding: older loaders report "corrupt atom table" and the run
# dies as an anonymous `undef`). kex checks this floor against the `erl` it is
# about to spawn and diagnoses the mismatch instead. 0 disables the check —
# set when erlc is missing (BEAM modes then need prebuilt artifacts anyway)
# or when the release cannot be determined.
set(KEX_RUNTIME_OTP_FLOOR 0)
if(ERLC_EXECUTABLE)
    # Prefer the erl sitting beside the discovered erlc — same install — so
    # the floor describes the beams actually being compiled, not whatever
    # erl happens to be first on PATH.
    cmake_path(GET ERLC_EXECUTABLE PARENT_PATH _erlc_dir)
    find_program(ERL_EXECUTABLE erl HINTS "${_erlc_dir}")
    if(ERL_EXECUTABLE)
        execute_process(
            COMMAND ${ERL_EXECUTABLE} -noshell -eval
                "io:format(\"~s\",[erlang:system_info(otp_release)]),halt()."
            OUTPUT_VARIABLE _otp_release
            RESULT_VARIABLE _otp_result
            TIMEOUT 30
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(_otp_result EQUAL 0 AND _otp_release MATCHES "^[0-9]+$")
            set(KEX_RUNTIME_OTP_FLOOR "${_otp_release}")
            # OTP 27 is the oldest Kex supports on BEAM: the runtime relies on
            # modules it introduced (json, which JSON.parse and JSON.stringify
            # use; on older OTP they silently fell back to the Kex parser,
            # which is too slow for real documents). Refuse to build a runtime
            # that would load on anything older.
            if(_otp_release LESS 27)
                message(FATAL_ERROR
                    "Kex needs Erlang/OTP 27 or newer; ${ERL_EXECUTABLE} is OTP ${_otp_release}. "
                    "Install a newer Erlang (brew install erlang, asdf, or erlef/setup-beam in CI), "
                    "or put its bin/ first on PATH, then re-run cmake.")
            endif()
        else()
            message(WARNING "Runtime beams: could not determine the OTP release of ${ERL_EXECUTABLE}; the BEAM runtime-version check will be disabled")
        endif()
    endif()
endif()

if(ERLC_EXECUTABLE AND KEX_RUNTIME_BEAMS)
    # The intrinsic modules keep their abstract code for the simplify pass
    # (tools/runtime/keep_abstract_code.escript); without escript they keep
    # erlc's compressed copy, which kex does not read, and lose only that.
    set(_keep_abstract_code "")
    cmake_path(GET ERLC_EXECUTABLE PARENT_PATH _erlc_bin)
    find_program(ESCRIPT_EXECUTABLE escript HINTS "${_erlc_bin}")
    if(ESCRIPT_EXECUTABLE)
        set(_keep_abstract_code
            COMMAND ${ESCRIPT_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/runtime/keep_abstract_code.escript
                ${KEX_RUNTIME_BEAMS})
    endif()
    add_custom_command(
        OUTPUT ${KEX_RUNTIME_BEAMS}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${KEX_RUNTIME_BEAM_DIR}
        # The version reaches the BEAM side as erlc defines rather than a
        # second copy of the numbers: kex_intrinsic_kex:version/0 has to
        # answer exactly what the native binary reports.
        COMMAND ${ERLC_EXECUTABLE}
            -DKEX_VERSION_MAJOR=${KEX_VERSION_MAJOR}
            -DKEX_VERSION_MINOR=${KEX_VERSION_MINOR}
            -DKEX_VERSION_PATCH=${KEX_VERSION_PATCH}
            "-DKEX_VERSION_PRERELEASE=\"${KEX_VERSION_PRERELEASE}\""
            "-DKEX_GIT_REVISION=\"${KEX_GIT_REVISION}\""
            +debug_info
            -o ${KEX_RUNTIME_BEAM_DIR} ${KEX_RUNTIME_ERL}
        ${_keep_abstract_code}
        DEPENDS ${KEX_RUNTIME_ERL} ${CMAKE_SOURCE_DIR}/tools/runtime/keep_abstract_code.escript
        COMMENT "Compiling Kex runtime Erlang modules"
        VERBATIM
    )
    add_custom_target(kex_runtime_beams DEPENDS ${KEX_RUNTIME_BEAMS})
    set(KEX_HAS_RUNTIME_BEAMS TRUE)
    message(STATUS "Runtime beams: compiled by OTP ${KEX_RUNTIME_OTP_FLOOR} (loadable by OTP ${KEX_RUNTIME_OTP_FLOOR}+ only)")
else()
    message(STATUS "Runtime beams: skipped (erlc not found); BEAM modes require prebuilt runtime artifacts")
endif()

# The driver: what `kex` builds programs with. stdlib_interface_test links it
# too, to read the standard library as the compiler describes it.
set(KEX_DRIVER_SOURCES
    src/driver/toolchain.cxx
    src/driver/prelude_build.cxx
    src/driver/compile.cxx
    src/driver/native_build.cxx
    src/driver/program_support.cxx
    src/driver/build_passes.cxx
    src/driver/stdlib_interfaces.cxx)
add_executable(kex src/main.cxx src/repl/input.cxx src/repl/session.cxx ${KEX_DRIVER_SOURCES}
    src/driver/iam_ai.cxx)
target_link_libraries(kex PRIVATE kex_lib)
target_compile_definitions(kex PRIVATE KEX_RUNTIME_OTP_FLOOR=${KEX_RUNTIME_OTP_FLOOR})
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_sources(kex PRIVATE src/lsp/server.cxx src/lsp/tey_roots.cxx
                                src/lsp/ket_template.cxx src/lsp/snippets.cxx)
    target_compile_definitions(kex PRIVATE KEX_HAS_LSP=1)
    target_link_libraries(kex PRIVATE lsp)
endif()
if(KEX_HAS_RUNTIME_BEAMS)
    add_dependencies(kex kex_runtime_beams)
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # Installing strips the build tree's run path, and with it the only record
    # of where a shared dependency outside the system directories lives:
    # Homebrew's Boost.Context on Linux left the installed kex unable to start.
    # Keep the directories the link actually used.
    set_target_properties(kex PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
    install(TARGETS kex RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY src/stdlib/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/kex/stdlib
        FILES_MATCHING PATTERN "*.kex")
    # The package.kex vocabulary ships beside the stdlib but NOT inside it:
    # anything under stdlib/ is compiled into the prelude artifact, and these
    # names (`version`, `target`, `kex`) must reach a manifest only.
    install(DIRECTORY src/manifest/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/kex/manifest
        FILES_MATCHING PATTERN "*.kex")
endif()

# ── Kex stdlib artifact unit ─────────────────────────────────────────────
# The prelude manifest selects standard-library sources from src/stdlib and is
# compiled into a
# kex_prelude.beam entry plus Kex.* companion modules. They are placed beside
# the runtime beams so BEAM runs put the unit on the -pa path and lazy-load it
# on first use. Built by the freshly-built kex binary (Kex → Core Erlang →
# beam), so it depends on `kex` and the intrinsic beams it calls.
if(KEX_HAS_RUNTIME_BEAMS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(KEX_PRELUDE_BEAM "${KEX_RUNTIME_BEAM_DIR}/kex_prelude.beam")
    file(GLOB_RECURSE KEX_STDLIB_SRC CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/src/stdlib/*.kex")
    # KEX_STDLIB_DIR is passed explicitly rather than left to the binary's
    # own discovery: that walks up from the EXECUTABLE (../src/stdlib), which
    # only finds the sources when the build tree sits inside the source tree.
    # An out-of-tree build — what `tey kex install` does, building into its
    # cache — failed with "no prelude source root is available".
    add_custom_command(
        OUTPUT ${KEX_PRELUDE_BEAM}
        COMMAND ${CMAKE_COMMAND} -E env
            "KEX_STDLIB_DIR=${CMAKE_SOURCE_DIR}/src/stdlib"
            $<TARGET_FILE:kex> --build-prelude ${KEX_RUNTIME_BEAM_DIR}
        # The opt-in modules' checked interfaces (kex_stdlib_interfaces.bin): a
        # first build reads them instead of checking the opt-in library to learn
        # them (kexhq/kex#800).
        COMMAND ${CMAKE_COMMAND} -E env
            "KEX_STDLIB_DIR=${CMAKE_SOURCE_DIR}/src/stdlib"
            $<TARGET_FILE:kex> --build-stdlib ${KEX_RUNTIME_BEAM_DIR}
        DEPENDS kex ${KEX_STDLIB_SRC} ${KEX_RUNTIME_BEAMS}
        COMMENT "Prebuilding the Kex standard library (kex_prelude.beam, its interfaces)"
        VERBATIM
    )
    add_custom_target(kex_prelude_beam ALL DEPENDS ${KEX_PRELUDE_BEAM})
    # --build-prelude also emits Kex.* companion modules whose filenames are
    # discovered only at build time, so install the complete beam directory.
    install(DIRECTORY "${KEX_RUNTIME_BEAM_DIR}/"
        DESTINATION ${CMAKE_INSTALL_DATADIR}/kex/runtime
        FILES_MATCHING PATTERN "*.beam"
        PATTERN "kex_stdlib_interfaces.bin"
        # What the JavaScript and native backends compile the library from.
        PATTERN "kex_stdlib_functions.bin")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # NODERAWFS maps every fs call straight through to Node's real host
    # filesystem (no MEMFS sandbox, no --preload-file needed) — this is
    # what lets `node build-wasm/kex.js some/real/path.kex` work at all,
    # Deliberately not applied to kex_repl_wasm (below),
    # which needs to run in an actual browser, where NODERAWFS doesn't
    # apply — that target uses --preload-file instead. This is what makes
    # `make spec-wasm` possible at all.
    target_link_options(kex PRIVATE -sNODERAWFS=1)
endif()

if(READLINE_LIB AND READLINE_INCLUDE)
    target_compile_definitions(kex PRIVATE HAS_READLINE=1)
    target_include_directories(kex PRIVATE ${READLINE_INCLUDE})
    target_link_libraries(kex PRIVATE ${READLINE_LIB})
    message(STATUS "Readline support: enabled")
else()
    message(STATUS "Readline support: disabled (readline not found)")
endif()

# Wasm-only: a small C API (src/wasm_repl.cxx) for driving the interpreter
# from JS — deliberately not the `kex` CLI binary above, whose interactive
# REPL loop assumes a real blocking stdin (readline or a plain-stdin
# fallback), neither of which exists in a browser. See
# web/index.html for the test page that loads this.
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kex_repl_wasm src/wasm_repl.cxx)
    target_link_libraries(kex_repl_wasm PRIVATE kex_lib)
    target_link_options(kex_repl_wasm PRIVATE
        -sMODULARIZE=1
        # A real `export default`, not just Emscripten's default UMD-style
        # module.exports/AMD-only wrapper — that form works when imported
        # from Node (whose ESM loader treats a CommonJS module.exports as
        # the default export automatically) but silently has no export at
        # all when loaded via a browser <script type="module">, since
        # neither `module` nor `exports` exist there. Confirmed the hard
        # way via an actual headless-browser run of web/index.html, not
        # just the Node-based smoke tests used earlier in this file's
        # history — testing only through Node wasn't sufficient here.
        -sEXPORT_ES6=1
        -sEXPORT_NAME=createKexReplModule
        -sEXPORTED_FUNCTIONS=_kex_version,_kex_repl_banner,_kex_repl_create,_kex_repl_destroy,_kex_repl_set_inspect,_kex_repl_eval,_kex_repl_check,_kex_repl_complete,_malloc,_free
        -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,stringToUTF8,lengthBytesUTF8
        # Embeds the unified stdlib into MEMFS. `prelude.kex` selects the
        # automatic subset; opt-in modules resolve from the same root.
        # Keep each flag and its mapped path together. CMake otherwise
        # de-duplicates the repeated --preload-file flag, leaving the second
        # path as a bogus linker input.
        "SHELL:--preload-file ${CMAKE_SOURCE_DIR}/src/stdlib@/stdlib"
    )
    # The standard library's interfaces as the native compiler describes
    # them, which `--build-stdlib` wrote beside the compiled prelude: the
    # browser REPL checks against them (replInterfaces in src/wasm_repl.cxx),
    # as the native and wasm CLIs do. About 1.6 MB, 150 KB compressed; the
    # compiled prelude itself (4.5 MB) stays out, since nothing here runs it.
    # Without a native build the REPL reads the interfaces from the source.
    if(KEX_WASM_RUNTIME_UNIT AND
       EXISTS "${KEX_WASM_RUNTIME_UNIT}/kex_stdlib_interfaces.bin")
        target_link_options(kex_repl_wasm PRIVATE
            "SHELL:--preload-file ${KEX_WASM_RUNTIME_UNIT}/kex_stdlib_interfaces.bin@/runtime/kex_stdlib_interfaces.bin"
        )
        set_property(TARGET kex_repl_wasm APPEND PROPERTY LINK_DEPENDS
            "${KEX_WASM_RUNTIME_UNIT}/kex_stdlib_interfaces.bin")
    endif()
endif()

enable_testing()

# Parse, type-check, and lower the exact source set selected by prelude.kex.
# Run with: cmake --build build --target check-prelude
set(KEX_PRELUDE_MANIFEST "${CMAKE_SOURCE_DIR}/src/stdlib/prelude.kex")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${KEX_PRELUDE_MANIFEST}")
file(GLOB_RECURSE KEX_PRELUDE_CHECK_DEPS CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/src/stdlib/*.kex")
set(KEX_PRELUDE_CHECK_DIR
    "${CMAKE_BINARY_DIR}/prelude-check")
add_custom_target(check-prelude
    COMMAND ${CMAKE_COMMAND} -E echo "Checking prelude..."
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "${KEX_PRELUDE_CHECK_DIR}"
    COMMAND ${CMAKE_COMMAND} -E env
        "KEX_STDLIB_DIR=${CMAKE_SOURCE_DIR}/src/stdlib"
        $<TARGET_FILE:kex> --build-prelude
        "${KEX_PRELUDE_CHECK_DIR}"
    DEPENDS kex ${KEX_PRELUDE_CHECK_DEPS}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    VERBATIM
)

add_executable(beam_test tests/beam_test.cxx)
target_link_libraries(beam_test PRIVATE kex_lib)
target_include_directories(beam_test PRIVATE tests)
add_test(NAME beam_test COMMAND beam_test)

add_executable(pass_test tests/pass_test.cxx)
target_link_libraries(pass_test PRIVATE kex_lib)
target_include_directories(pass_test PRIVATE tests)
add_test(NAME pass_test COMMAND pass_test)
add_executable(tail_returns_test tests/tail_returns_test.cxx)
target_link_libraries(tail_returns_test PRIVATE kex_lib)
target_include_directories(tail_returns_test PRIVATE src)
add_test(NAME tail_returns_test COMMAND tail_returns_test)

add_executable(mangle_test tests/mangle_test.cxx)
target_link_libraries(mangle_test PRIVATE kex_lib)
target_include_directories(mangle_test PRIVATE tests)
add_test(NAME mangle_test COMMAND mangle_test)

add_executable(constructors_test tests/constructors_test.cxx)
target_link_libraries(constructors_test PRIVATE kex_lib)
target_include_directories(constructors_test PRIVATE tests)
add_test(NAME constructors_test COMMAND constructors_test)

add_executable(resolve_core_test tests/resolve_core_test.cxx)
target_link_libraries(resolve_core_test PRIVATE kex_lib)
target_include_directories(resolve_core_test PRIVATE tests)
add_test(NAME resolve_core_test COMMAND resolve_core_test)

add_executable(named_arguments_test tests/named_arguments_test.cxx)
target_link_libraries(named_arguments_test PRIVATE kex_lib)
target_include_directories(named_arguments_test PRIVATE tests)
add_test(NAME named_arguments_test COMMAND named_arguments_test)

add_executable(string_utils_test tests/string_utils_test.cxx)
target_link_libraries(string_utils_test PRIVATE kex_lib)
target_include_directories(string_utils_test PRIVATE tests)
add_test(NAME string_utils_test COMMAND string_utils_test)

add_executable(diagnostics_test tests/diagnostics_test.cxx)
target_link_libraries(diagnostics_test PRIVATE kex_lib)
target_include_directories(diagnostics_test PRIVATE tests)
add_test(NAME diagnostics_test COMMAND diagnostics_test)

add_executable(interface_cache_test tests/interface_cache_test.cxx)
target_link_libraries(interface_cache_test PRIVATE kex_lib)
target_include_directories(interface_cache_test PRIVATE tests)
add_test(NAME interface_cache_test COMMAND interface_cache_test)

add_executable(codegen_test tests/codegen_test.cxx)
target_link_libraries(codegen_test PRIVATE kex_lib)
target_include_directories(codegen_test PRIVATE tests)
target_compile_definitions(codegen_test PRIVATE KEX_EXAMPLES_DIR="${CMAKE_SOURCE_DIR}/examples")
if(TARGET kex_prelude_beam)
    target_compile_definitions(codegen_test PRIVATE
        KEX_RUNTIME_BEAM_DIR="${KEX_RUNTIME_BEAM_DIR}")
    add_dependencies(codegen_test kex_prelude_beam)
endif()
add_test(NAME codegen_test COMMAND codegen_test)

add_executable(lexer_test tests/lexer_test.cxx)
target_link_libraries(lexer_test PRIVATE kex_lib)
target_include_directories(lexer_test PRIVATE tests)
# The lossless-token round trip reads every .kex file in the checkout.
target_compile_definitions(lexer_test PRIVATE KEX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME lexer_test COMMAND lexer_test)

add_executable(diagnostic_codes_test tests/diagnostic_codes_test.cxx)
target_link_libraries(diagnostic_codes_test PRIVATE kex_lib)
target_include_directories(diagnostic_codes_test PRIVATE tests)
add_test(NAME diagnostic_codes_test COMMAND diagnostic_codes_test)

add_executable(parser_test tests/parser_test.cxx)
target_link_libraries(parser_test PRIVATE kex_lib)
target_include_directories(parser_test PRIVATE tests)
# The lossless syntax tree round trip reads every .kex file in the checkout.
target_compile_definitions(parser_test PRIVATE KEX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME parser_test COMMAND parser_test)

add_executable(module_resolver_test tests/module_resolver_test.cxx)
target_link_libraries(module_resolver_test PRIVATE kex_lib)
target_include_directories(module_resolver_test PRIVATE tests)
add_test(NAME module_resolver_test COMMAND module_resolver_test)

add_executable(stdlib_interface_test tests/stdlib_interface_test.cxx ${KEX_DRIVER_SOURCES})
target_link_libraries(stdlib_interface_test PRIVATE kex_lib)
target_include_directories(stdlib_interface_test PRIVATE tests)
target_compile_definitions(stdlib_interface_test PRIVATE
    KEX_RUNTIME_SOURCE_DIR="${CMAKE_SOURCE_DIR}/runtime/src")
if(TARGET kex_prelude_beam)
    target_compile_definitions(stdlib_interface_test PRIVATE
        KEX_RUNTIME_BEAM_DIR="${KEX_RUNTIME_BEAM_DIR}")
    add_dependencies(stdlib_interface_test kex_prelude_beam)
    add_test(NAME stdlib_interface_test COMMAND stdlib_interface_test)
endif()

add_executable(semantic_test tests/semantic_test.cxx)
target_link_libraries(semantic_test PRIVATE kex_lib)
target_include_directories(semantic_test PRIVATE tests)
if(TARGET kex_prelude_beam)
    target_compile_definitions(semantic_test PRIVATE
        KEX_RUNTIME_BEAM_DIR="${KEX_RUNTIME_BEAM_DIR}")
    add_dependencies(semantic_test kex_prelude_beam)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # kex_lib already exports the prebuilt unit's directory when it has one;
    # defining it again would be a macro redefinition.
    if(NOT KEX_WASM_RUNTIME_UNIT)
        target_compile_definitions(semantic_test PRIVATE KEX_RUNTIME_BEAM_DIR="")
    endif()
    target_link_options(semantic_test PRIVATE -sNODERAWFS=1)
endif()
add_test(NAME semantic_test COMMAND semantic_test)

add_executable(validation_test tests/validation_test.cxx)
target_link_libraries(validation_test PRIVATE kex_lib)
target_include_directories(validation_test PRIVATE tests)
add_test(NAME validation_test COMMAND validation_test)

add_executable(interpreter_test tests/interpreter_test.cxx)
target_link_libraries(interpreter_test PRIVATE kex_lib)
target_include_directories(interpreter_test PRIVATE tests)
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_link_options(interpreter_test PRIVATE -sNODERAWFS=1)
endif()
add_test(NAME interpreter_test COMMAND interpreter_test)

if(KEX_HAS_RUNTIME_BEAMS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # The walker's intrinsic table against the BEAM runtime's exports (#856).
    add_executable(intrinsic_parity_test tests/intrinsic_parity_test.cxx)
    target_link_libraries(intrinsic_parity_test PRIVATE kex_lib)
    target_include_directories(intrinsic_parity_test PRIVATE tests)
    add_dependencies(intrinsic_parity_test kex_runtime_beams)
    add_test(NAME intrinsic_parity_test
        COMMAND intrinsic_parity_test ${KEX_RUNTIME_BEAM_DIR})
    # `kex --features`: what a program reaches that the target backend lacks.
    # BEAM by default; -R (on either side of --features) reports the walker.
    add_test(NAME features_cli_test
        COMMAND kex --features ${CMAKE_SOURCE_DIR}/spec/module_info_guard_walker.kex)
    set_tests_properties(features_cli_test PROPERTIES
        PASS_REGULAR_EXPRESSION "BEAM: everything this program reaches is supported"
        FAIL_REGULAR_EXPRESSION "walker")
    add_test(NAME features_cli_walker_test
        COMMAND kex --features -R ${CMAKE_SOURCE_DIR}/spec/module_info_guard_walker.kex)
    set_tests_properties(features_cli_walker_test PROPERTIES
        PASS_REGULAR_EXPRESSION "the walker \\(kex -R\\): 4 calls cannot work.*\\(guarded\\)"
        FAIL_REGULAR_EXPRESSION "BEAM:")
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # Compile the browser REPL entry point natively as a lightweight contract
    # test. This catches session-configuration drift without requiring a
    # browser or Asyncify-capable JS harness in the native CI job.
    add_executable(wasm_repl_test
        tests/wasm_repl_test.cxx
        src/wasm_repl.cxx)
    target_link_libraries(wasm_repl_test PRIVATE kex_lib)
    target_include_directories(wasm_repl_test PRIVATE tests)
    add_test(NAME wasm_repl_test COMMAND wasm_repl_test)

    add_executable(lsp_test
        tests/lsp_test.cxx
        src/lsp/server.cxx
        src/lsp/tey_roots.cxx
        src/lsp/ket_template.cxx
        src/lsp/snippets.cxx)
    target_link_libraries(lsp_test PRIVATE kex_lib lsp)
    target_include_directories(lsp_test PRIVATE tests)
    add_test(NAME lsp_test COMMAND lsp_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # Against the compiled standard library, as the editor runs: its interface
    # is the one hover and completion read. From source, a call's overload
    # documented itself by a key the compiled one never produces, so the
    # hover tests passed while the editor showed Bits.count's prose for a list.
    if(TARGET kex_prelude_beam)
        add_dependencies(lsp_test kex_prelude_beam)
        set_tests_properties(lsp_test PROPERTIES
            ENVIRONMENT "KEX_RUNTIME_DIR=${KEX_RUNTIME_BEAM_DIR}")
    endif()

    # A search over the corpus, not a test: `make fuzz-lsp`.
    add_executable(lsp_sweep tests/lsp_sweep.cxx)
    target_link_libraries(lsp_sweep PRIVATE lsp)
endif()

add_executable(ket_template_test tests/ket_template_test.cxx src/lsp/ket_template.cxx)
target_include_directories(ket_template_test PRIVATE tests)
add_test(NAME ket_template_test COMMAND ket_template_test)

add_executable(examples_test tests/examples_test.cxx)
target_link_libraries(examples_test PRIVATE kex_lib)
target_include_directories(examples_test PRIVATE tests)
add_test(NAME examples_test COMMAND examples_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(completion_test tests/completion_test.cxx)
target_link_libraries(completion_test PRIVATE kex_lib)
target_include_directories(completion_test PRIVATE tests)
if(TARGET kex_prelude_beam)
    target_compile_definitions(completion_test PRIVATE
        KEX_RUNTIME_BEAM_DIR="${KEX_RUNTIME_BEAM_DIR}")
    add_dependencies(completion_test kex_prelude_beam)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # kex_lib already exports the prebuilt unit's directory when it has one;
    # defining it again would be a macro redefinition.
    if(NOT KEX_WASM_RUNTIME_UNIT)
        target_compile_definitions(completion_test PRIVATE KEX_RUNTIME_BEAM_DIR="")
    endif()
    target_link_options(completion_test PRIVATE -sNODERAWFS=1)
endif()
add_test(NAME completion_test COMMAND completion_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(repl_test tests/repl_test.cxx)
target_link_libraries(repl_test PRIVATE kex_lib)
target_include_directories(repl_test PRIVATE tests)
add_test(NAME repl_test COMMAND repl_test)

# Drives the real `kex` binary's REPL loop (prompt, multi-line continuation,
# colorValue rendering) over stdin — repl_test.cxx's ReplSession bypasses
# main.cxx entirely, so it can't catch bugs in that loop or in colorValue().
add_executable(repl_cli_test tests/repl_cli_test.cxx)
target_link_libraries(repl_cli_test PRIVATE kex_lib)
# forkpty, for the test that pastes into the REPL on a terminal.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(repl_cli_test PRIVATE util)
endif()
target_include_directories(repl_cli_test PRIVATE tests)
target_compile_definitions(repl_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(repl_cli_test kex)
add_test(NAME repl_cli_test COMMAND repl_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_test(NAME installed_layout_test
    COMMAND ${CMAKE_COMMAND}
        -DKEX_BUILD_DIR=${CMAKE_BINARY_DIR}
        -DKEX_INSTALL_TEST_PREFIX=${CMAKE_BINARY_DIR}/test-install
        -P ${CMAKE_SOURCE_DIR}/tests/installed_layout_test.cmake)

add_test(NAME dependency_layering_test
    COMMAND ${CMAKE_COMMAND}
        -DKEX_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_SOURCE_DIR}/tests/dependency_layering_test.cmake)

if(KEX_HAS_RUNTIME_BEAMS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_test(NAME prelude_artifact_test
        COMMAND ${CMAKE_COMMAND}
            -DKEX_BINARY=$<TARGET_FILE:kex>
            -DKEX_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DKEX_ARTIFACT_TEST_DIR=${CMAKE_BINARY_DIR}/test-prelude-artifacts
            -P ${CMAKE_SOURCE_DIR}/tests/prelude_artifact_test.cmake)
endif()

# Verifies ANSI coloring is consistent across the REPL, IO.inspect, and error
# diagnostics by driving the real `kex` binary. colorizeMessage() and the
# diagnostic print loops live in main.cxx, unreachable from the in-process
# test harness, so this asserts on the binary's raw output bytes.
add_executable(color_cli_test tests/color_cli_test.cxx)
target_link_libraries(color_cli_test PRIVATE kex_lib)
target_include_directories(color_cli_test PRIVATE tests)
target_compile_definitions(color_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(color_cli_test kex)
add_test(NAME color_cli_test COMMAND color_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# An internal error or a crash says it is a compiler bug and links an issue.
add_executable(crash_report_test tests/crash_report_test.cxx)
target_link_libraries(crash_report_test PRIVATE kex_lib)
target_include_directories(crash_report_test PRIVATE tests)
target_compile_definitions(crash_report_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(crash_report_test kex)
add_test(NAME crash_report_test COMMAND crash_report_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# `--info` is a machine contract other tools parse (Tey reads the OTP floor
# out of it), so its shape is pinned by a test rather than by convention.
add_executable(info_cli_test tests/info_cli_test.cxx)
target_link_libraries(info_cli_test PRIVATE kex_lib)
target_include_directories(info_cli_test PRIVATE tests)
target_compile_definitions(info_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(info_cli_test kex)
add_test(NAME info_cli_test COMMAND info_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(complete_cli_test tests/complete_cli_test.cxx)
target_link_libraries(complete_cli_test PRIVATE kex_lib)
target_include_directories(complete_cli_test PRIVATE tests)
target_compile_definitions(complete_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(complete_cli_test kex)
add_test(NAME complete_cli_test COMMAND complete_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# `kex -s <Name>`: the standard library looked up by name. Mostly in-process,
# on a source of the test's own; the binary is driven for the CLI contract.
add_executable(api_help_test tests/api_help_test.cxx)
target_link_libraries(api_help_test PRIVATE kex_lib)
target_include_directories(api_help_test PRIVATE tests)
target_compile_definitions(api_help_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(api_help_test kex)
add_test(NAME api_help_test COMMAND api_help_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# `kex --skill`: every example in the guide a model is told to trust is put
# through the checker and the interpreter.
add_executable(skill_test tests/skill_test.cxx)
target_link_libraries(skill_test PRIVATE kex_lib)
target_include_directories(skill_test PRIVATE tests)
target_compile_definitions(skill_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(skill_test kex)
add_test(NAME skill_test COMMAND skill_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Regression test for #248: `--parse` must report a syntax error rather than
# silently printing a partial AST with the offending (and subsequent)
# declarations missing.
add_executable(parse_diagnostics_cli_test tests/parse_diagnostics_cli_test.cxx)
target_link_libraries(parse_diagnostics_cli_test PRIVATE kex_lib)
target_include_directories(parse_diagnostics_cli_test PRIVATE tests)
target_compile_definitions(parse_diagnostics_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(parse_diagnostics_cli_test kex)
add_test(NAME parse_diagnostics_cli_test COMMAND parse_diagnostics_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(multi_module_check_cli_test tests/multi_module_check_cli_test.cxx)
target_link_libraries(multi_module_check_cli_test PRIVATE kex_lib)
target_include_directories(multi_module_check_cli_test PRIVATE tests)
target_compile_definitions(multi_module_check_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(multi_module_check_cli_test kex)
add_test(NAME multi_module_check_cli_test COMMAND multi_module_check_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(stdlib_shadow_cli_test tests/stdlib_shadow_cli_test.cxx)
target_link_libraries(stdlib_shadow_cli_test PRIVATE kex_lib)
target_include_directories(stdlib_shadow_cli_test PRIVATE tests)
target_compile_definitions(stdlib_shadow_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(stdlib_shadow_cli_test kex)
add_test(NAME stdlib_shadow_cli_test COMMAND stdlib_shadow_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(compiled_dependency_cli_test tests/compiled_dependency_cli_test.cxx)
target_link_libraries(compiled_dependency_cli_test PRIVATE kex_lib)
target_include_directories(compiled_dependency_cli_test PRIVATE tests)
target_compile_definitions(compiled_dependency_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(compiled_dependency_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(compiled_dependency_cli_test kex_prelude_beam)
endif()
add_test(NAME compiled_dependency_cli_test COMMAND compiled_dependency_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(using_bare_collection_cli_test tests/using_bare_collection_cli_test.cxx)
target_link_libraries(using_bare_collection_cli_test PRIVATE kex_lib)
target_include_directories(using_bare_collection_cli_test PRIVATE tests)
target_compile_definitions(using_bare_collection_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(using_bare_collection_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(using_bare_collection_cli_test kex_prelude_beam)
endif()
add_test(NAME using_bare_collection_cli_test COMMAND using_bare_collection_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(type_module_using_cli_test tests/type_module_using_cli_test.cxx)
target_link_libraries(type_module_using_cli_test PRIVATE kex_lib)
target_include_directories(type_module_using_cli_test PRIVATE tests)
target_compile_definitions(type_module_using_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(type_module_using_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(type_module_using_cli_test kex_prelude_beam)
endif()
add_test(NAME type_module_using_cli_test COMMAND type_module_using_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(trait_across_modules_cli_test tests/trait_across_modules_cli_test.cxx)
target_link_libraries(trait_across_modules_cli_test PRIVATE kex_lib)
target_include_directories(trait_across_modules_cli_test PRIVATE tests)
target_compile_definitions(trait_across_modules_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(trait_across_modules_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(trait_across_modules_cli_test kex_prelude_beam)
endif()
add_test(NAME trait_across_modules_cli_test COMMAND trait_across_modules_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(imported_callback_cli_test tests/imported_callback_cli_test.cxx)
target_link_libraries(imported_callback_cli_test PRIVATE kex_lib)
target_include_directories(imported_callback_cli_test PRIVATE tests)
target_compile_definitions(imported_callback_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(imported_callback_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(imported_callback_cli_test kex_prelude_beam)
endif()
add_test(NAME imported_callback_cli_test COMMAND imported_callback_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(collapse_cache_cli_test tests/collapse_cache_cli_test.cxx)
target_link_libraries(collapse_cache_cli_test PRIVATE kex_lib)
target_include_directories(collapse_cache_cli_test PRIVATE tests)
target_compile_definitions(collapse_cache_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(collapse_cache_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(collapse_cache_cli_test kex_prelude_beam)
endif()
add_test(NAME collapse_cache_cli_test COMMAND collapse_cache_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(separate_check_cli_test tests/separate_check_cli_test.cxx)
target_link_libraries(separate_check_cli_test PRIVATE kex_lib)
target_include_directories(separate_check_cli_test PRIVATE tests)
target_compile_definitions(separate_check_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(separate_check_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(separate_check_cli_test kex_prelude_beam)
endif()
add_test(NAME separate_check_cli_test COMMAND separate_check_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
# The programs of examples/ the JavaScript and native backends compile, run
# with Node and clang where there are any.
add_executable(new_backends_cli_test tests/new_backends_cli_test.cxx)
target_link_libraries(new_backends_cli_test PRIVATE kex_lib)
target_include_directories(new_backends_cli_test PRIVATE tests)
target_compile_definitions(new_backends_cli_test PRIVATE
    KEX_BINARY_PATH="$<TARGET_FILE:kex>"
    KEX_GMP_INCLUDE="${GMP_INCLUDE}"
    KEX_PCRE2_INCLUDE="${PCRE2_INCLUDE}"
    KEX_GMP_LIB="${GMP_LIB}"
    KEX_PCRE2_LIB="${PCRE2_LIB}")
add_dependencies(new_backends_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(new_backends_cli_test kex_prelude_beam)
endif()
add_test(NAME new_backends_cli_test COMMAND new_backends_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# The JavaScript and LLVM IR of tests/backend_output/, compared with the files
# there.
add_executable(backend_output_test tests/backend_output_test.cxx)
target_include_directories(backend_output_test PRIVATE tests)
target_compile_definitions(backend_output_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(backend_output_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(backend_output_test kex_prelude_beam)
endif()
add_test(NAME backend_output_test COMMAND backend_output_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(unit_cache_embed_cli_test tests/unit_cache_embed_cli_test.cxx)
target_link_libraries(unit_cache_embed_cli_test PRIVATE kex_lib)
target_include_directories(unit_cache_embed_cli_test PRIVATE tests)
target_compile_definitions(unit_cache_embed_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(unit_cache_embed_cli_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(unit_cache_embed_cli_test kex_prelude_beam)
endif()
add_test(NAME unit_cache_embed_cli_test COMMAND unit_cache_embed_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Names resolved against the whole program instead of the module's own
# declarations and imports (kexhq/kex#476). Several modules in separate files,
# run on both backends, so this too drives the real binary.
add_executable(name_collision_test tests/name_collision_test.cxx)
target_link_libraries(name_collision_test PRIVATE kex_lib)
target_include_directories(name_collision_test PRIVATE tests)
target_compile_definitions(name_collision_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(name_collision_test kex)
if(TARGET kex_prelude_beam)
    add_dependencies(name_collision_test kex_prelude_beam)
endif()
add_test(NAME name_collision_test COMMAND name_collision_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Regression test for #372: the `--run` cache used to key its fingerprint on
# a git revision string and the stdlib sources' size/mtime only, never on the
# `kex` binary itself — so a rebuild from uncommitted compiler changes with
# the git HEAD unchanged could keep serving a stale cached `.beam`/mainArity.
add_executable(run_cache_cli_test tests/run_cache_cli_test.cxx)
target_link_libraries(run_cache_cli_test PRIVATE kex_lib)
target_include_directories(run_cache_cli_test PRIVATE tests)
target_compile_definitions(run_cache_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(run_cache_cli_test kex)
add_test(NAME run_cache_cli_test COMMAND run_cache_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# A BEAM program's arguments reach main verbatim (kexhq/kex#837): erl is
# started with an argument vector, never through `sh -c`.
add_executable(beam_args_cli_test tests/beam_args_cli_test.cxx)
target_link_libraries(beam_args_cli_test PRIVATE kex_lib)
target_include_directories(beam_args_cli_test PRIVATE tests)
target_compile_definitions(beam_args_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(beam_args_cli_test kex)
add_test(NAME beam_args_cli_test COMMAND beam_args_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Risk #2: the prelude interface cache keyed on stdlib sources + version
# only, so a same-version compiler rebuild served the previous build's
# interfaces. Same shape as run_cache_cli_test above.
add_executable(interface_cache_cli_test tests/interface_cache_cli_test.cxx)
target_link_libraries(interface_cache_cli_test PRIVATE kex_lib)
target_include_directories(interface_cache_cli_test PRIVATE tests)
target_compile_definitions(interface_cache_cli_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(interface_cache_cli_test kex)
add_test(NAME interface_cache_cli_test COMMAND interface_cache_cli_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Regression test for kexhq/kex#377: a `serving` block in a sibling module
# (not the entrypoint) failed its first slot call once `Net.HTTP` was
# anywhere in the build. Two compilation units and real BEAM execution, so
# like multi_module_check_cli_test.cxx this drives the real binary rather
# than living in spec/*.kex.
add_executable(serving_imported_module_beam_test tests/serving_imported_module_beam_test.cxx)
target_link_libraries(serving_imported_module_beam_test PRIVATE kex_lib)
target_include_directories(serving_imported_module_beam_test PRIVATE tests)
target_compile_definitions(serving_imported_module_beam_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(serving_imported_module_beam_test kex)
add_test(NAME serving_imported_module_beam_test COMMAND serving_imported_module_beam_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Hot code reload: three compiled versions of one module loaded in turn into
# a live VM (src/ir/passes/upgrade.cxx, kex_intrinsic_process's serving upgrade).
add_executable(hot_reload_beam_test tests/hot_reload_beam_test.cxx)
target_link_libraries(hot_reload_beam_test PRIVATE kex_lib)
target_include_directories(hot_reload_beam_test PRIVATE tests)
target_compile_definitions(hot_reload_beam_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(hot_reload_beam_test kex)
add_test(NAME hot_reload_beam_test COMMAND hot_reload_beam_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Two Kex programs as two connected BEAM nodes (--sname/--cookie, Node).
# Skips itself where distributed Erlang cannot start.
add_executable(cluster_beam_test tests/cluster_beam_test.cxx)
target_link_libraries(cluster_beam_test PRIVATE kex_lib)
target_include_directories(cluster_beam_test PRIVATE tests)
target_compile_definitions(cluster_beam_test PRIVATE KEX_BINARY_PATH="$<TARGET_FILE:kex>")
add_dependencies(cluster_beam_test kex)
add_test(NAME cluster_beam_test COMMAND cluster_beam_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Warnings for every target this file builds — the compiler, its library, the
# wasm REPL and every test — so an unused variable or a pessimizing move shows
# up in the build that introduced it. Applied per target, not through
# add_compile_options, so vendored code (third_party/lsp-framework, added with
# add_subdirectory) keeps its own flags. -Wmissing-field-initializers stays off:
# aggregates here are initialized partially on purpose (`{kind, name}`, the
# rest defaulted). KEX_WERROR, on by default, turns every warning into an
# error; release builds and the published images turn it off, so a newer
# compiler on a runner cannot fail a release (CI still builds with it on).
option(KEX_WERROR "Treat compiler warnings as errors" ON)
if(NOT MSVC)
    set(KEX_WARNING_FLAGS -Wall -Wextra -Wno-missing-field-initializers)
    # GCC's -Wmaybe-uninitialized is unreliable under -fsanitize=address (its
    # manual says so): GCC 15 flags libstdc++'s own <regex> there. Sanitizer
    # builds drop it; after -Wall, which would turn it back on.
    if(KEX_SANITIZE AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        list(APPEND KEX_WARNING_FLAGS -Wno-maybe-uninitialized)
    endif()
    if(KEX_WERROR)
        list(APPEND KEX_WARNING_FLAGS -Werror)
    endif()
    get_property(kex_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS kex_targets)
        get_target_property(kind ${target} TYPE)
        if(kind MATCHES "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|OBJECT_LIBRARY)$")
            target_compile_options(${target} PRIVATE ${KEX_WARNING_FLAGS})
        endif()
    endforeach()
endif()
