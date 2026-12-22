# Effects and Traits

## Effect System: `foul`

Kex tracks effects without monads. Functions are either pure or foul.

### Rules

- `let` — pure function. Compiler enforces no effects.
- `foul` — effectful function (replaces `let`, not a modifier on it).
- `main` — implicitly foul.
- Pure functions cannot call foul functions (compile error).
- Foul functions can call pure functions freely.

### Examples

```kex
# Pure
let parse(input: String) -> Config do
  ...
end

# Foul
foul readConfig(path: String) -> Result<Config, AppError> do
  IO.readFile(path).try.parse()
end

foul startApp do
  Supervisor.start(restart: :only_crashed) do
    Supervisor.worker { startDatabase() }
  end
end

# One-liner
foul printHello = IO.printLine("Hello!")

# Entry point
main do
  IO.printLine("Hello!")
end
```

### `using` is for imports

`using` is a namespace import mechanism (not effects):

```kex
module App do
  using Http

  let router = Router.Config {}
    .get("/", ~handleHome)
end
```

### `IO.inspect` — debug escape hatch

`IO.inspect` is a special IO call that the compiler ignores for purity checking. Pure functions can use it freely.

```kex
let parse(input: String) -> Config =
  let tokens = tokenize(input)
  IO.inspect(tokens)  # doesn't make this foul
  buildConfig(tokens)
```

- Always available, even in pure functions
- Compiler never treats it as a foul call
- Prints to stderr, not stdout
- Fully eliminated (argument included) in release builds — don't put side effects inside `IO.inspect()`
- Compiler flag (`--inspect=keep`) to retain in release for production debugging

### Relationship to processes

Effects are visible in the code through service calls (`IO.readFile`, `Net.fetch`, etc.). The compiler infers which services a foul function uses — no manual capability annotations needed. Tooling (LSP, docs) can display inferred capabilities on hover.

### Foul closures

Closures are never annotated as foul. Instead, the enclosing function's purity determines what's allowed:

```kex
# Fine — enclosing function is foul
foul process(nums: [Integer]) -> [Integer] do
  nums.map { |n| IO.printLine(n); n * 2 }
end

# Error — enclosing function is pure, closure calls foul
let process(nums: [Integer]) -> [Integer] do
  nums.map { |n| IO.printLine(n); n * 2 }  # compile error
end
```

No changes to `map`'s signature needed — it accepts any closure. Purity is checked at the context level, not the closure level.

### Foul trait functions

Traits can declare foul functions:

```kex
trait Serializable do
  foul save : (path: String) -> Result<Void, Error>
  foul load : (path: String) -> This
end
```

A trait can mix pure and foul functions. Implementors must match the foul marker.

### Granular capabilities

Not in the syntax. The compiler infers capabilities from the body. If granular restrictions are needed later, they can be added as optional annotations without breaking existing code.

---

## Traits

Traits declare type contracts. They use type signatures for required functions and `let` for default implementations.

### Syntax

```kex
trait Showable do
  showValue :> String
end

trait Monad<F<_>>, requires: Applicable do
  into : F<A> -> (A -> F<B>) -> F<B>
end
```

- `name :> type` — required function on the receiver; `:>` stands for the `this` argument, so `showValue :> String` takes no other argument and returns a `String`.
- `name : type` — required function written with every argument, the receiver first (`into : F<A> -> ...`); `wrap : A -> F<A>` has no receiver and is called through the type, as `M.wrap(x)`.
- `let name(...) = ...` — default implementation, can be overridden.
- `, requires: Applicable` — the traits it builds on (below).

The stdlib's `Monad` (in `src/stdlib/algebra.kex`) is exactly the trait above.

### Traits that build on traits

`trait Monoid, requires: Semigroup` makes `Monoid` build on `Semigroup`:

- a type implementing `Monoid` implements `Semigroup` too, and must define
  what both require (`identity` and `combine`);
- a function bound by `Monoid` (`A is Monoid =>`) may call `combine`, and
  `Monoid`'s own defaults may call it on `this`;
- listing `Semigroup` beside it in `implement:` is allowed, and changes nothing.

A required trait takes the same parameters as the trait requiring it, of the
same kinds, and is given them in order: `Monad<F<_>>` may require
`Applicable<F<_>>`, never `Monoid`. A trait cannot require itself, directly
or through another.

The stdlib has two such lines:

```
Semigroup   combine           Functor<F<_>>      map
└ Monoid    + identity        └ Applicable<F<_>> + wrap, mapWith
  └ Group   + inverse           └ Monad<F<_>>    + into
```

### Implementation via `make`

```kex
make Optional<X>, implement: Monad do
  let wrap(value: Y) -> Y? = Just(value)
  let into(@None, _) = None
  let into(@Just(x), f) = f(x)
  # ... and Functor's `map`, Applicable's `mapWith`
end

make Result<_, E>, implement: Monad do
  let wrap(value: Y) -> Result<Y, E> = Ok(value)
  let into(@Error(e), _) = Error(e)
  let into(@Ok(x), f) = f(x)
  # ... and Functor's `map`, Applicable's `mapWith`
end
```

(Simplified from `src/stdlib/optional.kex` and `src/stdlib/result.kex`:
implementing `Monad` implements `Applicable` and `Functor`, which it requires.)

### `this` and `This`

- `this` — the instance (value-level). Used inside `make` blocks and trait signatures.
- `This` — the implementing type (type-level). Used in trait signatures to refer to the concrete type.

```kex
trait Cloneable do
  clone :> This
end

make MyRecord, implement: Cloneable do
  let clone -> MyRecord = MyRecord { ...this }
end
```

---

## Higher-Kinded Types (HKTs)

A trait can abstract over a type constructor: `F<_>` in a trait's parameters
means "this trait applies to things that take a type parameter."

```kex
trait Functor<F<_>> do
  map : F<A> -> (A -> B) -> F<B>
end
```

- `Optional` is a type constructor — it has a "hole" (`Optional<_>`).
- `Integer` is a complete type — no hole, can't be used where `F<_>` is expected.

The stdlib's `Functor`, `Applicable` and `Monad`
(`src/stdlib/algebra.kex`) are implemented by `List`, `Optional` and `Result`
(and `Validation` for `Applicable`), and generic code takes any of them with
a bound: `let incremented(M is Monad => xs: M<Integer>) -> M<Integer>`.
The other traits that work today are covered in `docs/types.md`
(`Comparable`, `Equatable`, `Enumerable`).

### Type parameter convention

Single uppercase letters (`A`, `B`, `C`) are type parameters, not concrete types.

---

## Shared State

No global mutable variables. If you need shared mutable state, use a process.

```kex
# Module-level `let` is fine (immutable constant)
let MAX_RETRIES = 3

# Mutable shared state = a process
foul startCounter -> Process<CounterMessage> do
  spawn do
    var state = 0
    loop do
      receive do
        :increment => state = state + 1
        (:get, sender) => sender.send(state)
      end
    end
  end
end
```

Module-level `var` does not exist. This avoids concurrency bugs and keeps the process model as the single mechanism for shared state.

---

## Design Rationale

- **No mandatory monads.** The process model handles effects at runtime (isolation, sequencing, failure) — no need to encode them in the type system.
- **`foul` gives signature-level effect information** without monadic ceremony (no lifting, no transformer stacks). Compiler infers granular capabilities.
- **Monads are opt-in.** Available as a trait for those who want parser combinators, validation chains, etc. — but never required.
- **HKTs are opt-in.** Most code won't need `F<_>`. It exists for library authors who want full abstraction.
- **No global mutable state.** Shared state lives in processes — the single concurrency primitive.
