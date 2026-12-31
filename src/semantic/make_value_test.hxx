#pragma once
#include "types.hxx"
#include "value_test.hxx"

#include <functional>
#include <string>

namespace kex::semantic {

// What making a test asks the checker of a resolved type.
struct ValueTestQuestions {
    // What stands behind an alias or a distinct type; null for any other.
    std::function<TypePtr(const TypePtr&)> behind;
    // Whether the type is a trait a program or the library declares.
    std::function<bool(const TypePtr&)> isTrait;
    // Whether the type of this identity is a module's.
    std::function<bool(const std::string&)> inModule;
    // Whether a type's name is surely its identity.
    std::function<bool(const std::string&)> settled;
};

// The test a value of `type` passes.
auto makeValueTest(const TypePtr& type, const ValueTestQuestions& checker) -> ValueTestPtr;

} // namespace kex::semantic
