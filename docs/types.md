# Type System

## Primitives

- `Integer` — arbitrary-precision integer; the default for plain integer literals. `Int` is an alias for `Integer`; use `Int64` for a fixed-width 64-bit integer.
- `Float` — 64-bit floating point (the default for a plain float literal, e.g. `3.14`)
- `String` — UTF-8 string
- `Char` — a single character, written `'a'`, `'\n'`, etc.
- `Bool` — `true` or `false`
- `None` — the absent case of an optional; it is falsy in conditions. Use `match`, `or`, or `set?` to handle presence explicitly.

### `String`, `Char`, and `[Char]` are three distinct types

A `String` is not a list. `Char` is not a 1-character `String`. And `[Char]` — a list of `Char` — is an ordinary list, not a `String`. Convert between the two with `chars` and `join("")`:

```kex
let c = "hello".at(1).try    # Char: 'e'
c == 'e'                     # true (Char == Char)
c == "e"                     # false — Char is not a String

['h', 'i'] == "hi"           # type error: a [Char] is never a String
"hi".chars                   # ['h', 'i'] — converts String -> [Char]
['h', 'i'].join("")          # "hi"       — converts [Char] -> String
'a'.string                   # "a"        — converts Char   -> String
IO.printLine(['h', 'i'])     # prints "['h', 'i']" — it is a list
```

The generic `to` conversion returns an optional: `None` means the value cannot
be converted. A `Char` also has `.string`, which always returns a `String`.
Some library types, including `Type` and `Measure`, define a total
`to(String)` overload that returns `String` directly. Check the receiver's
signature to see whether a conversion needs optional handling:

```kex
'a'.string                   # "a"       : String   — total, no .or("") needed
'a'.to(String)               # Just("a") : String?  — the protocol, uniform
5.to(String)                 # Just("5") : String?
"x".to(Integer)              # None      : Integer?
```

A conversion that could never answer a value is a type error, as long as the
checker knows both types:

```kex
["10"].to(Integer)           # type error: a [String] is never an Integer
["10"].first.to(Integer)     # Just(10)
```

`+` can concatenate characters and strings without an explicit conversion:

```kex
'a' + 'b'                    # "ab"  — two Chars build a String
"ab" + 'c'                   # "abc"
```

Strings support sequence functions such as `first`, `take`, `drop`, and `sort`.
`take` returns a `String`; `first` returns a `Char?`. Use `chars` to work with
a list of characters instead.

`map` collects its results into a list. Use `mapChars` when the callback returns
characters and you want a string:

```kex
"hi".map(&.upperCase)        # ['H', 'I'] : [Char]
"hi".mapChars(&.upperCase)   # "HI"       : String
"hi".map(&.codepoint)        # [104, 105] : [Integer]
```
`contains?` searches for a substring on a string and an element on a list:

```kex
"hello".contains?("ell")         # true  — String: substring
"hello".chars.contains?('e')     # true  — [Char]: membership
```

## Generics

Single-letter identifiers are generic type variables. Multi-letter identifiers are concrete types.

```kex
# A, B, K, V — generic
# Int, String, User — concrete
let identity(a: A) = a
let map(list: [A], f: A -> B) -> [B] = ...
```

## Traits

Traits declare type contracts. A trait lists required function signatures; default implementations use `let`. Types opt in via `make X implement: Trait do`.

```kex
trait Comparable do
  compare :> This -> Ordering
end

trait Describable do
  let describe = "a ${this.to(String).or("")}"   # default — overridable
end

make Point, implement: Comparable do
  let compare(other: Point) -> Ordering = @x.compare(other.x).thenBy { @y.compare(other.y) }
end
```

- `This` — the concrete implementing type (type-level); `this` — the instance (value-level)
- `let name(...) = ...` inside a `trait` block is a default implementation, overridable in `make`
- A type can implement multiple traits: `make X, implement: Comparable, Describable do`
- No diamond problem — trait membership is structural, not class-style inheritance

### Built-in Traits

| Trait | Satisfied by |
|-------|-------------|
| `Number` | Any integer or float type |
| `Integer` | `Integer` (arbitrary-precision) and all sized int types |
| `Float` | `Float32`, `Float64` |
| `Comparable` | Any type with `make X implement: Comparable` |
| `Equatable` | Any type with `make X implement: Equatable` |

### Numeric Bounds

Each sized numeric type has `MAX` and `MIN`, typed as that type: `Int8.MAX`
is `127`, `UInt64.MAX` is `18446744073709551615`, and `Byte.MAX` is `255`
(`UInt8` is another name for `Byte`).
`Integer` has none, since it is arbitrary-precision.

A sized integer stays in its range where a value enters the type: a literal
written for one must fit (`let b: Int8 = 200` is a type error), and `.to(Int8)`
answers `None` outside the range, alike for every sized type. Arithmetic on
sized values answers an `Integer`, which never wraps (`Int8.MAX + 1` is `128`);
it goes back into a sized type only through `.to`, and `.as` only widens from
a narrower sized type.

A `Float` is always finite: an operation that would produce infinity or NaN
raises, as the BEAM requires. `Float.MAX` and `Float.MIN` (also `Float32` and
`Float64`) are the bounds to use where other languages reach for infinity:

```kex
let lowest = readings.reduce(Float.MAX) { |low, x| x < low then x else low }
```

For a float type, `MIN` is the most negative finite value, not the smallest
positive one.

### `compare`, ordering and equality

`compare` answers an `Ordering`, declared in the standard library
(src/stdlib/comparable.kex):

```kex
type Ordering = Less | Equal | Greater
```

`compare` is the one function a type writes to be ordered. `Comparable`
builds the rest from it as defaults: `<`, `>`, `<=`, `>=`, `==`, `!=`, `min`,
`max` and `clamp`. A list's `sort`, `min`, `max` and `uniq`, and its
`contains?` and `indexOf`, use it as well.

So for a type with `compare`, `==` means "compares `Equal`", even when the
fields differ, and this holds wherever two values meet: on their own, in a
list, an optional, a tuple or a map:

```kex
record Fraction do
  num : Integer
  den : Integer
end

make Fraction, implement: Comparable do
  let compare(other: Fraction) -> Ordering = (@num * other.den).compare(other.num * @den)
end

let half = Fraction { num: 1, den: 2 }
half == Fraction { num: 2, den: 4 }          # true: they compare Equal
[half].contains?(Fraction { num: 2, den: 4 })  # true
```

A type without `compare` keeps structural equality: two values are `==` when
their fields are. That is the default and the fast one. Where the checker
knows such a type, `==` compiles to one term comparison. Where it knows a type
with `compare`, `==` calls that `compare` directly, and it is inlined as for
`<`. Only a value whose type is unknown until it runs is looked up then.

A `compare` should call two values `Equal` only when the program may treat
them as the same: `==`, `uniq` and `contains?` will.

## Sum Types (Enums)

```kex
type Shape
  = Circle(Float)
  | Rectangle(Float, Float)
  | Triangle(Float, Float, Float)

type Optional<A> = Just(A) | None
type Result<A, E> = Ok(A) | Error(E)
```

## Union Types

Inline unions are allowed but discouraged in favor of declared types:

```kex
let handle(input: String | Int) = ...
```

## Optional

`String?` is sugar for `Optional<String>`. `None` is the empty optional value.

```kex
let email: String? = None
let name: String? = Just("Akos")
```

## Records

```kex
record User do
  name : String
  age : Int
  email : String? = None
end

let user = User { name: "Akos", age: 30 }
```

## Tuples

Fixed-size, heterogeneous, per-position types:

```kex
let point: (Int, Int) = (1, 2)
let (x, y) = point
```

## Lists

Variable-size, homogeneous:

```kex
let nums: [Int] = [1, 2, 3]
let [first | rest] = nums
```

## Maps

JSON-style syntax, bracket access:

```kex
let ages = { "alice": 30, "bob": 25 }
let age = ages["alice"]   # -> Int?
let { "alice": a } = ages
```

## Range

`1..10` is a `Range<Integer>`, which implements `Enumerable`.
Its `.min` and `.max` return optionals; a range such as `10..1` is empty.

```kex
let r = 1..10
r.max   # Just(10)
r.map { |x| x * 2 }
```

## Formatting numbers

`to(String, format)` writes a number by a digit pattern, built with the
`Number.format` tag:

```kex
1.5.to(String, Number.format`#.00`)       # Just("1.50")   exactly two decimals
1.5.to(String, Number.format`#.##`)       # Just("1.5")    at most two
2.0.to(String, Number.format`#.##`)       # Just("2")
2.5.to(String, Number.format`#`)          # Just("3")      whole, ties away from zero
7.to(String, Number.format`000`)          # Just("007")    at least three digits
1234567.to(String, Number.format`#,##0`)  # Just("1,234,567")   grouped by thousands
1.125.second.to(String, Number.format`#.00`)   # Just("1.13 s")
Rational.of(1, 8).to(String, Number.format`#.00`)   # Just("0.13")   rounded exactly
```

- `0` is a required digit and `#` an optional one. Optional digits come
  before required ones in the integer part (`#0`) and after them in the
  decimals (`.0#`).
- `,` separates groups in the integer part; the digits between the last `,`
  and the point set the group size. With `culture:`, the culture's group
  separator replaces it.
- `.` starts the decimals, at most 15. The value is rounded to as many as the
  pattern allows; a value that rounds to zero has no minus sign. A `Float`
  holds most decimals only approximately (the float nearest `1.005` is a
  little below it, so `#.00` writes `1.00`); a `Rational` rounds exactly.
- The integer part always has at least one digit: `#.00` writes `0.50`.
- Integers stay exact however large; their decimals are zeros.

The pattern is checked during compilation, so a mistake fails the build with
a caret on the character:

```kex
Number.format`#.#0`   # error: a required decimal cannot follow an optional one; write `.0#`
```

A pattern known only at run time goes through `NumberFormat.parse`, which
answers a `Result` (`Error(Format.PatternError { position, message })` says where the
pattern goes wrong).
An interpolating tag (`` Number.format$`#.${zeros}` ``) is not checked during
compilation; an invalid one renders as `None`.

`radix:` still writes an integer in another base: `255.to(String, radix: 16)`
is `Just("ff")`.

## Units

`Measure` is the shared representation for every unit family. Time units are
available directly from the prelude and produce time measures stored
canonically as an exact Integer count of nanoseconds (other dimensions hold a
Float in their base unit):

```kex
let elapsed: Duration = 2.5.second

elapsed.canonical                 # 2500000000
elapsed.kind                      # :time
elapsed.to(String)                # Just("2.5 s")
```

Every `to(String…)` answers `String?`, whatever the receiver: a conversion
may not apply, and one shape covers them all. Interpolation and printing go
through `showValue` instead and need no unwrapping: `"took ${elapsed}"`.

A time measure is a `Duration` (`Measure<Quantity.Time>`), the span `Date`,
`Time` and `DateTime` take (below): `5.second`, `90.minute`, `2.day`. Every
timeout takes a Duration or Integer milliseconds: `Task.sleep(500)` and
`Task.sleep(500.millisecond)` wait as long. A Duration is scaled by a number
with `*` and `/` (`1.day * 3`) and ordered with `<` and `compare`.

## Types as values

`Type.of(x)` answers what a value is, as a record you can hold, print, compare
and take apart. It is in the prelude.

```kex
Type.of(42).to(String)                  # Just("Integer")
Type.of([1, 2]).to(String)              # Just("[Integer]")
Type.of((1, "a")).to(String)            # Just("(Integer, String)")
Type.of(Date.of(2026, 7, 30))         # Result<Date.Date, Time.TimeError>
Type.of(x) == Type.named("Date.Date")  # ordinary record equality
Type.of(point).fieldNames             # ["x", "y"]
Type.of(Light).constructorNames       # ["Light", "Dark"]
Type.returnedBy(Date.parse).to(String)  # Just("Result<Date.Date, Time.TimeError>")

"34".to(Type.of(234))                 # Just(34) — `.to` takes a Type value
5.to(String)                          # Just("5") — or a bare type name
```

`fields` and `constructors` describe a type's shape as declared, for code that
derives something from it — a decoder, a form, a schema:

```kex
Type.of(point).fields.map { |f| (f.name, f.valueType.showValue) }
# [("x", "Integer"), ("label", "String?")]
Type.of(user).fields.filter { |f| f.optional? || f.default? }   # may be left out
Type.of(Light).constructors.map { |c| (c.name, c.arity) }
# [("Light", 0), ("Dark", 1)]
```

Each `Type.Field` has `name`, `valueType` (the declared type as a `Type`),
`optional?` (declared `T?`) and `default?` (has a declared default). Each
`Type.Constructor` has `name`, `arity` and `argTypes`. Both come in declaration
order.

The answer comes from the compiler where it has one: a checked expression
knows things a value cannot carry, such as the unused half of a `Result` or
that `Light` belongs to `Shade`. Where it does not — gradual code,
`--no-check`, a value arriving from another process — the value itself is
asked. That fallback is honest but lossy: `Type.of([])` is `[?]`, because an
empty list has no element to inspect.

A function's type is its signature — parameters, result, and whether calling it
is a side effect:

```kex
Type.of(helloWorld).to(String)    # Just("String -> String")
Type.of(shout).to(String)         # Just("foul String -> String")
Type.of(shout).pure?              # false
```

`Type.returnedBy` is answered by the compiler alone, so it needs the NAME of a
function: a lambda or a function value carries no signature at runtime, and an
overloaded name has no single answer. Both are compile errors.

Either form can be written where a TYPE goes — in a declaration, an
annotation, or a binding:

```kex
type Row = Type.returnedBy(parseRow)     # a computed alias, usable as a type
answer : Type.of(42)                     # a standalone declaration
let answer = 7
let items: [Colour] = []                 # ordinary annotations, now on bindings
```

One limit: expressions inside a string interpolation are not type-checked, so a
`Type.of` written in `${...}` falls back to the value and reports a bare
`Function` for a function argument. Bind it outside the interpolation.

## Dates and times

Three civil record types, each in a standard-library module of its own outside
the prelude. `Date` is a calendar day with no time and no zone, `Time` a time of
day with no date and no zone, and `DateTime` both plus a fixed offset from UTC.
Their functions work qualified with no import (`Date.of`, `DateTime.now()`),
and the type is `Date.Date` written in full. `using Date` names it bare, as in
`let due: Date`, and brings in the weekdays as `Weekday.Monday` …
`Weekday.Sunday`. The modules share function names (`of`, `parse`, `now`), so
to name several of the types bare, import just the types:
`using Date, only: [Date, Weekday]` and `using DateTime, only: [DateTime]`.
The spans `5.second` and `1.month` are in the prelude.

```kex
let due = Date.of(2026, 7, 30).try   # Date
due.iso                                  # "2026-07-30"
due.weekday.name                         # "Thursday"
(due + 10.day).iso                    # "2026-08-09"
due.addMonths(1).iso                     # "2026-08-30"; clamps when needed

let moment = DateTime.parse("2026-07-30T14:03:00+02:00").try
moment.utc.iso                           # "2026-07-30T12:03:00Z"
moment.epochSeconds                      # 1785412980
moment.compare(other)                    # Less | Equal | Greater, by instant

DateTime.now()                               # foul: reads the host clock
```

`Date`, `Time`, `DateTime` and `Duration` are `Comparable`, so `<`, `==`, `max`
and a list's `sort`, `min` and `max` order them: a `DateTime` by instant,
whatever its offset. 12:00Z and 14:00+02:00 are `==`; compare their `offset`
too to tell them apart. A list's `sort`, `min` and `max` need a `Comparable` element type; for
anything else, pass a block to `sort` or use `sortBy`, `minBy` and `maxBy`.

Each type has a module of its own — `Date.of`, `Date.parse`, `Date.fromEpochDay`,
`Time.of`, `Time.parse`, `Time.midnight`, `DateTime.of`, `DateTime.parse`,
`DateTime.fromEpochSeconds` — and all three answer `now()` and `utcNow()`
(`Date.today()` reads better where you want a day). The calendar helpers
`Date.daysInMonth(year, month)` and `Date.leapYear?(year)` live in `module Date`. Use UFCS to call functions with these record values as their first argument.

Zones are fixed offsets only — UTC, an explicit `+02:00`, or the system zone's
offset at a given instant. Named IANA zones and DST rules are not modeled, so
`DateTime.now()` is correct for the present moment but cannot predict the offset
for a future local time.

Physical SI constructors and arithmetic are opt-in through `Units.SI`. `using`
brings its public names into scope, so qualification is only needed without an
import or to resolve an ambiguous name:

```kex
using Units.SI

let distance = 100.meter  # Measure
let speed = distance / 9.58.second
distance.to(String, in: kilo(Meter))  # Just("0.1 km")
5.kilometer.to(String)                # Just("5.0 km")
let energy = 31544.watt * 1.hour
energy.to(String, in: kilo(Watt * TimeUnit.Hour))  # Just("31.544 kWh")
```

What a unit measures is part of its type: `Meter` is a `Unit<Quantity.Length>`
and `Watt` a `Unit<Quantity.Power>`, as `5.meter` is a
`Measure<Quantity.Length>`. Converting to a unit of another dimension is a
compile error, so `convertTo` returns the measure itself:

```kex
5.kilometer.convertTo(Meter).showValue   # "5000.0 m"
1500.watt.convertTo(Meter)               # does not compile
```

`kilo`, `mega`, `giga`, `milli`, `micro` and `nano` take a unit and return one
of the same dimension: `kilo(Meter)` is the kilometre. To *write* a measure in
a prefixed unit, use the fused constructor: `5.kilometer`, `3.kilowatt`,
`250.milligram`.

Units multiply and divide as measures do, with the same table of dimensions:

```kex
let energy = 31544.watt * 1.hour
energy.to(String, in: kilo(Watt * TimeUnit.Hour))            # Just("31.544 kWh")
let pace = 10.meter / 1.second
pace.to(String, in: kilo(Meter) / TimeUnit.Hour)             # Just("36.0 km/h")
Volt * TimeUnit.Hour                                         # does not compile
```

Every unit is displayed the same way: `90.minute.to(String, in: TimeUnit.Hour)`,
`5000.meter.to(String, in: kilo(Meter))`, `size.to(String, in: MiB)`. Each
takes a digit pattern as well (see [Formatting numbers](#formatting-numbers)),
labelled `format:` after `in:`:
`` 1500.watt.to(String, in: kilo(Watt), format: Number.format`#.00`) `` is
`Just("1.50 kW")`.

The time units, `TimeUnit.Nanosecond` through `TimeUnit.Week`, are in the
prelude. They live in the module `TimeUnit`, so they are always written with
it and never collide with a `Second` or a `Day` of your own.

A unit of your own is a value of the `Unit` record, typed by its dimension:

```kex
let Fortnight: Unit<Quantity.Time> = Unit {
  factor: 1209600000000000.0, dimension: :time, symbol: "fn"
}
6.week.to(String, in: Fortnight)   # Just("3.0 fn")
```

Decimal and binary information units are provided separately by `Units.Data`.
They produce the same `Measure` type; the uppercase names are conversion unit
values:

```kex
using Units.Data

let asset: Measure<Quantity.Data> = 5.megabyte
let binary: Measure<Quantity.Data> = asset.convertTo(MiB)
let cache = 2.gibibyte
asset.to(String, in: MB)   # Just("5.0 MB")
asset.to(String, in: MiB)  # Just("4.76837158203125 MiB")
```

Data constructors use singular names, just like SI: `byte`, `kilobyte`,
`megabyte`, `gigabyte`, `terabyte`, `kibibyte`, `mebibyte`, `gibibyte`, and
`tebibyte`. `byteSize` is an alias for `byte`.
`KB` means 1000 bytes, while `KiB` means 1024 bytes. Likewise, `MB` is
1000000 bytes and `MiB` is 1048576 bytes.

File and data APIs return integer byte counts. Import `Units.Data` to compare
those counts directly with a data-size threshold:

```kex
using Units.Data

type UploadCheck = Accepted | FileTooBig

let checkSize(file: FS.FileInfo) -> UploadCheck do
  if file.size > 30.megabyte
    return FileTooBig
  end
  return Accepted
end
```

`<`, `>`, `<=`, and `>=` work with the byte count on either side. They compare
against the measure's size in bytes, so `1048576 > 1.megabyte` is true while
`1048576 > 1.mebibyte` is false. Comparing a byte count with a time or SI
measure is a compile error.

Use `.byte` when you want to display or convert a byte count:

```kex
using Units.Data

main do
  match FS.File.size("report.pdf") do
    Ok(count) => do
      let fileSize = count.byte
      IO.printLine(fileSize.to(String, in: MB).or(""))   # decimal MB
      IO.printLine(fileSize.convertTo(MiB))
    end
    Error(_) => IO.printError("Cannot read the file size")
  end
end
```

For an in-memory payload, `Binary.length` counts bytes. `String.count` counts
characters; use the UTF-8 byte count when measuring encoded text:

```kex
using Units.Data

let payload = Binary.fromBytes([104, 105])
payload.length.byte.to(String)  # Just("2.0 B")
"é".count                      # 1 character
"é".bytes.count.byte.to(String) # Just("2.0 B")
1048576.byte.convertTo(MiB).showValue # "1.0 MiB"
```

Keep integer byte counts for file offsets, read lengths, and buffer sizes.
`Measure` uses floating-point quantities for unit conversion and display.

## Enumerable

`Range`, `[A]` (lists), `String`, `Map<K, V>`, and the opt-in `Data.Set`,
`Data.Queue` and `Data.Stack` collections implement one collection trait
through the same `trait`/`make implement:` mechanism as the Type Hierarchy
section above — not nominal inheritance:

```kex
trait Enumerable<T> do
  reduce :> A -> (A -> T -> A) -> A
  items  :> [T]
  # defaults built on reduce: each, eachIndexed, all?, any?, none?, one?,
  #   find, count(predicate), map, mapIndexed, filter, into, filterMap
  # defaults answering a list, built on items: reject, partition, sort,
  #   sortBy, min, max, minBy, maxBy, sum(f), groupBy, tally, uniq, first,
  #   take, drop, takeWhile, zip, join, contains?, slices, windows
end

make A is Discrete => Range<A>, implement: Enumerable<A> do
  let reduce(acc, f) = ...
  let items = ...
end
```

A type may override any default to keep its own shape (`Map.filter` answers a
map, `Set.map` a set) or to be faster (`List` keeps its own implementations).

`Stream<A>` remains lazy and provides its own `map`, `filter`, `take`, and
`drop`; it is not `Enumerable` because reducing an unbounded stream may not
terminate. `Feed<A>`, the one-shot counterpart for a source that can only be
read once, is not `Enumerable` either — every read of it is `foul`, and
folding it twice would answer different things. `feed.items` drains it into a
list. See `docs/streams.md`.

## Atoms

Atoms are named values such as `:ok`, `:error`, and `:reset`. Use them for
labels and message tags when you need a fixed name rather than arbitrary text.
Two atoms with the same name are equal. An atom is distinct from a string:
`:ok.string` returns `"ok"`.

An atom can also be used as a type that accepts only that value. A union of
atoms restricts a value to a set of names:

```kex
let status: :ok | :error = :ok
type CounterMsg = :increment | :reset | (:get, Process<Int>)
```

Here `status` accepts only `:ok` or `:error`. `CounterMsg` accepts the two
simple message tags or a tuple containing `:get` and a process identifier.

## Block Type

`Block<A>` represents a `do...end` block:

- `Block<A>` — returns last expression
- `Block<[A]>` — collects each expression into a list
- `Block<P, A>` — a `do |p| ... end` block handed a `P`. The result is always
  the last argument, so `Block<P, Q, A>` is handed two values, and
  `Block<P, [A]>` collects

```kex
type HtmlFunction = String? -> [String] -> Block<[Element]> -> Element
```

## Specialized Make

`make` can target specialized generic types:

```kex
make [Int] do
  let sum = this.reduce(0, ~(+))
end

make [String] do
  let unlines = this.join("\n")
end
```

The compiler picks the most specific match at the call site.
