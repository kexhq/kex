# Kex Language Specification

Kex is a functional programming language with Ruby-like syntax, immutability by
default, Uniform Function Call Syntax (UFCS), an Elixir-style process model, and
an effect system that distinguishes pure code from side-effecting ("foul") code.
It compiles to BEAM (Core Erlang) and also runs on a tree-walking interpreter.

File extension: `.kex`.

---

## 1. Program Structure

A Kex program is a sequence of top-level declarations:

| Declaration | Keyword | Purpose |
|---|---|---|
| Function | `let` / `foul` | Named functions and multi-clause definitions |
| Type | `type` | Union types, type aliases, abstract types |
| Record | `record` | Named-field product types |
| Trait | `trait` | Function contracts with optional defaults |
| Make block | `make` | Attach functions to a type |
| Module | `module` | Namespace declarations |
| Compiled block | `compiled` | Group definitions evaluated at compile time |
| Using | `using` | Import module members into scope |
| Pragma | `#[...]` | Compile-time directives |
| Main | `main` | Program entry point |

Execution starts in `main`. Top-level expressions outside any declaration are
implicitly wrapped in a synthetic `main` block, so small scripts need no `main`:

```kex
IO.printLine("hello")          # runs directly
```

A full program:

```kex
let greet(name: String) -> String do
  return "Hello, ${name}!"
end

main do
  IO.printLine(greet("world"))
end
```

A program has exactly one entry point, in the file it runs from:

- At most one `main` per file (KEXEP-0163).
- With a `main`, nothing else at the top level runs: a bare statement or a
  `using M do ... end` body beside it is an error (KEXEP-0164). Without one,
  those statements are the entry point, as in the script above.
- A file another one uses (`using M`) runs nothing: a `main` in it
  (KEXEM-0012) or a top-level statement (KEXEM-0013) is an error.
- A module holds declarations, so a `using` in a module body has no body of
  its own (KEXEP-0165). Inside a function, `using M do ... end` is scoping
  and stays.

A top-level `let` is a declaration, and pure like any other `let`: it cannot
call a `foul` function. Effects go in `main`, or in a `foul` function it calls.

---

## 2. Lexical Structure

### Comments

Line comments start with `#` and run to end of line:

```kex
# This is a comment
let x = 42  # inline comment
```

There are no block comments.

### Identifiers

| Convention | Meaning | Example |
|---|---|---|
| `lowerCase` | Functions, variables, fields, atoms | `map`, `userName` |
| `UpperCase` | Types, modules, records, constructors | `List`, `Just` |
| trailing `?` | Predicate (returns `Bool`) | `even?`, `empty?` |
| trailing `!` | Mutating call (rebinds receiver) | `push!`, `filter!` |

Lowercase identifiers may end with a single `?` or `!`. Uppercase identifiers
consist of `[A-Z][A-Za-z0-9]*`.

An initialism in an uppercase name is written in full caps, not Pascal-cased:
`IO`, `FS`, `ENV`, `JSON`, `AST`, `SI` — never `Io`, `Json`, or `Ast`. This
applies to the whole of an uppercase name and to each dot-separated segment of
a module path (`Kex.AST`, `Units.SI`). A name that merely begins with an
initialism keeps the rest in Pascal case: `JSONDecoder`, not `JsonDecoder` or
`JSONdecoder`.

A single uppercase letter is a type parameter (see *Generics*), so one-letter
names are unavailable; two-letter initialisms like `IO` are fine.

### Literals

| Token | Example | Type |
|---|---|---|
| Integer | `42`, `1_000_000` | `Integer` (arbitrary precision, GMP) |
| Float | `3.14`, `2.718_28` | `Float` |
| String | `"hello"`, `"v: ${expr}"`, `` `raw` `` | `String` |
| Char | `'a'`, `'0'`, `'\n'` | `Char` |
| Bool | `true`, `false` | `Bool` |
| Atom | `:ok`, `:b@localhost`, `:"b@host.example.com"` | `Atom` |

An underscore in a numeric literal separates two digits and is otherwise
ignored (`1_000 == 1000`, `0xFF_FF`, `1_000.000_5`). It goes between two
digits, one at a time: `1__000`, `1_`, `0x_FF` and `1_.5` are errors.

A source file is UTF-8 text. A byte that is not part of valid UTF-8, in a
literal, a comment or anywhere else, is an error at that byte.

An atom is a named value, often used as a label, a status, or a message tag.
Write it with a leading colon: `:ok`, `:error`, or `:reset`. Atoms with the
same name are equal; an atom and a string are different values.

```kex
:ok == :ok        # true
:ok == :error     # false
:ok.string        # "ok"
```

Node names can include `@`, as in `:app@localhost`. Use quotes for spaces or punctuation:
`:"two words"` or `:"app@host.example.com"`. Quoted atoms do not interpolate.

To convert text to an atom:

| Form | Behavior | Result |
|---|---|---|
| `"hello".as(Atom)` | Converts a string literal at compile time | `Atom` |
| `Atom.from(text)` | Creates or finds an atom at run time | `Atom` |
| `text.to(Atom)` | Finds an existing atom, or returns `None` | `Atom?` |

On the BEAM, atoms are never freed. Use `text.to(Atom)` for external input to
avoid creating an unbounded number of atoms.

`value.atom?` answers whether any value is an atom: `:ok.atom?` is `true`,
while a `Bool`, `None` and a constructor such as `Red` are not atoms.

### String Interpolation

Strings support `${expr}` interpolation. The expression is evaluated and
converted to its string representation:

```kex
let name = "world"
IO.printLine("Hello, ${name}!")      # Hello, world!
IO.printLine("2 + 2 = ${2 + 2}")     # 2 + 2 = 4
```

The text is the value's `showValue`. A String shows as itself, and `Just(x)` and
`Ok(x)` as `x`, `None` as nothing. What a value holds (a list's elements, a
tuple's, a map's, a record's fields, a constructor's payload) is written as
`inspected` writes it, so a String inside keeps its quotes:

```kex
IO.printLine("${["a", "b"]}")        # ["a", "b"]
IO.printLine("${Error("x")}")        # Error("x")
IO.printLine("${Just("a")}")         # a
```

Escape sequences: `\n`, `\r`, `\t`, `\\`, `\$`, `\"`.

### Raw Backtick Strings

A backtick string is multiline and non-interpolating. Backslashes are always
literal, `${...}` is ordinary text, and two consecutive backticks inside the
body produce one literal backtick.

```kex
let pattern = `\d+`
let text = `the syntax ${name} stays unchanged`
let quoted = `a ``backtick```
```

A literal whose opening backtick is followed immediately by a newline is
block-shaped. The opening newline is dropped, the closing delimiter's line is
dropped when it holds only whitespace (the newline before it stays, so a block
literal ends in `\n`), and the longest leading-whitespace run shared by every
nonblank line is removed. Blank lines do not count towards that margin and are
emitted empty. The value therefore does not depend on where the literal or its
closing backtick sits in the source.

### Raw Tagged Literals

An adjacent lower-case identifier tags a raw backtick string:

```kex
let firstPart(parts: [String], values: [Any]) -> String do
  parts.first.or("")
end

let text = firstPart`raw body`
```

The tag is an ordinary function called as `tag(parts, values)`. A raw tagged
literal supplies one string in `parts` and an empty `values` list. Whitespace
between the identifier and opening backtick disables tagging, so
`` firstPart `raw body` `` is two separate expressions.

A tag may be qualified by a module path: `` Number.format`#.00` `` is the call
`Number.format(["#.00"], [])`, resolved like any other `Number.format(...)`.
Its companion validator (below) is looked up in that module too.

### Interpolating Backtick Strings

A `$` before the opening backtick enables `${expression}` holes:

```kex
let name = "Ada"
let greeting = $`Hello, ${name}!`
```

The parser stores the string parts and expression ASTs separately. Each value
is converted to a string only when an untagged interpolating literal is
evaluated. Write `$${` for literal `${`; backslashes remain fully literal.

The same marker works with a tag:

```kex
let captured = capture$`SELECT * FROM users WHERE id = ${userId}`
```

This calls `capture(["SELECT * FROM users WHERE id = ", ""], [userId])`.
Values are passed in their original types; the tag decides whether to escape,
bind, convert, or reject them.

In an untagged interpolating literal, a `${...}` hole that is the only thing on
its line stands for a block: the value's lines after the first are indented to
the hole's own column and one trailing newline is dropped, so a spliced
fragment keeps its shape instead of drifting to the left margin. A tagged
literal is untouched — its values reach the tag in their original types.

### Compile-Time Tag Validation

A raw tag may have a pure companion named `validateTag`:

```kex
let query(parts: [String], values: [Any]) -> String =
  parts.first.or("")

let validateQuery(source: String) -> [TaggedValidation.Issue] do
  if source.blank? then
    [TaggedValidation.fatal("query must not be empty")]
  else
    []
  end
end

let users = query`SELECT * FROM users`
```

The convention is mechanical: `regex` uses `validateRegex`, `html` uses
`validateHtml`, and `myTag` uses `validateMyTag`. The companion must have the
pure signature `String -> [TaggedValidation.Issue]`. Fatal issues fail
the build; warnings continue it.

```kex
module TaggedValidation

type ByteSpan = At(Integer) | Between(Integer, Integer)
type Issue = Fatal(ByteSpan?, String) | Warn(ByteSpan?, String)
```

Byte spans use zero-based UTF-8 byte offsets in the cooked literal body.
`Between(start, end)` has an exclusive end and is rendered as an underlined
source range. JSON diagnostics include `end_line` and `end_column` when a range
is present. Invalid or reversed spans are compile errors produced by the
validator boundary. An absent span covers the whole literal. Issues are ordered
by their starting position, with whole-literal issues last.

`TaggedValidation` also provides `fatal`, `fatalAt`, `fatalBetween`,
`warn`, `warnAt`, and `warnBetween` constructors for validator implementations.

Only raw tagged literals are checked. Interpolating tags and ordinary function
calls remain runtime operations. Each validator invocation has a compiler-owned
one-second timeout. If a validator crashes or times out, the primary diagnostic
points to its definition and a note points to the tagged literal that triggered
the evaluation.

### Keywords

```
after  break  compiled  do  elif  else  end  false  final  foul
if  let  loop  main  make  match  module  next  private
public  receive  record  return  serving  slot  spawn  then  this
trait  true  type  using  var  when  while
```

`async`, `starting` and `stopping` are contextual: they open a form only in a
`serving` block (`async slot`, the `starting` and `stopping` hooks) and are
ordinary names everywhere else.

---

## 3. Types

### Primitive Types

| Type | Description |
|---|---|
| `Integer` | Arbitrary-precision integer (GMP) |
| `Float` | IEEE 754 double |
| `String` | UTF-8 text, interpolated |
| `Char` | Single character |
| `Bool` | `true` or `false` |
| `Atom` | Symbolic constant (`:ok`) |

A float literal is a `Float`, as an integer literal is an `Integer`. The sized
names (`Float32`, `Float64`, `Int32`, ...) are for code that needs a width,
and show in types only where a program writes them.

### Type Expressions

| Syntax | Meaning |
|---|---|
| `Integer` | Named type |
| `List<X>` | Generic application |
| `X -> Y` | Function type |
| `(A, B)` | Tuple type |
| `[X]` | List type |
| `{K: V}` | Map type |
| `A \| B` | Union type |
| `A & B` | Intersection type: a value that is both |
| `T?` | Optional sugar — `Optional<T> = Just(T) \| None` |
| `T or! E` | Result sugar — `Result<T, E> = Ok(T) \| Error(E)` |
| `A or B` | Either sugar — `Either<A, B> = Left(A) \| Right(B)` |
| `Block<X>` | Block/lambda type |
| `Block<P, X>` | Block handed a `P` (`do \|p\| ... end`); the result is written last |

Generic parameters are uppercase single letters: `<A>`, `<A, E>`.

`Any` is the type of every value. Anything can be passed where an `Any` is
taken, and what can be done with an `Any` is what can be done with every
value: show it (`"${value}"`, `IO.printLine`), compare it with `==`, convert
it (`.to(T)`). Anything else needs it narrowed first, with a `match` on its
type:

```kex
let describe(value: Any) -> String = match value do
  text: String => text.upperCase
  n: Integer   => "number ${n}"
  _            => "${value}"
end
```

`value.upperCase` on an `Any` is an error: it is not defined for every value
an `Any` may hold.

`value.is?(T)` asks the question without narrowing: a `Bool`, whether the
value is a `T`, or, when `T` is a trait, of a type that implements it. A
trait is known by the types a `make` claims it for, so `is?(Discrete)` holds
for an Integer or a Char:

```kex
value.is?(String)      # true for "text"
value.is?(Discrete)    # true for 3 and 'c'
```

`T` is written as a name, not passed as a value. A trait that holds by a
type's shape (`Showable`: every value shows) has no such list, so `is?` on it
is an error; `Number` is tested directly.

An intersection is a value that is every one of its members at once. Of
traits, it takes any value implementing all of them, and offers what each
one does:

```kex
let describe(value: Showable & Comparable) -> String = "${value} ${value > value}"

describe(3)     # an Integer is both
describe([1])   # error: a list is not Comparable
```

Of record types, it has every field of each: `{x: Integer} & {y: Integer}` is
`{x: Integer, y: Integer}`. An overloaded function's type is the
intersection of its signatures, which is how the checker shows one.

### Union Types (Algebraic Data Types)

```kex
type Shape
  = Circle(Float)
  | Rectangle(Float, Float)
  | Triangle(Float, Float, Float)

type ParseError = InvalidFormat(String) | Overflow | EmptyInput
```

Union variants are constructors: `Circle(5.0)` constructs a `Shape` value.
Variants with no payload (`Overflow`, `EmptyInput`) are atoms. A constructor
is written bare, or with the module that declares its type (`Geo.Circle(5.0)`,
§16), never with the type itself: `Shape.Circle(5.0)` is a check error, and so
is the pattern `Shape.Circle(r)`.

Two modules may each declare a constructor of one name: `Lamps.On` and
`Pumps.On` are never equal, and a pattern matches only its own. On the BEAM a
constructor of a module's type is named with its module, as a record is:
Erlang sees `Lamps.On` as `'Lamps.On'` and `Geo.Circle(5.0)` as
`{'Geo.Circle', 5.0}`, where a top-level `Overflow` is `'Overflow'`. It is
shown by its own name, `On`, everywhere.

`Just`, `None`, `Ok` and `Error` belong to the prelude's `Optional` and
`Result`, which the language itself builds and matches (`T?`, `or!`, `.try`,
`if @x`). A program's own type cannot declare one of them: `type Answer =
Yes | No | None` is a check error. Other prelude constructors (`Left`,
`Done`, `Less`) may be declared again; the program's own one wins where it
is in scope.

A leading `|` is optional, and is what disambiguates a **one-variant** union
from a transparent type alias — both are otherwise just a single capitalized
name after the `=`:

```kex
type FilePath     = String            # alias: FilePath IS String
type SafeDivError = | DivideByZero     # ADT: DivideByZero is a value
```

Without the pipe, `type SafeDivError = DivideByZero` aliases a type named
`DivideByZero` and introduces no constructor.

**Use the leading `|` only for a single constructor.** With two or more variants
the declaration is already unambiguous, so the pipe is redundant:

```kex
type Color = Red | Green | Blue        # no leading pipe — two or more variants

type Color =                           # multi-line, still no leading pipe
    Red
  | Green
  | Blue
```

**A declaration whose names are all types is a union of those types**, and
declares no constructor:

```kex
type Key   = Integer | String          # an Integer or a String
type Place = String | Local            # `record Local` is declared: a String or a Local
type Reply = String | Missing          # `Missing` is no type: two constructors
```

A value of any member is a `Key` as it is, and `k: Key` matches it. One name
that is no type where the declaration stands makes all of them constructors, so
`"a"` is no `Reply`, though `String` is one. A type that takes arguments
(`List`, `Map`) is no type by its bare name.
Unions may name each other, but not in a circle: `type A = B | Integer` with
`type B = A | String` is a check error.

Pattern matching destructures them:

```kex
make Shape do
  let area = match this do
    Circle(r)       => Math.PI * r * r
    Rectangle(w, h) => w * h
    Triangle(a, _, h) => 0.5 * a * h
  end
end
```

### Optional (`T?`)

`T?` desugars to `Optional<T> = Just(T) | None`:

```kex
let findUser(users: [User], name: String) -> User? do
  return users.find { |u| u.name == name }
end

match result do
  Just(user) => user.name
  None       => "not found"
end
```

### Result

`Result<T, E> = Ok(T) | Error(E)`. The `or!` sugar is shorthand:

```kex
let parsePort(s: String) -> Int or! ParseError do
  return Error(EmptyInput) if s.empty?
  return Ok(s.to(Integer).or(0))
end
```

`Int or! ParseError` is equivalent to `Result<Int, ParseError>`.

`or!` and `or` bind tighter than `->`, so in a standalone annotation the error
channel attaches to the return type, not to the whole function type:

```kex
parsePort : String -> Int or! ParseError    # String -> Result<Int, ParseError>
```

That is the same signature the `let parsePort(s: String) -> Int or! ParseError`
form declares. Parenthesize to wrap a function type itself:
`(String -> Int) or! ParseError`.

### Either

`Either<A, B> = Left(A) | Right(B)`. The `or` sugar is shorthand:

```kex
let classify(n: Integer) -> String or Integer do
  ...
end
```

### Type Hierarchy (parsed, not yet enforced)

The parser accepts `<` for type inheritance, but the hierarchy is currently
stored without semantic effect — there is no subtype checking, no function
inheritance from parent types, and no enforcement that subtypes implement
required signatures. This syntax is reserved for future use.

```kex
type Comparable do
  compare :> This -> Int
end

type Number < Comparable do
  add :> This -> This
end
```

---

## 4. Collections

### Lists

Ordered, homogeneous. `[X]` is the list type.

```kex
let nums = [1, 2, 3, 4, 5]
let empty = []
let consed = [0 | nums]          # prepend → [0, 1, 2, 3, 4, 5]
```

Elements of different types make a list of their **union**: every element is
of that one type, so the list is still homogeneous. Constructors of one ADT
make a list of that ADT. A trait is never chosen for you: a list of a trait
type is one you write.

```kex
let mixed = [1, "a"]                          # [Integer | String]
let numbers = [1, 2.0]                        # [Integer | Float]
let shapes = [Circle { r: 1.0 }, Square { s: 2.0 }]   # [Circle | Square]
let order = [Less, Equal, Greater]            # [Ordering]
let written: [Shape] = [Circle { r: 1.0 }, Square { s: 2.0 }]
```

A function every member has works on a union: `shapes.map(&.area)`. Anything
else is reached through a `match` with type patterns (`n: Integer => …`).
Where the list's type is expected, each element is checked against it
instead, so a wrong element is reported where it is.

### Tuples

Fixed-size, heterogeneous:

```kex
let pair = (1, "hello")
let triple = (true, 42, :ok)
```

`(1, 2, 3).as(List)` is the list `[1, 2, 3]`, its elements joined into one
type as a list literal's are. It takes a tuple literal; a tuple known only at
run time converts with `.items` or `.to(List)`.

### Maps

Key-value stores. `{K: V}` is the map type.

```kex
let scores = { alice: 95, bob: 72 }              # atom keys (:alice, :bob)
let config = { "host": "localhost", "port": 80 }  # string keys
```

Keys or values of different types make a map of their union, as list
elements do: `config` above is a `{String: String | Integer}`, so
`config.get("port")` is a `(String | Integer)?`, and using it as an `Integer`
takes a `match`.

Two keys are the same key when they are `==`, inside a list or a tuple too. The
key stays as it was first written, and the last value wins:

```kex
let rates = Map.from([(1.0, "low"), (2.5, "high")])
rates.get(1)          # Just("low"): 1 == 1.0
rates.put(1, "none")  # { 1.0: "none", 2.5: "high" }
```

Entries are listed and shown in the order of their keys, not in the order they
were added.

### Sets

Not part of the prelude: `using Data.Set` brings in the sorted `Set`, and
`using Data.UnorderedSet` the hash-based `UnorderedSet`.

Collections of distinct elements, in two flavours. Both are built from a list
and compare their elements structurally, the way map keys do.

```kex
let tags = Set.from(["b", "a", "b"])   # Set(a, b) — sorted, duplicate free
tags.contains?("a")                    # true
tags + ["c"]                           # Set(a, b, c)
tags - Set.from(["a"])                 # Set(b)
tags.map { |t| t.upperCase }           # Set(A, B)

let seen = UnorderedSet.from([3, 1, 2])
seen.contains?(2)                      # true — a hash lookup
seen.items.sort                        # [1, 2, 3]
```

`Set` iterates in ascending element order, so its elements must be `Comparable`.
Both answer `contains?` with a map lookup. `Set` also keeps the sorted list,
so `add` and `delete` cost a pass over it; `UnorderedSet` skips the list and the
`Comparable` requirement, and its iteration order is unspecified, so sort
`items` before comparing them. Both implement `Enumerable`
and `Monoid`, and offer `union`/`intersect`/`difference`/
`symmetricDifference`, `subset?`/`superset?`/`disjoint?`, and `add`/`delete`.

### Stack and Queue

Also under `Data`, and also opt-in: `using Data.Stack` and `using Data.Queue`.
`Stack` is last-in-first-out (`push`/`pop`/`peek`); `Queue` is
first-in-first-out (`enqueue`/`dequeue`/`peek`), implemented as a banker's
queue so both operations stay amortized O(1). Both are real lists underneath
— `items` is never opaque — and both implement `Enumerable`,
`Monoid`, `Showable` and `Blankable`, the same trait set `Data.Set` does.

```kex
let s = Stack.from([1, 2, 3])
s.peek             # Just(3)
s.push(4).items    # [1, 2, 3, 4]
s.pop              # Just((3, Stack(1, 2)))

let q = Queue.from([1, 2, 3])
q.enqueue(4).items # [1, 2, 3, 4]
q.dequeue          # Just((1, Queue(2, 3)))
```

Unlike `Set`, a `Queue`'s `front`/`back` split is not canonical — two queues
holding the same elements can be structurally unequal — so `Queue` overloads
`==` to compare `items` instead.

### Spread (`...`)

`...` splices a collection into the one being built. It is a spread, not an
operator: it is only valid inside a list literal, inside a map literal, or as a
statement in a `do` block body that a `Block<[A]>` parameter collects. Anywhere
else is a syntax error.

```kex
let xs = [1, 2]
[0, ...xs, 5]                    # [0, 1, 2, 5]
[...xs, ...other]
```

In a map, later entries win — so a spread overrides what precedes it, and is
itself overridden by what follows:

```kex
let m = { "a": 1, "b": 2 }
let n = { "b": 20, "c": 30 }

{ ...m, "z": 9 }                 # { a: 1, b: 2, z: 9 }
{ ...m, ...n }                   # { a: 1, b: 20, c: 30 }  — n's b wins
{ ...m, "b": 99 }                # { a: 1, b: 99 }
{ "b": 99, ...m }                # { a: 1, b: 2 }          — m's b wins
```

### Ranges

`a..b` creates a `Range` — a bounded sequence. Ranges implement `Enumerable`,
so they support `map`, `filter`, `reduce`, `sum`, `contains?`, etc.

```kex
let r = 1..100
r.sum                         # 5050
r.map { |x| x * x }.take(3)  # [1, 4, 9]
(2..n).all? { |d| n.modulo(d) != 0 }
```

---

## 5. Variables and Bindings

### Immutable (`let`)

```kex
let x = 42
let name = "Alice"
let (a, b) = (1, 2)          # tuple destructuring
let { name, age } = user    # record destructuring
```

### Mutable (`var`)

```kex
var count = 0
count = count + 1
```

`var` may carry a type annotation:

```kex
var total : Integer = 0
var done  : Bool = false
```

Only `var` bindings can be reassigned; `let` bindings are immutable.

### Compound Assignment

`+=`, `-=`, `*=`, `/=`, `%=`, `&&=`, and `||=` combine a binary operator with
assignment. `target <op>= value` desugars to `target = target <op> value`, so
`&&=`/`||=` keep `&&`/`||`'s short-circuit evaluation of `value`:

```kex
var count = 0
count += 1        # count = count + 1

var enabled = true
enabled &&= ready  # enabled = enabled && ready

mutable.age *= 2   # record fields too: mutable.age = mutable.age * 2
```

---

## 6. Functions

### Definition

Single-expression functions use `=`:

```kex
let double(n: Integer) = n * 2
let add(a, b) = a + b       # types inferred
```

Multi-line functions use `do...end`:

```kex
let greet(name: String) -> String do
  return "Hello, ${name}!"
end
```

`return` is required to yield a value from a `do...end` body. The last
expression without `return` is **not** an implicit return — use `return`.

Inside a block, `return` leaves the function the block was written in, as in
Ruby — not just the block:

```kex
let firstOver(items: [Integer], limit: Integer) -> Integer? do
  items.each do |item|
    return Just(item) if item > limit
  end
  None
end
```

It passes through any function in between, including a higher-order function
that has returns of its own. A named function defined inside a block
(`let f(x) do ... end`) is a function, not a block: its `return` leaves it. A block called after its function has already
returned (a stored handler, say) has nothing to leave but itself, so there
`return` gives the block's value. A block's own `rescue return X` is the
block's fallback value too: it replaces what the block would have produced.

### Multiple Clauses (Pattern Matching)

A function may have several clauses distinguished by parameter patterns. Clauses
are tried in order:

```kex
let factorial(0) = 1
let factorial(n: Integer) = n * factorial(n - 1)

let head([h | _]) = Just(h)
let head([])      = None
```

### Type Annotations

Parameter types follow `:`; return type follows `->`. All annotations are
optional (inferred when omitted) but enable compile-time checking:

```kex
let divide(a: Float, b: Float) -> Float do
  return a / b
end
```

### Named Arguments

Use a parameter's name as a label to make a call clearer. Labels may appear in
any order; positional arguments fill the remaining parameter slots in order.
Only parameters with default values may be omitted:

```kex
let greet(name: String, from: String = "Kex") -> String do
  "Hello, ${name} from ${from}"
end

greet("Ada")                       # => "Hello, Ada from Kex"
greet("Ada", from: "London")       # => "Hello, Ada from London"
greet(from: "London", name: "Ada") # => "Hello, Ada from London"
```

A function written in several clauses cannot give a parameter a default: write
one body with a `match`. Overloads with different parameter types can.

A type such as `String?` accepts `Just(text)` or `None`. It still requires an
argument unless the parameter has a default, such as `note: String? = None`:

```kex
let describe(name: String, note: String?) -> String do
  "${name}: ${note.or("no note")}"
end

describe("Ada", note: None)        # => "Ada: no note"
# describe("Ada")                 # error: note is required
```

Labels do not change how many arguments an overload requires. A call must
supply every required parameter of the selected overload:

```kex
let welcome(name: String, from: String) -> String = "${name} from ${from}"
let welcome(name: String, from: String, note: String?) -> String do
  "${name} from ${from}: ${note.or("no note")}"
end

welcome("Ada", from: "Kex")             # => "Ada from Kex"
welcome("Ada", from: "Kex", note: None) # => "Ada from Kex: no note"
```

### Foul Functions

Functions performing I/O, process operations, or calling foul functions must be
marked `foul` (see §14 Effect System):

```kex
foul readConfig(path: String) do
  return FS.File.read(path)
end
```

### Trailing Conditionals

Any expression may be followed by a trailing `if`:

```kex
return Error(EmptyInput) if s.empty?
count = count + 1 if line.contains?("ERROR")
break if done
```

A trailing conditional is a statement: when its condition is false it produces
nothing, so it has no value. `let x = 5 if ready?` is an error, and so is one
as the last line of a function that returns a value. Write both branches with
`then`/`else` instead.

---

## 7. Operators

### Arithmetic

`+  -  *  /  %` (modulo)

### Comparison

`==  !=  <  >  <=  >=`

### Logical

`&&  ||  !` (prefix not)

### Range

`..` — creates a `Range`: `1..100`.

---

## 8. Control Flow

### If / Elif / Else

```kex
if n > 0
  "positive"
elif n < 0
  "negative"
else
  "zero"
end
```

Single-line `if` uses `then` for the body but still requires `end`:

```kex
if x > 0 then "yes" else "no" end
if x > 0 then "big" elif x < 0 then "small" else "zero" end
```

Every condition, `if` and `elif` alike, must be a `Bool`.

The value of an `if` is the value of the branch that ran. Branches of different
types give their union, as list elements do (see Lists). An `if` **without
`else`** has no value, because when no branch runs it produces nothing. As a
statement that is fine. Where a value is needed (a function's result, a `let`,
an argument) it is an error: add an `else`. Nothing is wrapped into an optional
for you. Write `n > 5 then Just(n) else None` when that is what you mean.

### Then-Else (Ternary)

A standalone ternary expression — no `if`, no `end`. Both branches are required:

```kex
let sign = n > 0 then "positive" else "negative"
```

Nesting another `then/else` requires parentheses.

### If-Let

Pattern match in an `if` condition; the body runs only if the match succeeds:

```kex
if let Just(v) = maybeValue
  IO.printLine("got: ${v}")
end
```

### Match

```kex
match shape do
  Circle(r)       => 3.14 * r * r
  Rectangle(w, h) => w * h
  _               => 0.0
end
```

Match clauses support guards with `when`:

```kex
match n do
  0              => "zero"
  n when n > 0   => "positive"
  _              => "non-positive"
end
```

A guard must be a `Bool`, in a `match` and on a `rescue` arm alike.

A bare `when` (no pattern) acts as a catch-all guarded clause:

```kex
match value do
  when value > 100 => "large"
  when value > 0   => "small"
  _                => "non-positive"
end
```

A named match variable binds the scrutinee:

```kex
match expr do |result|
  Ok(v)     => handle(v)
  Error(e)  => retry(result)
end
```

### While / Loop

```kex
while condition do
  body
end

loop do
  # runs forever until break
  break if done
end

# `loop do |i|` binds a 0-based iteration counter
loop do |i|
  IO.printLine(i)   # 0, 1, 2, ...
  break if i >= 9
end
```

The counter is optional and scoped to the loop body; `next` advances it just
like falling off the end of the body.

`break` exits the nearest enclosing `while`/`loop`. `next` skips to the next
iteration. Using `break`/`next` outside a loop, or inside a closure passed to a
function (e.g. an `each` block), is a compile error — they only apply to
explicit `while`/`loop` constructs.

---

## 9. Pattern Matching

Patterns appear in `match`, function heads, `let` destructuring, and `if let`.

| Pattern | Matches |
|---|---|
| `42`, `"hi"`, `true`, `:ok` | Literal equality |
| `x` | Variable binding (any value) |
| `_` | Wildcard (any value, discarded) |
| `(a, b)` | Tuple |
| `[h \| t]` | List head/tail |
| `[]` | Empty list |
| `[a, b, c]` | Fixed-length list |
| `1..5` | Range (inclusive) |
| `Circle(r)` | Constructor (union variant) |
| `{ name, age }` | Record destructuring (shorthand) |
| `{ x: x1, y: y1 }` | Record field binding |
| `{ "key": val }` | Map string-key destructuring |
| `@Circle(r)` | Match on `this`, in the clause head of a function in a make block |

### Record Destructuring

```kex
record User do
  name : String
  age  : Integer
end

record Address do
  city    : String
  country : String = "Hungary"
end

record Profile do
  user    : User
  address : Address
end

main do
  let user = User { name: "Alice", age: 30 }
  let addr = Address { city: "Budapest" }
  let profile = Profile { user: user, address: addr }

  # Shorthand — binds `name` and `age` from matching fields
  let { name, age } = user
  IO.printLine("${name} is ${age}")              # Alice is 30

  # Nested — reach into a record's inner records
  let { address: { city, country } } = profile
  IO.printLine("${city}, ${country}")            # Budapest, Hungary

  # Rename bindings with field: variable
  let { name: n, age: a } = user
  IO.printLine("${n} is ${a}")                   # Alice is 30
end
```

### Constants in Patterns

A constant's name in a pattern matches the values equal to the constant, as `==`
compares them. A constructor or a type of that name comes first.

```kex
let LIMIT = 8

let which(n: Integer) -> String do
  match n do
    LIMIT => "limit"
    _     => "other"
  end
end
```

A constant of another module is written with it (`Limits.HIGHEST =>`) or brought
in by a `using`. Such an arm covers no case on its own, so the match still needs
the arms for every other value.

### List Patterns

```kex
match list do
  []           => "empty"
  [x]          => "single: ${x}"
  [x, y]       => "pair: ${x}, ${y}"
  [x | rest]   => "head: ${x}, tail length: ${rest.count}"
end
```

---

## 10. Lambdas and Blocks

### Inline Lambda

`{ |params| expr }`:

```kex
let inc    = { |x| x + 1 }
let add    = { |a, b| a + b }
let thunk  = { 42 }              # zero-arg
```

### Multi-Line Block

`do |params| ... end`:

```kex
list.each do |item|
  IO.printLine(item)
end
```

Rule: `{ |params| expr }` for one-liners, `do |params| ... end` for multi-line.

### Shorthand Lambda (`&`)

`&` is receiver shorthand: `&.function` expands to `{ |x| x.function }`.

```kex
list.filter(&.even?)             # { |x| x.even? }
list.map(&.to(String).or(""))    # { |x| x.to(String).or("") }
```

The function name is always an identifier. To capture a *named* function or an
operator rather than call a function on the receiver, use `~` (below): `&f` and
`&.+` are not valid syntax, and the parser will point you at `~f` and `~(+)`.

### Currying (`~`)

`~f` captures `f` as a value. Each trailing `(args)` group partially applies
it, so `~f` on its own is just `f`:

```kex
let add(a, b) = a + b

[1, 2, 3].map(~double)           # { |x| double(x) }  — plain capture
let inc = ~add(1)                # { |b| add(1, b) }
[1, 2, 3].map(~add(10))          # [11, 12, 13]
```

A capture is always a function. Arguments that fill every parameter leave
none, so `~add(3, 4)` and `~add(3)(4)` are errors: write the call, `add(3, 4)`.
Where a function has several forms, the arguments partially apply the form that
takes the fewest more of them, as a defaulted parameter stays open:
`~String.split("a b")` is a function of the separator. A `_` gives the shape
itself: `~String.split(_, ",")` is `split(sep)` with the text left open.

Use `_` as a placeholder to fix a non-leading argument:

```kex
let sub5 = ~(-)(_, 5)            # { |a| a - 5 }
```

Written after a value, the function takes that value as its first argument,
as a call written the same way would:

```kex
let s = "hello"
["he", "lo"].map(~s.startsWith?) # ~startsWith?(s): { |p| s.startsWith?(p) }
["el", "x"].map(~s.contains?)    # [true, false]
```

Every binary operator can be captured with `~(op)` — `~(+)`, `~(-)`, `~(*)`,
`~(/)`, `~(%)`, `~(^)`, `~(==)`, `~(!=)`, `~(<)`, `~(<=)`, `~(>)`, `~(>=)`,
`~(&&)`, `~(||)`:

```kex
(1..100).reduce(0, ~(+))         # 5050
flags.reduce(true, ~(&&))        # all true?
```

Note that `~(&&)` and `~(||)` are ordinary two-argument functions: both
arguments are evaluated before the call, so they do not short-circuit the way
the `&&` and `||` operators do.

`~(!)` captures the unary negation as a one-argument function:

```kex
flags.map(~(!))                  # { |b| !b }
```

`-` in this position is always binary subtraction, since `~(-)(_, 5)` is how
you fix its right operand; there is no `~` capture of unary minus.

The name may be module-qualified, to any nesting depth:

```kex
["a", "b"].each(~IO.printLine)
[1, 2].map(~Math.Vec2.scale(2))
words.map(~Outer.Inner.Deep.shout)
```

### Higher-Order Functions

```kex
let applyTwice(f, x) = f(f(x))
applyTwice(~add(1), 5)           # 7
```

---

## 11. Uniform Function Call Syntax (UFCS)

Any function `f(x, ...)` can be called as `x.f(...)`. The receiver becomes the
first argument. Each call in a chain passes its result to the next function:

```kex
let result = requests
  .filter { |req| req.path.startsWith?("/admin") }
  .map { |req| req.path }

# equivalent to:
let result = map(filter(requests, { |req| req.path.startsWith?("/admin") }), { |req| req.path })
```

Free functions, make-block functions, and trait functions are all callable via UFCS.

---

## 12. Mutating Calls (`!`)

The `!` suffix rebinds a `var` to the result of a function call. It is syntactic
sugar — `list.push!(6)` is equivalent to `list = list.push(6)`:

```kex
var list = [1, 2, 3]
list.push!(6)                    # list is now [1, 2, 3, 6]
list.filter!(&.even?)            # list is now [2, 6]
list.map! { |x| x * 10 }        # list is now [20, 60]
```

Using `!` on a `let` binding is a compile error:

```kex
let frozen = [1, 2, 3]
# frozen.push!(4)  # ERROR: push! requires a var binding
```

---

## 13. Records

Records are immutable product types with named fields, optional defaults, and
optional type annotations:

```kex
record User do
  name  : String
  age   : Integer
  email : String? = None        # default value
end

record Address do
  street  : String
  city    : String
  country : String = "Hungary"  # default value
end
```

Construction uses `Type { field: value }`. Fields with defaults may be omitted:

```kex
let user = User { name: "Alice", age: 30 }
let addr = Address { street: "Main St", city: "Budapest" }
```

A bare field name is shorthand for `name: name`, mirroring how record patterns
destructure with `{ name, age }`:

```kex
let name = "Alice"
let age = 30

let user = User { name, age }              # User { name: name, age: age }
let other = User { name, age: 41 }         # the two forms mix freely
```

---

## 14. Make Blocks

`make` groups functions by the type of their first argument. Inside a make
block, this implicit argument is named `this`; the value before the dot supplies
it at the call site. `@field` is shorthand for `this.field`.

Functions with no explicit parameters still receive `this`, giving access to
`@field`:

```kex
record User do
  name : String
  age  : Integer
end

make User do
  let greet -> String do
    "Hi, ${@name}!"
  end

  let adult? -> Bool = @age >= 18

  let summary -> String = "${@name} is ${@age}"
end

main do
  let u = User { name: "Alice", age: 30 }
  IO.printLine(u.greet)          # Hi, Alice!
  IO.printLine(u.adult?)         # true
  IO.printLine(u.summary)        # Alice is 30
end
```

> **Note:** make functions that take **explicit parameters** beyond the implicit
> `this` are dispatched with the caller's receiver as `this`. This is supported
> for prelude types (e.g. `[X].push(x)`, `Map.put(k, v)`) but, for **user
> records**, `@field` access in parameterized make functions is not yet supported —
> use `match this do ... end` or a parameterless function in those cases.

### Make Targets

A make target may be a **supertype**, in which case the block applies to every
type beneath it. `Number` covers `Integer` and `Float`:

```kex
make Number do
  let doubled -> Number = this * 2
end

3.doubled     # 6
3.5.doubled   # 7.0
```

A more specific block wins over a broader one, so a type that defines the
function itself keeps its own version:

```kex
make Number do  let level = "number"  end
make Integer do let level = "integer" end

3.level    # "integer" — the concrete block wins
3.5.level  # "number"
```

A target may also be a **union**, applying the block to each member and to
nothing else:

```kex
make Float | Integer do
  let doubled -> Number = this * 2
end
```

The union's receiver is typed as the union, so a function there may be declared
at any trait all members satisfy (`Number`, above).

### `@` Shorthand

Inside make blocks, `@field` is shorthand for `this.field`, and `@function(args)`
is shorthand for `this.function(args)`:

```kex
make Circle do
  let area = Math.PI * @radius * @radius
end
```

### Functional record updates: `New`, `new`, and `This`

Record make blocks provide two ways to start from their receiver. `New { … }`
is an expression whose unlisted fields come from `this`. The mutable local
`new` initially refers to the same value; assigning one of its fields rebuilds
the record and rebinds only that local. Records themselves remain immutable.

```kex
make User do
  let birthday -> User = New { age: @age + 1 }

  let renamedAndActivated(name: String) -> User do
    new.name = name
    new.active? = true
    return new
  end
end
```

`New { age: 1 }` is equivalent to `This { ...this, age: 1 }`. A fully
overriding `New` does not read `this`; otherwise each omitted field is read
directly from the receiver, without constructing an intermediate record.

`This { … }` constructs the enclosing record from its declared defaults rather
than from the receiver. Mandatory fields must be supplied; omitted optional
fields become `None`. Both `New` and implicit `new` require a record receiver.
Outside a make block, `new` is an ordinary, non-reserved variable name.

Record spread is also available independently of make blocks. Entries are
applied left to right, so later spreads and fields win:

```kex
let moved = Point { ...point, x: 10.0 }
let merged = Point { x: 0.0, ...moved, y: 5.0 }
```

Field assignment works on any mutable record binding and is functional
rebinding sugar: `value.x = 1` replaces `value` with a fresh copy. Repeated
assignment and assignment in branches and loops are legal. Nested assignment
paths such as `value.owner.name = "Ada"` are not supported.

### Pattern Matching on `this` (`@` patterns)

Make functions can pattern-match on `this` directly using `@`:

```kex
make [A] do
  let isEmpty?(@[])  = true
  let isEmpty?(@_)   = false

  let head(@[x | _]) = Just(x)
  let head(@[])      = None
end
```

The receiver is a make function's one unwritten parameter, and `@` is the only
way to match it. Every other parameter is written, so in a make block a
clause-head pattern without `@` matches an argument, whatever its shape. A
function outside a make, trait or serving block has no receiver: it writes all
its parameters, and has no `:>`, `this`, `This` or `@`. In a make block, `:`
writes the receiver first (`greet : This -> String`), and `:>` leaves it out
(`greet :> String`).

```kex
make User do
  greet :> String
  let greet(@{ name }) = "Hi, ${name}!"            # the receiver's name

  greetOther :> This -> String                     # This -> This -> String
  let greetOther({ name }) = "${@name} greets ${name}"  # the argument's name
end
```

A clause that matches both writes the receiver first: `let ship(@Paid(_), id)`.
A range is written in parentheses: `let begins(@(x.._))`.

### Bounded Make

A bound before the target, closed by `=>`, limits a block to the
instantiations whose type arguments satisfy it (#651). Its functions apply
only there, and so does every trait it implements:

```kex
make A is Discrete => Range<A>, implement: Enumerable<A> do
  # `A` is the element type, as in any `make Range<A>`
  each :> (A -> Void) -> Void
  ...
end
```

`(1..5).sum` and `('a'..'e').items` work, since Integer and Char are
`Discrete`. `(0.0..1.0).sum` is a type error (KEXET-0511), and a Float range
is not `Enumerable`. A block without a bound still applies to every
instantiation, so `(0.0..1.0).contains?(0.5)` keeps working.

Several variables are bounded with commas, and `&` joins traits on one:
`make K is Showable & Comparable, V is Showable => Pair<K, V> do`. `is` is a
bound only in this position, so it is not a reserved word.

### Final Make

`make final: Type` seals the make block — it cannot be reopened:

```kex
make final: Bool do
  let to(String) do
    match this do
      true  => Just("true")
      false => Just("false")
    end
  end
end
```

### Operator Overloading

Operators can be overloaded inside make blocks:

```kex
record Vec2 do
  x : Float
  y : Float
end

make Vec2 do
  let +(other: Vec2) -> Vec2 = Vec2 { x: @x + other.x, y: @y + other.y }
  let ==(other: Vec2) -> Bool = @x == other.x && @y == other.y
end
```

---

## 15. Traits

Traits declare function contracts. Required functions use `:>` (implicit `this` as
first parameter). Default implementations may call other trait functions via
`this`:

```kex
trait Shape do
  area      :> Float          # required
  perimeter :> Float          # required

  let describe = "area=${this.area}"   # default implementation
end
```

A type implements a trait with `make Type, implement: Trait`. The type must be a
record (so `@field` works) or provide its own `this` handling:

```kex
record Circle do
  radius : Float
end

record Rectangle do
  width  : Float
  height : Float
end

make Circle, implement: Shape do
  let area      = Math.PI * @radius * @radius
  let perimeter = 2.0 * Math.PI * @radius
  # describe inherited from the trait default
end

make Rectangle, implement: Shape do
  let area      = @width * @height
  let perimeter = 2.0 * (@width + @height)
  let describe  = "Rectangle ${@width}x${@height}"   # override default
end

main do
  let c = Circle { radius: 5.0 }
  let r = Rectangle { width: 3.0, height: 4.0 }
  IO.printLine(c.describe)       # area=78.539816
  IO.printLine(r.describe)       # Rectangle 3.0x4.0
end
```

A trait may require foul functions:

```kex
trait Logger do
  foul write :> String -> Unit
end
```

### Traits That Build on Traits

A trait may require others after its name and parameters, with `require:`.
A type implementing it implements them too, and must define what each of
them requires; a function bounded by it, and its own defaults, may call
their functions:

```kex
trait Semigroup do
  combine :> This -> This
end

trait Monoid, require: Semigroup do
  identity :> This
  let repeat(n: Integer) -> This = ...   # may call this.combine
end

make Integer, implement: Monoid do       # a Semigroup too
  let identity = 0
  let combine(other: This) -> This = this + other
end

let total(A is Monoid => xs: [A]) -> A = xs.reduce(A.identity) { |acc, x| acc.combine(x) }
```

A required trait takes the same parameters as the requiring one, of the same
kinds, and is given them in order: `trait Monad<F<_>>, require: Applicable`
gives `Applicable` its `F`. A trait that requires itself, directly or through
another, is an error, as is one whose parameters differ from those of a
trait it requires. `requires` is not a keyword.

### Trait-Constrained Functions

Function parameters may be constrained to a trait:

```kex
foul printShape(s: Shape) do
  IO.printLine(s.describe)
end
```

Each `s: Shape` is its own type: two such parameters may hold a Circle and a
Rectangle. To tie positions to one type that satisfies a trait, bound a type
variable before the parameters with `is`, closed by `=>` (#651):

```kex
let larger(A is Comparable => a: A, b: A) -> A = a > b then a else b

larger(3, 7)               # => 7, an Integer
larger("pear", "apple")    # => "pear", a String
larger(1, "x")             # type error: one A, an Integer and a String
```

A standalone signature writes the bound the same way, and `&` joins traits
on one variable:

```kex
larger : A is Comparable => A -> A -> A
let show(K is Showable & Comparable, V is Showable => k: K, v: V) -> String = "${k}=${v}"
```

An unbounded single letter stays implicit: `let identity(a: A) -> A` needs
no `=>`. A `make` block takes the same bound (Bounded Make, §14).

### Trait Parameters

A trait may take type parameters of its own, which each implementing type
fills when it claims the trait. The trait's signatures use them like any
type, and a default written with one answers in what that type filled in:

```kex
trait Enumerable<T> do
  reduce :> A -> (A -> T -> A) -> A
  let find(pred) -> T? = ...
end

make [X], implement: Enumerable<X> do ... end
make String, implement: Enumerable<Char> do ... end
make Map<K, V>, implement: Enumerable<(K, V)> do ... end

"hey".find { |c| c == 'e' }      # a Char?
[1, 2].find { |n| n > 1 }        # an Integer?
```

A claim written without arguments (`implement: Enumerable`) leaves them open.

### Traits Over Type Constructors

A trait may range over a type constructor rather than a type. Its parameter
writes its holes, `F<_>`, and a requirement names its receiver `F<A>`:

```kex
trait Functor<F<_>> do
  fmap : F<A> -> (A -> B) -> F<B>
end

make Box, implement: Functor do
  let fmap(f) -> Box<B> = Box { value: f(@value) }
end
```

A requirement with no receiver of its own, such as Applicable's `wrap : A ->
F<A>`, is called on the type: by name for a concrete one (`List.wrap(1)` is
`[1]`, `Optional.wrap(1)` is `Just(1)`), and through the letter in code
written once for every implementor. That letter is whichever container the
arguments are, so it must appear in a parameter's type:

```kex
let incremented(M is Monad => xs: M<Integer>) -> M<Integer> = xs.into { |x| M.wrap(x + 1) }

incremented([1, 2])    # [2, 3]
incremented(Just(1))   # Just(2)
```

`Applicable` combines two independent containers: `a.mapWith(b) { |x, y| ... }`
applies the function to the values of both. A list combines every pair, an
Optional or a Result the two values or the first failure, and a `Validation`
(`Valid(T)` or `Invalid([E])`, after `using Validation`) every value or every
failure, which is what checking several independent inputs wants:

```kex
name.checked.mapWith(email.checked) { |n, e| Signup { name: n, email: e } }
# Invalid(["name is empty", "email has no @"]), not just the first
```

`Algebra.traverse` and `Algebra.sequence` are written once over it: every result gathered,
or what the container makes of the failures.

```kex
Algebra.traverse(["1", "2"]) { |s| s.to(Integer) }   # Just([1, 2])
Algebra.sequence([Ok(1), Error("no")])               # Error("no")
```

`into` is a Monad's bind, what other languages call `flatMap`:
`xs.into { |x| ... }` applies the block to each value and joins what it answers. A list gives
every combination, an `Optional` stops at `None`, a `Result` at its first
`Error`:

```kex
[1, 2].into { |x| ["a", "b"].into { |y| [(x, y)] } }   # [(1, "a"), (1, "b"), (2, "a"), (2, "b")]
Just(8).into { |n| n.even? then Just(n / 2) else None }   # Just(4)
```

`.try` is the early exit for what can fail, usable anywhere. The function or
block it leaves then answers a `Result` or an `Optional`, and writes its own
success as one: `Ok(n + 1)`, `Just(name)`, or `Ok(())` where there is no value.
Nothing is wrapped automatically. Only a test's block (`it`, `describe`,
`before`, `after`) may end in a plain value.

The holes may be left out: a parameter's kind follows from how the trait's
signatures apply it, so `trait Functor<F>` with `fmap : F<A> -> ...` is the
same trait. Its uses must agree; `F<A>` in one signature and a bare `F` in
another is an error.

A type of two arguments names the one that varies with `_`, and keeps the
other: `make Tagged<_, E>, implement: Functor`. A function bounded by the
trait is written once for every such constructor, and `F` is whichever one it
is called with:

```kex
let bumped(F is Functor => xs: F<Integer>) -> F<Integer> = xs.fmap { |x| x + 1 }

bumped(Box { value: 1 })               # a Box<Integer>
bumped(Tagged { item: 1, tag: "t" })   # a Tagged<Integer, String>
```

Inside a `make` block, `This<B>` is the target applied again: a whole target
takes new arguments for its own (`make Box`: `This<B>` is `Box<B>`), and a type
lambda has its holes filled (`make Tagged<_, E>`: `This<B>` is
`Tagged<B, E>`):

```kex
make Box, implement: Functor do
  let fmap(f) -> This<B> = Box { value: f(@value) }
end
```

---

## 16. Modules

Modules namespace functions, records, types, traits, and nested modules:

```kex
module Geometry do
  let square(n) = n * n
  let cube(n)   = n * n * n

  module Constants do
    let pi  = Math.PI
    let tau = 2.0 * Math.PI
  end
end
```

### Qualified Access

```kex
Geometry.square(5)
Geometry.Constants.tau
```

### Using (Import)

`using` includes a module's public members in the current scope, including
its nested modules. You can then use their names directly:

```kex
using Geometry

square(5)       # => 25
Constants.tau   # the public nested module Geometry.Constants
```

For example, `using Net.HTTP` includes `HTTP`, `Client`, and `Headers`.
A request is written as `HTTP.get(url)`.

Use `only` or `except` to control which members are included. Use `as` when
you want an explicit module alias:

```kex
using Math, only: [sqrt]          # selective import
using Math, except: [tan]         # exclusion import
using Math, as: Maths             # alias
using Math, as: Maths, only: [sqrt] # alias + selective
```

Scoped `using` block:

```kex
using Math, only: [sqrt] do
  IO.printLine(sqrt(16.0))
end
```

### Modules of one name

A nested module a `using` brings in may share its name with a module already
in scope, a prelude module included. The name then reaches both, and a call
through it runs the function whose parameters take its arguments, the module
the name reached first tried first. `Culture` adds this way to the prelude's
number parsing:

```kex
using Culture

let hu = Culture.of("hu-HU").or(Culture.DEFAULT)
Float.parse("1,44", culture: hu)   # Culture.Float.parse
Float.parse("1.44")                # the prelude's Float.parse
Float.MAX                          # the prelude's Float.MAX
```

Without the `using`, only the module the name names is reached, and a call
none of its functions takes is an error.

### Privacy

```kex
module StringUtils do
  private do
    let repeat(s, n) = # ...   # only visible inside this module
  end

  let padLeft(s, width) = # ... # can call repeat internally; public
end
```

`public do ... end` blocks mark explicit public sections.

### Export (Re-export)

```kex
module Shop do
  export Pricing, only: [subtotal, standardTotal]
end
```

### Module info

A module is no value: `show(Math)` is an error. `X.module` is the one way to
get a value for a module. It answers a `Kex.Module` record the compiler
provides for every module, the program's own and libraries' included:

```kex
Math.module.name                          # "Math"
Math.module.functions                     # [Kex.FunctionInfo]: name, arity, signature
Net.Socket.TLS.module.supported?          # every public function works here, now
Net.Socket.TLS.module.supports?(:connect)
Net.Socket.TLS.module.whyNot              # String?: why not, e.g. "the ssl application is not available"
Net.Socket.TLS.module.unsupported         # [Kex.FunctionInfo]: the public functions that don't
```

`module` is a keyword: no function can be named `module`, and `.module`
follows only a module path (`x.module` on a value is an error).

`name` and `functions` are **static**: the same on every backend.
`supported?`, `supports?`, `whyNot` and `unsupported` are **dynamic**: they
answer for the backend and the machine running the program. Nothing declares
them. A function is supported when every intrinsic it reaches, through the
functions it calls, exists on the running backend and is usable now; the
backends' intrinsic tables and their environment probes (is Erlang's `ssl`
application there, is this a Unix) decide it. A module is supported when all
of its public functions are.

`supports?(:name)` takes a literal atom naming a public function of the module,
covering every overload of it. On a literal `X.module`, a name `X` does not
declare is a check error (`Net.Socket.TLS has no function conect`), and any
other argument, a computed atom included, is one too.

This works because declarations do not depend on the backend: every stdlib
and library function is declared for every backend, and what differs lives
behind intrinsics or interop (`BEAM.lists.reverse`), which count as
intrinsics of their backend.

### Nested Visibility Rules

Inside `private`/`public` blocks, the parser accepts: functions (`let`/`foul`),
type annotations, `make` blocks, `type`, `record`, and `using` declarations.
Nested modules, traits, and compiled blocks are not allowed inside visibility
sections.

---

## 17. Effect System (Pure / Foul)

Kex distinguishes **pure** functions from **foul** (side-effecting) ones.
Functions are pure by default. The `foul` keyword marks functions that perform
I/O, use processes, call other foul functions, or otherwise have observable
side effects:

```kex
let compute(x: Integer) = x * 2 + 1     # pure

foul readConfig(path: String) do
  return FS.File.read(path)
end
```

Rules:

- A pure function **cannot** call a foul function (compile error).
- `main` is implicitly foul.
- A module carries no effect: `foul` marks one function, so a `let` is pure
  wherever it appears. There is no `foul module` and no foul block.
- Guards in `match` must be pure — foul calls in guards are a compile error.

`IO`, `FS.File`, `FS.Directory`, `Http`, `System`, `Task`, and `Process`
operations are foul.
A direct call into the backend (`BEAM.lists.reverse(xs)`) is foul too, whatever
it names: nothing tells the checker what an Erlang function does.
Reading global `ENV` is foul because it is ambient process input. `main` also
receives the immutable environment snapshot as an explicit parameter; passing
that map to a helper preserves purity.

### Capabilities (`capability` / `with`)

A **capability** is a module whose implementation can be replaced for a
lexical region. It is declared like a module, with one keyword changed:

```kex
capability Clock do
  foul now() -> Integer do
    return DateTime.now.epochSeconds
  end
end
```

The bodies are the real implementation and run wherever nothing replaces them.
The member signatures are simultaneously the interface a stand-in must satisfy,
so a replacement is written as an ordinary `make` block:

```kex
record FrozenClock do
  at : Integer
end

make FrozenClock, implement: Clock do
  foul now() -> Integer = @at
end
```

`with` replaces the implementation for a region:

```kex
foul stamp() -> String = "at ${Clock.now()}"
foul deep()  -> String = "deep -> ${stamp()}"

with Clock = FrozenClock { at: 7 } do
  IO.printLine(deep())       # deep -> at 7
end
IO.printLine(deep())         # the real clock again
```

`stamp` and `deep` declare no dependency, take no extra parameter, and their
call to `Clock.now()` is written exactly as it would be in production. The
substitution still reaches them: it is threaded as one hidden context value
that every `foul` function carries.

Rules:

- Only a module declared `capability` may appear on the left of `with`. A
  non-capability, or a typo, is a compile error rather than a silent no-op.
- A stand-in must implement **every** member — the members are the interface.
- Bindings are **per-process**, snapshotted at `spawn`. A process spawned
  inside the region inherits the replacement; one spawned outside never sees
  it, so a `with` in one process cannot change what another process's code
  means.
- Replacement is lexical and cannot outlive its block, including when an error
  escapes it.
- A block or function reference keeps the replacements of the region it was
  **written** in, not the ones in force where it is later called. A helper
  that wraps `with` around a block it was handed does not reach into that
  block, and a block written inside a region still sees the replacement after
  the region has ended.
- Both backends agree.

The boundary is the innermost module that owns effectful members, so `FS.File`
and `FS.Directory` are capabilities while `FS` is not — `FS.Path` is pure
string manipulation with nothing to substitute.

The clock follows the same rule. `Time.Clock` is a capability with one member,
`now`, and every reading (`Time.now`, `Date.today`, `DateTime.now`,
`DateTime.utcNow`, `DateTime.epochNanos`) comes from it, while `Time` itself
stays a plain module. `Mock.Clock` is the ready-made stand-in, shaped like
`Mock.Files` and `Mock.Env`: a fixture, and a rule consulted instead of it.

```kex
with Time.Clock = Mock.Clock { at: launch } do
  Date.today()   # the date of `launch`, in its own zone
end

# The rule is written outside the region, so it reads the real clock: a
# clock that still runs, three days ahead.
with Time.Clock = Mock.Clock { onNow: Just({ DateTime.now() + 3.day }) } do
  runTheThing()
end
```

There is no global test clock: this is the only way to replace the time.

`BEAM` counts as a capability as well: a function that calls `BEAM.x.y`, or
calls one that does, requires `BEAM`, and tooling shows it like any other. It is
the one capability `with` cannot replace: a stand-in has to implement every
member, and the backend's functions are not a list anyone declares. To make such
a call replaceable, wrap it in a `capability` of your own.

> **Two senses of the word.** This is unrelated to the *target* capabilities in
> `docs/compilation.md`, which are the effects a build target is allowed to
> provide (`capabilities: [IO]`). That feature is still unimplemented; this one
> is a language construct about substituting an implementation.

---

## 18. Processes

Kex has an Elixir-style process model: lightweight processes, message passing,
links, monitors, and supervision trees.

### Spawn and Send

`spawn do ... end` starts a new process and returns it, a `Process<A>` whose `A`
is the kind of message it accepts:

```kex
type CounterMessage = Increment | Reset | Get(Process<Integer>)

foul startCounter -> Process<CounterMessage> do
  return spawn do counterLoop(0) end
end
```

`process.send(msg)` sends it a message of that kind:

```kex
counter.send(Increment)
```

### Receive

`receive do Pattern => body end` blocks until a matching raw message arrives:

```kex
foul counterLoop(n: Integer) do
  receive do
    Increment       => counterLoop(n + 1)
    Reset           => counterLoop(0)
    Get(sender)     => do
      sender.send(n)
      counterLoop(n)
    end
  end
end
```

`receive do |sender|` matches the conventional `{SenderPid, Payload}` shape
produced by `sendFrom`; each arm pattern is applied to the payload and
`sender` is bound to the pid. Use raw `receive` with explicit tuple patterns
when one mailbox mixes sender-bearing messages with OTP or foreign terms.

### Typed Servers

A `serving State do ... end` block describes a process: the state it holds and
how it handles each message. `Process.spawn(state)` returns `Server<State>`.

```kex
serving Counter do
  slot add(by: Integer) -> Integer do   # the sender waits for the answer
    new.count = @count + by             # `new` is installed when the slot ends
    new.count
  end

  async slot reset do                   # the sender does not wait
    new = New { count: 0 }
  end

  slot close -> Reply<Integer> = Conclude(@count)   # answer, then stop
end
```

- A `slot`'s sender waits and gets `T or! MessageError`; the slot declares
  `-> T` (`-> Void` included) or `-> Reply<T>`, which may answer later
  (`Deferred`, then `sender.reply(value)`) or stop the server
  (`Conclude(value)`). An `async slot`'s sender does not wait; it declares no
  result, or `-> Async` when it may stop the server (`Done`).
- In every slot `this` is the state the message arrived with, `new` the next
  state (installed on every exit), and `self : Server<This>` the server's own
  handle; a `-> Reply<T>` slot also has `sender : Sender<T>`.
- `name ::> Args -> T` declares a slot of several clauses: an implicit `This`
  receiver plus the slot's implicit names. Whether the clauses are `slot` or
  `async slot`, `let` or `foul`, is written on the clauses, never on the
  declaration; an `async slot`'s declaration lists only its arguments.

`starting` runs once in the new process before its first message, and may set
`new`; `Process.spawn` returns once it has. `stopping`, optionally taking the
`StopCause` (`Concluded`, `Shutdown` or `Crashed(Crash)`), runs once when the
server stops: after `Conclude` or `Done`, a supervisor's shutdown, or a slot
that crashed. Neither has a result type.

A `make Server<X>` block declares functions of the running server, run in the
caller's process; only `X`'s slots are messages. A slot in a `private do ...
end` block of the `serving` is sent only by `X`'s own code: its `serving` and
`make` blocks, `make Server<X>` included, and the module declaring `X`.
Anywhere else it is a compile error.

Slots, hooks, timeouts and BEAM interoperability are specified in
[Typed Servers](serving.md).

### Receive with Timeout

```kex
receive do
  (:ok, value) => handle(value)
after timeout: 5000
  IO.printLine("timed out")
end
```

The timeout, Integer milliseconds or a `Duration` (`after timeout: 5.second`),
belongs to the `after` clause it governs. `after` takes no pattern and no
arrow — it runs when nothing arrived, so there is nothing to bind — and its
body is newline-delimited, closing with the receive's own `end`.

A receive with no clauses and only an `after` waits out the timeout; one with
no `after` blocks until a message matches:

```kex
receive do
after timeout: 1000     # a plain wait; or after timeout: 1.second
end
```

### Tasks

`Task.start { expr }` spawns a background computation and returns a `Task`:

```kex
let t = Task.start { slowCompute(42) }

match t.await(5000) do
  Ok(result)  => IO.printLine("got: ${result}")
  Error(_)    => IO.printLine("task failed or timed out")
end
```

`Task.awaitAll([tasks])` awaits a list of tasks.

### Process Introspection

```kex
let me = Process.self            # the calling process
pid.alive?                       # is the process alive?
pid.link                         # link caller to pid (bidirectional exit)
pid.monitor                      # returns a Reference; demonitor with ref.demonitor
Process.register(pid, :name)     # register pid under an atom
Process.whereIs(:name)           # Process<A>? for a registered name
pid.kill(reason)                # send an exit signal
```

### Supervision

`Supervisor.start` starts a supervisor over the children its block lists, one
per line — or over a list passed in place of the block. Each
`Supervisor.worker` wraps a zero-argument block that should `spawn` the child
and return its pid; `Supervisor.supervisor(restart:)` nests a supervisor,
taking its children either way:

```kex
foul startCounter(name: String) do
  spawn do counter(name, 1) end
end

main do
  let result = Supervisor.start(restart: :only_crashed) do
    Supervisor.worker { startCounter("counter-A") }
  end
  match result do
    Ok(pid)    => IO.printLine("supervisor started: ${pid}")
    Error(msg) => IO.printLine("supervisor error: ${msg}")
  end
end
```

> **Backend note:** the interpreter supports only a flat
> `restart: :only_crashed` supervisor. Nesting and the `:all` and
> `:crashed_and_newer` strategies require the BEAM backend (the default
> runner) and produce an `Error` on the interpreter.

A `serving` server a supervisor restarts is named by its type.
`Supervisor.register(X)` is a child that starts `X` from its field defaults
and registers it after every start; `Server.of(X)` is a `Server<X>` on the
name, reaching whichever server holds it, and answering
`MessageError.NoProcess` while none does. `as: name` and `key: k` register
more servers of one type. The registry is node-local (`docs/serving.md`).

```kex
Supervisor.start(restart: :only_crashed) do
  Supervisor.register(RateLimiter)
end
Server.of(RateLimiter).allowed?
```

### Processes behind standard-library handles

A standard-library value that needs a process of its own is one under these
rules, and its type says so:

- **Services** shared by many processes are `serving` servers, typed
  `Server<X>`: an HTTP client (`Server<Net.HTTP.Client>`, from `Client.open`)
  and a DNS resolver (`Server<Net.DNS.Resolver>`, from `Resolver.system` and
  `Resolver.custom`). They start as `Process.spawn` starts a server, linked to
  the caller, and stop when the caller ends. Their work runs in each caller's
  process, so callers do not wait for one another, and a supervisor keeps one
  running by its type: `Supervisor.register(Client)`, then `Server.of(Client)`.
- **Resources** with one owner are `Linkable`: sockets, listeners, the
  WebSocket client's connection and a running HTTP server. The process behind
  one is linked to the process that opened it and ends when that process ends,
  closing what it holds, as an Erlang port does; a connection `accept` returns
  belongs to the caller of `accept`. `Linkable` gives each the functions of a
  process, `link`, `unlink`, `monitor` and `alive?`, and `handle.process` is
  the process itself.
  To keep one running, supervise the process that owns it, or start it in a
  worker, which answers the process:

  ```kex
  Supervisor.worker do
    let Ok(listener) = TCP.bind(endpoint)
    listener.process
  end
  ```
- A `Feed`'s cursor belongs to the process that made the feed and ends with
  it. A feed is a value, not a service, and is not `Linkable`.

No other standard-library value starts a process that outlives the call
making it.

---

## 19. Streams

Lazy, potentially infinite sequences. Unlike ranges (which are bounded),
streams evaluate elements on demand:

```kex
let naturals = Stream.from(0) { |n| n + 1 }
let firstTen = naturals.take(10)        # [0, 1, 2, ..., 9]

let primes = Stream.from(2) { |n| n + 1 }
  .filter do |n|
    (2..n - 1).all? { |d| n.modulo(d) != 0 }
  end

primes.take(5)                          # [2, 3, 5, 7, 11]
```

Stream functions:
`take(n)` → list, `drop(n)` → stream, `map(f)` → stream, `filter(pred)` →
stream.

---

## 20. Compiled Blocks

`compiled do...end` groups definitions that are available as module members and
evaluated at compile time. This is used to build zero-overhead DSLs:

```kex
module SQL do
  record Query do
    text   : String
    params : [Any] = []
  end

  record QueryBuilder do
    fields     : [Atom] = []
    table      : Atom   = :none
    conditions : [(String, Any)] = []
  end

  compiled do
    let select(fields) -> QueryBuilder do
      QueryBuilder { fields: fields }
    end

    make QueryBuilder do
      let from(table) -> QueryBuilder do
        QueryBuilder { fields: @fields, table: table, conditions: @conditions }
      end
      # ...
    end
  end
end

main do
  let q = SQL.select([:all]).from(:users)
  IO.printLine(q)                 # QueryBuilder { ... }
end
```

See `examples/compiled_sql.kex` and `examples/compiled_css.kex` for full
working examples.

---

## 21. Pragmas

Pragmas are compile-time directives placed before declarations:

```kex
#[Pure]
let compute(x) = x * 2
```

Pragmas are currently parsed and stored as metadata; they do not alter code
generation. `#[Pure]` documents intent but is not enforced beyond the existing
effect system.

The comment pragma `# kex: no-check` at the top of a file disables the type
checker for that file.

---

## 22. Testing

Kex ships a testing DSL in the prelude: `describe`, `it`, `assert`, plus
`before`/`after` hooks and an `Assert` helper module.

```kex
describe("Integer") do
  describe("even?/odd?") do
    it("identifies even numbers") do
      assert(4.even?)
      assert(0.even?)
      assert(!3.even?)
    end
  end
end
```

`assert` takes a `Bool` and fails the current test if false. An optional message
may be supplied: `assert(x > 0, "x must be positive")`.

`Assert` helpers: `Assert.equal(a, b)`, `Assert.notEqual(a, b)`,
`Assert.truthy(cond)`, `Assert.falsy(cond)`, `Assert.some(opt)`, `Assert.none(opt)`,
`Assert.ok(result)`, `Assert.error(result)`.

`before` / `after` run per-test by default; `before(:all)` / `after(:all)` run
once per group.

Test files use the `.spec.kex` convention — `foo.spec.kex` auto-loads
`foo.kex`'s declarations without needing to re-declare them.

---

## 23. Standard Library (Prelude)

The prelude is loaded automatically. Prelude functions are **sealed** — user code
can extend types with new functions but cannot redefine prelude functions.

The prelude is built on several core traits. `Enumerable` provides `map`,
`filter`, `each`, `reduce`, `find`, `any?`, `all?`, `into`, `filterMap`, and
`count(pred)` to any type that supplies `reduce`, and list-answering functions
such as `sortBy`, `groupBy`, `take` and `windows` to any that supplies `items`. `Blankable` provides
`blank?`/`present?`. Conditions take a `Bool`; there is no truthiness trait.

### 23.1 String

String implements `Enumerable` (over characters) and `Blankable`.

| Function | Signature | Description |
|---|---|---|
| `count`, `length` | `-> Integer` | Character count |
| `empty?` | `-> Bool` | No characters |
| `at(i)` | `-> Char?` | Character at index |
| `chars` | `-> [Char]` | List of characters |
| `rest` | `-> String` | All but first char |
| `split` | `-> [String]` | Split on runs of whitespace |
| `split(sep)` | `-> [String]` | Split on a separator, keeping every field (empty ones included) |
| `split(sep, trim: true)` | `-> [String]` | Split on a separator, dropping the empty fields |
| `split(sep, limit)` | `-> [String]` | Split into at most `limit` fields; zero means no limit |
| `graphemes` | `-> [String]` | Extended grapheme clusters (every other function works on codepoints) |
| `trim` | `-> String` | Strip leading/trailing whitespace |
| `upperCase` | `-> String` | Uppercase |
| `lowerCase` | `-> String` | Lowercase |
| `reverse` | `-> String` | Reverse |
| `contains?(sub)` | `-> Bool` | Substring test |
| `startsWith?(pre)` | `-> Bool` | Prefix test |
| `endsWith?(suf)` | `-> Bool` | Suffix test |
| `map(f)` | `(Char -> B) -> [B]` | Map chars |
| `filter(pred)` | `(Char -> Bool) -> String` | Keep matching chars |
| `uniq` | `-> String` | Remove duplicate chars |

### 23.2 Char

| Function | Description |
|---|---|
| `upperCase` / `lowerCase` | Case conversion (returns `Char`) |
| `digit?` | `0`–`9` |
| `alpha?` | Alphabetic |
| `space?` | Whitespace |
| `in?(range)` | Membership in a `Range<Char>` |

### 23.3 List

List implements `Enumerable`, `Blankable`. Numeric lists (`[Number]`) have
`sum`/`product`/`min`/`max`; `[String | Char]` lists have `join`.

| Function | Signature | Description |
|---|---|---|
| `first`, `second`, `third`, `last` | `-> X?` | Positional access |
| `rest` | `-> [X]` | All but first |
| `count`, `length` | `-> Integer` | Length |
| `empty?` | `-> Bool` | |
| `at(i)`, `get(i)` | `-> X?` | Index access |
| `get(i, default)` | `-> X` | Index with default |
| `contains?(x)` | `-> Bool` | Membership |
| `indexOf(x)` | `-> Integer?` | First index |
| `map(f)` | `(X -> Y) -> [Y]` | |
| `filter(pred)` | `(X -> Bool) -> [X]` | |
| `reject(pred)` | `(X -> Bool) -> [X]` | Inverse of filter |
| `into(f)` | `(X -> [Y]) -> [Y]` | Map + concat |
| `each(f)` | `(X -> Unit) -> Unit` | Side-effect loop |
| `find(pred)` | `(X -> Bool) -> X?` | First match |
| `any?(pred)`, `all?(pred)` | `(X -> Bool) -> Bool` | Quantifiers |
| `filterMap(f)` | `(X -> Y?) -> [Y]` | Filter+map via Optional |
| `reduce(init, f)` | `(A, A -> X -> A) -> A` | Left fold |
| `take(n)`, `drop(n)` | `Integer -> [X]` | Prefix/suffix |
| `push(x)` | `X -> [X]` | Append |
| `reverse` | `-> [X]` | |
| `sort` | `-> [X]` | Natural order |
| `sort(cmp)` | `(X -> X -> Ordering) -> [X]` | Custom comparator answering `Less`, `Equal` or `Greater` |
| `flatten` | `-> [X]` | One level |
| `zip(other)` | `[Y] -> [(X, Y)]` | Pairwise |
| `partition(pred)` | `(X -> Bool) -> ([X], [X])` | Split |
| `uniq` | `-> [X]` | Deduplicate |
| `join(sep)` | `String -> String` | (on `[String\|Char]`) |
| `sum`, `product` | `-> Number` | (on `[Number]`) |
| `min`, `max` | `-> X?` | (on `[Number]`) |
| `min(f)`, `max(f)` | `(X -> Y) -> X?` | By key |

### 23.4 Map

Map implements `Enumerable` (over `(key, value)` pairs), `Blankable`.

| Function | Signature | Description |
|---|---|---|
| `get(key)` | `-> V?` | Value or `None` |
| `get(key, default)` | `-> V` | Value or default |
| `put(k, v)` | `-> Map<K,V>` | New map with entry |
| `delete(k)` | `-> Map<K,V>` | New map without key |
| `has?(k)` | `-> Bool` | Key exists |
| `keys` | `-> [K]` | All keys |
| `values` | `-> [V]` | All values |
| `entries` | `-> [(K,V)]` | All pairs |
| `count` | `-> Integer` | Entry count |
| `merge(other)` | `Map<K,V> -> Map<K,V>` | Union; other wins |
| `mapValues(f)` | `(V -> W) -> Map<K,W>` | Transform values |
| `mapKeys(f)` | `(K -> J) -> Map<J,V>` | Transform keys |
| `filter(pred)` | `((K,V) -> Bool) -> Map<K,V>` | Keep matches |
| `reject(pred)` | `((K,V) -> Bool) -> Map<K,V>` | Drop matches |
| `each(f)` | `((K,V) -> Unit) -> Unit` | Iterate pairs |
| `map(f)` | `((K,V) -> R) -> [R]` | Map to list |
| `find(pred)` | `((K,V) -> Bool) -> (K,V)?` | First match |
| `any?(pred)`, `all?(pred)` | `((K,V) -> Bool) -> Bool` | |
| `blank?` | `-> Bool` | No entries |

### 23.5 Optional / Result / Either

```
Optional<X> = Just(X) | None        # sugar: X?
Result<X, E> = Ok(X) | Error(E)     # sugar: X or! E
Either<L, R> = Left(L) | Right(R)   # sugar: L or R
```

**Optional:**

| Function | Description |
|---|---|
| `none?` | `True` iff `None` |
| `set?` | `true` when the value is `Just` |
| `present?` | Same presence test through `Blankable` |
| `or(default)` | Unwrap or `default` |
| `map(f)` | `Just(x).map(f) = Just(f(x))`; `None` passes through |
| `into(f)` | Chain Optional-returning functions |

**Result:**

| Function | Description |
|---|---|
| `ok?`, `error?` | Variant tests |
| `or(default)` | Unwrap `Ok` or `default` |
| `map(f)` | Apply to `Ok` value; `Error` passes through |
| `into(f)` | Chain Result-returning functions |
| `toOptional` | `Ok(x)` → `Just(x)`; `Error(_)` → `None` |

**Either:** marker type; no functions beyond construction and pattern matching.

### 23.6 Integer / Float / Number

`Integer` and `Float` are distinct types but one numeric tower for comparison:
mixed operands promote, so `0` and `0.0` are the same number everywhere.

```kex
1 + 1.0     # 2.0   — arithmetic promotes
1 < 1.5     # true  — ordering promotes
0 == 0.0    # true  — equality is numeric, not representational

let safeDiv(_, 0) = Error(DivideByZero)   # also catches a 0.0 divisor
```

Literal patterns follow `==`, so an integer-literal pattern matches an equal
`Float` scrutinee and vice versa. Anything else would let `1 <= 1.0` and
`1 >= 1.0` both hold while `1 == 1.0` was false. Arithmetic promotes, but a
collection does not: `[1, 2.0]` is an `[Integer | Float]` (see Lists), and a
`Float` is only what was written as one.

**Integer** (implements `Blankable`, `Monoid`, `Group`):

| Function | Description |
|---|---|
| `even?`, `odd?` | Parity |
| `abs` | Absolute value |
| `sqrt` | Square root (returns `Float`) |
| `modulo(n)` | Mathematical modulo |
| `in?(range)` | Membership in inclusive range |
| `times(f)` | Call `f` with `0..self-1` |
| `floor`, `ceil`, `round` | No-ops on Integer (return `Integer`) |

**Float** (implements `Blankable`):

| Function | Description |
|---|---|
| `abs` | Absolute value |
| `sqrt` | Square root |
| `in?(range)` | Membership in inclusive range |
| `floor`, `ceil`, `round` | Nearest `Integer` |
| `toInteger` | Truncate toward zero |

**Module-level parsing** (`Integer`, `Float`, `Number`):

| Function | Returns | Description |
|---|---|---|
| `Integer.parse(s, radix: 10)` | `Result<Integer, NumberParseError<Integer>>` | Radix 2 to 36 |
| `Float.parse(s)` | `Result<Float, NumberParseError<Float>>` | Fraction and exponent optional |
| `Number.parse(s)` | `Result<Number, NumberParseError<Number>>` | A fraction or exponent makes a Float |

A failure says why as a case of `NumberParseError<T>`. The cases live in the
module `NumberParseError`, so they are written with it: `NumberParseError.NoDigits(at)`.

| Case | When |
|---|---|
| `NoDigits(at)` | No digit where one was expected: `""`, `"abc"`, `"-"` (at 1) |
| `Trailing(value, rest)` | A number, then more text: `Integer.parse("10 USD")` is `Trailing(10, " USD")` |
| `BadGrouping(at)` | A digit group of the wrong size: `"1 50"` in Hungarian |
| `OutOfRange` | Too large for the type: `Float.parse("1e999")` |
| `BadRadix(radix)` | A radix outside 2 to 36 |
| `BadCulture` | A culture whose number settings are unusable |

Positions count characters. `e.message` gives the reason as a sentence.

```kex
match Integer.parse(text) do
  Ok(n) => Money(n, Currency.DEFAULT)
  Error(NumberParseError.Trailing(n, unit)) => Money(n, unit.trim)
  Error(e) => die(e.message)
end
```

These functions read dot-only text with no grouping. Localized text needs
the opt-in `Culture` module: with `using Culture`, the same functions take a
culture as `culture:` (`Integer.parse(s, radix:, culture:)`,
`Float.parse(s, culture:)`, `Number.parse(s, culture:)`), whose group
separator is accepted once one appears: digits without separators read in
every culture. With `let hu = Culture.of("hu-HU").or(Culture.DEFAULT)`,
`Float.parse("1,44", culture: hu)`
answers `Ok(1.44)`, while `Float.parse("1,44")` is an `Error`. Printing
mirrors it, also only with `using Culture`: `(1500.5).to(String, culture: Culture.of("hu-HU").or(Culture.DEFAULT))`
groups with a non-breaking space, and a `Number.format` pattern combines
with a culture in `to(String, format, culture:)`. `Culture.of` resolves any
of the 249 preset ISO tags; `Culture.DEFAULT` is the dot-only technical
culture and `Culture.local` queries the system locale.

### 23.7 Math

Constants: `Math.PI`, `Math.E`.

All functions take `Number` (Integer or Float) and return `Float` unless noted.

| Function | Description |
|---|---|
| `sqrt`, `cbrt` | Roots |
| `sin`, `cos`, `tan` | Circular trig (radians) |
| `asin`, `acos`, `atan` | Inverse trig |
| `atan2(y, x)` | Two-arg atan |
| `deg2Rad(x)`, `rad2Deg(x)` | Angle unit conversion |
| `sinh`, `cosh`, `tanh` | Hyperbolic trig |
| `log(x)`, `log(x, base)` | Natural / base-N logarithm |
| `log2`, `log10` | Base-2 / base-10 log |
| `exp` | `e^x` |
| `pow(x, y)` | `x^y` |
| `abs(x)` | Absolute value (returns `Number`) |
| `floor(x)`, `ceil(x)` | → `Integer` |
| `hypot(x, y)` | `sqrt(x² + y²)` |

### 23.8 IO (`module IO`)

| Function | Description |
|---|---|
| `printLine(x)` | Write `x` + newline to stdout |
| `printLine` | Blank line |
| `print(x)` | Write `x` (no newline) |
| `inspect(x)` | Pretty-print to stderr, return `x` |
| `readLine` | Read a line from stdin → `Result<String?, ReadError>` (`Ok(None)` at end of input) |
| `readChar` | Read one character from stdin → `Result<String?, ReadError>` (`Ok(None)` at end of input) |
| `printError(x)` | Write to stderr |

### 23.9 Range

`a..b` constructs a `Range`. Implements `Enumerable`.

| Function | Description |
|---|---|
| `reduce(init, f)` | Left fold (Enumerable primitive) |
| `sum`, `product` | Aggregate |
| `contains?(x)` | Membership (inclusive) |
| `items` | Materialize as a list |
| `list` | Alias for `items` |

Implementing Enumerable provides its default functions (`map`, `filter`,
`each`, etc.).

### 23.10 Stream

Not in the prelude: `Stream.from` works as written, and `using Stream` brings
the module's names in to call them bare.

| Constructor / Function | Description |
|---|---|
| `Stream.from(start, step)` | Infinite stream from `start`, each next element `step` of the one before |
| `take(n)` | First `n` elements as a list |
| `drop(n)` | New stream offset by `n` |
| `map(f)` | Lazy map |
| `filter(pred)` | Lazy filter |

### 23.11 Console

ANSI styling constants (all become `""` under `--no-colors`, when `NO_COLOR`
is set, and when stdout is not a terminal): `Reset`, `Bold`,
`Dim`, `Italic`, `Underline`, `Red`, `Green`, `Yellow`, `Blue`, `Magenta`,
`Cyan`, `White`, `Gray`, etc.

| Function | Description |
|---|---|
| `Console.colorize(text, color)` | Wrap text in color + reset |
| `Console.enabled?` | Whether styling is active |

### 23.12 ENV

An immutable `Map<String, String>` snapshot of the process environment. Access
through the global `ENV` namespace is **foul** because it is an implicit input:
the value can change between process launches without appearing in a function's
arguments.

`main(args, env)` receives the same snapshot as an ordinary map. Operations on
that explicit value are pure, so pure helpers should accept `env` as a
parameter.

| Function | Description |
|---|---|
| `ENV.get(key)` | `String?` |
| `ENV.get(key, default)` | `String` |
| `ENV.has?(key)` | `Bool` |
| `ENV.keys`, `ENV.values`, `ENV.entries` | Collections |
| `ENV.count` | Entry count |
| `ENV.each(f)` | Iterate `(k, v)` pairs |

### 23.13 File / Directory (`foul`)

Filesystem operations are available through the `FS.File` and `FS.Directory`
modules. Paths use the `FilePath` type.

**File:**

| Function | Description |
|---|---|
| `FS.File.read(path)` | `Result<String, FileError>` — whole file, decoded as UTF-8 |
| `FS.File.readBytes(path)` | `Result<Binary, FileError>` — whole file, undecoded |
| `FS.File.write(path, content)` | `Result<Void, FileError>` — overwrite |
| `FS.File.writeBytes(path, binary)` | `Result<Void, FileError>` — overwrite with raw bytes |
| `FS.File.append(path, content)` | `Result<Void, FileError>` — append |
| `FS.File.readLines(path)` | `Result<[String], FileError>` — lines |
| `FS.File.feed(path)` | `Result<Feed<String>, FileError>` — lazy lines |
| `FS.File.exists?(path)`, `file?`, `directory?` | `Bool` |
| `FS.File.size(path)` | `Result<Integer, FileError>` — bytes |
| `FS.File.delete(path)`, `copy(src, dst)`, `rename(src, dst)` | `Result<Void, FileError>` |
| `FS.File.open(path, mode)` | Mode-specific `Result<FileHandle<R, W>, FileError>` |
| `FS.File.absolute(path)` | `Result<String, FileError>` — absolute path |
| `FS.Path.basename(path)`, `dirname(path)`, `extension(path)`, `join(a, b)` | Pure path operations |

`open` refines the handle capabilities from its mode:

| Mode | Result |
|---|---|
| `Read` | `Result<FileHandle<CanRead, CannotWrite>, FileError>` |
| `Write` | `Result<FileHandle<CannotRead, CanWrite>, FileError>` |
| `Append` | `Result<FileHandle<CannotRead, CanWrite>, FileError>` |
| `ReadWrite` | `Result<FileHandle<CanRead, CanWrite>, FileError>` |

Use `.try` inside `trying` to unwrap the result without losing the capability
information:

```kex
trying do
  let file = FS.File.open("notes.txt", FS.Read).try
  let first = file.readLine.try
  file.close
  first
rescue
  OpenFailed(_, _) => None
end
```

Every `FileError` but `InvalidUtf8(path, offset)` ends with a
`FileErrorReason`, the same on both backends: `NotFound`, `PermissionDenied`,
`IsDirectory`, `Exists`, `NotEmpty`, or `Other(name)` with the POSIX error
name in lowercase (`Other("enotdir")`). `ReadFailed(path, NotFound)` is a
missing file; `DeleteFailed(path, NotEmpty)` a directory that still has
entries.

Read functions are only available on `FileHandle<CanRead, W>`, and write functions
are only available on `FileHandle<R, CanWrite>`. For example, calling
`readLine` on a handle opened with `Write` is a compile-time error. Capabilities
do not currently track whether a handle has been closed.

**Directory:**

| Function | Description |
|---|---|
| `FS.Directory.create(path)`, `delete(path)`, `deleteAll(path)` | `Result<Void, FileError>` |
| `FS.Directory.list(path)`, `files`, `directories` | `Result<[String], FileError>` |
| `FS.Directory.exists?`, `current`, `home` | Existence / paths |

**FileHandle** functions:

- Read-capable (`Readable`): `get` (the next chunk of bytes), `readLine`, `readChar`, `read`, `readBytes`, `eof?`; also `feed`.
- Write-capable (`Writable`): `put` (raw bytes), `write`, `writeLine`, `print`, `printLine`.
- Every read answers a `Result`, with `Ok(None)` (or an empty value for `read`/`readBytes`) at the end of the input and `Error` on a failed read; `write` answers a `Result`, and `print`/`printLine` answer `Void`.
- All handles: `close`.

### 23.14 HTTP (`foul`)

Networking is opt-in: import `Net.HTTP`. `HTTP.get(url)` returns
`Result<Response<Binary>, NetError>`. Response bodies are bytes; convert them
with `to(String)` when expecting UTF-8 text. The validated status value is
available as `response.status.code`.

```kex
using Net.HTTP

match HTTP.get("https://example.com") do
  Ok(response) => IO.printLine(response.status.code)
  Error(error) => IO.printError(error.message)
end
```

HTTP 4xx and 5xx responses are `Ok` exchanges, rather than transport errors.
Requests do not follow redirects or retry automatically. Use `Client.open`
when several requests should share a connection pool. It starts a process, a
`Server<Client>` (§18), linked to the caller and stopping with it; requests
sent through it from several processes run at the same time, each in its
sender, on connections the client lends. Real network I/O requires the BEAM
backend; the interpreter returns `UnsupportedBackend`.

See [Networking](networking.md) for client options and error handling.

### 23.15 HTTP servers

Build an immutable `Router`, then pass it to `HTTP.serve` with the URL to
listen on for a foreground server. Handlers receive a request and context and
return a response:

```kex
using Net.HTTP

foul health(request: Request<Binary>, context: Context) -> Response<Binary> do
  return Response.text(200, "ok")
end

let router = Router.build.get("/health", ~health)
HTTP.serve("http://127.0.0.1:8080", router).try
```

Use `HTTP.start` to return immediately with a running-server handle,
`server.url` for the URL it answers on (with the actual port when started on
port 0), and `server.stop` for graceful shutdown. `Server.serve` and
`Server.start` take a `TCP.Endpoint` in place of the URL. Routes are checked
in declaration order. See [Networking](networking.md) for route patterns and
resource limits.

### 23.16 System (`foul`)

| Function | Description |
|---|---|
| `System.exit(code)` | Terminate the process with exit code |

### 23.17 Process / Task / Supervisor (`foul`)

See §18 for the full process API. Summary:

- `Process.self`, `pid.kill(reason)`, `Process.register(pid, name)`,
  `Process.whereIs(name)`
- `Process.send(msg)`, `Process.link`, `Process.unlink`, `Process.monitor`,
  `Process.alive?`
- `Reference.demonitor`
- `Task.start { expr }`, `task.await(timeout)`, `Task.awaitAll([tasks])`
- `Supervisor.start(restart: atom) do Supervisor.worker { spawnFn } end` — children one per line, or `Supervisor.start(restart: atom, [children])`; `Supervisor.supervisor` nests the same two ways
- `Supervisor.register(X)`, `as: name`, `key: k` — a child starting a server of `X` from its defaults, registered by its type; `Server.of(X)` (same labels) finds it

### 23.18 AST (Introspection)

Runtime access to the Kex parser itself:

| Function | Returns | Description |
|---|---|---|
| `Kex.AST.parse(source)` | `Result<Program, ParseError>` | Parse a program |
| `Kex.AST.parse(source, filename)` | `Result<Program, ParseError>` | With filename |
| `Kex.AST.parseFile(path)` | `Result<Program, ParseError>` | Read + parse |
| `Kex.AST.parseType(source)` | `Result<TypeRef, ParseError>` | Parse a type |
| `Kex.AST.parseExpression(source)` | `Result<Expression, ParseError>` | Parse an expr |

The returned `Program`, declaration records, `TypeRef`, `PatternRef`, and
`Expression` values use the same schema on the interpreter and BEAM. See
`src/stdlib/kex/ast.kex` for the public types.

### 23.19 Evaluator (Sandboxed)

Not part of the prelude — `using Evaluator` first.

Run Kex source in an isolated evaluator. The options record has fields:

- `allow : [Atom] = [:Math, :List, :String, :Integer, :Map, :Stream]`
- `modules : Map = {}`
- `maxSteps : Integer = 1_000_000`
- `maxDepth : Integer = 256`

| Function | Returns |
|---|---|
| `Evaluator.run(source)` | `Result<Any, EvaluationError>` |
| `Evaluator.run(source, opts)` | `Result<Any, EvaluationError>` |
| `Evaluator.runExpression(source)` | `Result<Any, EvaluationError>` |
| `Evaluator.runExpression(source, opts)` | `Result<Any, EvaluationError>` |

An `Error` says why there is no result, so a caller can tell wrong source from
a spent budget without reading text. `error.message` says it in words.

```kex
module Evaluator do
  type EvaluationError = ParseFailed(String, Integer, Integer)   # message, line, column
                       | CheckFailed([String])                 # each `line:column: message`
                       | StepLimitReached(Integer)             # maxSteps
                       | DepthLimitReached(Integer)            # maxDepth
                       | NotAllowed(String)                    # a call `allow` leaves out
                       | Failed(String)                        # a failure while it ran, `die` included
end
```

A `die` in the evaluated code ends that evaluation, not the program running it.

### 23.20 Kex (Backend Introspection)

`Kex.Backend` lives under `Kex`, so its constructors are qualified too.

```kex
module Kex do
  type Backend = Interpreter | Beam
end
```

| Function | Description |
|---|---|
| `Kex.BACKEND` | Active backend (`Kex.Interpreter` or `Kex.Beam`); `foul` |
| `Kex.BACKEND.interpreted?` / `.compiled?` / `.beam?` | Which kind of backend it is |
| `Kex.VERSION` | The running toolchain's version (`.release`, `.number`, `.revision`); `foul` |
| `Kex.BUILD_ARGS` | The build's `--define KEY=VALUE` settings, read only by compile-time code; `foul` |
| `X.module` | The module `X`, described: its functions and what of it runs here (§ Module info) |

```kex
if System.module.supports?(:run)
  IO.printLine(System.run("git", ["rev-parse", "HEAD"]))
end
```

### 23.21 Test Doubles (Mock)

| Module | Functions |
|---|---|
| `Mock.FS` | `File(path, content)`, `Directory(path)`, `clear()` |
| `Mock.Http` | `start()`, `respond(status, body)`, `respond(status, body, headers)`, `stop()` |
| `Mock.IO` | `start()`, `stop()`, `output()`, `clear()`, `input(lines)` |
| `Mock.ENV` | `set(name, value)`, `unset(name)`, `clear()` |
| `Mock.System` | `OS(name)`, `BITWIDTH(bits)`, `clear()` |

`Mock` is an opt-in module, not part of the prelude, and it is refused outside
a test: a `*.spec.kex` entry file, a REPL session, or a run started with
`--allow-mocks`. Everywhere else — including a compiled program booted
straight from `erl` — every `Mock.*` call, and building any `Mock.*` stand-in
(`Mock.Files`, `Mock.Env`, `Mock.Clock`), fails with an error naming it. See [testing.md](testing.md#mocks-are-test-only).

`Mock.IO` captures what the mocking process writes AND what the processes it
spawns write — the capture is inherited across `spawn` and `Task.start`, the
same way a spawned Erlang process inherits its parent's group leader — so a
test can assert on output produced by a worker it started. Both backends agree
on this (issue #141); `Mock.IO.stop()` hands real output back.

### 23.22 Conversion

The universal `to(value, Type)` function converts between types, returning an
`Optional`:

```kex
42.to(String)                    # Just("42")
"hello".to(String)               # Just("hello")
42.to(String).or("")             # "42"
"123".to(Integer)                # Just(123)
(1..5).to(List)                  # Just([1, 2, 3, 4, 5])
```

---

## 24. Traits (Prelude)

The prelude defines several reusable traits:

### Enumerable

Provides the higher-order traversal functions in terms of `reduce`, and the
list-answering ones (`sortBy`, `groupBy`, `take`, `windows`, ...) in terms of
`items`.
Conformances: String, List, Map, Range, and the opt-in Set, UnorderedSet,
Queue and Stack.

```
trait Enumerable<T> do
  reduce :> A -> (A -> T -> A) -> A     # required
  items  :> [T]                         # required
  # defaults: map, filter, each, find, any?, all?, into, filterMap,
  #   count(pred), reject, partition, sort, sortBy, min, max, minBy, maxBy,
  #   sum(f), groupBy, tally, uniq, first, take, drop, takeWhile, zip, join,
  #   contains?, slices, windows
end
```

### Blankable

Rails-style "blankness". Conformances: Bool, Integer, Float, String, Optional,
List, Map.

```
trait Blankable do
  blank? :> Bool          # required
  present? = !this.blank? # default
end
```

### Comparable

```
trait Comparable do
  compare :> This -> Ordering    # Less | Equal | Greater
end
```

`Number` implements it, so `Integer` and `Float` both inherit `compare` —
including across the two, since the ordering operators promote:

```kex
1.compare(2)      # Less
2.0.compare(1.5)  # Greater
1.compare(1.0)    # Equal
```

A type that implements `compare` also gets `<`, `>`, `<=`, `>=`, `==` and
`!=` from it: two of its values are `==` when they compare `Equal`, even if
their fields differ, wherever they meet (a list, an optional, `contains?`).
A type without `compare` keeps structural equality, which compiles to a
single term comparison.

### Algebraic

- `Semigroup` — requires `combine :> This -> This`
- `Monoid`, requires `Semigroup` — adds `identity :> This`, and the default `repeat(n)`
- `Group`, requires `Monoid` — adds `inverse :> This`

`Integer` and `Rational` implement `Group`, and so `Monoid` and `Semigroup`;
`String` and `[A]` implement `Monoid`.

### Errorable

```
trait Errorable do
  message :> String
end
```

Not in the prelude: `using Errorable` brings it in. Every standard-library
error type implements it (`NumberParseError<T>`, `TimeError`, `ReadError`,
`WriteError`, `MessageError`, `Crash`, `Format.PatternError`, `FS.FileError`,
`JSON.JSONError`, `Parsing.ParseError`, `Template.TemplateError`,
`OptionParser.OptionParseError`, `Units.Dynamic.UnitError`, `Regex.RegexError`,
`URIError`, `NetError` and `Kex.AST.ParseError`), so `e.message` describes any
of them for a person, with or without the `using`. `.try` and `rescue` do not
use it.

---

## 25. Backends

Kex targets two backends:

- **BEAM (Core Erlang)** (default) — compiles to `.core`, then to `.beam`, and
  runs it: `kex file.kex`, or `kex -c file.kex` to compile without running
- **Tree-walking interpreter** — `kex -R file.kex` runs a program on it, and
  `kex -i` opens a REPL on it

Both backends support the full language. The BEAM backend provides real
Erlang-level concurrency, distribution (`Node`, `--sname`/`--name`/`--cookie`),
hot code reload, and all supervisor restart strategies; the interpreter is a
single unnamed node and supports `restart: :only_crashed` only.

### CLI

```
kex file.kex            # run on BEAM (default)
kex                     # interactive BEAM REPL
kex -c file.kex         # compile to BEAM (.beam)
kex -R file.kex         # run on the tree-walk interpreter
kex -i                  # interactive tree-walk REPL
kex -C file.kex         # semantic check only
kex --features file.kex  # what the program reaches that each backend lacks
kex -n file.kex         # skip semantic check
kex -p file.kex         # print AST
kex -l file.kex         # print token stream
kex -E file.kex         # emit Core Erlang (.core)
kex -s file.kex         # print public API signatures
kex --no-colors         # disable ANSI colors
kex --progress file.kex # show each build step as it starts (on for -c)
kex -c -q file.kex      # build without showing any steps (--quiet)
```

A build shows its steps on stderr, one line as each begins, so the last line
is what is running now: the file being expanded, the phase being checked, the
module erlc is compiling.

```
[  0.0s]    Resolving main.kex
[  1.5s]    Expanding app/live/conversations.kex
[ 18.5s]     Checking 160 modules
[ 23.2s]     Lowering 160 modules
[ 27.6s]       Cached 178 unchanged modules
[ 27.6s]    Compiling 9 modules in 3 erlc runs
[ 28.9s]     Compiled 9/9 modules
[ 29.2s]     Finished ebin/kex_main.beam in 29.2s
```

`KEX_TIMINGS=1` adds how long each phase took, and names every dependency
whose `compiled do` expansion took longer than a quarter of a second.
`KEX_ERLC_JOBS` sets how many erlc runs go side by side (one per core, up to
eight, by default).

A build keeps what it can for the next one in `$KEX_CACHE` (else
`$XDG_CACHE_HOME/kex`, else `~/.cache/kex`; `KEX_CACHE=off` turns it off):
each module's `.beam` by its Core Erlang, template scans, what compile-time
evaluation decided (see compiled-eval.md), the compiled runtime of native
programs, and, for running a file, the whole build by its entry. When every file that build read is as it was, `kex
file.kex` starts it straight away (`Cached build of file.kex`); any one
changed, added where a module could come from, or a compile-time evaluation
that read the environment, files or the clock, and it builds as usual.
