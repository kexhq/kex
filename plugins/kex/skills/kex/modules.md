# Modules in Kex

A module is a namespace. Its functions are called with the module's name in
front, which needs no `using`, or by their bare names after `using`.

```kex
module Geometry do
  let square(n: Float) -> Float = n * n

  let circleArea(radius: Float) -> Float = Math.PI * square(radius)

  private do
    let secret(n: Float) -> Float = n
  end
end

module Report do
  using Geometry, only: [circleArea]

  let line(radius: Float) -> String = "area ${circleArea(radius)}"
end

main do
  IO.printLine(Geometry.square(3.0))         # the full name: no `using`
  IO.printLine(Report.line(1.0))
end
```

## A program in several files

A file that starts with `module Name` is found by `using Name` from the files
beside it, by its file name: `module Inventory` lives in `inventory.kex`. A
file with no `module` line cannot be used from another file.

```kex inventory.kex
module Inventory

type StockError = UnknownItem(String) | NotEnough(String, Integer)

record Item do
  name  : String
  count : Integer = 0
end

record Stock do
  items : [Item] = []
end

make Stock do
  let add(name: String, count: Integer) -> This do
    New { items: [...@items, Item { name, count }] }
  end

  let take(name: String, wanted: Integer) -> This or! StockError do
    let item = @items.find { |item| item.name == name }.try
    return Error(NotEnough(name, item.count)) if item.count < wanted
    let rest = @items.map do |other|
      let left = other.count - wanted
      other.name == name then Item { ...other, count: left } else other
    end
    Ok(New { items: rest })
  rescue return Error(UnknownItem(name))
  end

  let total -> Integer = @items.reduce(0) { |sum, item| sum + item.count }
end

let empty -> Stock = Stock {}
```

```kex shop.kex
using Inventory                              # finds inventory.kex beside this file

main do
  let stock = empty.add("tea", 5)            # without the `using`: Inventory.empty
  match stock.take("tea", 9) do
    Ok(left)                  => IO.printLine(left.total)
    Error(NotEnough(name, n)) => IO.printLine("only ${n} ${name}")
    Error(UnknownItem(name))  => IO.printLine("no ${name}")
  end
end
```

```kex stock.spec.kex
using Inventory                              # a spec reaches a module like any file

describe("Inventory") do
  it("refuses more than there is") do
    let stocked = Stock {}.add("mug", 1)
    Assert.equal(stocked.take("mug", 3), Error(NotEnough("mug", 1)))
  end
end
```

## Rules

- A file that is one module starts with `module Name` on its own line, with no
  `do` and no `end`; the rest of the file is the module. Nested modules use
  `module Name do ... end`.
- File names are snake_case, as `using` finds a module by its name: `module
  OptionParser` lives in `option_parser.kex`, `module Net.HTTP.WebSocket` in
  `net/http/web_socket.kex`.
- A program's own module named like a standard-library module (`module
  Parsing` in `parsing.kex`, or `module Console do ... end` in the program)
  shadows it in that program: `Parsing.x` is always the program's, and the
  stdlib's `Parsing` cannot be reached from it. The stdlib's own code keeps
  using its module, so a stdlib module added later never breaks a program. A
  file only named like a stdlib module, whose header declares no such module,
  is not that module.
- `using M` brings in every public name; `using M, only: [f, g]` brings in
  those; `using M, as: Short` only shortens the prefix. Put `using` in the
  narrowest place that needs it: a function body may start with one.
- Pick one: the full name and no `using` (`Geometry.square`), best for two or
  three uses, or `using Geometry` and the bare name (`square`). A `using` whose
  names are all written out in full does nothing: leave it out.
- What the prelude has (`Duration`, `Task`, `Process`, ...) needs neither.
- Everything is public unless it sits in the module's `private do ... end`
  block, which goes after the public functions.
- Inside a module, call its own functions by their bare names.
- A type's functions that take no receiver (`of`, `DEFAULT`, `from`) go in a
  module named after the type, beside its `record`: `Culture.Culture.of` in
  full, `Culture.of` under `using Culture`. A module and a type may share a
  name, and the `using` never brings `of` in bare.
  `of` builds a value from its own parts or looks one up by a key
  (`Rational.of(1, 2)`, `Culture.of("HU_HU")`); `from` converts from another
  type or a collection (`Set.from(items)`, `Rational.from(5)`).
  A tagged-literal tag stays at the module's top level instead: `re` under
  `using Regex`, as in `` re`\d+` ``.
- Standard-library modules outside the prelude work the same way: write
  `FS.File.read` or `JSON.parse` and no `using`, or `using FS` and `File.read`.
  `kex -s <Name>` says which module a name is in.
- A module is not a value: `show(Math)` is an error. `X.module` describes one
  (`module` is a keyword, so nothing can shadow it): `name`, `functions`, and
  whether it runs on this backend, `supported?`, `supports?(:f)`, `whyNot`,
  `unsupported`. Guard backend-specific code with it, not with `Kex.BACKEND`:
  `if System.module.supports?(:run)`. Every function is declared on every
  backend; only what it reaches differs.
- The checker warns (KEXWT-0003) of an unguarded call that cannot work on
  the backend it checks for, and says which guard silences it.
  `kex --features app.kex` lists everything the program reaches that each
  backend lacks.
