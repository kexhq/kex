# Modules and Visibility

> **Status.** Module declaration, nesting, `private do`, qualified access and
> `using` — including `only:`, `except:`, and `as:` — work on both backends.
> `using` is resolved during semantic analysis (`src/semantic/resolve_pass.cxx`),
> and each module compiles to its own BEAM module.

## Module Declaration

```kex
module Math do
  let pi = 3.14159
  let abs(n: Int) = ...

  module Trig do
    let sin(x: Float) = ...
  end
end
```

## Visibility

Functions are **public by default**. Use `private do...end` blocks for internal functions:

```kex
module Auth do
  private do
    let hashPassword(pw: String) = ...
    let validateLength(pw: String) = ...
  end

  # Public
  let authenticate(user: String, pw: String) = ...
end
```

Visibility scoping:
- `private` in a module — not exported
- `private` in a `make` block — only callable within that `make`
- Nested modules don't see parent's privates

Inside a `make` block, a function reaches its block's siblings (and itself) by
their bare name, with the receiver implicit: `decorate(text)` means
`this.decorate(text)`, and a bare `seed` naming a parameterless sibling means
`this.seed`. A local binding of the same name wins over the function, and so
does an ordinary zero-argument function.

## Using (Scoped Imports)

`using` brings public names from a module into scope. Bare, it takes everything
public:

```kex
using Html.Language do
  html do
    body do
      h1 "Hello"
    end
  end
end
```

### Selective imports

`only:` takes just the names listed; `except:` takes everything but them. The
two are mutually exclusive — using both is an error. `as:` binds the module to
a shorter name and imports nothing, leaving call sites qualified — so two
modules that export the same name can both be aliased in one file. Beside an
`only:` list it still binds the alias, and the listed names are imported as
usual. The alias is longer than one letter: a single capital such as `T` is a
type parameter, and `using M, as: T` is rejected.

```kex
using Math, only: [square, cube]     # square and cube, nothing else
using Math, except: [cube]           # everything public but cube
using Pricing, as: Price             # no names imported; call it Price.total
```

A module's own function hides an imported one of the same name, whatever
parameters each takes, and so does a function of the `make` block a call is
written in. A bare call that only the imported one fits is an error. Write its
full name instead:

```kex
using Stats            # has total(a: Integer, b: Integer)

let total(a: Integer) -> Integer = Stats.total(a, 1)
```

A name in an `only:`/`except:` list is a function, a type, or an operator in
parentheses:

```kex
using Vector, only: [magnitude, (+), (==)]
```

A constant of a module's `compiled` block is brought in the same way as a plain
one, by a bare `using` or an `only:` list:

```kex
# limits.kex
module Limits

compiled do
  let WIDTH = 4 * 20
end
```

```kex
using Limits, only: [WIDTH]

main do
  IO.printLine(WIDTH)        # 80
end
```

A type brings its constructors along. After `using Shades, only: [Shade]`,
`Shade`'s constructors (`Light`, `Tint`) can be named bare, both to build a
value and in a pattern. `except: [Shade]` leaves them out. Without a `using`
that brings it in, a module's constructor is written with its module,
`Shades.Light` or `Shades.Tint(2)`, in a pattern as well:

```kex
match shade do
  Shades.Light => "light"
  Shades.Tint(level) => "tint ${level}"
end
```

A `using` of a module brings in its own constructors, not those of the modules
nested in it. And a type declared in a nested module of its own name keeps
its constructors behind that name everywhere: no `using` brings them in bare
(a top-level module named like its type, as `module Validation`, does not). That
is how a type whose constructors would collide with other names is written,
as `FS.Permission`, whose `Readable` and `Writable` would otherwise shadow the
traits:

```kex
module FS do
  module Permission do
    type Permission = Readable | Writable | Executable
  end
  type Permission = Permission.Permission
end
```

`FS.Permission.Readable` anywhere, `Permission.Readable` under `using FS`; a
bare `Readable` is the trait.

Prefer a short `only:` list to a bare `using`: it says what this scope borrowed,
and a name added to the module later cannot appear here without an edit. See
[STYLE.md](../STYLE.md) §7 for the full ladder — qualified call, `as:`,
`only:`, then bare `using`.

### Scope

Three placements, narrowest first. When only one function needs a module, put
the `using` in that function: the names stay out of the rest of the file, and
nothing at the top of the file has to mention the module.

```kex
let summary(rows: [Row]) -> String do
  let header = "${rows.count} rows"
  using Formatting do                # just this block
    return "${header}\n${rows.first.render}"
  end
end

let report(rows: [Row]) -> String do
  using Formatting                   # rest of this function body
  return rows.map(&.render).join("\n")
end

module URI                           # rest of the file
using Parsing
```

## Effects in a Module

A module carries no effect of its own — there is no `foul module`. Each
function declares its own, so a `let` is pure wherever it appears:

```kex
module Logger do
  foul info(msg: String) = ...
  foul error(msg: String) = ...

  # Pure: formats a message without writing it anywhere.
  let format(level: Atom, msg: String) = ...
end
```

Calling `Logger.info` from a pure function is an error; calling
`Logger.format` is fine. See [purity.md](purity.md).

## Name resolution

A bare name is looked up in the module it is written in, then in the modules
enclosing it, then in what its `using` lines brought in. A top-level `using`
covers the rest of **its own file**: a module merged in from another file does
not see the entry file's imports.

What a module's file declares outside the module is that file's own. The
module may use it; a program that brings the module in with `using` gets the
module's names, not the file's:

```kex
# lib/pantry.kex
module Pantry do
  let stocked() -> Integer = shelves() * 2
end

let shelves() -> Integer = 3     # this file's own

# main.kex
using Pantry

main do
  IO.printLine(stocked())        # 6
  IO.printLine(shelves())        # error: pantry.kex declares it for itself
end
```

A qualified name means what it spells. `Net.HTTP.Request<Binary>` written
inside a module that declares its own `Request` is Net.HTTP's, and so is
`Web.Request<Binary>` after `using Net.HTTP, as: Web`.

The same holds for the declarations a module makes: a record's field types and
a `type` alias's body are read against that module's own `using` lines, once,
where they are declared — not again wherever the record or alias is used.

```kex
module Metro.Types
using Net.HTTP, only: [Request]

type Incoming = Request<Binary>     # Net.HTTP.Request<Binary>, everywhere
```

`value.field` reads the field whenever `value`'s type is a record declaring
it; a function of the same name, free or from another type's `make` block, is
not considered.

A record's own `make` functions belong to its qualified identity. Records
with the same short name in different modules can declare the same function
names: `Metro.Connection.Connection.send` and `Net.Connection.send` remain
separate implementations, selected by the receiver's record identity.

### A type's own functions

A module and a type may share a name. A function that belongs to a type but
takes no receiver of it (a lookup, a constant, a way to build one) lives in a
module named after the type, declared beside it. At the top level that is
`record Date` with `module Date do ... end`; inside a module, the same pair
nests:

```kex
module Culture                       # culture.kex

record Culture do
  name : String
  numbers : NumberSettings
end

module Culture do
  let DEFAULT = Culture { name: "default", numbers: ... }
  let of(code: String) -> Culture? = ...
end

let timeNames(culture: Culture) -> TimeNames = ...
```

`of` is the type's function, so its fully qualified name is
`Culture.Culture.of`, and that works anywhere without a `using`. `using
Culture` brings `Culture` (the type and its module) in bare, so `Culture.of` and
`Culture.DEFAULT` work under it. It does not bring `of` or `DEFAULT` in bare:
they are reached through their type, so two types' `of` never collide. Without
the `using`, `Culture.of` is an error: the module `Culture` has no `of`.
Functions of the module itself, like `timeNames`, stay at its top level and
are `Culture.timeNames` either way.

A tagged-literal tag is the exception: it stays at its module's top level, so
`using Regex` brings `re` in bare and `` re`\d+` `` reads as a literal.

## Module info

Every module has a compiler-provided `X.module`, a `Kex.Module` record. A
module is no value of its own, so this is the one way to hold one:

```kex
module App.Server do
  foul serveSecurely(endpoint, config) = Net.Socket.TLS.connect(endpoint, config)
end

App.Server.module.name                          # "App.Server"
App.Server.module.functions                     # [Kex.FunctionInfo]
App.Server.module.supports?(:serveSecurely)    # false on the walker: it reaches TLS
App.Server.module.supported?                    # false wherever any public function can't run
```

- `name` and `functions` are static. `supported?`, `supports?(:f)`, `whyNot`
  and `unsupported` answer for the running backend and machine.
- Availability is derived from the code: a function is supported when every
  intrinsic it reaches, transitively, exists on the running backend and its
  probe (if it has one) says it is usable now. Nothing lists features, so a
  library tells its users what works where without declaring anything.
- `supports?(:f)` takes a literal atom naming a public function of the module.
  On a literal `X.module` a name `X` does not declare is a check error.

### Declarations do not depend on the backend

Every stdlib and library function is declared for every backend. Code that
differs between backends lives behind intrinsics (`Kex.Intrinsic.…`) or
interop (`BEAM.…`), never behind a declaration that exists on one backend
only: a wrapper for a BEAM-only API is still declared everywhere and simply
has no implementation elsewhere. Interop calls count as intrinsics of their
backend, so `BEAM.lists.reverse` is supported only on BEAM. That is what lets
`supports?(:f)` check the name the same way everywhere.

### Guarding a call, and what folds

A literal `X.module.supports?(:f)` or `X.module.supported?` is answered
while compiling as far as it can be. Whether the backend implements what `f`
reaches is fixed once the target is chosen; whether the machine allows it
(Erlang's `ssl` loaded, say) is asked when the program runs:

| case | walker | BEAM |
|---|---|---|
| `System.module.supports?(:run)`, no probe | `true` | folds to `true` |
| `Net.Socket.TLS.module.supports?(:connect)`, has a probe | `false` | becomes the `ssl` probe alone |
| `App.Server.module.supports?(:backwards)`, reaches `BEAM.lists.reverse` | `false` | folds to `true` |

The walker answers from its own intrinsic table when the line runs, which
gives the same result. A module info held as a value
(`let m = Net.Socket.TLS.module`) is answered by the running backend's tables.

The checker checks a program for the backend it will run on: `kex -R` for
the walker, `kex`, `kex -c` and `kex -C` for BEAM. A call in the program's own
files to a library function that cannot work there is a warning (KEXWT-0003)
naming what it reaches and how to guard it:

```
warning: serveSecurely reaches Net.Socket.TLS.connect, which the walker does not support (...):
  guard it with `if Net.Socket.TLS.module.supports?(:connect)`, or handle Error(UnsupportedBackend)
```

A guard silences it: the call inside `if X.module.supports?(:f)` (covering
calls to `f`) or `if X.module.supported?` (covering every call into `X`), or
after `if !X.module.supported? ... return ... end`. A call whose Result is
examined where it is made (the subject of a `match`, bound by `let`, or
asked `.error?`, `.or`, ...) is not warned of either: it gets
`Error(...UnsupportedBackend...)` and handles it as any error. Interop
(`BEAM.…`) written in the program is not warned of: it names its backend on
purpose. Inside `with X = substitute do ... end` the substitute answers, so
calls into `X` there are not warned of.

`kex --features app.kex` lists every such call, guarded or not, for the
backend the program targets, from its call graph and that backend's real
table: BEAM by default, the walker with `kex -R --features app.kex`. A guard
is `supports?`/`supported?` or handling the Result; a `rescue` around the
call is not one, so it still warns.

Called anyway, a function whose intrinsic the backend does not define fails
with an ordinary Kex runtime error, the kind `Math.sqrt(-1.0)` raises, that
names it: `BEAM.lists.reverse is not supported on the walker; see kex
--features`, rather than an `undefined intrinsic` or `undef`. Most
networking functions answer `Error(...)` with `NetErrorKind.UnsupportedBackend`
instead, so a caller that handles their `Result` needs no guard.

## Access

```kex
Math.pi
Math.Trig.sin(1.0)
Logger.info("hello")
```
