// The backends' real intrinsic tables, compared (#856): the walker's
// `defineIntrinsic` registry against the exports of the BEAM runtime's
// `kex_intrinsic_*` modules. Every intrinsic one backend defines and the
// other does not must be on the allowance below, with the reason it is that
// backend's alone; anything else fails. A backend may still define an
// intrinsic it cannot run (the walker's sockets): that is its table's
// `unavailable`, not a difference here.
//
// Usage: intrinsic_parity_test <runtime beam dir>
#include "../src/common/backend_tables.hxx"
#include "../src/common/runtime_dir.hxx"
#include "../src/interpreter/evaluator.hxx"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <map>
#include <set>
#include <string>

namespace {

auto lowered(std::string text) -> std::string {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

// `category.function`, the category lower case as BEAM's module names are.
auto key(const std::string& name) -> std::string {
    const auto dot = name.rfind('.');
    return dot == std::string::npos ? name : lowered(name.substr(0, dot)) + name.substr(dot);
}

// Intrinsics only one backend defines, on purpose, each with why. Keyed as
// key() writes them.
const std::map<std::string, std::string> kWalkerOnly = {
    {"filehandle.atEnd?", "no Kex source calls it: the walker's handle natives predate FS.File"},
    {"filehandle.get", "no Kex source calls it: the walker's handle natives predate FS.File"},
    {"filehandle.getLine", "no Kex source calls it: the walker's handle natives predate FS.File"},
    {"mock.io.input", "the walker's own Mock.IO; BEAM mocks standard input in kex_mock"},
    {"test.after", "the walker runs describe/it natively; BEAM through kex_test"},
    {"test.assert", "the walker runs describe/it natively; BEAM through kex_test"},
    {"test.before", "the walker runs describe/it natively; BEAM through kex_test"},
    {"test.describe", "the walker runs describe/it natively; BEAM through kex_test"},
    {"test.it", "the walker runs describe/it natively; BEAM through kex_test"},
    {"test.skip", "the walker runs describe/it natively; BEAM through kex_test"},
};
const std::map<std::string, std::string> kBeamOnly = {
    // Helpers of the runtime itself, called by other runtime modules or by
    // compiled code, never from Kex source.
    {"binary.integer", "compiled fold of a Binary's bytes into the integer they write"},
    {"binary.slice", "compiled Binary.slice: its drop and take as one call"},
    {"evaluator.answer_atoms", "runtime helper: the atoms an answer may always hold"},
    {"feed.of_device", "runtime helper: a Feed over an Erlang IO device"},
    {"feed.of_handle", "runtime helper: a Feed over a file handle"},
    {"feed.of_stream", "runtime helper: a Feed over a stream"},
    {"fun.applyFlexible", "compiled code's call of a function value of unknown arity"},
    {"fun.applyPredicate", "compiled code's call of a predicate block"},
    {"fun.internalError", "the BEAM runners' report of a raw BEAM fault"},
    {"fun.items", "Enumerable.each's compiled branch (the walker's iterates in place)"},
    {"fun.located", "compiled code's located re-raise of a library fault"},
    {"fun.placed", "compiled code's rescue and runners placing a fault from its stack trace"},
    {"fun.patternMismatch", "compiled code's failed pattern"},
    {"fun.threadState", "compiled code's state threaded through a block"},
    {"fun.threadStates", "compiled code's state threaded through a block"},
    {"fun.truthy", "compiled code's condition test"},
    {"integer.parse_in_base", "runtime helper shared by number and fun parsing"},
    {"io.inspectRepl", "the BEAM REPL's display of a result"},
    {"io.inspectTyped", "the BEAM REPL's display of a typed result"},
    {"io.prompt", "IO.prompt's line editor (edlin); the walker's IO.prompt is print and readLine"},
    {"list.as_list", "runtime helper: any enumerable as an Erlang list"},
    {"map.canonical", "runtime helper: the form a key is stored under, one for all keys == to it"},
    {"map.fromErlang", "runtime helper: a Kex map for one an Erlang function answers"},
    {"map.pairs", "runtime helper: a map's entries as written, unsorted"},
    {"map.toErlang", "runtime helper: a map with its keys as written, for an Erlang function"},
    {"map.value", "runtime helper: the value of a stored entry"},
    {"math.float_of", "runtime helper: a number as a float, for kex_intrinsic_number"},
    {"math.raise_nan", "runtime helper: the error a NaN result raises"},
    {"math.raise_overflow", "runtime helper: the error an overflow raises"},
    {"module.describe", "X.module, which the walker builds in the evaluator"},
    {"module.missing_application", "runtime helper of the kex_probe/1 probes"},
    {"module.supports", "info.supports?(:f), which the walker answers in the evaluator"},
    {"module.usable", "a folded supports? that asks only the probes; the walker folds nothing"},
    {"net.failure_kind", "runtime helper: the NetErrorKind of an OTP failure reason"},
    {"net.failure_message", "runtime helper: an OTP failure reason as readable text"},
    {"net.host_address", "runtime helper: a host as an OTP address, an IP literal as a tuple"},
    {"net.host_text", "runtime helper: a host without the brackets of an IPv6 literal"},
    {"nethttpclient.request_limits", "runtime helper shared with kex_intrinsic_nethttp"},
    {"netwebsocket.accept", "the WebSocket server's handshake, run by the HTTP server"},
    {"node.apply_environment_cookie",
     "the VM's start: the cookie from KEX_COOKIE, set once the node is up"},
    {"number.add", "compiled arithmetic on a Number of unknown kind"},
    {"number.arith_failed", "compiled numeric arithmetic's failure, reported as the walker does"},
    {"number.divide", "compiled arithmetic on a Number of unknown kind"},
    {"number.eq", "compiled comparison on a Number of unknown kind"},
    {"number.gt", "compiled comparison on a Number of unknown kind"},
    {"number.gte", "compiled comparison on a Number of unknown kind"},
    {"number.lt", "compiled comparison on a Number of unknown kind"},
    {"number.lte", "compiled comparison on a Number of unknown kind"},
    {"number.mul", "compiled arithmetic on a Number of unknown kind"},
    {"number.neq", "compiled comparison on a Number of unknown kind"},
    {"number.pow", "compiled arithmetic on a Number of unknown kind"},
    {"number.sub", "compiled arithmetic on a Number of unknown kind"},
    {"number.to_float", "runtime helper: a Number as a float"},
    {"number.to_integer", "runtime helper: a Number as an integer"},
    {"process.code_change", "gen_server callback of a serving process"},
    {"process.converse", "compiled `serving` call: a request and its reply"},
    {"process.flatten_slot", "compiled call of a slot that can refuse: its answer in one Result"},
    {"process.handle_call", "gen_server callback of a serving process"},
    {"process.handle_cast", "gen_server callback of a serving process"},
    {"process.handle_info", "gen_server callback of a serving process"},
    {"process.init", "gen_server callback of a serving process"},
    {"process.server_call", "compiled `serving` call through gen_server"},
    {"process.server_cast", "compiled `serving` cast through gen_server"},
    {"process.spawnServing", "compiled `serving` process start"},
    {"process.terminate", "gen_server callback of a serving process: runs its `stopping` hook"},
    {"range.first", "runtime helper of compiled ranges"},
    {"range.last", "runtime helper of compiled ranges"},
    {"range.make", "runtime helper of compiled ranges"},
    {"stream.of_list", "runtime helper: a Stream over an Erlang list"},
    {"supervisor.register",
     "Supervisor.register, lowered at its call site; the walker's child runs Supervisor.serve"},
    {"time.seconds", "runtime helper: a Duration's seconds, for the other runtime modules"},
    {"time.nanos_ms", "runtime helper: a Duration's nanoseconds as whole milliseconds, rounded up"},
    {"time.timeout_ms", "runtime helper: a timeout, Duration or Integer, as milliseconds"},
    {"type.distinct_backing", "compiled code's distinct-type registry"},
    {"type.recordField", "compiled code's test for an open record type"},
    {"type.register_distinct", "compiled code's distinct-type registry"},
    {"type.register_layouts", "compiled code's record-layout registry"},
    {"type.updateRecord", "compiled record update of a record of unknown layout"},
    {"uri.components", "runtime helper shared by kex_intrinsic_url"},
    {"uri.composed", "runtime helper shared by kex_intrinsic_url"},
    {"uri.idnaHost", "runtime helper shared by kex_intrinsic_url"},
    {"uri.resolvedParts", "runtime helper shared by kex_intrinsic_url"},
};

auto allowed(const std::map<std::string, std::string>& allowance, const std::string& name) -> bool {
    if (allowance.contains(name)) {
        return true;
    }
    const auto dot = name.rfind('.');
    return dot != std::string::npos && allowance.contains(name.substr(0, dot) + ".*");
}

} // namespace

auto main(int argc, char** argv) -> int {
    const std::string runtimeDir = argc > 1 ? argv[1] : kex::prebuiltRuntimeBeamDir();
    const auto* beam = kex::beamBackendTable(runtimeDir);
    if (!beam) {
        std::cerr << "no kex_intrinsic_*.beam in '" << runtimeDir << "'\n";
        return 1;
    }
    const auto& walker = kex::interpreter::Evaluator::walkerBackendTable();
    std::set<std::string> walkerNames;
    for (const auto& [name, _] : walker.intrinsics) {
        walkerNames.insert(key(name));
    }
    std::set<std::string> beamNames;
    for (const auto& [name, _] : beam->intrinsics) {
        beamNames.insert(name);
    }
    int failures = 0;
    for (const auto& name : walkerNames) {
        if (!beamNames.contains(name) && !allowed(kWalkerOnly, name)) {
            std::cout << "only the walker defines " << name << "\n";
            ++failures;
        }
    }
    for (const auto& name : beamNames) {
        if (!walkerNames.contains(name) && !allowed(kBeamOnly, name)) {
            std::cout << "only BEAM defines " << name << "\n";
            ++failures;
        }
    }
    // An allowance nobody needs any more is stale: the backends agree now.
    for (const auto& [name, _] : kWalkerOnly) {
        if (!name.ends_with(".*") && (beamNames.contains(name) || !walkerNames.contains(name))) {
            std::cout << "stale walker-only allowance: " << name << "\n";
            ++failures;
        }
    }
    for (const auto& [name, _] : kBeamOnly) {
        if (!name.ends_with(".*") && (walkerNames.contains(name) || !beamNames.contains(name))) {
            std::cout << "stale BEAM-only allowance: " << name << "\n";
            ++failures;
        }
    }
    std::cout << walkerNames.size() << " walker intrinsics, " << beamNames.size()
              << " BEAM intrinsics, " << failures << " unexplained differences\n";
    return failures == 0 ? 0 : 1;
}
