#pragma once
// What a value has to be to belong to a type written in a program, as the
// checker resolved the type: aliases and distinct types opened, `This` and
// type arguments filled in, a trait or a type variable admitting everything.
// Both backends run it, for type patterns and to choose between overloads, so
// neither reads a type's spelling. Kept apart from typechecker.hxx so they can
// read it without the checker.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kex::semantic {

enum class ValueTestKind {
    // Any value.
    Any,
    // A value of the primitive, record or sum type `name`, by identity.
    Named,
    // An Integer the type of `bits` bits holds, `isSigned` or not.
    SizedInteger,
    // The element's test is the one member.
    List,
    // The key's and the value's.
    Map,
    // One for each element.
    Tuple,
    // None, or a Just of what the one member takes.
    Optional,
    // A record with each of `fields`, its value taken by the member beside it.
    Record,
    // A function taking `arity` arguments; a block takes none.
    Function,
    // One of the members, or every one.
    Union,
    Intersection,
    // The enclosing test labelled `name` again: a type that holds itself
    // (`type Tree = Integer | [Tree]`).
    Again,
};

struct ValueTest;
using ValueTestPtr = std::shared_ptr<const ValueTest>;

struct ValueTest {
    ValueTestKind kind = ValueTestKind::Any;
    std::string name;
    // What an `Again` inside calls this test; empty when none does.
    std::string label;
    // Named: a module declares the type, so its values carry its identity.
    bool inModule = false;
    // Named: whether `name` is surely the type's identity. A module that
    // compile-time code loads is checked apart from those it uses, and a type
    // of theirs is then named as written.
    bool settled = true;
    int bits = 0;
    bool isSigned = false;
    std::int64_t arity = 0;
    std::vector<std::string> fields;
    std::vector<ValueTestPtr> members;
};

} // namespace kex::semantic
