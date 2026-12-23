#pragma once

#include "ast.hxx"

#include <map>
#include <string>
#include <vector>

// The one rule for which same-name declarations are a single function
// (kexhq/kex#262). Kex writes a multi-clause function as several `let`s:
//
//   let repeat(0) = this.identity
//   let repeat(n: Integer) -> This do ... end
//
// `groupFunctionClauses` folds those into ONE FunctionDef whose `clauses`
// hold them in source order, right after parsing, so every later phase sees
// a function as one node instead of re-deriving the grouping on its own.
namespace kex::ast {

// The dispatch types of a make-block method's clause: the receiver type,
// then one per parameter.
auto methodDispatchTypes(const FunctionClause& clause, const std::string& receiverType)
    -> std::vector<std::string>;
auto methodDispatchTypes(const FunctionDef& function, const std::string& receiverType)
    -> std::vector<std::string>;

// Whether several same-name method signatures actually SEPARATE the values
// they accept, which is what makes them an argument-type overload set (one
// BEAM function each) rather than ordinary clause dispatch.
auto separableOverloadSignatures(const std::map<std::string, std::vector<std::string>>& signatures)
    -> bool;

// Whether a make-block method's first parameter is its receiver, matched by
// pattern (`@[x | _]`, `Point { x, y }`, `x.._`), rather than an argument
// after an implicit `this`: `repeat(0)`'s `0` is an argument.
auto takesReceiverPattern(const FunctionClause& clause) -> bool;

// Writes the `@` a make block's clauses leave out where its declaration says
// their first pattern is the receiver: under `ship :> String -> Reply`, which
// takes two values counting the receiver, `let ship(Paid(_), id)` is `let
// ship(@Paid(_), id)`. Done once, as the block is parsed, so the checker and
// both backends read one rule (kexhq/kex#1362). `let to(String)` under `to :>
// Type<T> -> T?` names one of the two, so its receiver stays implicit. So does
// that of `let read(1..5)` under `read :> Integer -> String`, whose range is
// the one argument declared: marked on the clause (kexhq/kex#1483).
auto markReceiverPatterns(MakeDef& block) -> void;

// A make-block method's BEAM arity: its receiver occupies position 0, either
// implicitly as `this` or explicitly as a receiver pattern.
auto methodArity(const FunctionClause& clause) -> size_t;
auto methodArity(const FunctionDef& function) -> size_t;

// A free function's arity: its parameters, with no receiver slot.
auto freeFunctionArity(const FunctionDef& function) -> size_t;

// The clauses of a function that each declare a signature of their own: the
// first, and every later one whose written parameter and result types differ
// from all before it. A clause declaring no types beside a typed sibling of
// its arity adds none (`repeat(0)` is a case of `repeat(n: Integer)`). An
// untyped multi-clause function has one; typed
// overloads folded into one function (`close(connection: TCPConnection)`,
// `close(listener: TCPListener)`) have one each. Whatever describes a
// function's contract — an interface, an export, a published signature —
// reads these rather than only the first clause.
auto signatureClauses(const FunctionDef& function) -> std::vector<const FunctionClause*>;

// The overloads of `function` that no run-time test tells apart, when it has
// any: two signatures of one arity whose parameters have the same shape at
// every position (`[Integer]` and `[String]` are both lists, `Integer?` and
// `String?` both optionals). The values cannot choose between them, so a
// backend calls the one the checker selected (kexhq/kex#1409). Each entry is
// one signature's clauses in source order, with the untyped cases of its
// arity; empty when every signature's values can tell it from the others.
auto inseparableOverloads(const FunctionDef& function)
    -> std::vector<std::vector<const FunctionClause*>>;

// A function's parameter names by position, for placing named arguments:
// each position takes the first name any clause gives it, since a clause may
// match one position with a pattern (`to(measure, String, @Kilo)`) where a
// sibling names it (`to(measure, String, in: SIPrefix)`).
auto parameterNames(const FunctionDef& function) -> std::vector<std::string>;

// Each position's default value, from the first clause that gives one.
auto parameterDefaults(const FunctionDef& function) -> std::vector<const ExprPtr*>;

// What a `serving` slot is, from what its source says: whether its sender
// waits, and whether its result may defer, answer or stop. `Answer` is `slot
// f -> T` (`Void` included), `Reply` is `slot f -> Reply<T>`, `Async` is
// `async slot f`, and `AsyncStop` is `async slot f -> Async`.
enum class SlotKind { Answer, Reply, Async, AsyncStop };

// The `::>` declaration of the slot `name` in a `serving` block, or null.
auto slotDeclaration(const MakeDef& serving, const std::string& name) -> const TypeAnnotation*;

// The name of a slot's declared result type (`Reply`, `Async`, `Integer`):
// the first clause's written `->`, else its declaration's. Under a declaration
// an async slot's types are its arguments unless the last is `Async`. Empty
// when none is written.
auto slotResultName(const FunctionDef& slot, const TypeAnnotation* declaration) -> std::string;

auto slotKind(const FunctionDef& slot, const TypeAnnotation* declaration) -> SlotKind;

// Folds adjacent clauses of the same function into one FunctionDef, in
// every container of the program. Idempotent, so it is safe to run again
// after compile-time expansion has spliced in generated declarations.
auto groupFunctionClauses(Program& program) -> void;

} // namespace kex::ast
