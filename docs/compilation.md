# Compilation

## Backends today

Kex runs two ways today:

- **BEAM** (default) — a lowering IR (`src/ir/`) emits Core Erlang, which
  `erlc` turns into `.beam`. `kex file.kex` compiles and runs it, `kex -c`
  compiles only, `kex -E` emits `.core` without invoking `erlc`.
- **Tree-walk interpreter** — `kex -R file.kex`. At full spec parity with the
  BEAM backend.

The interpreter is *also* compiled to WebAssembly via Emscripten to power the
in-browser REPL (`web/index.html`) — note that this is the interpreter running
in wasm, **not** Kex source compiled to wasm.

## Layered backends (potential future)

Directions considered but not built:
- Compiling Kex source directly to WASM (bare: basic IO; + runtime: processes, scheduling)
- Full OTP-style distribution on BEAM (multi-node)
- Native/LLVM for maximum performance

> Capability inference and pragmas below describe intended design and are **not
> yet implemented** — `foul` tracking is enforced at the semantic pass, but
> capability declarations are not read. Compiled metaprogramming IS built; see
> `docs/compiled-eval.md`.

## Capability Requirements

The compiler infers what capabilities each module needs:

- `IO` — file, network, stdin/stdout
- `Process` — spawn, receive, supervision
- `Distribution` — multi-node processes
- `Env` — environment variables
- `FFI` — foreign function calls

The build config declares what the target supports:

```
target: wasm
capabilities: [IO]
```

If a module in the dependency graph needs `Process` but the target only supports `IO`, that's a compile error.

## Optional Pragma

For documentation or as an intentional constraint:

```kex
#[Require Process, IO]
module MyServer do
  ...
end
```

The compiler would error if you accidentally add IO to a module you intended to keep pure.

## Compiled Metaprogramming

The `compiled` block runs at compile time before type-checking:

1. Compiler collects all declarations
2. Expands `compiled` blocks (pure computation), hoisting what survives into
   the enclosing scope so no `compiled` block reaches any later stage
3. Type-checks everything, including generated code

Step 2's hoist is what makes step 3 true: the type checker walks past a
`compiled` block, so before it existed nothing inside one was ever checked.

Compile-time code is pure, with no exceptions: a call that reaches outside
the program (the environment, a file, the clock, the terminal, a process, the
network) is refused before it runs, with KEXEC-0060 at the call. The same
source and compiler build the same program, whatever shell runs them.

## Compiler Implementation

The compiler is written in C++20, with a tree-walk interpreter and a Core Erlang (BEAM) codegen backend, plus an Emscripten/WASM build of the interpreter. Structure:

```
src/
  lexer/       — tokenizer
  parser/      — recursive descent parser
  ast/         — AST node types
  semantic/    — SemanticDB, collect/resolve passes, typechecker, traits
  interpreter/ — tree-walk interpreter, fiber/scheduler process runtime, stdlib
  ir/          — lowering IR + IR→Core Erlang emitter
  common/      — shared helpers (color, completion, prelude loader)
  prelude/     — prelude .kex sources
  main.cxx     — CLI entry point
```
