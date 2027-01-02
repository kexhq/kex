#pragma once
// The IR level of the pass infrastructure (docs/architecture.md): an
// ir::Module is the unit, as a Function is in LLVM. Every rewrite
// of a lowered module is a pass here, registered by name, and every module is
// emitted through the same pipeline:
// `simplify,specialize-blocks,fuse-lists,fuse-bytes,unpack-state,bool-conditions,tail-returns,guards,upgrade-points,verify` unless
// `kex --passes='...module(...)'` says otherwise.
#include "ir.hxx"
#include "../pass/pass_registry.hxx"

#include <ostream>
#include <string>
#include <string_view>

namespace kex::pass {
template <>
struct IRUnitLevel<ir::Module> {
    static constexpr std::string_view kName = "module";
};
} // namespace kex::pass

namespace kex::ir {

using ModulePassManager = pass::PassManager<Module>;
using ModuleAnalysisManager = pass::AnalysisManager<Module>;

// For instrumentation: a module's name, and the module as Core Erlang.
auto unitName(const Module& module) -> std::string;
auto printUnit(std::ostream& out, const Module& module) -> void;

// Calls inlined where the callee then cannot fail, and what is known computed
// (passes/simplify.hxx).
struct SimplifyPass : pass::PassInfoMixin<SimplifyPass> {
    static constexpr std::string_view kName = "simplify";
    static constexpr std::string_view kDescription =
        "inline small calls that then cannot fail; compute what is known at compile time";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// A function that takes a block, copied with the block it is called with in
// place (passes/specialize.hxx).
struct SpecializeBlocksPass : pass::PassInfoMixin<SpecializeBlocksPass> {
    static constexpr std::string_view kName = "specialize-blocks";
    static constexpr std::string_view kDescription =
        "copy a function that takes a block, with the block it is called with in place";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// A copy whose list only another copy walks, made one walk (passes/fuse.hxx).
struct FuseListsPass : pass::PassInfoMixin<FuseListsPass> {
    static constexpr std::string_view kName = "fuse-lists";
    static constexpr std::string_view kDescription =
        "walk a list once where one pure copy's list is only another's input";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// A walk of the list of a Binary's bytes, made a walk of the Binary
// (passes/fuse.hxx).
struct FuseBytesPass : pass::PassInfoMixin<FuseBytesPass> {
    static constexpr std::string_view kName = "fuse-bytes";
    static constexpr std::string_view kDescription =
        "walk a Binary in place of the list of its bytes";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// A tuple a loop makes for its next round, carried as its elements
// (passes/unpack_state.hxx).
struct UnpackStatePass : pass::PassInfoMixin<UnpackStatePass> {
    static constexpr std::string_view kName = "unpack-state";
    static constexpr std::string_view kDescription =
        "pass the elements of a loop's tuple in place of the tuple";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// A condition its IR proves a Bool, tested as itself instead of against
// `false`, `None` and `()` (passes/bool_conditions.hxx).
struct BoolConditionsPass : pass::PassInfoMixin<BoolConditionsPass> {
    static constexpr std::string_view kName = "bool-conditions";
    static constexpr std::string_view kDescription =
        "test a condition proved a Bool as itself, not against false, None and ()";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// An early return, or a failed `.try`, whose function has nothing left to do
// after it: the function's value, with no throw to a catch around the body
// (passes/tail_returns.hxx).
struct TailReturnsPass : pass::PassInfoMixin<TailReturnsPass> {
    static constexpr std::string_view kName = "tail-returns";
    static constexpr std::string_view kDescription =
        "make an early return or failed .try in tail position the function's value, with no "
        "throw";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// A function's clauses that compare a parameter with a constant, as a match in
// its body: first, so that no other pass meets such a test
// (passes/clause_tests.hxx).
struct ClauseTestsPass : pass::PassInfoMixin<ClauseTestsPass> {
    static constexpr std::string_view kName = "clause-tests";
    static constexpr std::string_view kDescription =
        "choose between clauses that compare a parameter with a constant in the body";
    static constexpr bool kRequired = true;
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// `when` guards out of BEAM guard position, before any pass reads the control
// flow they become.
struct GuardsPass : pass::PassInfoMixin<GuardsPass> {
    static constexpr std::string_view kName = "guards";
    static constexpr std::string_view kDescription =
        "move `when` guards out of BEAM guard position";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// Loop lifting, and the hot-code-upgrade points a reloaded module needs.
struct UpgradePointsPass : pass::PassInfoMixin<UpgradePointsPass> {
    static constexpr std::string_view kName = "upgrade-points";
    static constexpr std::string_view kDescription = "lift loops; insert hot-code-upgrade points";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// The Float overflow checks of a pure loop copy taken out of the loop: one
// try per call, and a checked twin run again on a `badarith`
// (passes/hoist_arith_checks.hxx).
struct HoistArithChecksPass : pass::PassInfoMixin<HoistArithChecksPass> {
    static constexpr std::string_view kName = "hoist-arith-checks";
    static constexpr std::string_view kDescription =
        "check a pure loop's Float overflow once per call, with a checked twin to run again";
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// What every pass left must be a well-formed module: a violation stops the
// build, naming each one, instead of reaching erlc. Runs wherever it is
// placed.
struct VerifierPass : pass::PassInfoMixin<VerifierPass> {
    static constexpr std::string_view kName = "verify";
    static constexpr std::string_view kDescription = "check the module is well formed";
    static constexpr bool kRequired = true;
    auto run(Module& module, ModuleAnalysisManager& analyses) -> pass::PreservedAnalyses;
};

// Every module pass, by name.
auto modulePassRegistry() -> const pass::PassRegistry<Module>&;
// The default pipeline, in two parts: a program's build records what each
// module's callers may inline between them (`record-inlinable`), when the
// module is simplified and not yet rewritten for the BEAM. `clause-tests`
// comes first, so that no other pass meets such a test.
inline constexpr std::string_view kSimplifyPipeline = "clause-tests,simplify";
inline constexpr std::string_view kEmitPipeline =
    "specialize-blocks,simplify,fuse-lists,fuse-bytes,unpack-state,bool-conditions,tail-returns,"
    "guards,upgrade-points,hoist-arith-checks,"
    "verify";
// The second part for a backend other than BEAM (src/backend/).
inline constexpr std::string_view kNeutralPipeline =
    "specialize-blocks,simplify,fuse-lists,bool-conditions,tail-returns,verify";
// The module pipeline to run: the user's (`--passes`), or the default. A
// pipeline that does not parse is a usage error, reported as one.
auto buildModulePipeline() -> ModulePassManager;

} // namespace kex::ir
