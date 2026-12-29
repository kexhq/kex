#pragma once

#include "ast.hxx"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <variant>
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

// Is this `let` a VALUE BINDING rather than a function definition?
//
// Not named "isConstant": Kex is immutable by default, so every `let` value
// binding is already constant — and arguably a function definition is too.
// Constancy is not the distinction. What matters here is whether the source
// wrote a PARAMETER LIST: a binding denotes a value we can compute now, whereas
// a `let` with a parameter list is a function the program calls at runtime,
// with arguments we cannot know, so it is left alone.
//
// It is a binding, not a function; the parser merely encodes a parameterless
// binding as a FunctionDef with one clause and no parameters (grammar.ebnf
// calls that clause form a "parameterless binding"), so that is the shape we
// match on. Being evaluated at compile time comes from the enclosing
// `compiled do` block, not from anything about the binding itself.
//
// `hasParamList` is what separates `let x = 3` from `let x() = 3` — both have
// empty `params`, and treating the second as a binding evaluated it at compile
// time, failed to substitute its (dot call) uses, and then pruned the
// definition. That is what `Undefined function: Css.stylesheet` was.
auto isValueBinding(const FunctionDef& function) -> bool;

// The dispatch types of a make-block function's clause: the receiver type,
// then one per parameter.
auto functionDispatchTypes(const FunctionClause& clause, const std::string& receiverType)
    -> std::vector<std::string>;
auto functionDispatchTypes(const FunctionDef& function, const std::string& receiverType)
    -> std::vector<std::string>;

// Whether several same-name function signatures actually SEPARATE the values
// they accept, which is what makes them an argument-type overload set (one
// BEAM function each) rather than ordinary clause dispatch.
auto separableOverloadSignatures(const std::map<std::string, std::vector<std::string>>& signatures)
    -> bool;

// Whether a make function's first parameter is its receiver, matched by an
// `@` pattern (`@[x | _]`, `@{ name }`, `@(x.._)`). The receiver is otherwise the
// implicit `this`: a pattern without `@` matches an argument, whatever its shape.
auto takesReceiverPattern(const FunctionClause& clause) -> bool;

// A make function's BEAM arity: its receiver occupies position 0, either
// implicitly as `this` or explicitly as a receiver pattern.
auto makeFunctionArity(const FunctionClause& clause) -> size_t;
auto makeFunctionArity(const FunctionDef& function) -> size_t;

// The names a body (`make`, `module`) defines `foul`, its visibility blocks'
// included. `foul` is written on the definition, never on the type declared
// above it (`poke :> Void`), so whoever reads that declaration asks here:
// without it a pure function could call `poke` (kexhq/kex#1645). By name alone,
// as overloads all have the same purity.
template <typename Items>
auto foulDefinitions(const Items& items) -> std::unordered_set<std::string> {
    std::unordered_set<std::string> names;
    const auto note = [&](const auto& item) {
        if (const auto* fn = std::get_if<std::unique_ptr<FunctionDef>>(&item);
            fn && *fn && (*fn)->isFoul) {
            names.insert((*fn)->name);
        }
    };
    for (const auto& item : items) {
        note(item);
        if (const auto* block = std::get_if<std::unique_ptr<VisibilityBlock>>(&item);
            block && *block) {
            for (const auto& inner : (*block)->items) {
                note(inner);
            }
        }
    }
    return names;
}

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
//
// A parameter that `takesTrait` says is declared as a trait tells nothing
// either: any type can implement it. So one makes every overload inseparable.
auto inseparableOverloads(
    const FunctionDef& function, const std::function<bool(const Param&)>& takesTrait)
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
