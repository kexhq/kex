# Functions

## Declaration

```kex
# Simple expression
let double(n: Int) = n * 2

# Block body
let greet(name: String) -> String do
  return "Hello, ${name}!"
end

# Multiple clauses (pattern matching)
let factorial(0) = 1
let factorial(n: Int) = n * factorial(n - 1)
```

## Type Annotations

Two forms:

- `:` — the full signature
- `:>` — the same with the receiver, `This`, left out. Only for a function that
  has a receiver, in a `make` or `trait` block: the block says which type was
  left out. Elsewhere there is no `:>`, `this` or `This`.

In a `make` block `:` is allowed too, but it writes every parameter, so the
receiver comes first: `greet : This -> String`, which `greet :> String`
shortens. Prefer `This` to the type's own name.

Either way, a `make` function's clauses do not write the receiver, unless
they match it with `@`. See [`@` — Match on This](pattern-matching.md#--match-on-this).

```kex
# Inside make Integer:
modulo :> This -> This    # full type: This -> This -> This

# Top level:
element : String -> [String] -> Element
```

## UFCS (Uniform Function Call Syntax)

`a.f(b)` calls `f(a, b)`: the value before the dot supplies the first
argument. This syntax is called Uniform Function Call Syntax (UFCS).

```kex
let add(a: Integer, b: Integer) = a + b

add(2, 3)   # 5
2.add(3)    # 5 — the same function call
```

Calls can be chained: `items.filter(...).map(...).take(10)`. Each result
becomes the first argument of the next function.

## Make Blocks

Group functions by the type of their first parameter. Inside `make`, that
parameter is named `this` and is supplied by the receiver at the call site:

```kex
make Integer do
  let even? = this.modulo(2) == 0
  let odd? = !this.even?
end

5.even?   # false — calls even?(5)
```

- Open by default — can be extended from anywhere
- `make final: Type` — closed, no reopening allowed

## The `to` Convention (Type Conversion)

Universal conversion via `value.to(TargetType)`. A catch-all implementation
dispatches through the private `Kex.Intrinsic.Fun.convertTo` primitive,
supporting `String`, `Integer`, `Float`, and `List` targets. Types can add
specialized clauses through `make`:

```kex
make Vector2D do
  let to(String) -> String? do
    return Just("(${this.x}, ${this.y})")
  end
end

# Usage:
42.to(String)             # Just("42")
3.14.to(Integer)          # Just(3)
"nope".to(Integer)        # None
myVec.to(String).or("")   # "(3.0, 4.0)"
```

`to` returns `Optional<TargetType>` because conversion can fail; callers
explicitly unwrap, pattern-match, or propagate that result.

## Pattern Matching in Functions

```kex
# `@` matches `this`, the parameter that is not written
make [A] do
  let first(@[]) = None
  let first(@[x | _]) = Just(x)
end

# Destructure the receiver's fields
make User do
  let greet(@{ name }) = "Hi, ${name}!"
  let adult?(@{ age }) = age >= 18
end

# Nested destructuring
make Line do
  let horizontal?(@{ start: { y: y1 }, end: { y: y2 } }) = y1 == y2
end

# Without `@`, a pattern matches an argument
make Point do
  same? :> This -> Bool
  let same?({ x, y }) = x == @x && y == @y
end
```

See [`@` — Match on This](pattern-matching.md#--match-on-this) for how the
patterns line up with the declaration.

## Default Parameters

```kex
let createElement(name: String, id: String? = None, classes: [String] = []) do
  ...
end
```

A defaulted Optional parameter takes a plain value too, passed as its `Just`:
`createElement("div", id: "main")` is `createElement("div", id: Just("main"))`.
`None` and a value that is already a `String?` are passed as they are. Only a
parameter with a default does this; a `T?` parameter without one still needs
its `Just`.

Only a function with one body takes defaults. Several clauses share their
parameters, so a call that leaves one out would not say which clause it means,
and a default on a clause is a compile error. Write one body with a `match`:

```kex
let scale(n: Integer, by: Integer = 2) -> String do
  match n do
    0 => "zero"
    _ => "${n * by}"
  end
end
```

Overloads, whose written types differ (`scale(n: Integer, by: Integer = 2)`
beside `scale(text: String, by: Integer = 2)`), each keep their own.

## Named Arguments

```kex
div(id: "main", classes: ["container"]) do
  ...
end
```

A label binds to the parameter of that name, wherever it sits, so labels may
name any subset of the defaulted parameters. Positional arguments fill the
parameters left over, in order, and a defaulted parameter that receives
neither takes its declared default. The same holds for a free function, a
`make` function and a function reached through `using`, on both backends:

```kex
make TableBuilder do
  let string(label: Atom, default: Any = :none, nullable: Bool = false, primaryKey: Bool = false) -> Col = ...
end

t.string(:id, primaryKey: true)   # default is :none, nullable is false
t.string(:name)                   # all three defaults
```

Before a `do ... end` block the parentheses may be left out, on a bare name
and on a qualified one alike:

```kex
define :add_owner, follows: :create_sessions do ... end
Migration.define :add_owner, follows: :create_sessions do ... end
```

## Type-Level Functions (Constructors)

Constructors and constants for a type live in a `module` of the same name,
declared alongside the type:

```kex
record Vector2D do
  x : Float
  y : Float
end

module Vector2D do
  let Polar(length: Float, angle: Float) -> Vector2D do
    return Vector2D { x: length * Math.cos(angle), y: length * Math.sin(angle) }
  end

  let Zero = Vector2D { x: 0.0, y: 0.0 }
  let UnitX = Vector2D { x: 1.0, y: 0.0 }
end

# Usage — fully qualified:
let v = Vector2D.Polar(5.0, Math.PI / 4.0)
let origin = Vector2D.Zero
```

One name carries three declarations, each serving a different purpose:
`record Vector2D` (its data), `module Vector2D` (its type-level functions) and
`make Vector2D` (functions whose first argument is a `Vector2D`).

Convention:
- **Capitalized** — constructors and constants (`Polar`, `Zero`, `UnitX`)
- **Lowercase** — functions in `make` blocks (`add`, `length`, `normalize`)

Type-level functions have no `this` — they create or return values of the type.
They are reachable only under the module name: bare `Polar(...)` is an
undefined function.

## Predicate Functions

Functions ending in `?` return `Bool`:

```kex
let empty?(list: [A]) -> Bool = ...
let adult?({ age }) = age >= 18
```

## Capturing, Currying and Partial Application

`~` captures a function as a value. On its own, `~f` *is* `f`. Each trailing `(args)` group partially applies it: bound arguments fill left-to-right, and `_` is an explicit placeholder for a specific position. Chained `(args)` groups that fully saturate the function call it immediately.

```kex
let add(a, b) = a + b
let multiply(a, b) = a * b

[1, 2, 3, 4].filter(~even?)    # plain capture — no argument group

let inc    = ~add(1)           # {|b| add(1, b)}
let double = ~multiply(2)      # {|b| multiply(2, b)}

[1, 2, 3].map(~multiply(10))           # [10, 20, 30]
[1, 2, 3, 4, 5].reduce(0, ~(+))        # 15 — operator as a two-arg function

let sub5 = ~(-)(_, 5)                  # {|a| a - 5}
sub5(20)                               # 15

```

A capture is always a function: `~add(3, 4)` and `~add(3)(4)` fill every
parameter, so they are errors. Write the call, `add(3, 4)`.

`_` can appear multiple times; each one becomes a positional parameter filled left-to-right.

### Operators

`~(op)` lifts any built-in binary operator into a two-argument function value — `~(+)`, `~(-)`, `~(*)`, `~(/)`, `~(%)`, `~(^)`, `~(==)`, `~(!=)`, `~(<)`, `~(<=)`, `~(>)`, `~(>=)`, `~(&&)`, `~(||)`.

`~(&&)` and `~(||)` are ordinary functions, so both arguments are evaluated before the call — they do not short-circuit the way the operators do.

`~(!)` is the one unary capture:

```kex
flags.map(~(!))                        # {|b| !b}
```

`-` in this position is always binary subtraction, since `~(-)(_, 5)` is how you fix its right operand. There is no capture of unary minus.

### Qualified names

The captured name may be module-qualified, to any nesting depth:

```kex
["a", "b"].each(~IO.printLine)
["x", "y"].map(~String.upperCase)
[1, 2].map(~Outer.Inner.Deep.add(10))  # partial application works too
```

## Closures

```kex
# Inline
arr.map { |x| x + 1 }

# Multi-line
arr.each do |x|
  process(x)
end

# Zero-arg
let thunk = { 42 }

# Receiver shorthand — `&.` calls a function on the argument
arr.map(&.name)           # { |x| x.name }
arr.filter(&.adult?)      # { |x| x.adult? }

# Capture — `~` passes a named function
arr.sort(~compare)

# Value capture (not reference)
var x = 10
let snap = { x }
x = 20
snap()   # 10
```
