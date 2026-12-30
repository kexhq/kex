#pragma once
// What the type checker decided a call-shaped expression is, when that is
// neither a call with a selected signature nor an imported function (those
// have tables of their own). Every such decision is recorded,
// so no later pass resolves the call again (src/hir/); kept
// apart from typechecker.hxx so lowering can read it without the checker.
#include <string>
#include <unordered_map>
#include <vector>

namespace kex::ast {
struct FunctionClause;
struct FunctionDef;
} // namespace kex::ast

namespace kex::semantic {

// What a built-in binary operator is known to apply to, which says how the
// backend may compute it: two Integers take the machine operator outright,
// two numbers, Strings or Chars compare without a type test, and anything
// else takes the checked runtime operation. Two Floats are numbers whose
// arithmetic the backend may also compute in floats outright. Two values of
// a type that holds no number Kex compares by value (`Char?`, an enum, a
// record of Strings: no Float, `Number` or Measure inside) are `==` exactly
// when they are the same term, so equality needs no runtime comparison.
// A Float and an Integer, in either order, are numbers whose `/` is float
// division, so the backend may divide them outright too.
// Appended last: persisted HIR stores the value.
enum class BuiltinOperands {
    Checked,
    Integer,
    Number,
    String,
    Char,
    Float,
    Exact,
    FloatAndInteger
};

enum class CallKind {
    Constructor,
    FieldRead,
    ModuleReference,
    // A function a trait-typed receiver has through that trait.
    TraitFunction,
    // A function value bound in scope (`f(x)`, a block parameter).
    ValueCall,
    // A function whose receiver's type is not known: found on the value
    // when the call runs.
    Dispatch,
    // `x.to(T)` / `x.as(T)`: a conversion to the named type.
    Conversion,
    // A record or sum type named as a namespace (`TCP.Endpoint`).
    TypeReference,
    // A runtime primitive the checker handles itself (`pid.send(msg)`).
    Builtin,
    // A binary operator a type overloads (`a + b` on a `make` block's `+`):
    // owner is the left operand's type, as the checker printed it.
    Operator,
    // A function the receiver's own type answers — its `make` block's, or a
    // trait default it inherits: owner is the type.
    MakeFunction,
    // A function of the receiver type's home module, called by UFCS
    // (`conn.close` is `TCP.close(conn)`): owner is its qualified name.
    ModuleFunction,
    // Answered only by a `make` for a type declared elsewhere, in a module
    // not in scope here (no `using` names it): owner is that module. The
    // call is an undefined function wherever it runs.
    Hidden,
    // A function of the backend, called through `BEAM.` (`BEAM.lists.reverse`):
    // owner is its path.
    Foreign,
    // A compile-time intrinsic folded to its answer (`Type.of(x)`): owner is
    // its name, as the checker spells it (`Type::of`).
    Intrinsic,
    // A function NAMED, not called (`Type.of(Date.parse)`): owner is its
    // qualified name.
    FunctionReference,
    // `x.is?(T)`: whether the value is of a type, or of a type implementing a
    // trait. owner: the types tested, comma-separated (a trait's implementors).
    TypeTest,
};

struct DecidedCall {
    CallKind kind;
    // The ADT a constructor builds, the record whose field is read, the
    // module referenced, the trait dispatched through, the binding called,
    // or the conversion's target type.
    std::string owner;
    // An Operator's implementation: the operator itself, or `==` for a `!=`
    // that negates the owner's overloaded `==` (`negated`); for one imported,
    // its backend function, in `backendModule`.
    std::string function = {};
    // A Builtin operator's operands.
    BuiltinOperands operands = BuiltinOperands::Checked;
    bool negated = false;
    std::string backendModule = {};
    // An MakeFunction written with no receiver inside its type's `make` block
    // (`decorate(x)`, or `seed` named bare): `this` is the receiver.
    bool onThis = false;
    // An Operator of the RIGHT operand's type, applied to the operands
    // swapped: `2 * z` is `z * 2`, since `+` and `*` commute (kexhq/kex#894).
    bool swapped = false;
};

// The overloads of a function that no test on a value tells apart, for each
// function with any: `[Integer]` and `[String]` are both lists, a distinct
// type looks like the type behind it, and any type can implement a trait. The
// values cannot choose between them, so a backend calls the one the checker
// selected (kexhq/kex#1409). Each entry is one overload's clauses in source
// order, with the untyped cases of its arity.
using InseparableOverloads = std::
    unordered_map<const ast::FunctionDef*, std::vector<std::vector<const ast::FunctionClause*>>>;

// The same between functions: a `make` block's overloads are a function each,
// and these are the ones no value tells from the key.
using RivalFunctions =
    std::unordered_map<const ast::FunctionDef*, std::vector<const ast::FunctionDef*>>;

} // namespace kex::semantic

namespace kex::semantic {

// A trait default a `make` block inherits: the trait, by its identity, and
// the function's name. Named rather than pointed at, since the trait may be
// declared in another unit (the prelude's `Enumerable` for `Data.Set`); each
// backend finds the default's body where it keeps the trait's functions.
struct InheritedDefault {
    std::string trait;
    std::string name;
};

} // namespace kex::semantic
