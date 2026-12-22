#pragma once
// What `X.module` answers about a module (#857), as far as the compiler knows
// it: the module's name and its public functions, each with the intrinsics it
// reaches. Whether those intrinsics exist and are usable is the running
// backend's question (#856): each backend answers it from its own intrinsic
// table when it builds the `Kex.Module` record, so nothing here names a
// feature or a backend.
#include <string>
#include <string_view>
#include <vector>

namespace kex::semantic {

// One public function of a module, one entry per declared arity.
struct ModuleFunctionInfo {
    std::string name;
    int arity = 0;
    // As `kex -s` and hover print it: `connect : String -> Integer -> ...`.
    std::string signature;
    // Every intrinsic the function reaches, transitively, as
    // `Category.function/arity` (`NetTLS.connect/3`), or an interop call as
    // `BEAM.module.function/arity`. One reached only on some backends carries
    // the condition the stdlib branches on: `@Interpreter ` (reached only
    // under that backend) or `@!Interpreter ` (reached under every other).
    std::vector<std::string> intrinsics;
};

struct ModuleInfo {
    std::string name;
    std::vector<ModuleFunctionInfo> functions;
    // What the module needs whatever function is called, as `intrinsics`
    // writes it: `BEAM.crypto` for `BEAM.crypto.module`, BEAM interop, which a
    // backend that cannot call BEAM code does not support.
    std::vector<std::string> reached;
};

// The prefix of an intrinsic reached only when the backend is `backend`, and
// of one reached only when it is not.
inline auto onlyUnderBackend(std::string_view backend) -> std::string {
    return "@" + std::string(backend) + " ";
}
inline auto exceptUnderBackend(std::string_view backend) -> std::string {
    return "@!" + std::string(backend) + " ";
}

// Whether a reached intrinsic, as ModuleFunctionInfo::intrinsics writes it,
// is reached at all under `backend`; when it is, `name` is set to the
// intrinsic without its condition.
inline auto reachedUnder(std::string_view entry, std::string_view backend, std::string& name)
    -> bool {
    if (entry.empty() || entry.front() != '@') {
        name = std::string(entry);
        return true;
    }
    const auto space = entry.find(' ');
    if (space == std::string_view::npos) {
        name = std::string(entry);
        return true;
    }
    const bool negated = entry.size() > 1 && entry[1] == '!';
    const auto condition = entry.substr(negated ? 2 : 1, space - (negated ? 2 : 1));
    name = std::string(entry.substr(space + 1));
    return negated ? condition != backend : condition == backend;
}

} // namespace kex::semantic
