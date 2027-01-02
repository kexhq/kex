#pragma once
// The functions every backend has for lowering and the passes to call by name:
// what neither an operation (Op) nor a function of the standard library says.
// Each backend has its own way to run them; the BEAM's are Erlang functions
// (erlang_operations.cxx).
#include "../common/well_known.hxx"

#include <string>

namespace kex::ir::primitives {

// The module of those on any value, and of the ones a `Map` and a `List` need.
inline const std::string kModule = "Kex.Primitive";
inline const std::string kMapModule = "Kex.Primitive.Map";
inline const std::string kListModule = "Kex.Primitive.List";

// Fails with the message, or the reason, given.
inline const std::string kFail = "fail";
// A list of Strings, and of such lists, as one String.
inline const std::string kJoined = "joined";
inline const std::string kIntegerText = "integerText";
// The elements of a tuple, as a list.
inline const std::string kElements = "elements";
// The function of a module, by its name and how many arguments it takes.
inline const std::string kFunctionNamed = "functionNamed";
// The process that runs this, a new one that runs a block, and a value kept by
// the process under a name.
inline const std::string kSelf = "self";
inline const std::string kSpawn = "spawn";
inline const std::string kKept = "kept";

inline const std::string kBitAnd = "bitAnd";
inline const std::string kBitOr = "bitOr";
inline const std::string kBitXor = "bitXor";
inline const std::string kBitNot = "bitNot";
inline const std::string kShiftLeft = "shiftLeft";
inline const std::string kShiftRight = "shiftRight";

// A map's: `get` fails without the key, `getOr` gives its last argument.
inline const std::string kGet = "get";
inline const std::string kGetOr = "getOr";
inline const std::string kFind = "find";
inline const std::string kHas = "has";
inline const std::string kPut = "put";
inline const std::string kRemove = "remove";
inline const std::string kMerge = "merge";
inline const std::string kSize = "size";
inline const std::string kKeys = "keys";
inline const std::string kValues = "values";
// The map of a list of pairs, whose keys are taken as they are.
inline const std::string kFrom = "from";

// A list's: `reverseOnto` puts the first, reversed, before the second.
inline const std::string kAppend = "append";
inline const std::string kReverseOnto = "reverseOnto";
inline const std::string kAll = "all";

// Whether a call to `module` is one every backend runs where it stands: a
// primitive on any value, or a function of Erlang's own module that has no
// neutral name. It raises no message of Kex's, and the BEAM takes it in a guard.
inline auto isBuiltIn(const std::string& module) -> bool {
    return module == kModule || module == names::kErlangBifModule;
}

} // namespace kex::ir::primitives
