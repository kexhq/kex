# Backends: BEAM, Browser and Native

> 📋 **Design.** The first example programs compile to both new
> backends (`kex --emit-js`, `kex --emit-llvm`); most of this is not built. It says what a backend has
> to provide, so that JavaScript for the browser (kexhq/kex#917) and native code
> through LLVM (kexhq/kex#1656) fit beside BEAM. It is meant to be corrected by
> the first small slice of both. The order of the work is in kexhq/kex#1659, and
> this document is the first step of kexhq/kex#1658.

Decided already, and not argued again here:

- JavaScript is for the browser only. Its first user is metro's client-side code.
  Node or Bun may run it for tests.
- The runtime for the browser is written in TypeScript.
- Native emits LLVM IR. Its first user is the kv86 emulator. It must run
  long-lived programs too, though BEAM stays the better choice for servers.
- Native frees and reuses memory by ownership, which the compiler proves. Values it
  cannot prove unshared are reference counted, with no tracing collector. An
  immutable value with one owner is updated in place.
- There are immutable and mutable arrays of a fixed size, for elements of any type.
  The mutable one comes first.

What this draft proposes, in short:

1. **Every name in the IR says how its value is stored.** This is the largest
   change, and both new backends need it.
2. The IR has operations of its own instead of Erlang's functions.
3. A `return` and a failed `.try` are jumps where they can be. Only real
   failures unwind the stack.
4. A pure function never waits, so in the browser only functions that may wait
   pay for being able to.
5. Arrays are generic, and the element type decides how one is stored. Processes
   share only immutable ones, so no memory is ever changed by two of them.

## Where the IR stands

The IR (`src/ir/ir.hxx`) has a shape that suits any backend: arguments are
atomic, a reassigned variable is a new name, and loops are tail calls. What it
says is about the BEAM:

- **It has no types.** The checker knows them, but a few nodes carry only a hint
  (`Proven`), and nothing in the IR says what a function returns.
- **Receivers are tested at run time.** `r.fullReg(0)` on a value the checker
  knows is a `Registers` calls a function that asks `is_record(This,
  'Registers', 5)` again.
- **Operations are Erlang's by name**: `element`, `is_record`,
  `iolist_to_binary`, `maps:get`. Several passes match on those names.
- **Some passes exist for the BEAM.** `guards` and `clause-tests` move what its
  guards cannot hold, `upgrade-points` is hot code reload, and
  `hoist-arith-checks` works around where `badarith` is caught.
- **Early exits are throws**, caught at the function's edge.
- **A block that reassigns outer variables** keeps them in the process
  dictionary, unless the callee was copied with the block in place.
- **It has no text form.** `--print-after` prints Core Erlang.

## 1. Representations

A `Float` and an `Integer` have to be told apart wherever a value's type is not
known, for instance when `inspect` prints `2.0` or `2`. An Erlang term says
which it is. A JavaScript number does not: `2.0` and `2` are the same value. A
machine register does not either.

So each name, parameter, result and field in the IR gets a representation:

| Representation | BEAM | Browser | Native |
| --- | --- | --- | --- |
| `Any` | term | JS value | tagged word |
| `Integer` | integer | number, or `BigInt` beyond 2⁵³ | tagged word: small, or a pointer to a GMP number |
| `Int64`, `UInt32`, ... | integer | number (`BigInt` for 64 bits) | machine integer |
| `Float` | float | number | `double` |
| `Bool` | atom | boolean | 1 bit |
| `Record(T)`, `Variant(T)` | tuple | object | pointer |

An explicit operation goes from one to another: `widen` to `Any`, and `narrow`
back where a pattern or a type test has shown what the value is. BEAM emits
nothing for them. In the browser, widening a `Float` wraps it in a small object.
On native it becomes a tagged word.

The representations come from the checker's types. They are what `Proven` is
today, but on every name, and checked by the `verify` pass.

**Where types do not hold.** A function called from Erlang, or from code
compiled with `--no-check`, may be given anything. It keeps `Any` parameters on
BEAM. The new backends do not accept a program that was not checked.

### What it costs

Measured for this draft, on a busy 8-core x86-64 machine. Take the numbers as
ratios. The native ones are C through `clang -O2`, standing for what the emitter
would write; the browser ones are Node 16.

| Operation | ns |
| --- | --- |
| kv86's `rd32` (two array reads, shifts and masks), BEAM | 140 |
| — native, tagged integers with every check | 13 |
| — native, machine integers | 10 |
| New value in a record of 10 fields, BEAM | 19 |
| — native, copied | 11 |
| — native, in place | 3 |
| `Integer` addition in JS, number with a check | 2 |
| — always `BigInt` | 40 |
| `Float` addition in JS, plain number | 4 |
| — wrapped in an object | 12 |
| Call in JS, plain function | 1.5 |
| — generator | 66 |

Three things follow:

- **`Integer` in the browser is a number that turns into a `BigInt`**, never
  always a `BigInt`.
- **Native can start with tagged integers.** Machine integers gain about a
  quarter more, so working out ranges (`Bits.and(x, 0xFF)` fits in 8 bits) can
  come later.
- **Only functions that may wait can be generators** in the browser. See
  [Processes](#5-processes).

## 2. Values

| Kex | BEAM (today) | Browser | Native |
| --- | --- | --- | --- |
| `Integer` | integer | number / `BigInt` | 63-bit small, else GMP |
| `Float` | float | number; wrapped in `Any` | `double`; boxed in `Any` |
| `Bool`, `()`, atoms | atoms | `true`/`false`, interned objects | small constants |
| `Char` | `{'Char', 120}` | object | code point; tagged in `Any` |
| `String` | UTF-8 binary | JS string | UTF-8 bytes with a count |
| `Binary` | `{'Binary', B}` | `Uint8Array` | bytes with a count |
| list | cons cells | cons cells | cons cells |
| tuple | tuple | array | object with a count |
| record, variant | tagged tuple | object of its type's class | object with a type pointer |
| `None`, variants without fields | atom | interned object | constant |
| map | Erlang map | persistent hash map | persistent hash map |
| function | fun | function | code pointer and captured values |

Rules that every backend has to follow, because programs can see them:

- **Integers have no limit.** An operation whose result does not fit switches to
  the big form, and a result that fits again switches back, so that equal
  integers look alike.
- **A `Float` is always finite.** Every operation that may overflow is checked,
  and fails with the place in the source. JavaScript and the processor answer
  infinity instead, so both need the test. BEAM's own `badarith` does it there.
- **`==` and map keys**: `1` and `1.0` are equal and one key, and so are `0.0` and
  `-0.0`. `kex_intrinsic_map.erl` has the rules, those for a `Measure` included.
- **Order.** Within one type the order is Kex's: numbers by value, strings by code
  point, a type's own `compare`, else field by field. It shows in `sort`, `min` and
  `Map.keys`. **Between types there is none that both backends of today share**:
  `[3, :b, "s", 2.5, (1, 2), [1], None].sort` puts `"s"` last on BEAM, which has
  Erlang's order, and fourth in the interpreter. The checker will refuse to sort a list
  of mixed types.
- **Strings compare by code point.** JavaScript's `<` compares UTF-16 units and
  puts `"～"` (U+FF5E) after `"😀"` (U+1F600), where Kex puts it before. `count`
  and `at` count code points too, and JavaScript's `length` does not.
- **Unicode tables.** A browser's `toLowerCase` and `Intl.Segmenter` follow the
  Unicode version of that browser. Where Kex promises one answer, the tables
  have to come from Kex.

### Integers on native, promoted in steps

An `Integer` has no limit, and pays for that only when it grows:

1. **A plain 64-bit number**, where its range is known to fit: a loop's counter, a
   masked value, an `Int64`. The type `Integer` alone is not enough, since all 64 bits
   are used and none is left to say that the value is big.
2. **Tagged**, the default: 63 bits and a mark, in one register, nothing allocated. The
   emitted code itself adds and checks for overflow, with no call.
3. **Big**, beyond that: one object with its digits inside, so one allocation. GMP's
   functions on digits (`mpn_*`) compute with it.

An operation moves its result up a step when it does not fit, and down again when it
does. Today there are the last two, but each operation is a call of the runtime, and a big
one is two allocations, the object and GMP's digits.

### Types at run time

`inspect`, `compare`, `==` and calls on an `Any` need to know a value's type.
BEAM finds the module of a type by the tuple's tag, in a table that each module
fills when it is loaded (`__kex_registry`).

The IR should say this once: a **type descriptor** for each record and sum type,
with its name, fields, variants, and the functions reachable by dispatch. BEAM
makes its registry from it. The others point to it from the value, as a class or
a type pointer.

## 3. Operations

The IR gets operations with Kex's meaning. Each emitter picks the instruction:

| Operation | BEAM | Browser | Native |
| --- | --- | --- | --- |
| integer `+ - *` | the same, no check | `+`, check, `BigInt` | add, check, GMP |
| float `+ - * /` | `+`, `badarith` | `+`, `Number.isFinite` | `fadd`, check |
| `Bits.and` | `band` | `&` up to 32 bits, else split | `and` |
| field of a record | `element` | property | load |
| new record with changes | new tuple | new object | reuse, or copy |
| is it this variant? | tuple's tag | class | type pointer |
| map get, put | `maps:get`, `maps:put` | runtime | runtime |
| join strings | binary | `+` | allocate, copy |
| array get, set | `atomics:get`, `atomics:put` | index | load, store |
| choose by a number | clauses | `switch` | `switch` |
| spawn, send, call a slot | runtime | runtime | runtime |

- `Call` names a Kex function by identity or a Kex intrinsic (`String.trim`),
  and never an Erlang module. BEAM turns the intrinsic into
  `kex_intrinsic_string:trim`.
- `BEAM.lists.reverse(x)` in a program becomes a `ForeignCall`, which only the
  BEAM emitter takes. The checker reports it elsewhere, as it does what an
  intrinsic lacks today.
- A backend's intrinsics are read from its own runtime, as `supports?` does now.

**Passes.** `simplify`, `specialize-blocks`, `fuse-lists`, `bool-conditions` and
`tail-returns` stay shared. `guards`, `clause-tests`, `upgrade-points` and
`hoist-arith-checks` move behind the BEAM emitter. Ownership is a pass in
front of the native one.

### Recursion

`List.map` calls itself and then puts the element in front of the result. The
BEAM's stack grows as it needs to. In Node such a function failed at about 9,800
elements, and a native thread's stack ends as well.

A shared pass can turn "the last call, inside a new list cell" into a loop that
fills the cell in afterwards. The program cannot see it, since nobody else has
the cell yet. It is needed for `map` and `filter` on both new backends.

Other deep recursion stays possible up to a limit, and going past it has to be a
failure that says so. On native a large reserved stack makes the limit high.

## 4. Leaving early, and failures

Three things are one mechanism in Core Erlang today and should be three in the
IR:

| | Example | In the IR |
| --- | --- | --- |
| Leaves this function | `return 0`, a failed `.try` | a jump to the function's end |
| Leaves from inside a block | `xs.each { \|x\| return x if x > 3 }` | a jump if the block was copied into the caller, otherwise unwinding |
| A failure | division by zero, no clause matches | unwinding, to the nearest `rescue` |

The BEAM may keep its throw for the first where a jump cannot be written.

Unwinding is a throw in JavaScript. On native it uses LLVM's `invoke` and
landing pads: nothing on the way that succeeds, and code that releases what each
function holds on the way that does not. A failure nobody rescues ends its
process, and then the process's whole memory goes at once, with nothing to
release one by one.

A failed `.try` carries the value of its `Error`, of any type. A runtime fault
carries a message with its place in the source, as `docs/error-handling.md`
describes.

**A `Result` that is returned need not be built on the heap.** Native can return it
in two registers, which one it is and its value. Then a function that may fail costs
the same as one that cannot (see kv86 below).

**`die` is not a failure.** It ends the whole program at once, from any process,
and no `rescue` sees it. A page and a program that loaded a Kex library cannot be
ended like that. There it stops everything Kex runs, tells the host, and
refuses later calls.

## 5. Processes

What a program may rely on **everywhere**:

- A process has its own state, and handles one message at a time.
- Messages from one process to another arrive in the order they were sent.
- A failure ends the process it happens in, and no other that is not linked.
- `slot`, `async slot`, `Task`, timers and timeouts mean the same.

What it may **not** rely on everywhere:

| | BEAM | Browser | Native |
| --- | --- | --- | --- |
| A busy process does not stop the others | yes | no | at a loop's turns and calls |
| Processes run at the same time | yes | no | later |
| Supervisors, links, monitors | yes | later | later |
| Hot code reload, other nodes | yes | no | no |

### In the browser

There is one thread, and a page must not wait. A call that waits for an answer
has to give the thread back and go on later. A generator can do that, but calls
through generators were about 40 times slower than plain ones.

**`foul` helps here.** A pure function cannot call a foul one, so it cannot wait.
All pure code compiles to plain functions. Among foul functions, those that reach
`receive`, a slot call with an answer, `Task.await` or `Task.sleep` may wait, and
the compiler can find them through the calls. Only they become generators.

Open: a foul function that takes a block, such as `each`, waits if the block
does. Where the block is copied in, that is settled. Where it is not, the
function needs two versions, or an answer from the block's type.

### Native

A process has its own memory, and a message is copied, as on BEAM. Reference
counts are then plain additions, and a process that ends frees everything it had.
The first version runs all processes on one thread, as fibers. Several threads
can come later without changing what a program sees.

### Slots

`picker.move(1)` is a call by name today:
`server_cast(Picker, 'move', [1])`, with the module's name kept in the server.
The IR gets operations for spawning and for each kind of slot call, and a table of
slots in the type's descriptor. BEAM keeps its names, which hot reload needs. The
other two put the function itself in the table.

## 6. Arrays

`Array<T>` is the immutable one and `MutableArray<T>` the other.

| | Mutable | Immutable |
| --- | --- | --- |
| Reading | `foul` | pure |
| Changing | `foul`, in place | pure, answers a new array |
| Sent to a process | refused | shared, or copied where that is cheaper |
| BEAM, numbers of a fixed size | `:atomics` | binary |
| BEAM, anything else | process dictionary, see below | tuple |
| Browser | `Int32Array` and the like, else an array | the same |
| Native | memory of the element's size | the same |

**The element type decides the storage.** An array of `Int64`, `UInt32`, `Int32` or
`UInt8` holds machine numbers. Any other holds values as they are stored elsewhere:
`String`s, records, `Integer`s without a limit.

**Only immutable arrays go from one process to another.** A mutable one belongs to
the process that made it. The checker refuses to send one, to capture one in a block
that another process runs, or to send a value that holds one, which it can tell from
the types. What follows from it:

- No two processes ever change the same memory, so there are no races, and native
  needs no atomic reads or writes.
- To hand over what a mutable array holds, freeze it. That copies it, or costs
  nothing if the array is not used again.
- An immutable array of numbers can really be shared: a binary on BEAM, memory with
  an atomic count on native. One of other values is copied on both, as messages are.
  A program cannot tell the difference.

**It decides whether a cycle is possible.** A mutable array can be put into itself
only if its element type leads back to it:

| Element type | Can it contain itself? |
| --- | --- |
| numbers, `String`, a record of such fields | no |
| `record Node do edges : MutableArray<Node> end` | yes |
| `Any`, a function, a type known only by a trait | perhaps |

The compiler can tell from the types, so the first kind costs nothing. For the
others, reference counting alone would never free a circle. A process that ends frees
all of its memory, circles too, so only programs that run for long would notice.
For those, native needs a small collector that looks only at such arrays, as Nim
does it. It can come after the first version.

Nothing else in Kex can make a cycle: values are immutable, and a block captures a
variable's value, not the variable, and cannot call itself. A local function can, so
native must pass it what it captured and not store it in itself.

**On BEAM a mutable array of anything but numbers is a problem.** The VM has nothing
that is mutable, holds any value, and is freed when nobody uses it. Measured for an
array of 1,024 elements, reading one and writing it back:

| | ns | Shared | Freed |
| --- | --- | --- | --- |
| `:atomics`, numbers only | 70 | yes | by itself |
| process dictionary | 260 | no | by hand, or when the process ends |
| ETS table | 270 | yes | by hand, or when the process ends |
| a tuple, copied each time | 1,040 | no | by itself |

The process dictionary it is, to begin with, since such an array belongs to one
process anyway. Inside `build`, below, the array is freed when the block ends. One
that lives longer is freed when its process ends, so a long-running server that makes
many keeps them.

- **On BEAM** a number in a mutable array takes 64 bits, whatever its type, as
  `:atomics` has only 64-bit integers. A `Float` would be stored as its bits, at some cost.
- **Writing a number that does not fit** fails, with a message that says so. A program
  that wants it to wrap around says so with `truncate` (kexhq/kex#1610).
- **An immutable array on BEAM** is quick to read and slow to change, as all of it is
  copied. A program that changes many elements builds it from a mutable one.
- **Which backend updates an immutable one in place?** Native does where the
  compiler proves that nobody else has the array, or sees at run time that its count
  is 1. BEAM and the browser have no counts, so there the proof is the only way.
  Building in a loop is the case worth proving first.

**Does filling an array make a function `foul`?** Not necessarily. An array that
is made, filled and frozen inside one call cannot be seen changing from outside:

```kex
let squares(n: Integer) = Array.build(n) { |cells|       # sketch, does not exist
  (0..<n).each { |i| cells.set(i, i * i) }
}
```

I would offer only this form as pure: the array exists while the block runs, and
`build` answers it frozen. The checker then has to refuse a block that lets it
out. Everything else that changes an array is `foul`.

## 7. Memory

Native only, as a pass on the IR with its representations. Ownership comes first, and
counting covers what it leaves.

### Ownership

- A value is **unique** if it was just made, or was moved from its only owner. At its
  last use it is overwritten or freed, with no count to look at.
- A parameter is unique if every call passes a unique value at its last use, and a
  result if every way out returns one. The native backend has the whole program, so
  this is solved over all its functions at once.
- An argument that is only read is borrowed, and costs nothing.
- Everything is freed before a tail call, so loops stay loops.
- **Big integers** are the first to gain. In `fib(n - 1, b, a + b)` the sum is the last
  use of `a`, so it is written over it.
- A record that is taken apart or changed gives its memory to the next one of the
  same size.
- Freeing a long list is a loop.
- **It has to follow values into lists, tuples and records.** In the 32 programs of
  `examples/` that native ran when this was measured, 30% of the objects were never
  stored in another, 66% were held by one, and 4% by more. One program made nine
  tenths of them, and those with maps or trees did not compile yet.

No proof finds every unique value, so how many it finds is measured: a report says
which values were proved unique and why others were not, and the tests keep the share
of dead objects that were freed. If that stays low on `binary-trees`, `map-heavy` and
kv86's core, counting comes sooner.

Measured for the first 10,000 Fibonacci numbers, computed and printed with GMP on an
Apple computer. The last row is C++ written by hand, so a best case:

| | Time | Memory |
| --- | --- | --- |
| Nothing freed, as today | 2.4 s | 18 GB |
| — with a faster allocator | 1.8 s | 17 GB |
| Two buffers, overwritten | 0.6 s | 3 MB |

### Counting

Some values have several owners, and which is the last shows only at run time: one
stored in two records, a list that is the tail of several, one that a block keeps.

- Only these have a count. It fits in the header an object has already.
- One whose count is 1 is reused like a unique one.
- Numbers in registers have no count, one more reason for representations.
- Immutable arrays of numbers have an atomic count, as processes share them. Nothing
  else does.

Until counting is there, a value not proved unique is never freed. What the proof
misses then costs memory, and never gives a wrong answer.

## On paper: metro's `EmojiPicker`

From metro's `docs/components`: `query` and `highlighted` as state, four events
and a list that is filtered on every key.

**On BEAM** it works today in another form. A smaller version of it, with `slot`s
for the events, was compiled for this draft and gives the same answer there and in
the interpreter. Its `Moved` event becomes:

```erlang
'move'(This, By) ->
    Found = found(This),
    New   = updateRecord(This, 'highlighted', clamp(element(3, This) + By, 0, length(Found) - 1)),
    {'kex_async', New, New}
```

**In the browser** the same IR would give this:

```js
function move(self, by) {                       // cannot wait: a plain function
  const last = Kex.sub(List.count(found(self)), 1);
  return new Picker(self.query, clamp(Kex.add(self.highlighted, by), 0, last));
}
```

| | Fits? | |
| --- | --- | --- |
| State, slots and events | ✅ | None of its slots wait, so it needs no generators |
| Searching: `filter`, `take`, `contains?`, `lowerCase` | ✅ | `lowerCase` needs Kex's Unicode tables, or accepts the browser's |
| `on:input="<%= Searched %>"` | ✅ | A constructor is a function |
| `onPicked : String -> Metro.Event` | ❌ | See below |
| Size of the page | ❓ | `kex_prelude.beam` is 4.6 MB, documentation included. Only what is reached may be sent, and calls on an `Any` reach everything of that name |

**A record with a function in it is not plain data.** Metro's design hands a
component rendered on the server to the browser "as it stands", but the server
cannot send the function in `onPicked`. Within the browser it is no problem. At
the border there are two ways: only components whose fields are data may be the
outermost one, or an event is described by a constructor's name instead of a
function. This is metro's to decide, and the compiler should report it, as in the
contract layer (kexhq/kex#918).

## On paper: kv86's core

From kv86 at `3b20b6f`: reading guest memory, changing a register, and running one
instruction.

**Reading memory** (`rd32`) looks up a page and then a word. With
representations, native code needs no test of the receiver and no tags:

```llvm
define i64 @"Machine.rd32"(ptr %cells, i64 %user, i64 %at) {
  %number = lshr i64 %at, 12
  %slot = add i64 %number, %user
  %entry = getelementptr i64, ptr %cells, i64 %slot
  %page = load i64, ptr %entry, align 8
  %mapped = icmp ne i64 %page, 0
  %low = and i64 %at, 3
  %aligned = icmp eq i64 %low, 0
  %fast = and i1 %mapped, %aligned
  br i1 %fast, label %read, label %slow

read:
  %offset = and i64 %at, 4095
  %cell = lshr i64 %offset, 2
  %index = add i64 %page, %cell
  %place = getelementptr i64, ptr %cells, i64 %index
  %word = load i64, ptr %place, align 8
  ret i64 %word

slow:
  %answer = musttail call i64 @"Machine.readSlow32"(ptr %cells, i64 %user, i64 %at)
  ret i64 %answer
}
```

(The bounds of the array are not checked here. `:atomics` does check them, so the
backend has to as well, unless it can prove the index.)

`user` and `at` are `Integer`s in the source. That they fit in 64 bits is known
only from their ranges. Until there is such an analysis they are tagged, at 13 ns
instead of 10.

**Running an instruction** is where the design was wrong at first:

```kex
foul executeOnRegisters(run: Action, r: Registers, before: Integer) -> Registers do
  run(this, r)
rescue |error|
  this.storeRegisters(r.withEip(r.eip + before))     # needs the registers from before
  BEAM.erlang.throw(error)
end
```

`run` gives a new `Registers`, but the `rescue` still holds the old one. Its count
is 2 at every instruction, so **it is never updated in place**, and rightly: a
fault must leave the registers as they were. In-place updates do nothing for the
hottest record in the program that was to gain from them. It is copied, at 11 ns
against 19 on BEAM. To do better, the fields would have to travel in registers
(kexhq/kex#1485 proposes that for BEAM).

| | Fits? | |
| --- | --- | --- |
| The machine as one array | ✅ | A mutable array of `Int64`. `peek` and `poke` become a load and a store |
| Other processes read and write it | ❌ | Not allowed any more, see below |
| `fullReg(0)`, `fullReg(1)`, ... | ✅ | `switch` |
| The loop over instructions | ✅ | A tail call to itself |
| Instructions as blocks in a list | ✅ | Calls through a function value, as on BEAM |
| Registers updated in place | ❌ | The `rescue` keeps the old ones |
| Faults: `BEAM.erlang.throw((:fault, ...))` | ✅ | As a `Result`, see below |
| Decoded blocks in the process dictionary | ❌ | Kex has no storage of its own that belongs to a process |

**kv86 shares its array in four ways**, and each becomes a message:

| Today | With the rule |
| --- | --- |
| The painter reads video memory while the processor runs, and reads it again until two pictures agree | The machine's process sends an immutable copy of what the screen needs, between two slices of its work. The painter still does the drawing |
| The window writes keys and mouse moves into the array | It sends them, and the machine takes them between two slices |
| The speaker reads what is played | The same as for the painter |
| A program reads `machine.text` while a session runs the machine | It asks the session |

No picture is caught half drawn any more. The copying is now the processor's work,
once per frame, and that has to be measured on both backends. kv86 will be
changed this way. It can be done before native exists, since messages and copies work
on BEAM today, and it shows early what a copy for each frame costs.

**Faults need nothing new.** kv86 throws them past functions that do not mention
them, which Kex refuses for its own failures. If those functions answer `Integer or!
Fault` instead, the fault travels as a value. For one read of guest memory:

| | Thrown | `or! Fault` |
| --- | --- | --- |
| BEAM | 131 ns | 151 ns with `match`, 137 with `.try` |
| Native, C through clang | 7.6 ns | 7.4 ns, in two registers |

A whole instruction has more such calls than one, so on BEAM kv86 should be measured
before it changes.

**The cache of decoded blocks** does need something: storage that belongs to a
process is written with `BEAM.…` today, and the core has to compile for both.

## Compiling and testing

- **JavaScript** is written as ES modules, **LLVM IR** as text for `clang`. Neither
  is linked into `kex`.
- **The IR gets a text form** and `--emit-ir`, so that tests can compare it without
  a backend.
- **The same specs run on every backend.** Each new one has a list of the specs it
  passes, which may only grow.
- **The interpreter is the judge.** It does not use the IR, so a mistake in the
  lowering that all the backends share shows up there.
- **The browser's runtime is TypeScript**, in one directory (`runtime/browser/`, say),
  the one place in the compiler where the rule against it in `AGENTS.md` does not hold. It is
  compiled to JavaScript when `kex` is built, and only that is shipped, so nobody who
  uses Kex needs TypeScript, Node or Bun.
- **The browser backend's specs run in Bun or Node.** Bun runs TypeScript as it is, and
  the VS Code extension's workflow uses it already. The two have different engines,
  Safari's and Chrome's, so running both now and then finds what only one accepts.
  What touches the page (events, rendering, a call to the server) still needs a real
  browser, later.

## The first programs

The two programs above test the design. They are not where to start. `examples/` has
154 files, and about half need nothing but the core language. Each step below adds
one or two things, and its programs already have known answers from the interpreter
and BEAM:

| Step | Programs in `examples/` | What it adds |
| --- | --- | --- |
| 1 | `hello`, `fact`, `fizzbuzz` | Calls, integers, strings, printing |
| 2 | `mandelbrot`, `loop_counter`, `fib` | `Float`, `return`, loops as jumps, ranges |
| 3 | `point`, `record`, `make`, `traits` | Records, dispatch, type descriptors |
| 4 | `qsort`, `closures`, `curry`, `blocks` | Lists, functions as values, long recursion |
| 5 | `binary_tree`, `optional`, `result`, `error_handling` | Sum types, `.try`, `rescue` |
| 6 | `maps`, `strings`, `json_parser`, `rational` | Maps, Unicode, big integers |
| 7 | `shopping_list`, `serving_rate_limiter`, `proc_task` | Processes |

Steps 1 to 5 are the first slice, on both new backends. They prove or refute sections
1 to 4 before anything large depends on them.

**For speed**, kexhq/bench has programs made to be measured, with versions in other
languages to compare with:

| Program | Shows |
| --- | --- |
| `binary-trees` | Reference counting and freeing |
| `nbody` | `Float`s in registers, records updated in place |
| `fannkuch-redux`, `spectral-norm` | Lists and loops |
| `pidigits` | Big integers |
| `map-heavy` | Maps |
| `process-ring` | Processes |

kv86's core and metro's components come after these, as the first real programs.

## Decided

For the language:

1. **Storage that belongs to a process**, typed, as kv86's `Local`, is part of the
   standard library.
2. **Arrays** are `Array<T>` and `MutableArray<T>`. A number that does not fit is a
   failure, and wraps around only through `truncate`.
3. **Mutable arrays of other values on BEAM** are kept in the process dictionary and
   freed when the process ends, to begin with.
4. **Order between types** is not defined. The checker refuses to sort a list of
   mixed types.
5. **`die` in a page or a library** stops everything Kex runs, tells the host, and
   later calls are refused.
6. **Recursion that goes too deep** is a failure with a clear message. `map` and
   `filter` become loops, so a long list is no problem.

For the project:

7. **Browsers** from about 2020 on, which have `BigInt` and modules.
8. **`--no-check` is refused** on the new backends.
9. **A target in `package.kex` says where it runs** with `platform:`, which is
   `:beam`, `:browser` or `:native`.
