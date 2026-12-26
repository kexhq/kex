#pragma once

#include "../ast/ast.hxx"
#include "../common/diagnostic_codes.hxx"
#include "../interpreter/value.hxx"
#include "../semantic/types.hxx"
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kex::semantic {
class TypeChecker;
}

namespace kex::compiled {

// Turns a compile-time VALUE back into an AST expression that evaluates to it.
//
// This is what makes compile-time evaluation zero-cost: the work happens during
// compilation and only a literal survives into the program. Shared by
// compiled-block constants and (later) `.emit()` chain collapse.
//
// Produces AST literals, deliberately not IR: lowering then applies the
// backend's own representation invariants (on BEAM a String is a binary and a
// Char is {'Char', N}) exactly as it does for hand-written literals. Emitting
// IR directly here would mean re-implementing them.
//
// Returns nullptr and sets `error` for anything with no literal form — a
// closure, a process id, a resource handle. Integers round-trip through their
// decimal text so arbitrary-precision values survive.
//
// `layouts` maps a record type to its DECLARED field order (see
// Evaluator::recordFieldOrder). A record value's own fields are an unordered
// map, and on BEAM a record is a tuple — so field order is ABI, and a reified
// record must be written in declaration order rather than in whatever order
// happens to be convenient. A type missing from `layouts` falls back to
// alphabetical, which is at least reproducible across builds.
using RecordLayouts = std::unordered_map<std::string, std::vector<std::string>>;

// How a value written in a place takes back the distinct types its static type
// holds there. A distinct type is erased at run time, so a value read back from
// the sandbox is its backing value (`"u1"`, not a `UserId`), and a literal does
// not enter a distinct type on its own (#874): the reified literal has to say
// `.as(UserId)` where the declared type does.
//
// A retag is a code read from the front: `D<identity>;` a distinct type,
// `L<code>` a list of, `O<code>` an optional of, `M<code><code>` a map of keys
// and values, `T<count>;<code>...` a tuple, and `_` nothing to retag. "" means
// nothing to retag anywhere inside.
//
// RecordRetags maps a record's identity to the retag of each field whose
// declared type holds a distinct type; a field missing from it needs none.
using RecordRetags = std::unordered_map<std::string, std::unordered_map<std::string, std::string>>;

// The retag of a value of `type`, as `checker` resolved it.
auto retagCode(const semantic::TypePtr& type, const semantic::TypeChecker& checker) -> std::string;

// The retags of every record `checker` knows that has a field needing one.
auto recordRetags(const semantic::TypeChecker& checker) -> RecordRetags;

// Everything reification needs beyond the value itself. A struct rather than
// more parameters because both members are optional and neither is meaningful
// at most call sites.
struct ReifyContext {
    const RecordLayouts* layouts = nullptr;
    // The expression each PlaceholderValue index stands for. A placeholder
    // reifies to a CLONE of the original AST rather than to a literal — that
    // is the whole point of it: `Query { text: "...id = $1", params: [userId] }`
    // keeps `userId` as the runtime reference it was.
    //
    // Null here means placeholders cannot be reified at all, and one reaching
    // the reifier is an error rather than a silent wrong answer.
    const std::vector<const ast::Expr*>* placeholders = nullptr;
    // The module that declared each sum type, by its bare name (Evaluator's
    // typeModules). Given, a constructor is written with its module — for a
    // literal going into a module that may not import it. Null writes every
    // constructor bare, as the module that evaluated it can read it.
    const std::unordered_map<std::string, std::string>* modules = nullptr;
    // The retags of records' fields (RecordRetags). Null retags nothing inside
    // a record.
    const RecordRetags* retags = nullptr;
    // Counts each `.as` written to put a distinct type back, when given.
    std::size_t* retagsWritten = nullptr;
};

// Why a value has no literal form. `code` is the diagnostic that reports it
// for a compile-time constant, one of the ConstantNotInlinable entries, and
// `args` its values apart from `{name}`, the constant, which the caller adds.
struct ReifyFailure {
    diag::Code code = diag::Code::None;
    diag::Args args;
    // The reason alone, in words, as a collapse report gives it ("kept: ...").
    auto reason() const -> std::string;
};

// `retag` is how the value itself takes its static type back (RecordRetags).
auto valueToLiteral(
    const interpreter::ValuePtr& value,
    const SourceLocation& location,
    ReifyFailure& failure,
    const ReifyContext& context = {},
    std::string_view retag = {}) -> ast::ExprPtr;

// The same, with the reason in words (ReifyFailure::reason) in `error`.
auto valueToLiteral(
    const interpreter::ValuePtr& value,
    const SourceLocation& location,
    std::string& error,
    const ReifyContext& context = {},
    std::string_view retag = {}) -> ast::ExprPtr;

} // namespace kex::compiled
