# Error handling

Kex uses values to represent missing data and expected failures:

- `A?` is shorthand for `Optional<A>`: `Just(value)` or `None`.
- `A or! E` is shorthand for `Result<A, E>`: `Ok(value)` or `Error(reason)`.

Use an optional when absence is enough information. Use a result when callers
need to know why an operation failed.

## Handling an optional

Supply a default with `or`, or match when each case needs different work:

```kex
let names = ["Ada", "Grace"]
names.first.or("unknown")   # => "Ada"
[].first.or("unknown")      # => "unknown"

match names.first do
  Just(name) => IO.printLine("Hello, ${name}")
  None => IO.printLine("No names supplied")
end
```

`map` transforms a present value and leaves `None` unchanged:

```kex
["Ada"].first.map(~upperCase).or("UNKNOWN")   # => "ADA"
```

Use `set?` and `none?` to check presence without extracting the value.

## Handling a result

Match to retain the error, or use `or` when discarding it is intentional:

```kex
match Integer.parse("42") do
  Ok(number) => IO.printLine(number)
  Error(reason) => IO.printError("Invalid number: ${reason}")
end

Integer.parse("invalid").or(8080)   # => 8080
```

`ok?` and `error?` check which case a result contains. They do not unwrap it.

## Chaining fallible steps

Use `map` when the next step returns a plain value. Use `into` when it
returns another result or optional, to avoid nested wrappers:

```kex
Integer.parse("21").map { |n| n * 2 }   # => Ok(42)

Integer.parse("21").into { |n|
  n > 0 then Ok(n) else Error("must be positive")
}   # => Ok(21)

Just("42").into { |text| Integer.parse(text).to(Optional) }   # => Just(42)
```

An `Error` or `None` skips the remaining callbacks in its chain.

## Unwrapping with `try`

`.try` extracts a value from `Just` or `Ok`. On `None` or `Error`, it raises a
failure; it does not supply a default. Use `trying` and `rescue` to handle that
failure around a sequence of operations:

```kex
main do
  trying do
    let number = Integer.parse("invalid").try
    IO.printLine(number * 2)
  rescue
    reason => IO.printError("Could not parse: ${reason}")
  end
end
```

Use `match`, `or`, or `into` when handling a single missing value or failure
is clearer at the call site.

A failure that nothing handles leaves the function with the failure as the
function's result. So a function that declares its result must be able to hold
one: `.try` is refused in a function whose declared result is neither a
`Result` nor an `Optional`, unless the function has a `rescue` or the `.try`
is inside `trying`.

```kex
# Refused: a caller would get an `Error` where a `User` was promised.
let registered(name: String) -> User do
  let user = find(name).try
  user
end

# The failure is the function's own result.
let registered(name: String) -> User or! String do
  let user = find(name).try
  Ok(user)
end

# Or the function answers for it.
let registered(name: String) -> User do
  find(name).try
rescue |reason|
  User { name: "nobody" }
end
```

A `rescue` reads the parameters of the function or block it rescues, and
what its own arms bind, but not what the body binds: the failure can come
before the binding, so the checker refuses such a read. To use a local of
the body, rescue the step that fails with `trying` after the binding:

```kex
# Refused: the rescue cannot read `host`.
let served(port: Integer) -> String do
  let host = Environment.host()
  start(host, port).try
rescue |reason|
  "failed on ${host}: ${reason}"
end

# The `trying` rescues the step that has `host`.
let served(port: Integer) -> String do
  let host = Environment.host()
  trying do
    start(host, port).try
  rescue
    reason => "failed on ${host}: ${reason}"
  end
end
```

A function that declares no result takes the failure into the result it
infers. `.try` on an `Optional` makes the result `T?`; `.try` on a
`Result<T, E>` makes it `T or! E`. The body writes its success as `Just(v)` or
`Ok(v)`:

```kex
let initial(names: [String]) = Just(names.first.try.upperCase)   # String?
```

Nothing is wrapped for you, whether the result is declared or inferred. A body
that ends in the plain value is refused, and so is one that ends without a
value, where the success is `Ok(())`:

```kex
# Refused: `.try` can fail, so the result is `Integer or! ...`, not Integer.
let next(text: String) = Integer.parse(text).try + 1

let next(text: String) = Ok(Integer.parse(text).try + 1)

foul show(path: String) -> Void or! FS.FileError do
  IO.printLine(FS.File.read(path).try)
  Ok(())
end
```

The checker also refuses a function that mixes `.try` on an `Optional` with
`.try` on a `Result`, as no one result holds both failures, and one that
declares no result, leaves early with `return` and ends in a plain value.

A block is a function too, so the same holds for it. A block whose `.try`
can fail gives `T?` or `T or! E`, and `map` hands back each element's
outcome:

```kex
let doubled = ["1", "x"].map { |text| Ok(Integer.parse(text).try * 2) }
# [Ok(2), Error(NoDigits(0))]
```

Only the block of a test function (`it`, `describe`, `before`, `after`) may end
in a plain value: the test takes the block's outcome itself, and fails when a
`.try` in it does.

`each`, `times` and any other function that takes a block returning `Void`
throw the block's result away, and the failure would go with it. A `.try` that
would leave such a block is refused, so handle the failure in the block:

```kex
["1", "x"].each do |text|
  IO.printLine(Integer.parse(text).try)
rescue
  _ => IO.printLine("skipped ${text}")
end
```

To have the failure as the result, use a function that keeps what its block
returns. `map` hands back each element's outcome, and `reduce` with a `Result`
for its accumulator carries the first failure to the end:

```kex
let sumAll(items: [String]) do
  let none: Integer or! NumberParseError<Integer> = Ok(0)
  items.reduce(none) { |total, s| Ok(total.try + Integer.parse(s).try) }
end
```

Where the block is passed as a function that must give a plain value, the
call is refused like any other block of the wrong type.

Where a value cannot be missing, bind it by its pattern instead; a mismatch is
a fault, not a result:

```kex
let Just(first) = names.first
```

## Runtime faults

Some failures are not values: a division by zero (by an `Integer` or a
`Float` zero), or a `Float` result that overflows (`1e308 * 10`) or has no
value (`Math.sqrt(-1.0)`). Such a fault ends the program unless `trying`, a
function's `rescue` or a block's `rescue` takes it. It is rescued like a
`.try` failure, the same way on both backends, and the reason is a `String`:
the message the program would otherwise print after `Error:`. It always says
where in the program it happened, in one form:

```
<file>:<line>:<column>: runtime error: <message>
```

A fault an operator or a pattern raises names the operator or the `let`
(`app.kex:4:7: runtime error: division by zero`). One a library function
raises names the function in its message, and its place is that of the call
in your program that led to it: the innermost call written in your source
(not the stdlib's) that the fault passes through, whether it calls the
library function itself or a function value. A fault inside the stdlib, an
operator's there included, never names a stdlib file:

```
app.kex:13:27: runtime error: Math.sqrt: undefined result (NaN)
app.kex:15:5: runtime error: division by zero   # from Rational.of(1, 0)
```

A failed `assert` is not given a place: the test that ran it reports it.

```kex
let zero() -> Integer = 0

let ratio(a: Integer, b: Integer) -> Integer do
  a / b
rescue |reason|
  IO.printError(reason)   # app.kex:4:7: runtime error: division by zero
  0
end

main do
  IO.printLine(ratio(1, zero()))   # 0
  trying do
    IO.printLine(Math.sqrt(-1.0))
  rescue
    reason => IO.printError(reason)   # app.kex:13:27: runtime error: Math.sqrt: undefined result (NaN)
  end
end
```

A function without a `rescue` passes a fault on to its caller: unlike a
`.try` failure, it never becomes the function's result. Rescue a fault where
the program can carry on, and prevent the ones you can foresee: check a
divisor rather than rescuing the division.

`.try` is for what can fail. To chain over any Monad, a list's every element
for instance, `into` is its bind (`xs.into { |x| ... }`, see the language
spec's higher-kinded traits).
