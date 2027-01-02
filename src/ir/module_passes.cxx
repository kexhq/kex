#include "module_passes.hxx"

#include "emit_core.hxx"
#include "passes/bool_conditions.hxx"
#include "passes/clause_tests.hxx"
#include "passes/fuse.hxx"
#include "passes/guards.hxx"
#include "passes/hoist_arith_checks.hxx"
#include "passes/simplify.hxx"
#include "passes/specialize.hxx"
#include "passes/tail_returns.hxx"
#include "passes/unpack_state.hxx"
#include "passes/upgrade.hxx"
#include "passes/verify.hxx"
#include "../pass/options.hxx"

#include <stdexcept>

namespace kex::ir {

auto unitName(const Module& module) -> std::string {
    return module.name;
}

auto printUnit(std::ostream& out, const Module& module) -> void {
    out << emitCore(module).source;
}

auto SimplifyPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    simplifyModule(module);
    return pass::PreservedAnalyses::none();
}

auto SpecializeBlocksPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    specializeBlocks(module);
    return pass::PreservedAnalyses::none();
}

auto FuseListsPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    fuseLists(module);
    return pass::PreservedAnalyses::none();
}

auto FuseBytesPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    fuseBytes(module);
    return pass::PreservedAnalyses::none();
}

auto UnpackStatePass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    unpackState(module);
    return pass::PreservedAnalyses::none();
}

auto BoolConditionsPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    boolConditions(module);
    return pass::PreservedAnalyses::none();
}

auto TailReturnsPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    tailReturns(module);
    return pass::PreservedAnalyses::none();
}

auto ClauseTestsPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    expandClauseTests(module);
    return pass::PreservedAnalyses::none();
}

auto GuardsPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    expandGuards(module);
    return pass::PreservedAnalyses::none();
}

auto UpgradePointsPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    insertUpgradePoints(module);
    return pass::PreservedAnalyses::none();
}

auto HoistArithChecksPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    hoistArithChecks(module);
    return pass::PreservedAnalyses::none();
}

auto VerifierPass::run(Module& module, ModuleAnalysisManager&) -> pass::PreservedAnalyses {
    const auto problems = verifyModule(module);
    if (!problems.empty()) {
        std::string message = "IR verification failed:";
        for (const auto& problem : problems) {
            message += "\n  " + problem;
        }
        throw std::runtime_error(message);
    }
    return pass::PreservedAnalyses::all();
}

auto modulePassRegistry() -> const pass::PassRegistry<Module>& {
    static const auto registry = [] {
        pass::PassRegistry<Module> passes;
        passes.registerPass<ClauseTestsPass>();
        passes.registerPass<SimplifyPass>();
        passes.registerPass<SpecializeBlocksPass>();
        passes.registerPass<FuseListsPass>();
        passes.registerPass<FuseBytesPass>();
        passes.registerPass<UnpackStatePass>();
        passes.registerPass<BoolConditionsPass>();
        passes.registerPass<TailReturnsPass>();
        passes.registerPass<GuardsPass>();
        passes.registerPass<UpgradePointsPass>();
        passes.registerPass<HoistArithChecksPass>();
        passes.registerPass<VerifierPass>();
        return passes;
    }();
    return registry;
}

auto buildModulePipeline() -> ModulePassManager {
    ModulePassManager pipeline;
    const auto text = pass::pipelineText(
        pass::IRUnitLevel<Module>::kName,
        std::string(kSimplifyPipeline) + "," + std::string(kEmitPipeline));
    if (auto problem = modulePassRegistry().build(pipeline, text)) {
        throw std::invalid_argument(*problem);
    }
    return pipeline;
}

} // namespace kex::ir
