#pragma once
// The modules of the runtime, as the shared IR names them: each backend has its
// own functions for what is in them, and the BEAM's are Erlang modules. A
// program reaches most of them as `Kex.Intrinsic.Map`; the names here keep the
// category in small letters, as every runtime spells it.
#include <optional>
#include <string>

namespace kex::ir::runtime {

inline const std::string kBinary = "Kex.Intrinsic.binary";
inline const std::string kBits = "Kex.Intrinsic.bits";
inline const std::string kFunctions = "Kex.Intrinsic.fun";
inline const std::string kInteger = "Kex.Intrinsic.integer";
inline const std::string kKex = "Kex.Intrinsic.kex";
inline const std::string kList = "Kex.Intrinsic.list";
inline const std::string kMap = "Kex.Intrinsic.map";
inline const std::string kMath = "Kex.Intrinsic.math";
inline const std::string kModules = "Kex.Intrinsic.module";
inline const std::string kNumber = "Kex.Intrinsic.number";
inline const std::string kProcess = "Kex.Intrinsic.process";
inline const std::string kRange = "Kex.Intrinsic.range";
inline const std::string kSupervisor = "Kex.Intrinsic.supervisor";
inline const std::string kTime = "Kex.Intrinsic.time";
inline const std::string kTypes = "Kex.Intrinsic.type";

// What no program names, only compiled code: finding a function by the value it
// is called on, showing values, and the tests a program has.
inline const std::string kValues = "Kex.Runtime.values";
inline const std::string kTests = "Kex.Runtime.tests";

// The module of a category, given in small letters.
auto intrinsicModule(const std::string& category) -> std::string;

// The category of such a module, none for any other.
auto categoryOf(const std::string& module) -> std::optional<std::string>;

// The Erlang module a module of the runtime is, and back; any other module is
// itself.
auto erlangModule(const std::string& module) -> std::string;
auto fromErlangModule(const std::string& module) -> std::string;

} // namespace kex::ir::runtime
