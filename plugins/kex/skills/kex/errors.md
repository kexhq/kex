# Errors in Kex

There are no exceptions. Failure is a value, and the type says which kind:

- `X?` is an optional, `Just(x)` or `None`: something may be missing and the
  reason does not matter.
- `X or! E` is a result, `Ok(x)` or `Error(e)`: something may fail and the
  caller needs to know why. Make `E` a variant type, not a `String`.

```kex
type ConfigError = MissingKey(String) | NotANumber(String)

# `.try` unwraps a success and leaves the function on a failure. Here a
# missing key leaves through `rescue`, which says what the function answers.
let port(settings: Map<String, String>) -> Integer or! ConfigError do
  let text = settings.get("port").try
  match Integer.parse(text) do
    Ok(n)    => Ok(n)
    Error(_) => Error(NotANumber(text))
  end
rescue return Error(MissingKey("port"))
end

let half(n: Integer) -> Integer? = n.even? then Just(n / 2) else None

# `foul` because it prints. Every case of the result is matched.
foul report(settings: Map<String, String>) -> Void do
  match port(settings) do
    Ok(n)                => IO.printLine("port ${n}")
    Error(MissingKey(k)) => IO.printError("no ${k}")
    Error(NotANumber(t)) => IO.printError("bad number ${t}")
  end
end

# `rescue |error|` catches whatever `.try` let go of. It shares the
# function's `end`, and reads the parameters, never the body's locals:
# the failure can come before they are bound (`trying` after them can).
foul firstLine(path: String) -> String do
  let text = FS.File.read(path).try          # the full name needs no `using`
  return text.lines.first.or("")
rescue |error|
  IO.printError("cannot read ${path}")
  return ""
end

# Steps that can each fail chain with `into`; `map` changes the value
# inside a success. The first failure is the answer.
let doubledPort(settings: Map<String, String>) -> Integer or! ConfigError do
  port(settings)
    .into { |n| n > 0 then Ok(n) else Error(NotANumber("${n}")) }
    .map { |n| n * 2 }
end

main do
  IO.printLine(doubledPort({ "port": "21" }).or(0))
  report({ "port": "8080" })
  report({ "port": "http" })
  report({})
  IO.printLine(half(10).map { |n| n + 1 }.or(0))
  IO.printLine(firstLine("/nonexistent"))
end
```

## Rules

- Leave an optional or a result once, at the end of the chain:
  `config.get("port").map(~clean).or("8080")`.
- `.or(default)` takes the plain value; `.or(None)` and `.or(Just(x))` are
  wrong, because the result is still wrapped. For a default worth computing
  only when needed, pass a block or a function: `.or { expensive() }`,
  `.or(~compute)`. On a result the block gets the error: `.or { |e| ... }`.
- `opt.to(Result, error)` turns an optional into a result (`opt.to(Result) { ... }`
  computes the error only for `None`), and `result.to(Optional)`
  goes the other way.
- `.try` works on optionals and results alike, inside a function that can
  itself fail or that ends in a `rescue`, in a `make` block as anywhere else.
  Without a `rescue`, the failure leaves the function as it is, so the
  function must answer that kind: an optional's `None` needs a `T?` result, and
  a result's `Error(e)` a `T or! E` whose `E` takes `e`. Nothing converts on its
  own: `opt.to(Result) { error }` and `result.mapError { |e| ... }` do it on
  purpose.
- Nothing is wrapped for you. A function or block with a `.try` that can leave
  it writes its own success: `Ok(x)`, `Just(x)`, or `Ok(())` after a last line
  that only does something. Only a test's block (`it`, `describe`, `before`,
  `after`) may end in a plain value.
- `result.map { |x| ... }` changes a success and passes a failure on;
  `result.into { |x| ... }` runs another step that can fail. Both exist on
  optionals too. `&.` shortens them: `stock.take("tea", 1).into(&.take("mug", 1))`.
- `if let Ok(n) = Integer.parse(text)` is for one interesting case; `match` is
  for when both cases do work.
- `rescue` has three forms: `rescue |error|` followed by lines,
  `rescue return value` on one line, and arms such as
  `NotFound(path) => return "missing"`.
- There is no `rescue do |error| ... end`, no `try do`, no `raise` and no
  `begin`.
- A runtime fault is not a value: a division by zero, or a Float that
  overflows or is NaN (`Math.sqrt(-1.0)`). It ends the program unless
  `trying` or a `rescue` takes it, on both backends; the reason is then the
  String the program would print after `Error:`, always
  `file:line:col: runtime error: message`. A library function's fault
  (`Math.sqrt: undefined result (NaN)`) takes the place of your call that led
  to it. Check a divisor rather than rescuing the division.
- `die("message")` ends the program. It is for a broken invariant, never for
  a failure a caller could handle.
