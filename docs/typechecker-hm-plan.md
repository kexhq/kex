# Type checker: Hindley–Milner with traits

The design the type checker follows: Hindley–Milner inference with traits as
type classes, the rules for what does not fit HM (§4.5), and the decisions
taken on top of it (§5–§9). It is a specification, kept current as the checker
changes.

The plan that brought the checker back to this design (tracking issue #808)
is done. Its history (the status log, the evidence of drift, staging, risks,
open questions and the type-name inventory, formerly §1–§3 and §10–§15) is in
this file's git history. Section numbers are kept, because source comments
cite them.

## 4. Hindley–Milner with traits

The design the new core implements. Anything that does not fit it is a
decision to raise on #808 first, not a special case to add.

### 4.1 The core is HM

- Every expression generates constraints, and **unification** solves them.
  Unification is the only way two types are related. It replaces the
  `argMatchesParam` sites, the "permissive" flags and the `UnknownType` escapes.
- **Annotated functions** get one type scheme, checked once. The exception is a
  bare trait result with several parameters of that trait, which is
  checked per call (§4.5, rule 7).
- **Unannotated functions are checked at each call site** (decision 1, §5).
  Re-checking a `let`-bound function at each use is a standard formulation of
  let-polymorphism: checking `let f = e in body` is equivalent to checking
  `body` with `e` substituted.
- A type variable in a **written signature is rigid** (#644): `let same(a: A) ->
  A` cannot be specialised by its body.
- An unsolved variable is either generalised (in an annotated signature) or an
  error. It is never a silent "accept", and there is no defaulting (decision 2).
- Mutable `var`s are monomorphic (the value restriction, as in ML).
- The textbook formulation to follow is HM(X) / OutsideIn-style constraint
  generation and solving.

### 4.2 Traits are type classes

Qualified types, after Jones:

- A bound such as `Comparable` on a type variable is a constraint, carried in
  the type scheme and discharged by instance resolution.
- `make … Box<A>, implement: Pretty` with a condition on `A` is an instance with
  a context (#651).
- Instances are coherent, with overlap and orphan rules, because separate
  compilation depends on it.
- Lowering passes dictionaries (#651).
- What a bare trait name means in each position is decision 4 and decision 5
  (§5).

### 4.3 Bidirectional checking is layered on HM

As in GHC and OCaml, check mode does not replace inference:

- `checkExpr(e, expected)` pushes an annotation or a known expected type down,
  into lambdas, branches, literals and arguments.
- Errors are then reported at the expression that is wrong, not at the end of a
  chain.
- Literals and the joins see their target (§4.5).
- Inference stays unification. Check mode only decides where constraints are
  generated and where errors are reported.
- Every syntax form has one rule, and every child is either checked against a
  type or inferred into a constraint. Guards and conditions are checked against
  `Bool`, bodies against their declared result types, and arguments against
  parameter types.

### 4.4 Extensions

Each is a known extension of HM that keeps principal types:

| Feature | Extension | Reference |
|---|---|---|
| Record rows (`spec/row_polymorphism.kex`) | row-polymorphic unification | Rémy; Leijen |
| Higher-kinded traits | kinds and kind inference; type variables in head position | Jones' constructor classes; Haskell 98 |
| Inferred capability sets | effect rows, unified like record rows | Koka (Leijen) |

### 4.5 What does not fit HM, and how it is contained

This is the **complete** list of rules that go beyond plain HM unification.
Each is one rule in one place. This section is normative: §5 gives the
evidence and the reasoning for each decision, and where the two differ, this
section wins. A new rule is added here first, or it does not exist.

1. **Numeric promotion.** `Integer` op `Float` gives `Float`, as one table in
   the operator rule. It is resolved when both operand types are known, and
   deferred as a constraint until then. It is never a subtype relation.
2. **Literals.** A literal takes the type expected of it: a declared type
   (`let b: UInt8 = 255`), or the other operand of an arithmetic operator
   (`x + 1` with `x: Float`). Unconstrained, `1` is `Integer` and `2.5` is
   `Float` (decision 2). A distinct type is not a type a literal takes: `1`
   enters a `BookId` only as `1.as(BookId)`, or two ids over `Integer` could
   be passed swapped (#874).
3. **The join** (decision 3, #415) for branches and list elements: equal types
   stay, sibling constructors join into their ADT, a branch that never returns
   drops out, and different types join into their **union**. The compiler never
   picks a trait for a join. A join happens only where no type is expected,
   and only over types already known (rule 6 makes sure of that).
   **Unification never forms a union.** It may bind a type variable to a union
   that already exists: `twice(x)` with `x : Integer | Float`, or `map` on an
   `[Integer | String]`, binds the variable to that union. What it never does
   is make one by joining two types, when `A` meets `Integer` in one place and
   `String` in another. That is a mismatch, as in plain HM, and only rule 3
   makes unions.
4. **Overload sets.** Kex chooses functions by type: same-name functions with
   different parameter types, functions on a receiver (`x.label` on `Dog` or on
   `Robot`), and `to(T)`. Every overload declares what it takes and returns, so
   an overloaded name has a fully known type: the **intersection** of its
   signatures, `(Integer -> String) & (String -> String)`.
   - A call with a known argument type resolves to the one matching member, and
     its result is that member's declared result.
   - A call whose argument is still unknown constrains it to the **union** of
     the members' parameter types. Its result is what every matching member
     answers when they agree; when they do not, the call stays open in the
     definition and is typed at each call with that call's types (decision 1,
     which wins here, decided 2026-11-24). A receiver whose type is a union
     already gets the union of the members' results.
   - A type variable is never solved by picking one member, which was #643's
     bug.

   This is what the checker already does: with `describe` overloaded on
   `Integer` and `String`, `let show(x) = describe(x)` is typed
   `Integer | String -> String`, and `show(2.5)` is rejected. `let tag(x) =
   x.label` accepts a `Dog` and a `Robot` and runs each correctly. Overloads
   stay overloads. They are not turned into type classes.
5. **Intersections** are kept, as the type of overload sets. Whether a program
   may also write intersection types itself is part of #342's type grammar.
6. **Unannotated functions are checked per call** (decision 1). They have no
   type scheme of their own. Each call checks the body with the argument types
   it receives, memoised by those types. This is the substitution formulation
   of let-polymorphism, not generalisation, and it gives up principal types for
   unannotated code.
7. **A bare trait as a result type follows the parameters** (decision 4). With
   one parameter of that trait, the result is that parameter's type, which is
   ordinary HM with an implicit type variable. With several parameters it would
   be a type function of the arguments (`join(A, B)`), which HM has no place
   for. Decided (2026-11-24): such a signature is checked per call, like an
   unannotated function (`spec/error_trait_result_several_params.kex`).
8. **Trait types are existentials** (decision 5). A value of type `Shape` or
   `Number` carries its implementation, and calls on it dispatch at run time.
   A value becomes one only where a trait type is **written**: a parameter, a
   typed `let`, a return type, an element type (`let xs: [Shape] = …`). A join
   never makes one (rule 3), and unification never does.

Anything else that passes today through `argMatchesParam`'s directional checks
(optional wrapping, `Any`, matching tolerant of unknowns) has to be justified as
one of these eight or become an error.

---

## 5. Decisions

The evidence and reasoning behind the rules in §4.5. Each was checked against
today's compiler before deciding. The rules themselves live in §4.5, and this
section does not restate them as a second specification.

### Decision 1: unannotated functions are checked at each call site

```kex
let f(c: Bool, x) = c then x else 1

f(true, 5)      # Integer
f(true, "s")    # String | Integer
```

- A branch whose type depends on an unannotated parameter is joined within each
  call's check, once the argument's type is known. No type scheme ever carries a
  pending join.
- Overload sets (§4.5, 4) rely on the same property.
- **Recursion:** a recursive unannotated function is checked monomorphically
  within its own body, or needs an annotation.
- **Module boundaries:** an exported function is annotated, so KexI carries its
  signature rather than its body. This matches the style rule that single-body
  functions carry inline types.
- **Hover** on an unannotated function shows its type at the call under the
  cursor.

Costs that the rule must handle, measured on today's compiler:

- **A function nobody calls must still be checked.** Today `let g(x) =
  x.upperCase + 1` with no caller gives "No errors found". Every body is
  checked at least once with fresh variables for its parameters, so an error
  that holds for every argument type (here, `String + Integer`) is reported at
  the definition.
- **Errors are reported once per definition.** Today a wrong body called twice
  reports the same error twice. Errors from per-call checks are deduplicated by
  location, listing the calls that triggered them.
- **Memoisation.** Nested unannotated calls re-check multiplicatively, the
  template-instantiation problem. Each check is memoised by the tuple of
  argument types.
- **Tooling has no type to show at the definition.** `kex -s`, KexI and hover
  at the definition need a display. Show the constraints the body puts on its
  parameters (`x: has upperCase`), or ask for an annotation.
- **"Exported functions are annotated" breaks existing code.** Counted, then
  decided (2026-11-24): required. An exported function that leaves a parameter
  or its result untyped, with no standalone signature, is KEXET-0514; private
  functions and a program file's own modules are exempt
  (`spec/error_exported_unannotated.kex`).

### Decision 2: number literals adapt only where a type is expected

- They are not polymorphic in the Haskell sense: no defaulting rules, no
  "ambiguous type variable" errors.
- Unconstrained, `1` is `Integer` and `2.5` is `Float`.
- A literal takes the expected type, including from the other operand of an
  arithmetic operator.
- `let b: UInt8 = 255` works today. `let x: Float = 1` is rejected today ("expected
  Float, got Integer") and becomes accepted.

### Decision 3: the join

One rule for `if`/`elif`/`else`, `<cond> then <a> else <b>`, `match`, list
elements, and a map's keys and values (`{ "ada": 36, "bob": "old" }` is a
`{String: Integer | String}`; maps widened to `Any` before, #771). An
atom-keyed map still takes its first value's type until #200, because serving
transitions are read as named fields (decision 7):

| Joined | Result |
|---|---|
| equal types | that type |
| sibling constructors (`Ok`/`Error`) | their ADT (`Result<…>`) |
| a branch that never returns | drops out |
| different types | their **union** |

```kex
[Circle {…}, Square {…}]           # [Circle | Square]
c then Circle {…} else Square {…}  # Circle | Square
[1, 2.0]                           # [Integer | Float]
c then n else x                    # Integer | Float, for n: Integer, x: Float
[1, "a"]                           # [Integer | String]
let shapes: [Shape] = [Circle {…}, Square {…}]   # [Shape]: a trait type only when written
```

- **The compiler never picks a trait for a join.** An earlier version of this
  decision joined types that share a trait to that trait (`[Circle, Square]` to
  `[Shape]`, `[1, 2.0]` to `[Number]`). Types share more traits than that
  suggests: `Integer` and `String` are both `Blankable`, `Truthyable` and
  `Monoid`, so it needed a list of traits that must never be picked, or new
  syntax to mark them. It also made a mixed list an error, at a distance, once
  someone added an `implement:` that gave its types a second shared trait.
  Unions have none of those problems.
- **A union loses nothing.** A union has a trait when every member has it
  (`TraitRegistry::satisfies`), so a shared function works on it: `s.area` on a
  `Circle | Square` checks, and runs on both backends today. `Integer | Float` is
  a `Number` wherever one is needed. Anything only one member has is reached
  through a `match` with type patterns (`c: Circle => …`), as written unions
  already are (`type Key = Integer | String` works today).
- **Where a type is expected, nothing is joined.** Each branch or element is
  checked against it, so `let t(c: Bool) -> String = c then 1 else "a"` reports
  the `1`, and `let shapes: [Shape] = [Circle {…}, Square {…}]` checks each
  element against `Shape`. A list literal takes the element type it is expected
  to have, so `sum([1, 2.5])` against `[Integer | Float]` is accepted (today it
  is rejected: "list elements must be the same type").
- **A join only sees known types.** Rule 6 checks an unannotated function per
  call, so `let f(c, x) = c then x else 1` joins `x`'s actual type at each call.
  No union is ever formed over an unsolved variable, and unification never
  creates one, so the HM core is untouched.
- **Promotion stays an operator rule.** `n + x` is `Float`. A branch join gives
  `Integer | Float` and does not promote.
- **A union of types the run time cannot tell apart is an error** (decided
  2026-11-24; KEXET-0512, `spec/error_indistinguishable_types.kex`). A union is used by telling its members apart at run time,
  in a `match` with type patterns or a call dispatched on the value. That works
  for records and ADTs, which are tagged, and for the primitives. It fails for a
  distinct type over a primitive: in `BookId | Integer`, both are integers at
  run time. Unions are inferred, so this matters more for them than for written
  trait types (decision 5), which have the same problem.
- **The cost.** In unannotated code, a branch that produces the wrong type is
  reported where the union is used, not at the branch. Plain HM (branches must
  agree) would report it at the branch. Annotating the result moves the error
  back to the branch.

Today's behaviour, which this replaces:

| Program | Today |
|---|---|
| `if c … 1 elif d … "a" else :b end` | error KEXET-0444 |
| `match n do 0 => 1; _ => "many" end` | error KEXET-0446 |
| `c then 1 else "a"` | error KEXET-0459 |
| `c then n else x`, `n: Integer, x: Number` | accepted as **`Integer`** |
| the same with branches swapped | accepted as **`Number`**: the result depends on branch order |
| `let xs: [Number] = [1, 2.0]` | error: "list elements must be the same type" |
| `[Circle {…}, Square {…}]` | accepted, inferred `[Shape]` |

The element join is `TraitRegistry::commonTrait` (`traits.cxx`). It returns
the *first* shared trait in iteration order, excludes a hard-coded list of
trait names (`kBuiltin`), and `joinElementType` falls back to `Unknown` when
nothing matches. That guess also gets in the way: a `[Circle {…}, Square {…}]`
literal passed to a `[Circle | Square]` parameter is rejected today, because it
was already guessed to be `[Shape]`. Under this decision `commonTrait` and its
list are deleted, not replaced. The block `if`, the inline conditional and
`match` are three separate pieces of code that disagree, and become one join.

### Decision 4: a bare trait as a result type is the parameters' type

```kex
let twice(x: Number) -> Number = x * 2
twice(3).even?      # Integer (today: "`even?` expects Integer, but got Number")
twice(2.5).round    # Float

let add(a: Number, b: Number) -> Number = a + b
add(1, 2)           # Integer
add(1, 2.5)         # Float, checked per call: see below
```

- **Decided:** with one parameter of that trait, the result is that parameter's
  type.
- **Decided (2026-11-24), option b:** with several parameters (`add` above), the
  call is checked per call, as for an unannotated function (`combine(1, 2.5)` is
  a Float; `spec/error_trait_result_several_params.kex`). The reasoning: Making the result the
  join of what they received is a type function, `add : A -> B -> join(A, B)`.
  Checking the body once against it means proving that `promote(A, B)` fits
  `join(A, B)` for rigid `A` and `B`, which this plan does not specify. That
  contradicts rule 6's "annotated functions are checked once". Options:
  - a. Several parameters with the same bare trait and a bare trait result
    must name the type, and a bare result is an error saying so.
  - b. Such signatures are checked per call, like unannotated functions.
  - c. Specify the symbolic rule for promotion against the join.
- **A surprise to document:** `let avg(x: Number) -> Number = x / 2.0` is an
  error for `avg(3)`, because the body gives `Float` while the result must be
  `Integer`. Such a function is written `-> Float`.
- The trait may sit at any depth of a parameter. On `make [Number]`,
  `sum :> Number` returns the element type, so `[Integer].sum` is `Integer`
  with no new syntax.
- No type-variable syntax is needed for these cases. An opaque "some number the
  callee chooses" is no longer something a signature can say.

### Decision 5: a trait is a type

- A trait type is a type you **write**: `let xs: [Shape] = …`, `x: [Number]`.
  A list of `Shape`s is homogeneous in `Shape`, as `[Integer]` is in `Integer`,
  so §23.6's "collections stay homogeneous" holds. The compiler never infers a
  trait type (decision 3): an unannotated `[1, 2.0]` is `[Integer | Float]`, and
  §23.6's wording changes so that it is no longer an error.
- A value of a trait type carries its implementation (an existential, or trait
  object). Calls on it dispatch at run time through that implementation. That
  is the one place the backends do not follow a checker-chosen implementation.
- A trait type satisfies its own trait (like `dyn Trait: Trait` in Rust). A
  `Number` value can be passed where `x: Number` is expected, and decision 4
  then gives `Number` back.
- A bare trait as a parameter's whole type (`x: Shape`) is generic: each
  occurrence is its own type, fixed by the call. A trait inside a type
  (`[Shape]`, `Shape?`) is the trait type. #651's syntax rules should state both.
- Today `let xs: [Number] = [1, 2.0]` is rejected ("list elements must be the
  same type") while mixed record lists are accepted. With the expected type
  pushed into the literal (decision 3), both are accepted.
- **Types the run time cannot tell apart.** Dispatch on
  a `[Shape]` element works from the value's own run-time type, which fails for
  a distinct type over a primitive (a `BookId` is an `Integer` at run time). It
  is the same question as for unions (decision 3), decided the same way: a
  distinct type stored as a trait it implements in its own `make` is KEXET-0513.
  A `Showable` parameter is the exception: the value goes through its own
  `showValue`, which both backends honour.

### Decision 6: effects are inferred through written signatures

- Every function type in a written signature gets a hidden effect variable. The
  stdlib's `map : [A] -> (A -> B) -> [B]` is pure when its block is pure and
  `foul` when its block is, with the text unchanged.
- A `foul` block passed through a pure `runTwice(f: Block<Void>)` is rejected.
  Today it is accepted and runs the effect twice. This closes #142 **for
  function values passed through signatures**.
- **Open: effects inside data.** Function values also live in record
  fields. The stdlib's own `Mock.Clock { onNow: Just({ DateTime.now() +
  3.day }) }` stores a `foul` block in one. A hidden effect variable on
  signatures does not reach a field, so a `foul` block can still escape through
  data, and #142 does not fully close. Options:
  - a. A type with a function-typed field gets a hidden effect parameter, as in
    Koka. That means hidden parameters on user types, shown in hover.
  - b. Calling a function read from a field is treated as possibly `foul`, so a
    pure function cannot call one. This is conservative but simple.
  - c. Accept the gap and state that #142 closes for signatures only.
  Decided (2026-11-23): a. Implemented in the analyzer (`checkEffectFlow`):
  a block that runs something foul, a capture of a foul function, and a
  record, list or tuple built with one carry a foul effect, the record's
  hidden effect parameter instantiated by its value. A function that calls a
  parameter, or a block read out of one, is effect-transparent in it, through
  other functions too, and hover says `foul when 'h' carries an effect`. A
  guard may not hand an effect to such a parameter (KEXEF-0010), nor contain a
  foul block or capture at all (KEXEF-0009), since what it hands one to may
  run it.
- `foul` stays the written declaration and is checked against the inferred
  effects. A function inferred to have effects but written `let` is an error, as
  today.

### Decision 7: places for today's special cases

- **Serving transitions:** the general fix is #200, a type parameter filled in
  from context, so `Reply<Integer>` inside `serving Counter` knows its state is
  `Counter`. Until then, the `:new`/`:state`/`:stop` recognition is one named
  rule, not part of the general return check.
- **`Any`:** the top type. Anything can be passed as `Any`, and nothing can be
  done with one until it is narrowed by a type pattern, like TypeScript's
  `unknown`. It is never a silent escape (#764).
- **Distinct types** (`BookId`): nominal types. A value enters one only
  through `.as`, a literal included (§4.5, 2; #874).
- **Atom literal types** (`:ok`): singleton types. Different atoms join into a
  union (`:ok | :error`), and are accepted as `Atom` where `Atom` is expected.
- **Sized numbers:** concrete types that implement `Number`. Literals adapt to
  them.

### Decision 8: a conditional without `else` has no value (#809)

- As a statement it is allowed: `if ready? … end`, `if let Just(x) = y … end`,
  `IO.printLine(x) if ready?`.
- Where a value is expected (a declared result, a typed `let`, an argument, an
  operand) it is an error: "`if` without `else` has no value; add an `else`".
- There is no implicit wrapping into `T?`. An optional is written out:
  `n > 5 then Just(n) else None`.
- Both backends produce the same `Void` value. Today the walker yields `None`,
  BEAM yields `:ok`, and the checker types the `if` as `Never`.
- The inline form already requires its `else` (`c then 1` alone is a parse
  error, KEXEP-0063).

### Decision 9: `Void` and `Never` are the language's two types

- `Void` is "produces nothing useful" (`-> Void`, `.each`, `IO.printLine`).
  `Never` is the bottom type of an expression that does not return.
- They never stand in for each other.
- Inside the checker the names are swapped today: `PrimitiveType::Unit` is the
  source's `Void`, and `struct VoidType` is `Never`. They are renamed to match
  the language. No `Unit` type is added.

---

## 6. Numbers

### 6.1 What stays

- `Number` is already a trait inside the checker (`traits.cxx:323`).
- `1 + 2.5`, `0 == 0.0`, ordering across numbers, and integer-literal patterns
  matching floats stay. They are operator and pattern rules, not subtyping.
- The runtime numeric tower (the four backend sites that make `0` and `0.0` one
  number) is untouched.

### 6.2 What `Number` means in each position

| Written | Meaning |
|---|---|
| `x: Number` as a parameter | generic: any number, fixed by the call (decision 5) |
| `-> Number` as a result | the type the `Number` parameters received (decision 4) |
| `[Number]`, `Number?` written as a type | the trait type: values of any number type (decision 5). Never inferred: an unannotated `[1, 2.0]` is `[Integer \| Float]` (decision 3) |

Signatures that change with decision 4, each now returning the caller's type:

- `List.sum` and `List.product`, both forms (`list.kex:37`, `:47`, `:621`, `:763`)
- `Math.abs : Number -> Number` (`math.kex:315`)
- `units.kex:571` (`scaledValue`) and `units/si.kex:295` (`prefixScaled`)
  become `-> Float`. Their comments say `-> Number` only works around
  `Integer / Float` being typed `Integer` (#766, since fixed).
- `examples/wc.kex`, `spec/generic_alias.kex`, `spec/number_comparable.kex`,
  `spec/result_annotation_precedence.kex`

The 45 stdlib parameters typed `Number` are unaffected.

### 6.3 `Integer` and `Float`

Today the two are not the same kind of thing:

| Written | Is today | Prints as |
|---|---|---|
| `Integer`, `Int` | the concrete arbitrary-precision type (`types.cxx:213`) | `Integer` |
| `Int64` | a sized type | **`Int`** (`types.cxx:316`), the name that, written, means `Integer` |
| `Float` | a **trait bound** over `Float32`/`Float64` (`types.cxx:244`, `traits.cxx:90`) | `Float` |
| `2.5` | `Float64` | `Float64` |

`Integer` is also a trait name (`traits.cxx:87`), satisfied by every sized
integer. The asymmetry caused #766 (`count * price` on `price: Float` typed
`Integer`, patched in 7eb0d7ac by teaching `isFloat` about the bound) and is
part of why `Integer / Float` is typed `Integer` in some contexts.

Proposal: no name is both a type and a trait.

- `Number` is the only numeric trait.
- `Integer` is the concrete arbitrary-precision type. `Int` stays its alias
  (249 uses).
- `Float` becomes the concrete 64-bit float, the same type as `Float64`. BEAM
  floats are 64-bit, so a trait over `Float32` buys nothing at run time.
  `Float32` stays a concrete sized type for binaries and FFI.
- Sized integers (`Int8` … `UInt64`, `Byte`) are concrete types implementing
  `Number`, and stop satisfying a trait called `Integer`.
- `Int64` prints as `Int64`.
- Promotion is one table over the concrete types, so the special case in
  `isFloat` goes.

The cost is that a `Float32` value no longer passes where `Float` is expected
without a conversion. No stdlib or spec code relies on it beyond the
`Float32`/`Float64` constant modules in `number.kex` and
`spec/numeric_bounds.kex`.

The original design made `Float` a trait on purpose, and `Int` an alias for
`Int64`. Decided (2026-11-24): nearly the rule `Integer` follows. A float is a
`Float`, and `Float64` shows only where a program wrote it. A literal's type
prints `Float`, and a written `Float` is that concrete type, not a bound over
the float types.

---

## 7. No type names in the compiler

### 7.1 Where it stands

No decision in `src/semantic` compares a type's name as a string literal. Every
name the compiler needs is in `kex::names`, and `make check-type-names` fails
on a new comparison outside its allowlist (`TYPE_NAMES_ALLOW` in the
`Makefile`). The walker may still compare names where it builds or prints a
run-time value, which is representation, not a type decision.

### 7.2 What must remain: the syntax's own vocabulary

| Syntax | Needs |
|---|---|
| `T?` | `Optional<T>` (`Just(T) \| None`) |
| `A or B` | `Either<A, B>` (`Left(A) \| Right(B)`) |
| `T or! E` | `Result<T, E>` (`Ok(T) \| Error(E)`) |
| `[T]` | `List<T>` |
| `{ "k": v }`, `Map<K, V>` | `Map<K, V>` |
| conditions, `true`/`false` | `Bool` |
| `"…"`, `'c'`, interpolation | `String`, `Char` |
| `1`, `2.5` | `Integer`, `Float` |
| `:x` | `Atom` |

Tuples `(A, B)`, functions `A -> B`, unions `A | B`, `Void` and `Never` belong to
the type grammar and need no name.

### 7.3 Rules

1. **Each sugar expands in exactly one place**, the type-expression resolver,
   into an ordinary application of the declared stdlib type. After that,
   `Optional<Integer>` is a type like `Box<Integer>`, and nothing downstream
   tests the name.
2. **Each name lives once, in one registry header**, used by reference. The
   declarative-intrinsics work (`names::TestBuiltin`) is the precedent.
3. **Behaviour comes from declarations, not names**: traits (`Tryable`,
   `Number`), stdlib functions (`or`), and the generic ADT rules.
4. **Fix stdlib declarations first** where they are the real cause: `Range`'s
   implementations, `sum`'s result, the derived-trait property.
5. **A CI guard** fails the build when a new type-name comparison appears in
   `src/`. A text search alone would also match diagnostic text and printing, so
   it works from an **allowlist**: the registry, the resolver, and each
   remaining site classified as value representation, recorded with its reason.
   A new site fails until it is classified. The guard is written in C++ or Kex.

---

## 8. Dimensions, and kinds

### 8.1 Dimensions are a library

Nothing about dimensions is built into the language. `Measure<D>`, the
`Quantity` records, units and products stay ordinary stdlib code, and users
extend them with the same tools.

**The hole.** `Measure<D>` already gets `+`, `-`, comparisons and `Duration`
right. The gap is `*`, `/` and `per` (`units/si.kex:326`, `:345-346`), which
return a bare `Measure`, and a bare `Measure` reads as `Measure<anything>`:

```kex
using Units.SI

main do
  let speed = 100.meter.per(10.second)
  IO.printLine(speed + 5.second)      # accepted today, prints "15.0 m/s"
  let t: Duration = 2.meter * 3.meter # accepted today
end
```

**The design: products are overloads by type.** Each meaningful product is
declared with the dimension it returns, so the overload-set rule (§4.5, 4)
types it:

```kex
make Measure<Quantity.Power> do
  let *(other: Measure<Quantity.Time>) -> Measure<Quantity.Energy> = Measure { … }
end

make Measure<Quantity.Voltage> do
  let *(other: Measure<Quantity.Current>) -> Measure<Quantity.Power> = Measure { … }
end
```

- **The dimension is in the type, the unit is in the value.** The type is
  chosen by the overload above. The display unit is chosen at run time by
  patterns on unit constructors, as `make SIUnit do let *(@Watt, @Hour) ->
  UnitDefinition` already does (`units/si.kex:228`). So `2.watt * 3.hour` is
  typed `Measure<Quantity.Energy>` and displays as `6.0 Wh`, while
  `2.watt * 3.meter` is a type error.
- **Each overload builds its result as a record** (`Measure { canonical: …,
  value: …, unit: … }`), so its declared result fixes `D`. The private `product`
  helper that returns a bare `Measure` goes.
- **No generic `*` or `/` on bare `Measure`.** The ones at `units/si.kex:345-346`
  and `per`/`times` become declared products. An unlisted product is a type
  error, and code that really needs one goes through `Units.Dynamic`
  explicitly.
- **Derived dimensions stay named records** (`Area`, `Speed`, `Volume`,
  `Charge`), as `Quantity` has them today. `Time * Power` needs its own
  overload beside `Power * Time`.

A probe confirms the checker already types this correctly: with products
declared on `make Qty<Dim.Length>`, `meters(2.0) * meters(3.0)` is a
`Qty<Dim.Area>`, and both a wrong result type and a wrong operand are rejected
with readable errors.

**Users add dimensions the same way:**

```kex
module Money do
  record Currency do
  end
  record Rate do
  end

  make Measure<Currency> do
    let /(other: Measure<Quantity.Time>) -> Measure<Rate> = Measure { … }
  end
end

let pay: Measure<Money.Rate> = Money.euro(3600.0) / 1.hour
```

They declare a record for the dimension, define units with `UnitDefinition`
(or the `Unit` trait for a unit ADT, like `TimeUnit`), and declare the
products that make sense. `+`, `-`, comparisons and display come from the
stdlib's generic `Measure<D>`.

**What the language needs.** These are general fixes, needed beyond units:

1. **Overload conflicts compare full signatures.** Today the module above is
   rejected: "`/` is defined twice for receiver `Measure`: here and in the
   prelude" (KEXET-0128). The prelude's `/` is `Duration / Number`
   (`duration.kex:39`), which has a different receiver type argument and a
   different parameter. The conflict check (`receiver_conflicts.cxx`) compares
   only the receiver's type name. It must compare the receiver with its type
   arguments, and the parameter types. This is §4.5's overload-set rule, and
   §7's move away from type names.
2. **A coherence rule for overloads across modules.** It applies only to
   **adding an overload to a name declared in another module**, such as `/` on
   `Measure<Currency>` beside the prelude's `/`. Such an overload may be declared
   only in a module that declares one of its operand types. `Money` can define
   `Currency / Time`, but no module other than the stdlib can define
   `Power * Time`, so two libraries cannot give the same product different
   results. This is the orphan rule, applied to overloads.

   It does **not** restrict new names. A module adding its own function to a
   stdlib type (`make String do let shout …`) is ordinary Kex: 24 files in
   `examples/`, `spec/` and `../slick` do it. Two modules adding the same new
   name to the same type are already caught by KEXES-0004.
3. **No bare generic type.** `Measure` written without its argument must not
   silently mean `Measure<anything>`. It is the same class as #648 (type-argument arity),
   and is now KEXET-0109.
4. **Done:** `compiled do` able to splice a *type* into a signature
   (`-> Measure<%{dimension}>`). `units/si.kex` already notes that "a template
   cannot splice a type, only a name". With it, a stdlib generator could write a
   product, its mirror and its inverses (`Energy / Time = Power`,
   `Energy / Power = Time`) from one line, such as
   `Units.product(Power, Time, Energy)`.

**Rejected alternative: dimensions in the type system.** Kennedy's units of
measure, as in F#, give every product automatically: a dimension kind,
unification modulo abelian groups, and dimension expressions such as
`Length / Time` and `Length^3`. It is the most expressive option, and it would
allow code that is generic over dimensions (`let square(m: Measure<D>) ->
Measure<D * D>`). It is rejected because it builds a units feature into the
type system: a solver, new type syntax and new error forms, for what a library
can do with overloads. If the boilerplate of declared products ever outweighs
that, it can be reconsidered.

### 8.2 Higher-kinded traits

Built (2026-11-24) on the HM core, with kinds (`*`, `* -> *`) and kind
inference:

- A trait parameter writes its kind with holes: `trait Functor<F<_>>` is
  `* -> *`. Written without holes, it takes the kind its signatures apply it
  with (`trait Monad<F>` with `F<A>` is `Monad<F<_>>`); uses that disagree are
  KEXEP-0159 (`spec/trait_kind_inference.kex`).
- `[X]`, `X?`, `Map<K, V>` and `Box<A>` read as a head applied to arguments
  (`TypeApp`, `applicationOf`), so a type variable can stand in head position
  (`F` for `List` or `Optional`). `F is Functor =>` binds `F` to the caller's
  constructor (`spec/higher_kinded_traits.kex`).
- A multi-argument constructor names the argument that varies with a type
  lambda (decided 2026-11-23): `make Result<_, E>, implement: Functor`, or
  `make Map<K, _>`. Neither `Result` nor `Map` is reordered.
- A bound's kind is checked at use: `F<A, B>` under `F<_>` is KEXET-0109.
- HKT signatures, type-lambda holes and trait kinds cross KexI and the
  interface cache, so they work through separate compilation.
- Under HM there is no variance question: `F<Integer>` and `F<Number>` are
  related only by unifying `F` and the arguments.

Not yet checked: an implementation whose type has the wrong kind
(`make Point, implement: Functor` for a plain `record Point`, or
`make Pair, implement: Functor` for `Pair<A, B>` without a type lambda), and a
kind-`*` parameter applied to arguments (`T is Showable => x: T<Integer>`).
These are accepted at the declaration and fail only at a use.

### 8.3 Effect sets

The kind for inferred capability requirements (§9 and decision 6).

---

## 9. Capabilities: inferred, never written, shown by the LSP

Capability requirements stay out of the syntax. They are computed like types,
as a checker answer every consumer reads.

Hover already prints `requires Clock` with the `← … uses Clock` chain
(`lsp/server.cxx:2009`), but the inference (`analyzer.cxx:570-670`) is a
syntactic call graph keyed by bare names, built before type checking. Over a
real LSP session:

| Function | Uses Clock via | Hover before | Hover now |
|---|---|---|---|
| `direct` | `Clock.now()` | `requires Clock` | `requires Clock` |
| `Stamper.stamp` (in a `make` block) | `Clock.now()` | nothing | `requires Clock` |
| `viaMake` | `Stamper {…}.stamp` | nothing | `requires Clock` via `stamp` |
| `viaStdlib` | `FS.File.read` | nothing | `requires FS.File` |
| `viaTime` | `Time.now` | nothing | `requires Time.Clock` (compiled stdlib) |

The cause: only top-level and module functions are walked (never `make`
blocks), `x.f` cannot be followed before the checker resolves it, imported
interfaces record only `isCapability` and not per-function requirements, and
names defined twice are dropped.

To fix:

1. Build requirement sets from the checker's decided calls (the HIR,
   `--dump-hir`), keyed by the resolved function. That covers `make` blocks,
   calls with a receiver, overloads and names defined twice in a unit.
2. Export each function's set in its KexI interface, so imported and stdlib
   functions carry their requirements to callers like their types do.
3. Show them where types show: hover today, and inlay hints or a code lens on
   function heads later.

The same per-function set, carried on function values, closes #142 for function values passed through signatures (decision 6). Effects inside data are open.
The dictionaries #651 needs in lowering and the hidden capability context are
both implicit parameters, one resolved statically and one scoped by `with`, so
they should share one lowering mechanism. Sandboxing (#183, #185) then needs
nothing more from the checker: `with only: []` is a block whose effect set is
empty.

#793 (a stand-in with fewer parameters passing) is fixed.

