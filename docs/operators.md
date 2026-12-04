# Operators

## Fixed Set

Kex has a fixed set of operators. No custom operators allowed — they make code unreadable.

No pipe operator (`|>`) either — UFCS covers chaining: `input.parse.transform.format`.

## Arithmetic

| Op | Meaning |
|----|---------|
| `+` | Addition / String concatenation |
| `-` | Subtraction |
| `*` | Multiplication |
| `/` | Division (truncates on integers) |
| `%` | Remainder (sign of the dividend) |
| `^` | Power |
| `-` (prefix) | Negation |

### Integer powers

On two integers, `^` answers an Integer for an exponent of at least zero and
a Float for a negative one: `2 ^ 3` is `8`, `2 ^ -1` is `0.5`. The checker
types it by the exponent when it knows it (a literal, `-1`), and as
`Integer | Float` when the exponent is known only when run, so `2 ^ n` is no
Integer until a `match` says so. `pow` is the exact form: `2.pow(-1)` is the
Rational `1/2`, as Ruby's `2 ** -1` is `(1/2)`.

### Integer division and remainder

On two integers, `/` and `%` **truncate toward zero**, like Erlang, Elixir
and C: the quotient drops its fraction, and the remainder takes the sign of
the dividend. Ruby and Python floor instead. Kex keeps the floored pair by
name: `div` rounds the quotient toward negative infinity and `modulo` takes
the sign of the divisor (`divmod` answers both).

| | `a / b` | `a % b` | `a.div(b)` | `a.modulo(b)` |
|---|---|---|---|---|
| `7`, `2` | 3 | 1 | 3 | 1 |
| `-7`, `2` | -3 | -1 | -4 | 1 |
| `7`, `-2` | -3 | 1 | -4 | -1 |
| `-7`, `-2` | 3 | -1 | 3 | -1 |

The two pairs agree when the signs agree or the division is exact. Both keep
their identity: `(a / b) * b + a % b == a` and
`a.div(b) * b + a.modulo(b) == a`. Use `modulo` to wrap an index that may have
gone negative, and `div` with it.

```kex
(-7) / 2           # -3
(-7) % 2           # -1
(-7).div(2)        # -4
(-7).modulo(2)     # 1
(-1).modulo(3)     # 2
```

Prefix `-` binds more tightly than a call on its operand, so `-7.div(2)` is
`(-7).div(2)`, which is -4, and `-7.abs` is 7. Write `-(x.abs)` to negate the
result of a call. `^` keeps its mathematical reading: `-2 ^ 2` is `-(2 ^ 2)`,
which is -4. Prefix `!` is different: it applies to the whole chain, so
`!xs.empty?` is `!(xs.empty?)`. A qualified name is not a value to negate, so
`-Math.PI` and `-Complex.Complex.from(1, 2)` negate the whole call.

A `Float` operand makes `/` an ordinary float division: `7 / 2.0` is 3.5.

All backends agree on this, as does compile-time evaluation in a
`compiled do` block; `spec/integer_division_signs.kex` holds the full table.

## Comparison

| Op | Meaning |
|----|---------|
| `==` | Structural equality |
| `!=` | Not equal |
| `<` | Less than |
| `>` | Greater than |
| `<=` | Less or equal |
| `>=` | Greater or equal |

## Boolean

| Op | Meaning |
|----|---------|
| `&&` | Logical AND |
| `\|\|` | Logical OR |
| `!` | Logical NOT (prefix) |

## Special

| Op | Meaning |
|----|---------|
| `..` | Range (`1..10`) |
| `...` | Spread into a list, a map, or a `Block<[A]>` body |
| `!` (suffix) | Mutating call on var |
| `~` (prefix) | Capture / partial application (`~func`, `~func(args)`, `~Mod.func`, `~(op)`) |
| `&.` (prefix) | Receiver shorthand (`&.function` = `{ \|x\| x.function }`) |

`~` and `&.` are easy to confuse. `~name` captures the function `name` and
passes it along; `&.name` builds a lambda that calls `.name` **on its
argument**. Each has exactly one spelling: `&` is always followed by `.` and an
identifier, and every operator capture goes through `~`. `&name` and `&.+` are
both invalid, and the parser points you at `~name` and `~(+)`.

Every binary operator can be captured with `~(op)`, plus `~(!)` for unary
negation. See [functions.md](functions.md#operators) for the full list and the
short-circuiting caveat on `~(&&)` / `~(||)`.

## Overriding

Types can override operator behavior in `make` blocks:

```kex
make Vector do
  let +(other: This) -> This do
    return Vector { x: this.x + other.x, y: this.y + other.y }
  end

  let ==(other: This) -> Bool do
    return this.x == other.x && this.y == other.y
  end
end
```

## String Concatenation

`+` works for strings:

```kex
"hello " + "world"   # "hello world"
```

Prefer interpolation for complex cases:

```kex
"${greeting}, ${name}!"
```

## Equality

`==` is structural equality by default. Override in `make` for custom behavior.
