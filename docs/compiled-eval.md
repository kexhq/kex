# Compile-Time Expression Evaluation

> 📋 **Design doc — mostly built.** This is the original sketch, kept for its
> reasoning. Where what exists deviates from it is listed below.
>
> Built since: `compiled do` blocks, compile-time constants, `let %name` /
> `type %name` / `make %name` generation, chain collapse including
> placeholders for free runtime variables, and `--collapse-report`.
>
> Deviations worth knowing before trusting the text below:
> - **`.emit()` is not a special name.** Any function of a `compiled` block
>   terminating an all-known expression collapses; the trigger is "fully
>   determined", not the chain shape or the function's name.
> - **Placeholder misuse is not an error.** Where this doc specifies a hard
>   error at the call site, the implementation falls back to building at
>   runtime and reports it under `--collapse-report`. Failing the build for a
>   program that is merely un-optimizable was the wrong trade.
> - **`Symbol` is not a Kex type.** The examples below said `Symbol`; atoms are
>   `Atom`, and that is what they now say.

## Summary

Modules can define functions inside `compiled do...end` blocks, marking them as compile-time evaluable. When user code calls `.emit()` (or `.compile()`) on a function chain where that function was defined inside a `compiled` block, the compiler evaluates the entire chain at compile time. The result is spliced into the program as a literal value. Free variables from the enclosing runtime scope are auto-detected and become parameterized placeholders.

## Mechanism

### Authoring (library side)

A module defines its builder functions inside a `compiled do...end` block:

```kex
module SQL do
  record QueryBuilder do
    fields     : [Atom] = []
    table      : Atom = :none
    conditions : [(String, Any)] = []
  end

  record Query do
    text   : String
    params : [Any] = []
  end

  compiled do
    let select(fields) -> QueryBuilder do
      QueryBuilder { fields: fields }
    end

    make QueryBuilder do
      let from(table: Atom) -> QueryBuilder do
        QueryBuilder { fields: @fields, table: table }
      end

      let where(conditions) -> QueryBuilder do
        QueryBuilder { fields: @fields, table: @table, conditions: @conditions + conditions }
      end

      let emit() -> Query do
        # ... build SQL string from accumulated state ...
        Query { text: sql, params: params }
      end
    end
  end
end
```

The `compiled` block is the only marker needed. No special annotations, no new keywords.

### Consumption (user side)

User code looks completely normal:

```kex
let q = SQL.select(:all).from(:users).where(id: eq(userId)).emit()
```

This is a regular function chain. The compiler recognizes that `.emit()` was defined in a `compiled` block and triggers compile-time evaluation.

### What the compiler produces

At compile time, the chain evaluates to:

```kex
Query { text: "SELECT * FROM users WHERE id = $1", params: [userId] }
```

At runtime, `q` is the resulting record value; the builder calls have already been evaluated.

## Free Variable Detection

When evaluating a compile-time chain, the compiler distinguishes:

- **Compile-time values**: literals (`:all`, `:users`, `"John"`, `10`), atoms, other constants
- **Free variables**: identifiers from the enclosing runtime scope that don't exist in the compile-time environment

Free variables are automatically treated as parameterized placeholders. The compile-time evaluator tracks them and emits them in the result's params list (or wherever the `.emit()` implementation places them).

```kex
let userId = get_user_id()  # runtime value

let q = SQL.select(:all).from(:users).where(id: eq(userId)).emit()
#                                                  ^^^^^^
#                     userId is not a compile-time constant → becomes $1
```

The compiler sees that `userId` isn't available at compile time, so it:
1. Assigns it placeholder index `$1`
2. Evaluates the chain with the placeholder flowing through
3. The `.emit()` body builds `"... WHERE id = $1"` and puts `userId` in the params list
4. At runtime, the original `userId` identifier is referenced in the params array

A map bound to a name first is as known as one written in place, since a binding never changes. Its keys reach the builder, and its values are the runtime placeholders. Each value is still computed once, in order, where the map is bound:

```kex
let row = { id: id, created_at: Clock.milliseconds() }
Database.insert(Users).values(row)   # collapses to "INSERT INTO users (created_at, id) ..."
```

A name bound again after the map (`let`, `var`, a block parameter, a pattern) is left for runtime, as is a map that arrives as a parameter.

## Trigger Convention

`.emit()` is not a language keyword — it's a naming convention. The actual rule is:

> If a function was defined inside a `compiled do...end` block, and the entire chain from the root can be evaluated at compile time (modulo free variables), then calling that function triggers compile-time evaluation.

In practice, DSL authors use `.emit()` for query-like builders and `.compile()` for things that produce functions (like routers). The compiler doesn't distinguish — any function in the compiled block can be the trigger.

### Partial chains stay runtime

Without calling a compiled-block function as the terminal:

```kex
let builder = SQL.select(:all).from(:users)
# ^ This is a normal runtime value (QueryBuilder record).
# No compile-time evaluation happens because the chain
# doesn't terminate with a compiled-block function that
# produces a final result.
```

All the functions (`select`, `from`, `where`) are in the compiled block, so what decides is the *expression*, not which function ends it:

> Compile-time evaluation is triggered when the **whole expression is determined** — every argument is a compile-time constant or a free runtime variable (which becomes a placeholder).

As built, this is narrower than "the chain terminates" in one direction and wider in another: a static PREFIX collapses even when the terminal call cannot (`SQL.select(...).from(:users)` becomes a literal inside a chain that still calls `.where(...)` at runtime), and an expression whose outermost node is not a call at all collapses too (`"0 " + Css.px(24)`).

## Routing Example

For frameworks that generate dispatch logic:

```kex
module Router do
  record Route do
    method  : Atom
    path    : String
    handler : (Request) -> Response
  end

  record RouteTable do
    routes : [Route] = []
  end

  compiled do
    let build() -> RouteTable = RouteTable {}

    make RouteTable do
      let get(path: String, handler: (Request) -> Response) -> RouteTable do
        RouteTable { routes: @routes ++ [Route { method: :get, path: path, handler: handler }] }
      end

      let post(path: String, handler: (Request) -> Response) -> RouteTable do
        RouteTable { routes: @routes ++ [Route { method: :post, path: path, handler: handler }] }
      end

      let compile() -> (Request) -> Response do
        # Analyze all routes at compile time.
        # Generate an optimized dispatch function:
        # - static paths → direct pattern match
        # - parameterized paths (/users/:id) → segment extraction
        # - overlapping prefixes → nested match (trie-like)
      end
    end
  end
end
```

Usage:

```kex
let dispatch = Router.new()
  .get("/", ~index)
  .get("/users", ~listUsers)
  .get("/users/:id", ~getUser)
  .post("/users", ~createUser)
  .compile()
```

At compile time, the router knows all routes statically. `.compile()` produces a multi-clause function with BEAM-optimal pattern matching — no route table traversal at runtime.

## Constraints

### Purity

Code inside `compiled do...end` must be pure, and the compiler enforces it. A call to a built-in that reaches outside the program is refused before it runs: reading the environment (`ENV.get`), reading or writing a file, the clock (`Date.today`, `Time.now`), printing, processes, the network. It is a compile error, KEXEC-0060, placed at the call in the program that reaches outside, in the block itself or in a function it calls:

```
app.kex:2:26: [KEXEC-0060]: Error, this call reaches outside the program (through `Env.getWithDefault`), and compile-time code must be pure
  |
2 |   let BUILD_TAG = ENV.get("BUILD_TAG", "dev")
  |                   ^^^^^^^^^^^^^^^^^^^^^^^^^^^
```

This holds for a function the block calls, `foul` or not, and the code cannot `rescue` it. There is no exception for the environment: a build that read it would depend on an input nobody declared, so the same source and compiler could build different programs. A setting meant for the build is an explicit build input instead: see Build settings, below.

A builder chain the compiler collapses on its own (below) follows the same rule, without an error: a chain that would reach outside the program is not collapsed, and runs when the program does. `--collapse-report` says so.

Tagged-literal validators, which also run while compiling, follow the same rule.

### Build settings

A build takes settings on the command line, `--define KEY=VALUE` (or `-D`, repeatable), and compile-time code reads them as `Kex.BUILD_ARGS`, a `{String: String}`. A build tag, a feature switch or an endpoint per deployment is baked into the program this way:

```kex
compiled do
  let BUILD_TAG = Kex.BUILD_ARGS.get("build_tag", "dev")
  let TRACING = Kex.BUILD_ARGS.get("tracing", "off") == "on"
end

main do
  IO.printLine("build ${BUILD_TAG}")
end
```

```
kex -c --define build_tag=2026.12 --define tracing=on app.kex
```

In a Tey package the settings are declared in `package.kex`, and `tey build`, `tey run` and `tey test` pass them on:

```kex
define("build_tag", default: "dev")
define("api_url", env: "SHOP_API_URL", default: "http://localhost:4000")
define("release", env: "SHOP_RELEASE")
```

A setting's value is `-D KEY=VALUE` (or `--define`, repeatable) on those commands when given, else its `env:` variable when that is set, else its `default:`; one with none of them fails the build, naming the variable. `-D` can also add a setting the manifest does not declare. `tey run` builds `ebin/` again when the settings differ from the ones it was built with. A value is baked into the program, so never make a secret a setting: read it with `ENV.get` when the program runs.

The settings are strings: convert one in the block (`Kex.BUILD_ARGS.get("port", "8080").to(Integer)`). A later `--define` of the same key wins. `--collapse-report` lists the settings a build was made with.

The settings exist only while the program is built, so only compile-time code reads them. `Kex.BUILD_ARGS` anywhere else, including a helper function in a `compiled do` block (the block's functions are kept for the running program), is a compile error, KEXEC-0061: bind what the program needs to a constant in the block instead.

### Totality

The compile-time evaluator must terminate. Infinite loops or unbounded recursion at compile time are a compile error (with a configurable step limit).

### Type safety

The result of `.emit()` must have a concrete type known at compile time. The type checker validates the spliced result against the expected type at the call site.

The constants of a `compiled do` block are checked before they are evaluated, with the declarations of the modules they use. An error in one is reported where it is written, as in any other code.

`.try` in a constant gives the value of the success. A constant has no caller to hand a failure to, so a `.try` that fails stops the build, KEXEC-0063, and the error says what it failed with.

### Error reporting

If compile-time evaluation fails (type mismatch, assertion, step limit), the error points back to the original call site in user code, not into the framework's compiled block internals (unless `--verbose` is passed).

### Kept between builds

A build (`kex --compile`, `--check`, running a file) keeps what each collapse evaluated in the cache (`$KEX_CACHE`, else `$XDG_CACHE_HOME/kex`, else `~/.cache/kex`; `KEX_CACHE=off` turns it off), and the next build reuses it instead of evaluating again. An entry holds the evaluated values, reified again on the way back in, and lists every file it was made from: the file itself, templates it embeds, the modules whose constants it uses, and every module the evaluation loaded, with theirs. Any of them changing, or the compiler or the standard library changing, makes the next build evaluate again. So does a change to the build settings (`--define`): they are part of every entry's key.

Since compile-time code cannot reach outside the program (Purity, above), those files are all an evaluation depends on, and every result can be kept. The REPL and the language server keep nothing between runs.

## Relationship to Existing `compiled` Features

This extends the existing `compiled do...end` mechanism which currently supports:

- **Compile-time constants**: `MAX_RETRIES = 3`
- **Declaration generation**: `TYPES.each do |name| let %name?(...) = ... end`
- **Type generation**: `type %name = ...`
- **Type splicing**: a generated function's signature may splice a type,
  `let %{prefix + "meter"}(value: Number) -> Measure<%{dimension}> = ...`.
  The splice runs when the declaration is generated, and its value (a type
  name, or a String that spells one) becomes the type written there. Outside
  a generated declaration it is KEXEC-0058; a value that names no type is
  KEXEC-0059.

The new capability adds:

- **Module function definitions**: functions defined in `compiled` are compile-time evaluable
- **Expression evaluation**: `.emit()` triggers collapse of a complete chain
- **Free variable detection**: runtime values flow through as placeholders

All three features share the same `compiled do...end` syntax and the same compile-time evaluator.

## See Also

- `examples/compiled_sql.kex` — full SQL builder example
- `examples/compiled_router.kex` — full routing framework example
- `examples/compiled.kex` — declaration generation examples (existing)
