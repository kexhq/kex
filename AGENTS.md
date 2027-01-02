# Kex Language Compiler

Kex is a functional programming language with Ruby-like syntax, UFCS (Uniform Function Call Syntax), immutability by default, and an Elixir-style process model. File extension: `.kex`.

## Build

```
cmake -B build -G "Unix Makefiles"
cmake --build build
```

Run: `./build/kex <file.kex>`

That build sets no `CMAKE_BUILD_TYPE`, so it is unoptimized: quick to rebuild
after an edit, slow to run (the tree-walk interpreter about 10x slower, the
checker about 5x). For running the suites or measuring anything, build an
optimized copy beside it and point `make` at it:

```
cmake -B cmake-build-release -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build cmake-build-release
make BUILD_DIR=cmake-build-release test-all
```

CI, the Docker images and releases build with `-DCMAKE_BUILD_TYPE=Release`.

### Emscripten/wasm build

Powers `web/index.html`'s in-browser REPL. Requires `emsdk` active, pinned to
**5.0.7** (not Homebrew's Emscripten — see `third_party/gmp-wasm/README.md`
for a real regression in newer versions), plus two prebuilt static
dependencies: `third_party/gmp-wasm/{include,lib}` and
`third_party/pcre2-wasm/{include,lib}` (both gitignored rather than vendored;
each directory's README.md has its build recipe). CI builds and caches both
from scratch; see `.github/workflows/ci.yml`'s `wasm` job.

```
make build-wasm   # emcmake cmake -B build-wasm && cmake --build build-wasm
make test-wasm    # + runs the interpreter test suite via Node
```

## Project Structure

- `grammar.ebnf` — formal grammar specification (EBNF)
- `examples/` — example `.kex` source files covering all language features
- `src/` — compiler source (C++20)
  - `src/lexer/` — tokenizer (token.hxx/cxx, lexer.hxx/cxx)
  - `src/parser/` — recursive descent parser (parser.hxx/cxx)
  - `src/ast/` — AST node types (ast.hxx)
  - `src/semantic/` — semantic analysis: analyzer, typechecker, traits, module rules, the name index tooling reads
  - `src/lsp/` — language server; `workspace` holds its documents
  - `src/interpreter/` — tree-walk interpreter, fiber/scheduler process runtime, stdlib (stdlib/)
  - `src/ir/` — lowering IR + IR→Core Erlang emitter (ir.hxx, lower, emit_core)
  - `src/common/` — shared helpers (color, completion, prelude_loader)
  - `src/help/` — `kex -s <Name>`: stdlib help read from the stdlib sources
  - `src/skill/` — `kex --skill`: embeds the guide for models writing Kex into the binary
- `plugins/kex/` — the Claude Code plugin. Its `skills/kex/*.md` are the guide: the same files `kex --skill` prints, and every example in them is run by `skill_test`
- `.claude-plugin/marketplace.json` — lists that plugin, so the repository is its own marketplace
  - `src/stdlib/` — standard-library `.kex` sources; `prelude.kex` selects the automatically visible subset
  - `src/main.cxx` — CLI entry point

## Code Style

- Never let Python, JavaScript, TypeScript into the repository. The one exception is the browser backend's runtime, in TypeScript, and its tests (`docs/backend-design.md`).
- C++20
- Formatted by clang-format 20 per `.clang-format`: run `make format` after editing C++ (it uses `clang-format-20` from PATH when there is one, else plain `clang-format`, which must then be version 20); CI's `format` job (`make format-check`) fails on unformatted code
  - `make format` only touches files git tracks (`git ls-files`), so a new `.cxx`/`.hxx` is skipped until it is `git add`ed: add new files first, then format
  - Run `make format-check` before every commit, and do not push while it reports anything
- File extensions: `.hxx` (headers), `.cxx` (source)
- camelCase for function names
- `m_member` for class members
- `auto foo() -> ReturnType` trailing return style
- Namespace: `kex`

## Type checking: resolve names, never match text

The checker, the backends and the tooling decide what a name means by
resolving it, never by its spelling:

- A written name is resolved once, through scope (`using` with `only:`/`except:`/`as:`,
  enclosing modules, the prelude's automatic imports), to an identity: what it
  declares and where. Everything after that works on the identity.
- Never take a name apart or glue one together to decide something: no
  `rfind('.')`/`substr` to get a "bare" or "owner" part, no `module + "." + name` to
  build a key to look up, no "try the full name, then its last segment" fallback,
  no "the only declaration with this bare name" guess. Two declarations with the
  same spelling are different things, and text cannot tell them apart.
- Tables are keyed by identity, not by whatever spellings happen to reach them.
  "Does a string like this exist in some table?" is not a type check.
- Tooling (LSP, help) takes the checker's answers (what a name resolved to,
  which overload a call selected), rather than looking names up again with
  exclusions.

## Commit style
Make the commits brief, always do modifications via PRs. Always make the PR descriptions detailed.

### Kex (`.kex` sources)
Use the `STYLE.md` file for concrete rules and examples for Kex code (`.kex` files).

## Current Status

Lexer, parser, AST, semantic analysis, tree-walk interpreter, the Elixir-style process runtime (fibers/scheduler), and BEAM codegen (lowering IR → Core Erlang) are all implemented. Type checker runs by default (`--no-check` to skip). Traits, currying (`~`), arbitrary-precision integers (GMP), and a rich stdlib are implemented.

Compile-time metaprogramming (`compiled do ... end`) is implemented: constants inlined at their use sites, `let %name` / `type %name` / `make %name` declaration generation, and builder-chain collapse that evaluates a fully-determined expression during compilation and reifies the result — carrying free runtime variables through as placeholders. `--collapse-report` says what collapsed and why the rest did not. See `docs/compiled-eval.md`.

The module system and packaging are implemented: each Kex module compiles to its own BEAM module (`Kex.Inventory`, `Kex.Inventory.Pricing`), `using` takes `only:` / `except:` / `as:`, and Tey (`tey/`) resolves transitive dependencies under Kex and OTP version constraints. (The `.kexo` binary IR/distribution format is dropped.)
