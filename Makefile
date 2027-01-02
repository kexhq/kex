.PHONY: docs
.PHONY: build-tey spec-tey build format format-check test spec spec-orphans spec-prelude spec-stdlib spec-beam spec-stdlib-beam spec-examples spec-examples-beam check-examples run-examples run-examples-beam spec-wasm spec-browser spec-native spec-source-interfaces test-all clean repl run check install uninstall help build-wasm test-wasm web-demo fuzz-differential bench-net

BUILD_DIR = build
KEX = $(BUILD_DIR)/kex
# A spec that runs the compiler itself (kex_load_beam) runs this one: the
# compiler under test, not whatever `build/kex` happens to be.
export KEX_UNDER_TEST = $(abspath $(KEX))
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
STDLIBDIR ?= $(PREFIX)/share/kex/stdlib

WASM_BUILD_DIR = build-wasm
# Node's stack, in KB, for the wasm suites. A C++ call that may throw goes
# through a JS `invoke_*` trampoline and back into wasm (Emscripten's JS
# exceptions, which Asyncify needs), so each walker call costs several KB of
# V8 stack: at Node's default (~1 MB) recursion ended about 113 calls deep,
# and time_zone_named.kex overflowed on some x86-64 runners and not others,
# depending on when V8 optimized which frames. 4 MB stays well inside the
# 8 MB thread stack, so running out is still a RangeError, not a crash.
WASM_NODE_STACK_KB = 4000
WASM_NODE = node --stack-size=$(WASM_NODE_STACK_KB)

# Bound concurrency to the available CPUs. With Unix Makefiles, bare
# `--parallel` means unlimited jobs, which can exhaust memory compiling the
# larger translation units. Override with make JOBS=2 on memory-limited hosts.
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
CMAKE_BUILD_JOBS = --parallel $(JOBS)

# GNU `timeout` bounds a backend that hangs, but macOS ships without it
# (coreutils installs it as `gtimeout`). Fall back to running unbounded rather
# than failing every spec with "timeout: command not found" — which is what the
# macOS CI job did the moment `spec-beam` started gating.
TIMEOUT_CMD := $(shell command -v timeout 2>/dev/null || command -v gtimeout 2>/dev/null)
# 8s was tuned on a warm dev machine, where a BEAM spec takes ~0.35s. A cold CI
# runner is far slower, and on Linux `timeout` signals the whole process group —
# so a spec that overran took erlc down with it and reported `erlc failed`,
# which reads like a codegen bug rather than a deadline. The bound exists to
# catch a HUNG backend, so it can be generous.
TIMEOUT_SPEC := $(if $(TIMEOUT_CMD),$(TIMEOUT_CMD) 30,)
TIMEOUT_SUITE := $(if $(TIMEOUT_CMD),$(TIMEOUT_CMD) 90,)
BEAM_SPEC_TIMEOUT ?= 30
# A timed-out VM gets one fresh run; a second timeout fails regardless of output.
# Kill after five more seconds if it does not respond to TERM.
TIMEOUT_BEAM_SPEC := $(if $(TIMEOUT_CMD),$(TIMEOUT_CMD) --kill-after=5 $(BEAM_SPEC_TIMEOUT),)
BEAM_SPEC_FILES ?= $(wildcard spec/*.kex)

help:
	@echo "Kex Language Compiler"
	@echo ""
	@echo "  make build        Build the compiler"
	@echo "  make format       Reformat all C++ sources with clang-format"
	@echo "  make format-check Fail if any C++ source is not clang-formatted"
	@echo "  make test         Run all unit tests (C++ test binaries)"
	@echo "  make spec         Run spec programs and verify output"
	@echo "  make test-all     Run unit tests + spec suites, incl. BEAM (used by CI)"
	@echo "  make build-tey    Compile Tey with the freshly built kex"
	@echo "  make tey-run      Write ./tey-run, a Tey launcher for this checkout"
	@echo "  make spec-tey     Run Tey own spec suite (requires erlc)"
	@echo "  make test-tey-launcher  Test tey/bin/tey's own stdin/pty handling"
	@echo "  make test-process-stream-pty  Test that System.stream hands its child the terminal"
	@echo "  make docs         Generate this checkout's reference into ../docs/generated"
	@echo "  make parse        Parse all examples (syntax check)"
	@echo "  make check-examples  Type-check all examples"
	@echo "  make run-examples    Run all examples on the walker (run-examples-beam: BEAM)"
	@echo "  make repl         Start the REPL"
	@echo "  make install      Install kex to $(BINDIR)"
	@echo "  make uninstall    Remove kex from $(BINDIR)"
	@echo "  make clean        Remove native, wasm, and package build artifacts"
	@echo "  make run F=<file>  Run a .kex file"
	@echo "  make check F=<file>  Semantic check a .kex file"
	@echo "  make build-wasm   Build the Emscripten/wasm target (requires emsdk"
	@echo "                    active, pinned per third_party/gmp-wasm/README.md,"
	@echo "                    and a prebuilt third_party/gmp-wasm/{include,lib})"
	@echo "  make test-wasm    Build the wasm target + run its test suite via Node"
	@echo "  make web-demo     Build the wasm target and serve web/index.html locally"
	@echo "                    (in-browser REPL test page) — Ctrl-C to stop"
	@echo "  make spec-beam    Run the spec suite through the BEAM backend and"
	@echo "                    check it against the tree-walker's golden output."
	@echo "                    FAILS on any difference — the two backends are"
	@echo "                    expected to agree on every spec."
	@echo "  make fuzz-differential  Walker vs BEAM on generated programs (tools/fuzz.kex);"
	@echo "                    FUZZ_SEED / FUZZ_CASES / FUZZ_OUTDIR / FUZZ_BUDGET_MS"
	@echo "  make fuzz-metamorphic   Relations, type- and syntax-breaking spec mutations,"
	@echo "                    fresh seed (METAMORPHIC_SEED / METAMORPHIC_CASES)"
	@echo "  make fuzz-metamorphic-coverage  The metamorphic search with LLVM coverage"
	@echo "  make fuzz-garbage       Nonsense input: kex must fail cleanly"
	@echo "                    (GARBAGE_SEED / GARBAGE_CASES)"
	@echo "  make fuzz-lsp           Language-server answers checked against the checker's"
	@echo "  make test-fuzz          Test the differential fuzzer's generator"
	@echo "  make test-metamorphic   Gate the metamorphic relations that pass"
	@echo "  make test-garbage       Test the garbage fuzzer's inputs and oracle"
	@echo "  make test-sanitize      The tests, the specs and a short fuzz with ASan + UBSan"
	@echo "                    (builds build-sanitize/ with KEX_SANITIZE=address,undefined)"
	@echo "  make spec-wasm    Same, but through the wasm-built kex CLI via Node"
	@echo "                    (requires build-wasm; expected to match closely,"
	@echo "                    since it's the same tree-walker as native)."
	@echo ""

# Configure quietly, but NEVER quietly: piping cmake into `tail` discarded its
# exit status, so a failed configure (a stale cache naming a compiler that
# cannot build for this machine, say) went unnoticed and the build ran on into
# a half-generated tree — surfacing as "Not a file: VerifyGlobs.cmake" or
# mismatched archives, neither of which names the real problem. On failure the
# whole configure output is printed and the build stops.
build:
	@output=$$(cmake -B $(BUILD_DIR) -G "Unix Makefiles" 2>&1) || { \
		echo "$$output"; \
		echo ""; \
		echo "cmake could not configure $(BUILD_DIR)."; \
		echo "If its cache names the wrong compiler, remove the directory and try again:"; \
		echo "    rm -rf $(BUILD_DIR) && make build"; \
		exit 1; \
	}; echo "$$output" | tail -1
	@cmake --build $(BUILD_DIR) $(CMAKE_BUILD_JOBS)

# C++ formatting, per .clang-format. Every tracked .cxx/.hxx outside
# third_party/. Pinned to clang-format 20: other major versions disagree on
# details, and CI's `format` job runs `format-check` with that version. A
# `clang-format-20` on PATH (the name CI and apt.llvm.org use) is preferred over
# plain `clang-format`, which on many machines is a newer major version.
CLANG_FORMAT ?= $(shell command -v clang-format-20 2>/dev/null || echo clang-format)
FORMAT_FILES = git ls-files -z '*.cxx' '*.hxx' ':!:third_party/**'

format:
	@$(FORMAT_FILES) | xargs -0 $(CLANG_FORMAT) -i

format-check:
	@$(FORMAT_FILES) | xargs -0 $(CLANG_FORMAT) --dry-run --Werror

# Decisions the compiler takes by a name's text, which may only become fewer.
# TYPE_NAMES_ALLOW: a type's name compared with a literal (`== "Optional"`),
# per file and name; the names live in src/common/well_known.hxx
# (docs/typechecker-hm-plan.md §7). NAME_TEXT_ALLOW: lines that take a name
# apart or glue one together (a search for '.', `+ "." +`, the kex::mangle
# helpers that do the same), per file; CLAUDE.md, "Type checking: resolve
# names, never match text". check-type-names fails when a count rises and when
# one falls without its list following (`make type-names-allowlist`).
TYPE_NAMES_ALLOW := tools/type-name-comparisons.allow
NAME_TEXT_ALLOW := tools/name-text.allow
TYPE_NAME_SITES = grep -rnoE '(==|!=) *"[A-Z][A-Za-z0-9.]*"' src --include='*.cxx' --include='*.hxx' \
	| grep -v '^src/common/well_known.hxx:' \
	| sed -E 's/^([^:]+):[0-9]+:.*"(.*)"$$/\1 \2/' | LC_ALL=C sort | uniq -c | awk '{print $$2, $$3, $$1}'
NAME_TEXT = find(_last_of|_first_of)?\(.\..[,)]|\+ *"\." *\+|(starts|ends)_with\(.*"\."|(memberOf|scopeOf|hasScope|qualify|segmentsOf|lastSegment)\(
NAME_TEXT_SITES = grep -rcE '$(NAME_TEXT)' src --include='*.cxx' --include='*.hxx' \
	| grep -v ':0$$' | tr ':' ' ' | LC_ALL=C sort

.PHONY: check-type-names type-names-allowlist
check-type-names:
	@current=$$(mktemp); failed=0; \
	compare() { \
		diff -u "$$1" "$$current" > "$$current.diff" && return; \
		failed=1; echo "error: $$2 differ from $$1:"; \
		grep -E '^[-+][^-+]' "$$current.diff"; echo "Where the count rose, $$3"; \
	}; \
	$(TYPE_NAME_SITES) > "$$current"; \
	compare $(TYPE_NAMES_ALLOW) "type-name comparisons (file name count)" "use src/common/well_known.hxx, or make the decision a declaration."; \
	$(NAME_TEXT_SITES) > "$$current"; \
	compare $(NAME_TEXT_ALLOW) "lines working on a name's text (file count)" "resolve the name once and work on its identity (CLAUDE.md)."; \
	rm -f "$$current" "$$current.diff"; \
	test $$failed = 0 || { echo "A lower count is progress: run 'make type-names-allowlist'."; exit 1; }

type-names-allowlist:
	@$(TYPE_NAME_SITES) > $(TYPE_NAMES_ALLOW)
	@$(NAME_TEXT_SITES) > $(NAME_TEXT_ALLOW)
	@echo "$(TYPE_NAMES_ALLOW): $$(wc -l < $(TYPE_NAMES_ALLOW) | tr -d ' ') entries"
	@echo "$(NAME_TEXT_ALLOW): $$(awk '{n += $$2} END {print n}' $(NAME_TEXT_ALLOW)) lines"

# The type checker's size, which may only go down: its files' lines, and the
# tables (maps and sets) TypeChecker holds. A new rule goes in a file of its
# own under src/semantic/, a new lookup in the table that already knows. When a
# change makes the checker smaller, lower these to what the check prints. It
# also refuses a test for UnknownType itself, which types.hxx names questions for.
CHECKER_MAX_LINES := 34928
CHECKER_MAX_TABLES := 158
CHECKER_MAX_MATCHES := 121

.PHONY: check-checker-size
check-checker-size:
	@lines=$$(cat src/semantic/typechecker*.cxx src/semantic/typechecker*.hxx | wc -l | tr -d ' '); \
	tables=$$(tr '\n' ' ' < src/semantic/typechecker.hxx \
		| grep -oE 'std::(unordered_)?(multi)?(map|set)<[^;()]*> +m_[A-Za-z]+' | wc -l | tr -d ' '); \
	echo "type checker: $$lines lines (at most $(CHECKER_MAX_LINES)), $$tables tables (at most $(CHECKER_MAX_TABLES))"; \
	test $$lines -le $(CHECKER_MAX_LINES) && test $$tables -le $(CHECKER_MAX_TABLES) \
		|| { echo "error: the type checker grew. Look for the rule or table that already exists, or put the new one in its own file under src/semantic/."; exit 1; }
	@matches=$$(cat src/semantic/*.cxx | grep -oE 'argMatchesParam\(' | wc -l | tr -d ' '); \
	echo "comparisons of a value with a type: $$matches (at most $(CHECKER_MAX_MATCHES))"; \
	test $$matches -le $(CHECKER_MAX_MATCHES) \
		|| { echo "error: a new argMatchesParam. A value going where a type is expected calls expect (typechecker_expect.cxx)."; exit 1; }
	@! grep -nE '<UnknownType>' src/semantic/*.cxx src/semantic/*.hxx | grep -v '^src/semantic/types\.cxx:' \
		|| { echo "error: UnknownType is both a gap and a written Any. Ask isGap, isAny, isNotKnownYet or isUndetermined (types.hxx)."; exit 1; }

test: build
	@ctest --test-dir $(BUILD_DIR) --output-on-failure

# See third_party/gmp-wasm/README.md — requires `emsdk` active (pinned to
# 5.0.7; newer versions have a real Asyncify+exceptions regression) and a
# prebuilt third_party/gmp-wasm/{include,lib} (not checked in — rebuild
# locally per that README, or see .github/workflows/ci.yml for how CI
# builds and caches it).
# The wasm build reuses the NATIVE build's compiled stdlib unit
# (kex_prelude.beam and its Kex.* companions). Producing it means running the
# native kex through erlc, which a cross-compiled build cannot do — but
# READING it is pure parsing, and without it the checker falls back to
# extracting interfaces from .kex source, where inferred result types and
# trait bounds are simply absent. That made the same program type-check
# differently under wasm than natively. When no native build is present the
# fallback still applies, so this stays a soft dependency.
build-wasm:
	@emcmake cmake -B $(WASM_BUILD_DIR) \
		-DKEX_PREBUILT_RUNTIME_DIR=$(CURDIR)/$(BUILD_DIR)/runtime/beam
	@cmake --build $(WASM_BUILD_DIR) $(CMAKE_BUILD_JOBS)

# Only interpreter_test is run here — it's the suite this project has
# actually verified passes under wasm (187/187, matching the native suite)
# throughout the process-model/wasm work; the CLI-driving test binaries
# (repl_cli_test, color_cli_test) shell out to a native `kex` executable
# path that doesn't exist in a wasm build, so they're a native-only concern.
#
# Then the browser REPL (kex_repl_wasm) as the npm package ships it: the
# package assembled from this build, and its own tests (packages/kex/test)
# run in Node against it, across the JS boundary every embedder crosses.
test-wasm: build-wasm
	@$(WASM_NODE) $(WASM_BUILD_DIR)/interpreter_test.js
	@bash packages/kex/scripts/build.sh >/dev/null
	@npm test --silent --prefix packages/kex

# Serves the repo root so web/index.html can load ../build-wasm/kex_repl_wasm.js
# (see that file's own relative import) — must run from the repo root, not
# from inside web/. Ctrl-C to stop.
web-demo: build-wasm
	@echo "Demo running at http://localhost:8743/web/index.html (Ctrl-C to stop)"
	@$(KEX) --run tools/serve.kex 8743

# Every suite gates, on both backends: a walker/BEAM difference is a build
# failure, not a note.
test-all: test spec-orphans check-examples spec spec-prelude spec-stdlib spec-examples \
          run-examples spec-beam spec-prelude-beam spec-stdlib-beam spec-examples-beam \
          run-examples-beam spec-test-json \
          verify-hir-stdlib build-tey spec-source-interfaces

# The compiler built with AddressSanitizer and UBSan (KEX_SANITIZE), in its
# own tree: the C++ tests and the spec suites on both backends, then a short
# run of each fuzzer that feeds it input, so a use-after-free or a read past
# an end is reported where it happens. Optimized, to keep the suites
# bearable; frame pointers kept for the reports. Leak checking is off: the
# interpreter keeps its values to the end on purpose.
#
# In two parts, which CI runs on a machine each: one after the other they came
# close to its time limit, and a slow machine went past it.
.PHONY: build-sanitize test-sanitize test-sanitize-units test-sanitize-specs lower-sanitize
SANITIZE_BUILD_DIR ?= build-sanitize
SANITIZE_KEX = $(SANITIZE_BUILD_DIR)/kex
export ASAN_OPTIONS ?= detect_leaks=0:abort_on_error=0:halt_on_error=1
export UBSAN_OPTIONS ?= print_stacktrace=1:halt_on_error=1
build-sanitize:
	@cmake -B $(SANITIZE_BUILD_DIR) -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DKEX_SANITIZE=address,undefined > /dev/null
	@cmake --build $(SANITIZE_BUILD_DIR) $(CMAKE_BUILD_JOBS)

test-sanitize: test-sanitize-units test-sanitize-specs

test-sanitize-units: build-sanitize
	@$(MAKE) --no-print-directory -o build BUILD_DIR=$(SANITIZE_BUILD_DIR) SANITIZED=1 test

test-sanitize-specs: build-sanitize
	@$(MAKE) --no-print-directory -o build -o build-sanitize BUILD_DIR=$(SANITIZE_BUILD_DIR) SANITIZED=1 spec lower-sanitize
	@"$(SANITIZE_KEX)" --run-walker --no-colors -- tools/garbage.kex "$(GARBAGE_SEED)" 60 "$(SANITIZE_KEX)" "$(GARBAGE_OUTDIR)" 60000
	@"$(SANITIZE_KEX)" --run-walker --no-colors -- tools/metamorphic.kex "$(METAMORPHIC_SEED)" 30 "$(SANITIZE_KEX)" "$(METAMORPHIC_OUTDIR)" 60000 search
	@"$(SANITIZE_BUILD_DIR)/lsp_sweep" --kex "$(SANITIZE_KEX)" --out "$(LSP_SWEEP_OUTDIR)" --checks garbage,crash --timeout 300 $(wildcard examples/*.kex)

# What spec-beam runs, only lowered to Core Erlang (`-E`): the sanitizers watch
# the compiler's own lowering and emitting, and the 12 minutes erlc and the VM
# took under them are spared (spec-beam itself runs unsanitized in `test`). A
# spec may fail its check on purpose, so only a sanitizer report (exit 99) or a
# signal fails the run.
lower-sanitize: build-sanitize
	@echo "Lowering the spec suite under the sanitizers..."
	@out=$$(mktemp -d); trap 'rm -rf "$$out"' EXIT INT TERM; failed=0; lowered=0; \
	for f in $(BEAM_SPEC_FILES); do \
		if grep -q "# kex: check-only\|# kex: types-only\|# kex: skip-beam" "$$f" 2>/dev/null; then continue; fi; \
		rc=0; \
		ASAN_OPTIONS="$$ASAN_OPTIONS:exitcode=99" UBSAN_OPTIONS="$$UBSAN_OPTIONS:exitcode=99" \
			"$(SANITIZE_KEX)" -E -o "$$out" --no-colors "$$f" >"$$out/log" 2>&1 || rc=$$?; \
		if [ $$rc -eq 99 ] || [ $$rc -gt 128 ]; then \
			printf "  \033[31m✗\033[0m %s (exit %s)\n" "$$(basename $$f)" "$$rc"; sed 's/^/    /' "$$out/log" | head -40; \
			failed=$$((failed + 1)); \
		else \
			lowered=$$((lowered + 1)); \
		fi; \
	done; \
	echo "  $$lowered lowered, $$failed sanitizer failures"; \
	[ $$failed -eq 0 ]

# The checker decides every call the standard library makes: none is left
# for a backend to work out (`--verify-hir`, src/hir/).
.PHONY: verify-hir-stdlib
verify-hir-stdlib: build
	@dir=$$(mktemp -d) && "$(KEX)" --verify-hir --build-prelude "$$dir"; \
	status=$$?; rm -rf "$$dir"; exit $$status

# Harness and generator regressions, including simulated crashes/timeouts.
.PHONY: test-fuzz test-spec-beam-runner test-devirt
test-spec-beam-runner: build
	@"$(KEX)" --run-walker --no-colors tools/spec_beam_runner.spec.kex

test-fuzz: build
	@KEX="$(KEX)" "$(KEX)" --run-walker --no-colors tools/fuzz.spec.kex
	@KEX="$(KEX)" "$(KEX)" --run-walker --no-colors tools/fuzz_cli.spec.kex

# Net.HTTP.Server throughput against a local load generator (kexhq/kex#670).
# Not part of test-all: it takes a few minutes and its numbers depend on the
# machine. See tools/bench/net/run.sh.
bench-net: build
	@bash tools/bench/net/run.sh $(KEX)

test-devirt: build
	@tools/devirt-correspondence.sh "$(KEX)" $(BEAM_SPEC_FILES)

# Differential fuzzer (tools/fuzz.kex): generates correct-by-construction
# programs and requires the walker and BEAM backends to agree on every one.
# Fixed seed by default, so a failure replays with the same invocation.
FUZZ_SEED ?= 42
FUZZ_CASES ?= 400
FUZZ_OUTDIR ?= /tmp/kex-fuzz
FUZZ_BUDGET_MS ?= 15000
fuzz-differential: build
	@"$(KEX)" --run-walker --no-colors -- tools/fuzz.kex "$(FUZZ_SEED)" "$(FUZZ_CASES)" "$(KEX)" "$(FUZZ_OUTDIR)" "$(FUZZ_BUDGET_MS)"

# Garbage fuzzer (tools/garbage.kex): token soup, cut and spliced programs,
# raw bytes. Every step must answer in time, exit 0 or 1, and report what is
# wrong as a located diagnostic. A fresh seed from the clock unless
# GARBAGE_SEED is given; the run prints it, so a finding replays.
.PHONY: fuzz-garbage test-garbage
GARBAGE_SEED ?=
GARBAGE_CASES ?= 100
GARBAGE_OUTDIR ?= /tmp/kex-garbage
GARBAGE_BUDGET_MS ?= 15000
fuzz-garbage: build
	@"$(KEX)" --run-walker --no-colors -- tools/garbage.kex "$(GARBAGE_SEED)" "$(GARBAGE_CASES)" "$(KEX)" "$(GARBAGE_OUTDIR)" "$(GARBAGE_BUDGET_MS)"

test-garbage: build
	@"$(KEX)" --run-walker --no-colors tools/garbage.spec.kex

# Metamorphic checks (tools/metamorphic.kex). The gate runs the fixed
# relations that pass. The search runs every relation and mutates the spec
# programs the way a type error would: the checker must reject the result,
# or it must run alike on both backends. A fresh seed from the clock unless
# METAMORPHIC_SEED is given; the run prints it, so a finding replays.
.PHONY: test-metamorphic fuzz-metamorphic fuzz-metamorphic-coverage
METAMORPHIC_OUTDIR ?= /tmp/kex-metamorphic
METAMORPHIC_SEED ?=
METAMORPHIC_CASES ?= 40
METAMORPHIC_MODE ?= search
test-metamorphic: build
	@"$(KEX)" --run-walker --no-colors tools/metamorphic.spec.kex
	@"$(KEX)" --run-walker --no-colors -- tools/metamorphic.kex 0 10 "$(KEX)" "$(METAMORPHIC_OUTDIR)" 15000 gate

fuzz-metamorphic: build
	@"$(KEX)" --run-walker --no-colors -- tools/metamorphic.kex "$(METAMORPHIC_SEED)" "$(METAMORPHIC_CASES)" "$(KEX)" "$(METAMORPHIC_OUTDIR)" 15000 "$(METAMORPHIC_MODE)"

fuzz-metamorphic-coverage:
	@JOBS="$(JOBS)" METAMORPHIC_SEED="$(METAMORPHIC_SEED)" \
		METAMORPHIC_CASES="$(METAMORPHIC_CASES)" \
		bash tools/metamorphic_coverage.sh

# Language-server sweep (tests/lsp_sweep.cxx): asks `kex --lsp` about the
# identifiers of each file and reports where its answer contradicts the
# checker's — a hover type, a name completion should offer or must not, the
# diagnostics, a definition target. A search, not a gate; one finding per
# line, so two runs diff. LSP_SWEEP_FILES picks the files.
.PHONY: fuzz-lsp
LSP_SWEEP_FILES ?= $(wildcard examples/*.kex)
LSP_SWEEP_OUTDIR ?= /tmp/kex-lsp-sweep
LSP_SWEEP_SEED ?= 1
fuzz-lsp: build
	@"$(BUILD_DIR)/lsp_sweep" --kex "$(KEX)" --out "$(LSP_SWEEP_OUTDIR)" --seed "$(LSP_SWEEP_SEED)" $(LSP_SWEEP_FILES)

SHELL := /bin/bash

# Writes the JavaScript and LLVM IR that backend_output_test expects anew, after
# a change to what the backends write. Look at the diff before committing it.
.PHONY: update-backend-output
update-backend-output: build
	@KEX_UPDATE_BACKEND_OUTPUT=1 "$(BUILD_DIR)/backend_output_test" > /dev/null
	@git diff --stat -- tests/backend_output

# A spec that no target runs looks exactly like a passing one. `spec` and
# `spec-beam` both skip any spec/*.kex with no .expected sibling, and the
# describe/it suites live in spec/stdlib/ — so a suite dropped into spec/
# with neither was silently never executed. Nine of them had accumulated,
# one of which did not compile on BEAM at all (kexhq/kex#231).
spec-orphans:
	@orphans=""; \
	for f in spec/*.kex; do \
		[ -e "$$f" ] || continue; \
		if [ -f "$${f%.kex}.expected" ]; then continue; fi; \
		orphans="$$orphans $$f"; \
	done; \
	if [ -n "$$orphans" ]; then \
		echo "error: spec files that no target runs:"; \
		for f in $$orphans; do echo "  $$f"; done; \
		echo ""; \
		echo "Give each one a .expected golden file, or move a describe/it"; \
		echo "suite to spec/stdlib/ where spec-stdlib runs it."; \
		exit 1; \
	fi; \
	echo "No orphaned specs."

spec: build
	@echo "Running spec programs..."
	@failed=0; passed=0; \
	for f in spec/*.kex; do \
		exp_file="$${f%.kex}.expected"; \
		if [ ! -f "$$exp_file" ]; then continue; fi; \
		if [ -n "$(SANITIZED)" ] && grep -q "# kex: skip-sanitize" "$$f" 2>/dev/null; then continue; fi; \
		kex_flags="--run-walker --no-colors"; \
		if grep -q "# kex: no-check" "$$f" 2>/dev/null; then kex_flags="$$kex_flags --no-check"; fi; \
		if grep -q "# kex: check-only" "$$f" 2>/dev/null; then kex_flags="-C --no-colors"; fi; \
		if grep -q "# kex: types-only" "$$f" 2>/dev/null; then kex_flags="-C -t --no-colors"; fi; \
		if grep -q "# kex: run-beam" "$$f" 2>/dev/null; then \
			kex_flags="--run --no-colors"; \
			if grep -q "# kex: no-check" "$$f" 2>/dev/null; then kex_flags="$$kex_flags --no-check"; fi; \
		fi; \
		if grep -q "# kex: compile-run" "$$f" 2>/dev/null; then \
			tmpdir=$$(mktemp -d /tmp/kex_spec_cr_XXXXXX); \
			$(KEX) -c --no-colors -o "$$tmpdir" "$$f" > /dev/null 2>&1; \
			beamfile="$$tmpdir/kex_$$(basename "$${f%.kex}").beam"; \
			actual=$$($(KEX) --run "$$beamfile" 2>&1); \
			rm -rf "$$tmpdir"; \
		else \
		actual=$$($(KEX) $$kex_flags "$$f" 2>&1); \
		fi; \
		expected=$$(cat "$$exp_file"); \
		if [ "$$actual" = "$$expected" ]; then \
			printf "  \033[32m✓\033[0m %s\n" "$$(basename $$f)"; \
			passed=$$((passed + 1)); \
		else \
			printf "  \033[31m✗\033[0m %s\n" "$$(basename $$f)"; \
			diff <(echo "$$actual") <(echo "$$expected") | head -10 | sed 's/^/    /'; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; \
	echo "  $$passed passing, $$failed failing"; \
	[ $$failed -eq 0 ]

# `rc` is authoritative: a suite with failures now exits non-zero (see
# kex_test:maybe_print_summary and the walker's testsFailed check). The tallies
# are still scraped out of the output because this loop reports TOTALS across
# files, which no single exit status can carry.
spec-prelude: build
	@echo "Running prelude spec suite..."
	@failed=0; passed=0; \
	for f in spec/prelude/*.kex; do \
		output=$$($(KEX) --run-walker --no-colors "$$f" 2>&1); \
		rc=$$?; \
		f_passed=$$(echo "$$output" | grep -oE '[0-9]+ passed' | grep -oE '[0-9]+'); \
		f_failed=$$(echo "$$output" | grep -oE '[0-9]+ failed' | grep -oE '[0-9]+'); \
		f_passed=$${f_passed:-0}; f_failed=$${f_failed:-0}; \
		if [ "$$rc" -ne 0 ] && [ "$$f_failed" -eq 0 ]; then f_failed=1; fi; \
		if [ "$$rc" -eq 0 ] && [ "$$f_failed" -eq 0 ]; then \
			printf "  \033[32m✓\033[0m %s (%s passed)\n" "$$(basename $$f)" "$$f_passed"; \
		else \
			printf "  \033[31m✗\033[0m %s (%s passed, %s failed)\n" "$$(basename $$f)" "$$f_passed" "$$f_failed"; \
			{ echo "$$output" | grep '✗' || echo "$$output" | head -n 6; } | sed 's/^/    /'; \
		fi; \
		passed=$$((passed + f_passed)); \
		failed=$$((failed + f_failed)); \
	done; \
	echo ""; \
	echo "  $$passed passed, $$failed failed"; \
	[ $$failed -eq 0 ]

# Same gating rule as spec-beam. A spec whose subject IS the tree-walker (the
# backend predicates in kex.spec.kex, whose BEAM counterpart is
# spec/backend_predicates_beam.kex) marks itself `# kex: interpreter-only` and
# is skipped here rather than counted as a difference.
spec-prelude-beam: build
	@echo "Running prelude spec suite through BEAM..."
	@failed=0; passed=0; \
	for f in spec/prelude/*.kex; do \
		if grep -q "# kex: interpreter-only" "$$f" 2>/dev/null; then continue; fi; \
		output=$$($(TIMEOUT_SUITE) $(KEX) --run --no-colors "$$f" 2>&1); \
		rc=$$?; \
		f_passed=$$(echo "$$output" | grep -oE '[0-9]+ passed' | grep -oE '[0-9]+'); \
		f_failed=$$(echo "$$output" | grep -oE '[0-9]+ failed' | grep -oE '[0-9]+'); \
		f_passed=$${f_passed:-0}; f_failed=$${f_failed:-0}; \
		if [ "$$rc" -ne 0 ] && [ "$$f_failed" -eq 0 ]; then f_failed=1; fi; \
		if [ "$$rc" -eq 0 ] && [ "$$f_failed" -eq 0 ]; then \
			printf "  \033[32m✓\033[0m %s (%s passed)\n" "$$(basename $$f)" "$$f_passed"; \
		else \
			printf "  \033[31m✗\033[0m %s (%s passed, %s failed)\n" "$$(basename $$f)" "$$f_passed" "$$f_failed"; \
			{ echo "$$output" | grep '✗' || echo "$$output" | head -n 6; } | sed 's/^/    /'; \
		fi; \
		passed=$$((passed + f_passed)); \
		failed=$$((failed + f_failed)); \
	done; \
	echo ""; \
	echo "  $$passed passed, $$failed failed"; \
	[ $$failed -eq 0 ]

# Runs the whole spec suite through the BEAM instead of the per-file tag
# system `spec` uses, and diffs against the SAME .expected golden files —
# any mismatch means the two backends produce different output for that
# program. Skips check-only specs (those are about semantic checking, not
# runtime execution — same exclusion `spec` doesn't need since it already
# dispatches per-tag).
#
# GATING as of 2026-08-12: the suite has matched the walker on every spec for
# long enough that a new mismatch means a regression, not a known gap. The
# remaining walker/BEAM differences are representation-level (pid rendering, a
# Range printing as its item list) and live outside this suite.
# Strings are UTF-8 binaries and Chars are tagged {'Char', N}
# tuples on BEAM, so the old charlist ambiguities ([] vs "", [Int] vs
# String, Char vs Int) are gone.
#
# stdout and stderr are captured SEPARATELY and concatenated (stdout first)
# rather than merged with `2>&1`. A BEAM node writes the two streams through
# two independent ports whose flush order is not guaranteed, so a merged
# capture is a race: spec/module_scoped_make.kex produced its fatal
# `Internal error:` line between two stdout lines on one CI run and after
# them on another, from the same commit. The walker (plain C++ streams) has no
# such reordering, so the goldens all end with whatever went to stderr, and
# every spec in this suite matches under the separated capture.
spec-beam: build
	@echo "Running spec suite through BEAM..."
	@failed=0; passed=0; \
	beam_out=$$(mktemp); beam_err=$$(mktemp); \
	trap 'rm -f "$$beam_out" "$$beam_err"' EXIT INT TERM; \
	for f in $(BEAM_SPEC_FILES); do \
		exp_file="$${f%.kex}.expected"; \
		if [ ! -f "$$exp_file" ]; then continue; fi; \
		if grep -q "# kex: check-only" "$$f" 2>/dev/null; then continue; fi; \
		if grep -q "# kex: types-only" "$$f" 2>/dev/null; then continue; fi; \
		if grep -q "# kex: skip-beam" "$$f" 2>/dev/null; then continue; fi; \
		rc=0; \
		$(TIMEOUT_BEAM_SPEC) $(KEX) --run --no-colors "$$f" >"$$beam_out" 2>"$$beam_err" || rc=$$?; \
		if [ $$rc -eq 124 ] || [ $$rc -eq 137 ]; then \
			printf "  Retrying %s after a timeout\n" "$$(basename $$f)"; \
			rc=0; \
			$(TIMEOUT_BEAM_SPEC) $(KEX) --run --no-colors "$$f" >"$$beam_out" 2>"$$beam_err" || rc=$$?; \
		fi; \
		if [ $$rc -eq 124 ] || [ $$rc -eq 137 ]; then \
			printf "  \033[31m✗\033[0m %s (BEAM timed out twice)\n" "$$(basename $$f)"; \
			failed=$$((failed + 1)); \
			continue; \
		fi; \
		actual=$$(cat "$$beam_out" "$$beam_err"); \
		expected=$$(cat "$$exp_file"); \
		if [ "$$actual" = "$$expected" ]; then \
			printf "  \033[32m✓\033[0m %s\n" "$$(basename $$f)"; \
			passed=$$((passed + 1)); \
		else \
			printf "  \033[31m✗\033[0m %s (BEAM output differs)\n" "$$(basename $$f)"; \
			diff <(echo "$$actual") <(echo "$$expected") | head -10 | sed 's/^/    /'; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; \
	echo "  $$passed matching, $$failed differing"; \
	[ $$failed -eq 0 ]

# The same programs, and the examples against the interpreter, through the
# backends beside BEAM: as JavaScript with Node, and as native programs with
# clang. spec/browser.known and spec/native.known list what does not work yet
# (tools/spec-backend.sh). BACKEND_SPEC_FILES picks the programs.
BACKEND_SPEC_FILES ?= $(wildcard spec/*.kex) $(wildcard examples/*.kex)
spec-browser spec-native: spec-%: build
	@echo "Running specs and examples through the $* backend..."
	@tools/spec-backend.sh "$(KEX)" $* $(JOBS) $(BACKEND_SPEC_FILES)

# Same idea, but through the wasm-built `kex` CLI (via Node, using
# NODERAWFS for real file access — see CMakeLists.txt) instead of BEAM —
# this is the SAME tree-walker as native, so it's expected to match very
# closely; any mismatch here is more likely a genuine wasm-specific
# regression worth investigating, not a documented feature gap.
# Every spec checked twice: against the compiled standard-library interfaces
# and, with KEX_SOURCE_INTERFACES=1, against the ones read from source, which
# the browser REPL checks with (it has no runtime beams). The two must agree
# (kexhq/kex#1586). spec/source_interfaces.known lists the specs that do not
# yet, with the first error the source-only check gives; a new difference
# fails, and so does a listed spec that agrees now: take it off the list.
SOURCE_INTERFACES_KNOWN := spec/source_interfaces.known
spec-source-interfaces: build
	@echo "Checking specs against source-read interfaces..."
	@out=$$(mktemp -d); \
	for f in spec/*.kex; do \
		grep -q "# kex: no-check" "$$f" 2>/dev/null || echo "$$f"; \
	done | OUT="$$out" KEX_BIN="$(KEX)" xargs -n 1 -P $(JOBS) sh -c ' \
		name=$$(basename "$$1" .kex); \
		"$$KEX_BIN" -C --no-colors "$$1" > "$$OUT/$$name.compiled" 2>&1; \
		KEX_SOURCE_INTERFACES=1 "$$KEX_BIN" -C --no-colors "$$1" > "$$OUT/$$name.source" 2>&1; \
		true' check; \
	agreed=0; new=0; fixed=0; known=0; \
	for compiled in "$$out"/*.compiled; do \
		name=$$(basename "$$compiled" .compiled); \
		listed=$$(grep -c "^$$name[[:space:]]" $(SOURCE_INTERFACES_KNOWN)); \
		if cmp -s "$$compiled" "$$out/$$name.source"; then \
			if [ "$$listed" -gt 0 ]; then \
				printf "  \033[31m✗\033[0m %s agrees now: remove it from %s\n" "$$name" "$(SOURCE_INTERFACES_KNOWN)"; \
				fixed=$$((fixed + 1)); \
			else \
				agreed=$$((agreed + 1)); \
			fi; \
		elif [ "$$listed" -gt 0 ]; then \
			known=$$((known + 1)); \
		else \
			printf "  \033[31m✗\033[0m %s\n" "$$name"; \
			diff "$$compiled" "$$out/$$name.source" | head -10 | sed 's/^/    /'; \
			new=$$((new + 1)); \
		fi; \
	done; \
	rm -rf "$$out"; \
	echo ""; \
	echo "  $$agreed agreeing, $$known known differences, $$new new, $$fixed fixed"; \
	[ $$new -eq 0 ] && [ $$fixed -eq 0 ]

spec-wasm: build-wasm
	@echo "Running spec suite through the wasm-built kex CLI (via Node)..."
	@failed=0; passed=0; \
	for f in spec/*.kex; do \
		exp_file="$${f%.kex}.expected"; \
		if [ ! -f "$$exp_file" ]; then continue; fi; \
		kex_flags="--run-walker --no-colors"; \
		if grep -q "# kex: no-check" "$$f" 2>/dev/null; then kex_flags="$$kex_flags --no-check"; fi; \
		if grep -q "# kex: check-only" "$$f" 2>/dev/null; then kex_flags="-C --no-colors"; fi; \
		if grep -q "# kex: types-only" "$$f" 2>/dev/null; then kex_flags="-C -t --no-colors"; fi; \
		if grep -q "# kex: run-beam" "$$f" 2>/dev/null; then continue; fi; \
		if grep -q "# kex: skip-wasm" "$$f" 2>/dev/null; then continue; fi; \
		actual=$$($(TIMEOUT_SPEC) $(WASM_NODE) $(WASM_BUILD_DIR)/kex.js $$kex_flags "$$f" 2>&1); \
		expected=$$(cat "$$exp_file"); \
		if [ "$$actual" = "$$expected" ]; then \
			printf "  \033[32m✓\033[0m %s\n" "$$(basename $$f)"; \
			passed=$$((passed + 1)); \
		else \
			printf "  \033[31m✗\033[0m %s\n" "$$(basename $$f)"; \
			diff <(echo "$$actual") <(echo "$$expected") | head -10 | sed 's/^/    /'; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; \
	echo "  $$passed passing, $$failed failing"; \
	[ $$failed -eq 0 ]

# The machine-readable reporting modes of kexhq/kex#199 — what an editor's
# test explorer reads. Each mode is checked against a golden AND, separately,
# the two backends are diffed against each other: the shape is a contract, and
# a tool cannot care which backend ran the suite. Durations are normalised
# away; nothing else is, deliberately — the source locations are the whole
# point of these records, so a drift in them must fail here.
#
# The fixture lives in spec/test_explorer/ rather than spec/, so the suites
# that glob `spec/*.kex` leave it alone: it fails two cases on purpose.
TEST_JSON_FIXTURE := spec/test_explorer/reporting.spec.kex
TEST_JSON_NORMALISE := sed -E 's/"durationMs":[0-9.]+/"durationMs":0/'

spec-test-json: build
	@echo "Checking the JSON test-reporting modes (--test-json/--test-list/--test-only)..."
	@failed=0; \
	for case in "json:--test-json" "list:--test-list" \
	            "only:--test-json --test-only 'reporting > nested'"; do \
		name=$${case%%:*}; flags=$${case#*:}; \
		golden="spec/test_explorer/reporting.$$name.expected"; \
		walker=$$(eval $(TIMEOUT_SPEC) $(KEX) --run-walker --no-colors $$flags "$(TEST_JSON_FIXTURE)" 2>&1 | $(TEST_JSON_NORMALISE)); \
		beam=$$(eval $(TIMEOUT_SPEC) $(KEX) --run --no-colors $$flags "$(TEST_JSON_FIXTURE)" 2>&1 | $(TEST_JSON_NORMALISE)); \
		expected=$$(cat "$$golden"); \
		for backend in walker beam; do \
			actual=$$(if [ "$$backend" = walker ]; then echo "$$walker"; else echo "$$beam"; fi); \
			if [ "$$actual" = "$$expected" ]; then \
				printf "  \033[32m✓\033[0m %s (%s)\n" "$$name" "$$backend"; \
			else \
				printf "  \033[31m✗\033[0m %s (%s differs from %s)\n" "$$name" "$$backend" "$$golden"; \
				diff <(echo "$$actual") <(echo "$$expected") | head -10 | sed 's/^/    /'; \
				failed=$$((failed + 1)); \
			fi; \
		done; \
	done; \
	echo ""; \
	[ $$failed -eq 0 ]

spec-stdlib: build
	@echo "Running opt-in stdlib spec suite..."
	@failed=0; passed=0; \
	for f in spec/stdlib/*.kex; do \
		kex_flags="--run-walker --no-colors"; \
		if grep -q "# kex: no-check" "$$f" 2>/dev/null; then kex_flags="$$kex_flags --no-check"; fi; \
		output=$$($(KEX) $$kex_flags "$$f" 2>&1); \
		rc=$$?; \
		f_passed=$$(echo "$$output" | grep -oE '[0-9]+ passed' | grep -oE '[0-9]+'); \
		f_failed=$$(echo "$$output" | grep -oE '[0-9]+ failed' | grep -oE '[0-9]+'); \
		f_passed=$${f_passed:-0}; f_failed=$${f_failed:-0}; \
		if [ "$$rc" -ne 0 ] && [ "$$f_failed" -eq 0 ]; then f_failed=1; fi; \
		if [ "$$rc" -eq 0 ] && [ "$$f_failed" -eq 0 ]; then \
			printf "  \033[32m✓\033[0m %s (%s passed)\n" "$$(basename $$f)" "$$f_passed"; \
		else \
			printf "  \033[31m✗\033[0m %s (%s passed, %s failed)\n" "$$(basename $$f)" "$$f_passed" "$$f_failed"; \
			{ echo "$$output" | grep '✗' || echo "$$output" | head -n 6; } | sed 's/^/    /'; \
		fi; \
		passed=$$((passed + f_passed)); failed=$$((failed + f_failed)); \
	done; \
	echo ""; echo "  $$passed passed, $$failed failed"; [ $$failed -eq 0 ]

# examples/*.spec.kex, on both backends (kexhq/kex#164). Unlike the loops
# above, a spec that exits non-zero without reporting a count (a type error,
# a crash) is a failure too, not a silent zero.
spec-examples-beam: BACKEND_FLAGS = --run
spec-examples-beam: BACKEND_NAME = through BEAM
spec-examples: BACKEND_FLAGS = --run-walker
spec-examples: BACKEND_NAME = on the walker
spec-examples spec-examples-beam: build
	@echo "Running example specs $(BACKEND_NAME)..."
	@failed=0; passed=0; \
	for f in examples/*.spec.kex; do \
		if [ "$(BACKEND_FLAGS)" = "--run" ] && grep -q "# kex: interpreter-only" "$$f" 2>/dev/null; then continue; fi; \
		kex_flags="$(BACKEND_FLAGS) --no-colors"; \
		output=$$($(KEX) $$kex_flags "$$f" 2>&1); \
		rc=$$?; \
		f_passed=$$(echo "$$output" | grep -oE '[0-9]+ passed' | grep -oE '[0-9]+'); \
		f_failed=$$(echo "$$output" | grep -oE '[0-9]+ failed' | grep -oE '[0-9]+'); \
		f_passed=$${f_passed:-0}; f_failed=$${f_failed:-0}; \
		if [ "$$rc" -ne 0 ] && [ "$$f_failed" -eq 0 ]; then f_failed=1; fi; \
		if [ "$$f_failed" -eq 0 ]; then \
			printf "  \033[32m✓\033[0m %s (%s passed)\n" "$$(basename $$f)" "$$f_passed"; \
		else \
			printf "  \033[31m✗\033[0m %s (%s passed, %s failed)\n" "$$(basename $$f)" "$$f_passed" "$$f_failed"; \
			echo "$$output" | grep -E '✗|error' | sed 's/^/    /'; \
		fi; \
		passed=$$((passed + f_passed)); failed=$$((failed + f_failed)); \
	done; \
	echo ""; echo "  $$passed passed, $$failed failed"; [ $$failed -eq 0 ]

spec-stdlib-beam: build
	@echo "Running opt-in stdlib spec suite through BEAM..."
	@failed=0; passed=0; \
	for f in spec/stdlib/*.kex; do \
		if grep -q "# kex: interpreter-only" "$$f" 2>/dev/null; then continue; fi; \
		if grep -q "# kex: skip-beam" "$$f" 2>/dev/null; then continue; fi; \
		kex_flags="--run --no-colors"; \
		if grep -q "# kex: no-check" "$$f" 2>/dev/null; then kex_flags="$$kex_flags --no-check"; fi; \
		output=$$($(KEX) $$kex_flags "$$f" 2>&1); \
		rc=$$?; \
		f_passed=$$(echo "$$output" | grep -oE '[0-9]+ passed' | grep -oE '[0-9]+'); \
		f_failed=$$(echo "$$output" | grep -oE '[0-9]+ failed' | grep -oE '[0-9]+'); \
		f_passed=$${f_passed:-0}; f_failed=$${f_failed:-0}; \
		if [ "$$rc" -ne 0 ] && [ "$$f_failed" -eq 0 ]; then f_failed=1; fi; \
		if [ "$$rc" -eq 0 ] && [ "$$f_failed" -eq 0 ]; then \
			printf "  \033[32m✓\033[0m %s (%s passed)\n" "$$(basename $$f)" "$$f_passed"; \
		else \
			printf "  \033[31m✗\033[0m %s (%s passed, %s failed)\n" "$$(basename $$f)" "$$f_passed" "$$f_failed"; \
			{ echo "$$output" | grep '✗' || echo "$$output" | head -n 6; } | sed 's/^/    /'; \
		fi; \
		passed=$$((passed + f_passed)); failed=$$((failed + f_failed)); \
	done; \
	echo ""; echo "  $$passed passed, $$failed failed"; [ $$failed -eq 0 ]

# Type-check every example (kexhq/kex#226). `parse` only proves they parse,
# and the example specs only run the files that have specs, so a type error in
# any other example went unnoticed until someone ran it by hand.
check-examples: build
	@echo "Type-checking all examples..."
	@failed=0; passed=0; \
	for f in $$(find examples -name '*.kex' | sort); do \
		if output=$$($(KEX) --check --no-colors "$$f" 2>&1); then \
			passed=$$((passed + 1)); \
		else \
			printf "  \033[31m✗\033[0m %s\n" "$$f"; \
			echo "$$output" | grep error | head -3 | sed 's/^/    /'; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; echo "  $$passed passed, $$failed failed"; [ $$failed -eq 0 ]

# Run every example that is not a spec, on each backend, and fail on a non-zero
# exit. Only that: the output is not compared, the example specs check that.
# A file's own markers say how it runs:
#   # kex: run-beam          BEAM only (Erlang interop, real sockets)
#   # kex: interpreter-only  the walker only
#   # kex: runs-forever      a server or clock: passes if still running after
#                            RUN_FOREVER_SECONDS (needs `timeout`)
#   # kex: needs-display     opens a window: type-checked by check-examples,
#                            never run here (CI has no display)
#   # kex: allow-mocks       uses Mock.* outside a spec
#   # kex: args 1 2 3        the program's arguments
RUN_EXAMPLE_TIMEOUT ?= 60
RUN_FOREVER_SECONDS ?= 3
run-examples-beam: BACKEND_FLAGS = --run
run-examples-beam: BACKEND_NAME = through BEAM
run-examples-beam: BACKEND_SKIP = interpreter-only
run-examples: BACKEND_FLAGS = --run-walker
run-examples: BACKEND_NAME = on the walker
run-examples: BACKEND_SKIP = run-beam
run-examples run-examples-beam: build
	@echo "Running examples $(BACKEND_NAME)..."
	@failed=0; passed=0; skipped=0; \
	for f in $$(find examples -name '*.kex' ! -name '*.spec.kex' | sort); do \
		if grep -q "# kex: $(BACKEND_SKIP)" "$$f"; then skipped=$$((skipped + 1)); continue; fi; \
		if grep -q "# kex: needs-display" "$$f"; then skipped=$$((skipped + 1)); continue; fi; \
		flags="$(BACKEND_FLAGS) --no-colors"; \
		if grep -q "# kex: allow-mocks" "$$f"; then flags="$$flags --allow-mocks"; fi; \
		args=$$(sed -n 's/^# kex: args //p' "$$f" | head -1); \
		limit=$(RUN_EXAMPLE_TIMEOUT); forever=0; \
		if grep -q "# kex: runs-forever" "$$f"; then \
			if [ -z "$(TIMEOUT_CMD)" ]; then skipped=$$((skipped + 1)); continue; fi; \
			limit=$(RUN_FOREVER_SECONDS); forever=1; \
		fi; \
		rc=0; \
		output=$$($(if $(TIMEOUT_CMD),$(TIMEOUT_CMD) --kill-after=5 $$limit,) $(KEX) $$flags "$$f" $$args </dev/null 2>&1) || rc=$$?; \
		if [ $$rc -eq 0 ] || { [ $$forever -eq 1 ] && [ $$rc -eq 124 ]; }; then \
			passed=$$((passed + 1)); \
		else \
			if [ $$rc -eq 124 ]; then why="timed out after $${limit}s"; else why="exit $$rc"; fi; \
			printf "  \033[31m✗\033[0m %s (%s)\n" "$$f" "$$why"; \
			echo "$$output" | grep -v 'issues/new' | tail -3 | sed 's/^/    /'; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; echo "  $$passed passed, $$failed failed, $$skipped skipped"; [ $$failed -eq 0 ]

parse: build
	@echo "Parsing all examples..."
	@failed=0; passed=0; \
	for f in examples/*.kex; do \
		if $(KEX) -p "$$f" > /dev/null 2>&1; then \
			printf "  \033[32m✓\033[0m %s\n" "$$(basename $$f)"; \
			passed=$$((passed + 1)); \
		else \
			printf "  \033[31m✗\033[0m %s\n" "$$(basename $$f)"; \
			$(KEX) -p "$$f" 2>&1 | head -1 | sed 's/^/    /'; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; \
	echo "  $$passed passing, $$failed failing"; \
	[ $$failed -eq 0 ]

repl: build
	@$(KEX)

run: build
	@$(KEX) $(F)

check: build
	@$(KEX) --check $(F)

install:
	@test -x "$(KEX)" || { echo "Missing $(KEX). Run 'make build' first."; exit 1; }
	@mkdir -p "$(BINDIR)"
	@mkdir -p "$(STDLIBDIR)"
	@install -m 755 "$(KEX)" "$(BINDIR)/kex"
	@cp -R src/stdlib/. "$(STDLIBDIR)/"
	@if [ -d "$(BUILD_DIR)/runtime/beam" ]; then \
		mkdir -p "$(PREFIX)/share/kex/runtime"; \
		install -m 644 "$(BUILD_DIR)"/runtime/beam/*.beam "$(PREFIX)/share/kex/runtime/"; \
		for file in kex_stdlib_interfaces.bin kex_stdlib_functions.bin; do \
			if [ -f "$(BUILD_DIR)/runtime/beam/$$file" ]; then \
				install -m 644 "$(BUILD_DIR)/runtime/beam/$$file" "$(PREFIX)/share/kex/runtime/"; \
			fi; \
		done; \
	fi
	@echo "Installed kex to $(BINDIR) and standard library to $(STDLIBDIR)"

uninstall:
	@rm -f "$(BINDIR)/kex"
	@rm -rf "$(STDLIBDIR)"
	@rm -f "$(PREFIX)/share/kex/runtime"/*.beam
	@rm -f "$(PREFIX)/share/kex/runtime/kex_stdlib_interfaces.bin"
	@rm -f "$(PREFIX)/share/kex/runtime/kex_stdlib_functions.bin"
	@rmdir "$(STDLIBDIR)" 2>/dev/null || true
	@echo "Removed kex from $(BINDIR) and standard library from $(STDLIBDIR)"

clean:
	@rm -rf "$(BUILD_DIR)" "$(WASM_BUILD_DIR)" packages/kex/dist

# Tey's own suites. Run through the BEAM backend because that is how Tey
# actually runs — `tey` is compiled to .beam by the release — and because the
# tree-walker cannot currently resolve a prelude module (FS) from inside a
# `foul module` loaded via --source-root, which is a walker gap rather than
# anything about Tey.
#
# --source-root tey/src puts Tey.* on the module path without a package
# install, so the suites run straight from a checkout.
#
# Not folded into `test-all`: Tey needs erlc, and `make test` is expected to
# work on a machine that only builds the compiler.
#
# console.spec.kex runs Tey through its launcher, from tey/ebin.
spec-tey: build-tey
	@echo "Running Tey spec suite through BEAM..."
	@failed=0; passed=0; \
	for f in tey/spec/*.spec.kex; do \
		output=$$($(KEX) --run --no-colors --source-root tey/src "$$f" 2>&1); \
		rc=$$?; \
		f_passed=$$(echo "$$output" | grep -oE '[0-9]+ passed' | grep -oE '[0-9]+'); \
		f_failed=$$(echo "$$output" | grep -oE '[0-9]+ failed' | grep -oE '[0-9]+'); \
		f_passed=$${f_passed:-0}; f_failed=$${f_failed:-0}; \
		if [ "$$rc" -ne 0 ] && [ "$$f_failed" -eq 0 ]; then f_failed=1; fi; \
		if [ "$$rc" -eq 0 ] && [ "$$f_failed" -eq 0 ]; then \
			printf "  \033[32m✓\033[0m %s (%s passed)\n" "$$(basename $$f)" "$$f_passed"; \
		else \
			printf "  \033[31m✗\033[0m %s (%s passed, %s failed)\n" "$$(basename $$f)" "$$f_passed" "$$f_failed"; \
			{ echo "$$output" | grep '✗' || echo "$$output" | head -n 6; } | sed 's/^/    /'; \
		fi; \
		passed=$$((passed + f_passed)); failed=$$((failed + f_failed)); \
	done; \
	echo ""; echo "  $$passed passed, $$failed failed"; [ $$failed -eq 0 ]

# kexhq/kex#279: `tey/bin/tey` backgrounds `erl` (so a terminal's Ctrl+C can
# become the SIGTERM that runs kex_child_guard), and per POSIX an
# asynchronous list's stdin is /dev/null unless the command redirects it
# explicitly — so every interactive prompt Tey has silently took its
# default, even on a real terminal, until the launcher script redirected its
# own real stdin back in. Nothing that calls into kex_lib directly (every
# other test here) exercises tey/bin/tey's own process plumbing at all, and
# a pipe does not reproduce the bug either — only a real pty does. Compiles
# its own two-line throwaway program rather than driving `tey new`, so it
# does not need a working Tey build (build-tey, below) to catch a stdin
# regression in the launcher.
.PHONY: test-tey-launcher
test-tey-launcher: build
	@ruby tools/test-tey-pty-prompt.rb "$(KEX)" tey/bin/tey

# kexhq/kex#572: System.stream runs its child on the caller's own stdin,
# stdout and stderr, on both backends, which is how `tey console` gives its
# REPL a terminal. The spec suites capture through pipes and feed no stdin,
# so only a real pty shows the child a terminal; stderr is captured apart
# from stdout here too, which one golden file cannot ask.
.PHONY: test-process-stream-pty
test-process-stream-pty: build
	@ruby tools/test-process-stream-pty.rb "$(KEX)"

# Compiling Tey is itself a test: it is written in Kex, so a change to the
# compiler can break it, and until this existed the FIRST thing to find out
# was the release — `make -C tey install` runs in release.yml and nowhere
# else. A Tey that does not compile stopped a release rather than a pull
# request.
build-tey: build tey-run
	@$(MAKE) -C tey build KEX=../$(KEX)

# The Tey launcher for a checkout, as opposed to an install. `tey/bin/tey` is
# the INSTALLED one: it takes the directory above itself as $PREFIX and looks
# for the .beam files under $PREFIX/lib/kex/tey/ebin, which is the layout
# `make -C tey install` creates and nothing a checkout has. Run straight from
# the tree it finds no kex_main and reports that Tey "was built with a newer
# Erlang/OTP" — a hardcoded guess at the cause, and the wrong one here.
#
# So point it at the tree instead. TEY_EBIN and TEY_KEX are both `${VAR:-...}`
# defaults inside the scripts that read them, so exporting them here wins
# without touching either, and passing either one in still overrides this.
# TEY_KEX is what makes `./tey-run` use the compiler this checkout just built
# rather than whatever `tey kex use` selected globally.
ERL ?= $(shell dir=$$(dirname "$$(command -v erlc 2>/dev/null || echo erlc)"); \
         if [ -x "$$dir/erl" ]; then echo "$$dir/erl"; else command -v erl; fi)

tey-run: tey/bin/tey Makefile
	@printf '%s\n' \
	  '#!/bin/sh' \
	  '# GENERATED by the top-level Makefile — do not edit, run `make tey-run`.' \
	  '#' \
	  '# Runs Tey out of this checkout: the .beam files `make build-tey` wrote' \
	  '# to tey/ebin, driven by the kex in build/. Both are overridable —' \
	  '# TEY_EBIN, TEY_KEX and TEY_ERL are read here and by tey/bin/tey.' \
	  'set -eu' \
	  'ROOT=$$(CDPATH= cd -- "$$(dirname -- "$$0")" && pwd)' \
	  '' \
	  'TEY_EBIN=$${TEY_EBIN:-"$$ROOT/tey/ebin"}' \
	  'if [ ! -f "$$TEY_EBIN/kex_main.beam" ]; then' \
	  '  echo "tey-run: no Tey build in $$TEY_EBIN — run: make build-tey" >&2' \
	  '  exit 1' \
	  'fi' \
	  'export TEY_EBIN' \
	  '' \
	  '# The compiler this checkout builds, not the one `tey kex use` selected.' \
	  'TEY_KEX=$${TEY_KEX:-"$$ROOT/$(KEX)"}' \
	  'if [ ! -x "$$TEY_KEX" ]; then' \
	  '  echo "tey-run: no kex at $$TEY_KEX — run: make build" >&2' \
	  '  exit 1' \
	  'fi' \
	  'export TEY_KEX' \
	  '' \
	  '# The erl beside the erlc that compiled tey/ebin: a .beam cannot be' \
	  '# loaded by an older runtime than the one that produced it.' \
	  'TEY_ERL=$${TEY_ERL:-"$(ERL)"}' \
	  'export TEY_ERL' \
	  '' \
	  'exec "$$ROOT/tey/bin/tey" "$$@"' > $@
	@chmod +x $@
	@echo "Wrote ./tey-run (TEY_EBIN=tey/ebin, TEY_KEX=$(KEX), TEY_ERL=$(ERL))"

# The generated reference for THIS checkout, unreleased versions only — the
# every-tag rebuild is what CI runs (.github/workflows/docs.yml), and that
# needs a full git history plus a worktree per tag. Output defaults to
# ../docs/generated, the generated/ directory of a kexhq/docs checkout beside
# this one, so `marq dev ../docs` shows it inside the site; pass a directory
# as O= to put it elsewhere. The site itself (guide, landing page, theme) is
# authored and built in kexhq/docs with Marqraft.
#
# Both the stdlib and Tey are built. Neither is discovered: the stdlib is not
# a Tey package at all, so tools/build-docs.sh states each one's name and
# version explicitly rather than letting docgen read a package.kex that
# happens to be in the current directory (see the comments there).
docs: build-tey
	@SKIP_TAGS=1 tools/build-docs.sh $(O)
