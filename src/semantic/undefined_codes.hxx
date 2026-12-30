#pragma once
#include "../common/diagnostic_codes.hxx"

namespace kex::semantic {

// What a name nothing declares was read as.
enum class UndefinedKind { Name, ConstructorOrType, Variable, Function, Tag };

// The codes such a name is reported with.
struct UndefinedCodes {
    diag::Code plain;
    diag::Code hint;
    diag::Code notImported;
    diag::Code privateTo;
    diag::Code notVisible;
    diag::Code fileLocal;
};

auto undefinedCodes(UndefinedKind kind) -> UndefinedCodes;

} // namespace kex::semantic
