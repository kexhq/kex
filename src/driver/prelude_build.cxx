// The standard library as the build consumes it: the prelude's compiled
// interfaces and display tables read back from the prebuilt runtime, and
// `--build-prelude`, which compiles it. Moved out of main.cxx.
#include "../beam/beam_file.hxx"
#include "../beam/collect_metadata.hxx"
#include "../beam/kexi.hxx"
#include "../beam/kexi_registry.hxx"
#include "../common/artifact_versions.hxx"
#include "../common/diagnostics.hxx"
#include "../hir/hir.hxx"
#include "../ir/emit_core.hxx"
#include "../ir/module_passes.hxx"
#include "../ir/verify.hxx"
#include <cstdio>
#include "../ir/passes/simplify.hxx"
#include "../ir/passes/specialize.hxx"
#include "../ir/erlang_import.hxx"
#include "../ir/serialize.hxx"
#include "../pass/options.hxx"
#include "../ir/lower.hxx"
#include "../lexer/lexer.hxx"
#include "../module/discovery.hxx"
#include "../parser/parser.hxx"
#include "../semantic/analyzer.hxx"
#include "../semantic/symbol_info.hxx"
#include "../common/runtime_dir.hxx"
#include "build_support.hxx"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#ifndef __EMSCRIPTEN__
#include <cerrno>
#include <csignal>
#endif
#include "../common/diagnostics.hxx"
#include "../common/file_io.hxx"
#include "../common/prelude_interfaces.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/process.hxx"
#include "../common/well_known.hxx"

using kex::prebuiltRuntimeBeamDir;
using kex::readFile;
using kex::ir::FunctionTable;
using kex::process::runCommand;

namespace {

// The runtime module `module`'s functions the simplify pass may inline
// (ir/erlang_import.hxx), read from its .beam in `runtimeDir`.
auto importedTable(const std::string& runtimeDir, const std::string& module)
    -> std::optional<FunctionTable> {
    auto functions = kex::ir::importRuntimeFunctions(runtimeDir, module);
    if (functions.empty()) {
        return std::nullopt;
    }
    return FunctionTable(std::move(functions));
}

// What the simplify pass may inline: the table of each module this build
// lowers (the prelude and its companions, `Kex.Math`, ...), and the
// runtime's intrinsic modules as they are called.
auto inlinableFrom(std::map<std::string, std::vector<uint8_t>> tables)
    -> kex::ir::ForeignFunctions {
    return [tables = std::move(tables)](const std::string& module) -> std::optional<FunctionTable> {
        if (const auto table = tables.find(module); table != tables.end()) {
            return FunctionTable(table->second);
        }
        return importedTable(prebuiltRuntimeBeamDir(), module);
    };
}

} // namespace

auto preludeExternalModules() -> const kex::ir::ExternalModules& {
    static const auto modules = [] {
        auto runtimeDir = prebuiltRuntimeBeamDir();
        if (runtimeDir.empty()) {
            return kex::ir::ExternalModules{};
        }
        return kex::preludeRegistry(runtimeDir).buildExternalModules();
    }();
    return modules;
}

auto preludeSemanticInterfaces() -> const kex::semantic::ImportedInterfaces& {
    return kex::defaultPreludeInterfaces();
}

struct PreludeBuildModule {
    kex::ir::EmitResult emitted;
    kex::beam::KexiChunk interface;
    // The entry only: its functions a caller may copy (ir::specializableFunctions).
    std::vector<uint8_t> specializableIr;
    // The entry only: its functions a caller may inline (ir::inlinableFunctions).
    std::vector<uint8_t> inlinableIr;
    // Every function (ir::everyFunction), and the types' shapes.
    std::vector<uint8_t> functions;
    std::vector<kex::ir::ValueShape> shapes;
};

// Build the stdlib entry plus ordinary Kex module companions. The entry keeps
// receiver compatibility code until typed receiver ownership is carried into
// IR; public module calls already use companion interfaces.
auto compilePreludeCore(
    const std::string& dir, std::vector<PreludeBuildModule>* builtModules, bool verifyHir) -> bool {
    kex::ast::Program merged;
    const auto stdlibRoot = kex::standardLibraryRoot();
    std::vector<std::vector<std::string>> tierGroups;
    try {
        if (stdlibRoot) {
            tierGroups = kex::preludeTiersFromRoot(*stdlibRoot);
        }
    } catch (const std::exception& e) {
        std::cerr << "error: invalid prelude manifest: " << e.what() << "\n";
        return false;
    }
    if (tierGroups.empty()) {
        std::cerr << "error: no prelude source root is available\n";
        return false;
    }
    std::vector<std::string> files;
    for (const auto& tier : tierGroups) {
        files.insert(files.end(), tier.begin(), tier.end());
    }
    // Every opt-in module under the root, nested ones included, after the
    // prelude: one program, so a module can implement another's capability.
    // The root-level ones first: the entry's interface describes those (and
    // the prelude) only, see `rootLevelEnd`.
    auto optInFiles = kex::optInStdlibSources(*stdlibRoot);
    std::stable_partition(optInFiles.begin(), optInFiles.end(), [&](const std::string& file) {
        return std::filesystem::path(file).parent_path() == *stdlibRoot;
    });
    files.insert(files.end(), optInFiles.begin(), optInFiles.end());
    // Track item index boundaries per tier: tierBounds[t] = index of first
    // item belonging to tier t; the last entry is the total item count, the
    // opt-in modules counted in the last tier.
    std::vector<size_t> tierBounds(tierGroups.size() + 1);
    // A stdlib file that does not parse is reported as itself, and stops the
    // build before analysis. Parser recovery can drop the rest of an enclosing
    // block, and analyzing what survived produced a wall of type errors in
    // OTHER files (every String function missing after a truncated `make String`)
    // with nothing pointing at the file that was actually wrong (kexhq/kex#165).
    bool parsed = true;
    auto mergeFile = [&](const std::string& f) {
        kex::Lexer lex(readFile(f), f);
        kex::Parser parser(lex.tokenizeAll(), f);
        auto prog = parser.parseProgram();
        for (const auto& diag : parser.diagnostics()) {
            std::cerr << "error: prelude source: " << diag.location.file << ":"
                      << diag.location.line << ":" << diag.location.column << ": " << diag.message
                      << "\n";
            parsed = false;
        }
        for (auto& item : prog.items) {
            if (kex::ast::isMergedDeclaration(item)) {
                merged.items.push_back(std::move(item));
            }
        }
    };
    for (size_t t = 0; t < tierGroups.size(); t++) {
        tierBounds[t] = merged.items.size();
        for (const auto& f : tierGroups[t]) {
            mergeFile(f);
        }
    }
    // An opt-in file keeps its names inside its module: anything else at its
    // file scope would join the automatically imported module, visible with
    // no `using` to the checker and BEAM but not the walker (kexhq/kex#840).
    //
    // Where the nested opt-in files' items begin. The entry's interface is
    // flattened and imported automatically, so it is collected from the items
    // before this: a nested module's `make Integer` (Units.Data's `<` on a
    // Measure) otherwise answered with no `using`. Each nested module is
    // described by its own companion, as every opt-in module is.
    size_t rootLevelEnd = merged.items.size();
    const size_t preludeEnd = rootLevelEnd;
    for (const auto& f : optInFiles) {
        const auto first = merged.items.size();
        mergeFile(f);
        for (size_t i = first; i < merged.items.size(); i++) {
            const auto& item = merged.items[i];
            if (std::holds_alternative<std::unique_ptr<kex::ast::ModuleDef>>(item) ||
                std::holds_alternative<std::unique_ptr<kex::ast::UsingBlock>>(item) ||
                std::holds_alternative<std::unique_ptr<kex::ast::Pragma>>(item)) {
                continue;
            }
            const auto* location = std::visit(
                [](const auto& node) -> const kex::SourceLocation* { return &node->location; },
                item);
            std::cerr << "error: prelude source: " << location->file << ":" << location->line << ":"
                      << location->column
                      << ": an opt-in stdlib file declares this outside its module; move it "
                         "inside the module\n";
            parsed = false;
        }
        if (std::filesystem::path(f).parent_path() == *stdlibRoot) {
            rootLevelEnd = merged.items.size();
        }
    }
    if (!parsed) {
        return false;
    }
    tierBounds.back() = merged.items.size();
    try {
        kex::semantic::Analyzer analyzer;
        if (!analyzer.analyze(merged)) {
            for (const auto& diag : analyzer.diagnostics()) {
                if (diag.level == kex::semantic::Diagnostic::Level::Error) {
                    std::cerr << "error: prelude interface: " << diag.location.file << ":"
                              << diag.location.line << ":" << diag.location.column << ": "
                              << diag.message << "\n";
                }
            }
            return false;
        }

        // The prelude lowers from what its own check decided, as every other
        // program does.
        const kex::hir::Program hir(merged, analyzer);
        // `--verify-hir --build-prelude`: the stdlib decides every call too.
        if (verifyHir) {
            const auto problems = kex::hir::verify(hir);
            for (const auto& problem : problems) {
                std::cerr << problem << "\n";
            }
            std::cerr << "prelude: " << problems.size() << " undecided call sites\n";
            if (!problems.empty()) {
                return false;
            }
        }
        const kex::ir::LowerContext selfContext{.lowersPrelude = true, .hir = &hir};
        std::vector<kex::ir::Module> modules;
        modules.push_back(kex::ir::lowerProgramTiered(merged, tierBounds, "prelude", selfContext));
        auto splitModules = kex::ir::lowerModules(merged, "prelude", selfContext);
        for (size_t i = 1; i < splitModules.size(); i++) {
            modules.push_back(std::move(splitModules[i]));
        }

        std::vector<uint8_t> specializableIr;
        // The entry's functions a caller may copy with its block in place, as
        // lowered: written into kex_prelude.beam, and the companions below copy
        // from this build's, not from the runtime being replaced.
        specializableIr = kex::ir::encodeFunctionTable(kex::ir::specializableFunctions(modules[0]));
        kex::ir::setForeignFunctions(
            [entry = modules[0].name,
             bytes = specializableIr](const std::string& module) -> std::optional<FunctionTable> {
                if (module != entry) {
                    return std::nullopt;
                }
                return FunctionTable(bytes);
            });
        // Every module's, as lowered: a companion calls the prelude's and the
        // others', and each ships its own in its .beam for programs to use.
        std::vector<std::vector<uint8_t>> inlinableIr;
        std::vector<std::vector<uint8_t>> functions;
        std::map<std::string, std::vector<uint8_t>> inlinableTables;
        for (const auto& module : modules) {
            inlinableIr.push_back(
                kex::ir::encodeFunctionTable(kex::ir::inlinableFunctions(module)));
            inlinableTables.emplace(module.name, inlinableIr.back());
            functions.push_back(kex::ir::encodeFunctionTable(kex::ir::everyFunction(module)));
        }
        kex::ir::setInlinableFunctions(inlinableFrom(std::move(inlinableTables)));
        auto pipeline = kex::ir::buildModulePipeline();
        kex::ir::ModuleAnalysisManager analyses(&kex::pass::standardCallbacks());
        builtModules->clear();
        for (size_t i = 0; i < modules.size(); i++) {
            PreludeBuildModule built;
            pipeline.run(modules[i], analyses);
            analyses.clear(modules[i]);
            // The standard library is checked as a program is (src/ir/verify.hxx).
            if (const auto problems = kex::ir::verify(modules[i]); !problems.empty()) {
                for (const auto& problem : problems) {
                    std::fprintf(
                        stderr, "IR verify: %s: %s\n", modules[i].name.c_str(), problem.c_str());
                }
                return false;
            }
            built.emitted = kex::ir::emitCore(modules[i]);
            built.inlinableIr = inlinableIr[i];
            built.functions = std::move(functions[i]);
            built.shapes = modules[i].shapes;
            std::ofstream out(dir + "/" + built.emitted.moduleName + ".core");
            if (!out) {
                return false;
            }
            out << built.emitted.source;

            if (i == 0) {
                built.specializableIr = specializableIr;
                kex::beam::CollectOptions options;
                options.unitId = kex::names::kPreludeModule;
                options.moduleAtom = built.emitted.moduleName;
                options.moduleName = std::string(kex::semantic::kFileLevelPreludeModule);
                options.collectTopLevel = true;
                options.flattenModules = true;
                for (size_t item = preludeEnd; item < rootLevelEnd; ++item) {
                    if (const auto* module =
                            std::get_if<std::unique_ptr<kex::ast::ModuleDef>>(&merged.items[item]);
                        module && *module) {
                        options.optInModules.insert((*module)->name);
                    }
                }
                options.role = kex::beam::KexiModuleRole::Entry;
                options.analysis = &analyzer;
                {
                    // The items before `rootLevelEnd`, lent and given back.
                    kex::ast::Program described;
                    for (size_t item = 0; item < rootLevelEnd; ++item) {
                        described.items.push_back(std::move(merged.items[item]));
                    }
                    built.interface = kex::beam::collectMetadata(described, options);
                    for (size_t item = 0; item < rootLevelEnd; ++item) {
                        merged.items[item] = std::move(described.items[item]);
                    }
                }
                built.interface.metadata.package.id = "kex.stdlib";
                built.interface.metadata.package.unitIds = {kex::names::kPreludeModule};
                built.interface.metadata.package.receiverProviders = {
                    std::string(kex::semantic::kFileLevelPreludeModule)};
                built.interface.metadata.package.automaticImports = {
                    std::string(kex::semantic::kFileLevelPreludeModule)};
                built.interface.sourceHash = kex::preludeSourceHash(files, *stdlibRoot);
            } else {
                kex::beam::CollectOptions options;
                options.unitId = kex::names::kPreludeModule;
                options.moduleAtom = built.emitted.moduleName;
                options.analysis = &analyzer;
                options.role = kex::beam::KexiModuleRole::Companion;
                options.entryBackPointer = kex::names::kPreludeModule;
                options.moduleName =
                    built.emitted.moduleName.starts_with(kex::names::kStdlibModulePrefix)
                        ? built.emitted.moduleName.substr(kex::names::kStdlibModulePrefix.size())
                        : built.emitted.moduleName;
                built.interface = kex::beam::collectMetadata(merged, options);
                kex::beam::qualifyModuleTypeNames(built.interface, merged, options.moduleName, {});
            }
            kex::beam::recordImplementations(
                built.interface, routedIn(built.emitted.routedImplementations));
            builtModules->push_back(std::move(built));
        }
        const auto automaticInterfaces = kex::sourcePreludeSemanticInterfaces();
        for (size_t i = 1; i < builtModules->size(); i++) {
            kex::beam::KexiCompanion companion;
            companion.beamAtom = (*builtModules)[i].emitted.moduleName;
            companion.relativePath = companion.beamAtom + ".beam";
            (*builtModules)[0].interface.metadata.companions.push_back(std::move(companion));
            const auto& sourceModule = (*builtModules)[i].interface.metadata.sourceModule;
            const auto automatic = automaticInterfaces.modules.find(sourceModule);
            if (!sourceModule.empty() && automatic != automaticInterfaces.modules.end() &&
                automatic->second.automaticImport) {
                (*builtModules)[0].interface.metadata.package.automaticImports.push_back(
                    sourceModule);
            }
        }
    } catch (const kex::ir::LowerError& e) {
        std::cerr << kex::diagnostics::formatFileDiagnostic(
            "prelude", kex::semantic::makeDiagnostic(
                           kex::semantic::Diagnostic::Level::Error, e.code, {}, e.args));
        return false;
    }
    return true;
}

namespace {
// The chunk of kex_prelude.beam holding its specializable functions.
constexpr const char* kSpecializableChunkId = "KxIR";
// The chunk of the prelude's .beam files holding the functions a caller may
// inline.
constexpr const char* kInlinableChunkId = "KxIn";
// The file beside them with every function and type of theirs. Erlang reads a .beam whole
// at each start, and needs none of it.
constexpr const char* kFunctionsFile = "kex_stdlib_functions.bin";

// The functions the runtime's `module`.beam records in `chunkId`, if it is
// there: the prelude and each of its companions (`Kex.Math`).
auto recorded(const std::string& module, const char* chunkId) -> std::optional<FunctionTable> {
    const auto runtimeDir = prebuiltRuntimeBeamDir();
    if (runtimeDir.empty() || module.empty() || module.find('/') != std::string::npos) {
        return std::nullopt;
    }
    const auto path = runtimeDir + "/" + module + ".beam";
    if (!std::filesystem::exists(path)) {
        return std::nullopt;
    }
    const auto beam = kex::beam::readBeamFile(path);
    if (const auto* chunk = beam.findChunk(chunkId)) {
        return FunctionTable(chunk->data);
    }
    return std::nullopt;
}
} // namespace

namespace {
// Read when it is first needed.
auto library() -> const kex::ir::LibraryIr& {
    static const auto read = [] {
        std::ifstream file(prebuiltRuntimeBeamDir() + "/" + kFunctionsFile, std::ios::binary);
        const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
        if (bytes.empty()) {
            throw std::runtime_error(
                std::string(kFunctionsFile) +
                " is missing beside the standard library; rebuild or reinstall the Kex toolchain");
        }
        return kex::ir::decodeLibrary(bytes);
    }();
    return read;
}
} // namespace

auto libraryFunction(const std::string& module, const std::string& name, int arity)
    -> const kex::ir::FunDef* {
    static kex::ir::ForeignFunctionSource functions;
    static const bool ready = [] {
        functions.set([](const std::string& name) -> std::optional<FunctionTable> {
            const auto table = library().tables.find(name);
            return table == library().tables.end() ? std::nullopt
                                                   : std::optional<FunctionTable>(table->second);
        });
        return true;
    }();
    (void)ready;
    return functions.find(module, name, arity);
}

auto libraryShapes() -> const std::vector<kex::ir::ValueShape>& {
    return library().shapes;
}

auto useStandardLibrarySpecializations(bool forBeam) -> void {
    kex::ir::setForeignFunctions([](const std::string& module) {
        return module == kex::names::kPreludeModule ? recorded(module, kSpecializableChunkId)
                                                    : std::nullopt;
    });
    kex::ir::setInlinableFunctions([forBeam](const std::string& module) {
        auto table = recorded(module, kInlinableChunkId);
        if (table || !forBeam) {
            return table;
        }
        return importedTable(prebuiltRuntimeBeamDir(), module);
    });
}

// Load stdlib record layouts from the embedded interface of the explicitly
// built prelude artifact. Compiled metadata stays separate from the user's AST.
auto loadPreludeRecordLayouts() -> std::vector<kex::ir::ExternalRecordLayout> {
    std::vector<kex::ir::ExternalRecordLayout> layouts;
    auto runtimeDir = prebuiltRuntimeBeamDir();
    if (runtimeDir.empty()) {
        return layouts;
    }
    const auto& registry = kex::preludeRegistry(runtimeDir);
    for (const auto* module : registry.allLoadedModules()) {
        for (const auto& record : module->chunk.metadata.records) {
            kex::ir::ExternalRecordLayout layout;
            // The layout is keyed by the tuple tag the record's own module emits,
            // so a construction here agrees with a pattern match there.
            layout.name = record.tagAtom.empty() ? record.name : record.tagAtom;
            layout.moduleAtom = module->beamAtom;
            for (const auto& field : record.fields) {
                layout.fields.push_back(field.name);
            }
            layouts.push_back(std::move(layout));
        }
    }
    return layouts;
}

// Prelude variant tags, so a compiled program can register their display info
// the same way it registers the prelude's record layouts.
auto loadPreludeVariantTags() -> std::vector<kex::ir::ExternalVariantTag> {
    std::vector<kex::ir::ExternalVariantTag> tags;
    auto runtimeDir = prebuiltRuntimeBeamDir();
    if (runtimeDir.empty()) {
        return tags;
    }
    const auto& registry = kex::preludeRegistry(runtimeDir);
    for (const auto* module : registry.allLoadedModules()) {
        for (const auto& adt : module->chunk.metadata.adts) {
            for (const auto& constructor : adt.constructors) {
                tags.push_back(
                    {constructor.tagAtom, static_cast<int>(constructor.arity), adt.name});
            }
        }
    }
    return tags;
}

// `--build-prelude DIR`: compile the standard library into DIR, attach each
// module's KexI interface, and drop artifacts of modules that no longer exist.
auto buildPrelude(const std::string& dir, bool verifyHir) -> int {
    std::vector<PreludeBuildModule> modules;
    if (!compilePreludeCore(dir, &modules, verifyHir)) {
        return 1;
    }
    try {
        // The prelude build directory is also the installed-runtime staging
        // directory. Remove companions from older builds so deleting or
        // renaming a Kex module cannot leave a stale beam that gets installed
        // merely because it still matches `*.beam`.
        std::unordered_set<std::string> currentCompanions;
        for (auto& module : modules) {
            module.interface.intrinsicAbiVersion = kex::kIntrinsicAbiVersion;
            module.interface.backendRepresentationVersion = kex::kBeamRepresentationVersion;
        }
        for (size_t i = 1; i < modules.size(); i++) {
            currentCompanions.insert(modules[i].emitted.moduleName);
        }
        std::error_code cleanupError;
        for (const auto& entry : std::filesystem::directory_iterator(
                 dir, std::filesystem::directory_options::skip_permission_denied, cleanupError)) {
            if (cleanupError) {
                break;
            }
            const auto& path = entry.path();
            const auto stem = path.stem().string();
            const auto extension = path.extension().string();
            if (stem.starts_with(kex::names::kStdlibModulePrefix) &&
                (extension == ".beam" || extension == ".core") &&
                !currentCompanions.contains(stem)) {
                std::filesystem::remove(path, cleanupError);
            }
            if (cleanupError) {
                break;
            }
        }
        if (cleanupError) {
            throw std::runtime_error(
                "could not remove stale stdlib artifact: " + cleanupError.message());
        }

        // -W0: erlc's warnings analyze the GENERATED Core Erlang, not Kex —
        // they carry no source location (`no_file:`) and the emitter's dead
        // statement-value lets make them inevitable. Real errors still fail
        // the exit-code check below.
        //
        // Two erlc runs: the entry alone, then every companion in one VM. A VM
        // started per companion cost more than compiling them (a hundred-odd
        // starts against ~11 s for all of them together), while the entry,
        // the one large module, keeps a VM of its own: compiled in the same
        // one as the rest, the VM grew to ~2.7 GB.
        const auto erlc = [&](size_t first, size_t last) {
            kex::process::Command cmd{erlcExecutable(), "+from_core", "-W0", "-pa", dir, "-o", dir};
            for (size_t i = first; i < last; i++) {
                cmd.push_back(dir + "/" + modules[i].emitted.moduleName + ".core");
            }
            return runCommand(cmd) == 0;
        };
        if (!erlc(0, 1) || (modules.size() > 1 && !erlc(1, modules.size()))) {
            return 1;
        }

        for (size_t i = 1; i < modules.size(); i++) {
            modules[i].interface.interfaceHash =
                kex::beam::computeInterfaceHash(modules[i].interface);
        }
        for (auto& companion : modules[0].interface.metadata.companions) {
            for (size_t i = 1; i < modules.size(); i++) {
                if (modules[i].emitted.moduleName == companion.beamAtom) {
                    companion.expectedHash = modules[i].interface.interfaceHash;
                }
            }
        }
        modules[0].interface.interfaceHash = kex::beam::computeInterfaceHash(modules[0].interface);

        for (auto& module : modules) {
            auto beamPath = dir + "/" + module.emitted.moduleName + ".beam";
            auto beam = kex::beam::readBeamFile(beamPath);
            // Part of the artifact: a copy made from it is code this build ships.
            if (!module.specializableIr.empty()) {
                beam.setChunk(kSpecializableChunkId, module.specializableIr);
            }
            if (!module.inlinableIr.empty()) {
                beam.setChunk(kInlinableChunkId, module.inlinableIr);
            }
            module.interface.artifactHash = kex::beam::computeArtifactHash(beam);
            beam.setChunk(kex::beam::KEXI_CHUNK_ID, kex::beam::serializeKexi(module.interface));
            kex::beam::writeBeamFile(beam, beamPath);
        }

        kex::ir::LibraryIr library;
        for (auto& module : modules) {
            library.tables.emplace(module.emitted.moduleName, std::move(module.functions));
            std::ranges::move(module.shapes, std::back_inserter(library.shapes));
        }
        const auto bytes = kex::ir::encodeLibrary(library);
        std::ofstream file(dir + "/" + kFunctionsFile, std::ios::binary);
        file.write(
            reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
        if (!file.flush()) {
            throw std::runtime_error(std::string("could not write ") + kFunctionsFile);
        }
    } catch (const std::exception& e) {
        std::cerr << "error: could not attach stdlib interface: " << e.what() << "\n";
        return 1;
    }
    return 0;
}

// The prebuilt runtime's record layouts and variant tags, read once: a build
// lowering many units asked for them once per unit.
auto preludeRecordLayouts() -> const std::vector<kex::ir::ExternalRecordLayout>& {
    static const auto layouts = loadPreludeRecordLayouts();
    return layouts;
}

auto preludeVariantTags() -> const std::vector<kex::ir::ExternalVariantTag>& {
    static const auto tags = loadPreludeVariantTags();
    return tags;
}
