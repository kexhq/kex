#include "kexi_registry.hxx"
#include "../common/well_known.hxx"
#include "beam_file.hxx"
#include "../common/artifact_versions.hxx"
#include "../common/prelude_loader.hxx"
#include "../lexer/lexer.hxx"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <unordered_set>

namespace kex::beam {

namespace {

// A function's declaration as the semantic layer knows a location: a
// standard-library file under this toolchain's own library root.
auto declaredAt(const KexiDeclaration& declaration) -> SourceLocation {
    if (declaration.line <= 0 || declaration.file.empty()) {
        return {};
    }
    auto file = declaration.file;
    if (declaration.inStandardLibrary) {
        const auto root = kex::standardLibraryRoot();
        if (!root) {
            return {};
        }
        file = (*root / file).lexically_normal().string();
    }
    return {internFilename(file), declaration.line, declaration.column};
}

auto incompatibleBuild(const KexiChunk& chunk, const std::string& label)
    -> std::optional<LoadError> {
    if (chunk.intrinsicAbiVersion != kex::kIntrinsicAbiVersion) {
        return LoadError{
            label + " uses private intrinsic ABI " + std::to_string(chunk.intrinsicAbiVersion) +
            ", but this toolchain "
            "requires ABI " +
            std::to_string(kex::kIntrinsicAbiVersion)};
    }
    if (chunk.backendRepresentationVersion != kex::kBeamRepresentationVersion) {
        return LoadError{
            label + " uses BEAM representation version " +
            std::to_string(chunk.backendRepresentationVersion) +
            ", but this toolchain requires version " +
            std::to_string(kex::kBeamRepresentationVersion)};
    }
    return std::nullopt;
}

auto typeNameStr(const KexiTypePtr& t) -> std::string {
    if (!t) {
        return "";
    }
    switch (t->kind) {
        case KexiType::Primitive: return t->name;
        case KexiType::Named: return t->name;
        case KexiType::List: return "List";
        case KexiType::Map: return "Map";
        case KexiType::Tuple: return "Tuple";
        default: return "";
    }
}

// Single-letter generic names in KexI signatures (`X`, `K`, `V`) map to
// sequential negative TypeVar ids (-1, -2, ...) in order of first appearance
// within one signature — the same convention the hand-written stdlib table
// uses, so diagnostics render them as A, B, ... and per-signature
// substitution keeps working.
using TypeVarMap = std::unordered_map<std::string, int>;

auto semanticType(const KexiTypePtr& type, TypeVarMap& vars) -> kex::semantic::TypePtr {
    using kex::semantic::Type;
    if (!type) {
        return Type::unknown();
    }
    auto convertAll = [&vars](const std::vector<KexiTypePtr>& types) {
        std::vector<kex::semantic::TypePtr> converted;
        for (const auto& item : types) {
            converted.push_back(semanticType(item, vars));
        }
        return converted;
    };
    switch (type->kind) {
        case KexiType::Primitive:
            // A `:macos`-shaped name is an atom LITERAL type: the leading colon is
            // how the metadata spells one, so a union of them reads back as
            // `:macos | :linux | ...` rather than `Atom | Atom | ...`.
            if (type->name.size() > 1 && type->name[0] == ':') {
                return Type::atom(type->name.substr(1));
            }
            // An Integer literal's digits: what a clause written `let ^(2)` takes.
            if (!type->name.empty() &&
                std::all_of(type->name.begin(), type->name.end(), [](unsigned char c) {
                    return std::isdigit(c) != 0;
                })) {
                return Type::integerLiteral(type->name);
            }
            // The checker's own table, so `Int` reads back as the Integer it was
            // checked as (this reader once made it Int64).
            if (auto builtin = kex::semantic::signatureBuiltinType(type->name)) {
                return builtin;
            }
            return Type::named(type->name);
        case KexiType::Named:
            if (!type->variant.empty()) {
                return Type::variantOf(type->name, type->variant);
            }
            if (type->typeArgs.empty() && type->name.size() == 1 && type->name[0] >= 'A' &&
                type->name[0] <= 'Z') {
                auto [it, _] = vars.try_emplace(type->name, -static_cast<int>(vars.size() + 1));
                return Type::genericLetter(it->second);
            }
            // Prelude make targets name these compound types (`make Map<K, V>`,
            // `make Optional<X>`); values of them carry the compound semantic
            // types, so normalize or receiver matching never succeeds.
            if (type->name == "Optional" && type->typeArgs.size() == 1) {
                return Type::optional(semanticType(type->typeArgs[0], vars));
            }
            if (type->name == kex::names::kMapType && type->typeArgs.size() == 2) {
                auto key = semanticType(type->typeArgs[0], vars);
                return Type::map(std::move(key), semanticType(type->typeArgs[1], vars));
            }
            if (type->name == kex::names::kListType && type->typeArgs.size() == 1) {
                return Type::list(semanticType(type->typeArgs[0], vars));
            }
            if (type->name == kex::names::kListType && type->typeArgs.empty()) {
                return Type::list(Type::unknown());
            }
            // `Block<R>`, or `Block<A, R>` for a block handed an `A`: the result
            // is the last argument, as it is written.
            if (type->name == "Block" && !type->typeArgs.empty()) {
                std::vector<semantic::TypePtr> params;
                for (size_t i = 0; i + 1 < type->typeArgs.size(); ++i) {
                    params.push_back(semanticType(type->typeArgs[i], vars));
                }
                return Type::func(
                    std::move(params), semanticType(type->typeArgs.back(), vars), true);
            }
            // `Any` is the source spelling of "no constraint" — every other path
            // that reads a type annotation resolves it to Unknown. Carried
            // through as a named type instead, `JSON.parse`'s `Result<Any, Error>`
            // yielded an `Any` payload that matched nothing: `config.try["k"]`
            // was rejected because `Any` is not `[A]`.
            if (type->name == "Any" && type->typeArgs.empty()) {
                return Type::unknown();
            }
            return Type::named(type->name, convertAll(type->typeArgs));
        case KexiType::Func: {
            // Each read in order, left to right as the type is written: a letter's
            // id is the order it is first read in, and the order a call's
            // arguments are evaluated in is the compiler's choice (GCC's and
            // Clang's differ), which named `B` `C` on Linux.
            auto params = convertAll(type->typeArgs);
            auto func = Type::func(std::move(params), semanticType(type->result, vars));
            std::get<kex::semantic::FuncType>(func->kind).foul = type->foul;
            return func;
        }
        case KexiType::Tuple: return Type::tuple(convertAll(type->typeArgs));
        case KexiType::List:
            return Type::list(
                type->typeArgs.empty() ? Type::unknown() : semanticType(type->typeArgs[0], vars));
        case KexiType::Map: {
            auto key =
                type->typeArgs.size() > 0 ? semanticType(type->typeArgs[0], vars) : Type::unknown();
            return Type::map(
                std::move(key), type->typeArgs.size() > 1 ? semanticType(type->typeArgs[1], vars)
                                                          : Type::unknown());
        }
        case KexiType::Optional:
            return Type::optional(
                type->typeArgs.empty() ? Type::unknown() : semanticType(type->typeArgs[0], vars));
        case KexiType::Union:
            return std::make_shared<kex::semantic::Type>(
                kex::semantic::Type{kex::semantic::UnionType{convertAll(type->typeArgs)}});
        case KexiType::Intersection: return Type::intersection(convertAll(type->typeArgs));
        case KexiType::Record: {
            std::vector<std::pair<std::string, kex::semantic::TypePtr>> fields;
            for (size_t i = 0; i < type->typeArgs.size(); i++) {
                fields.emplace_back(
                    i < type->fieldNames.size() ? type->fieldNames[i] : "",
                    semanticType(type->typeArgs[i], vars));
            }
            return Type::record(std::move(fields));
        }
        case KexiType::Constrained: {
            int genericId = 0;
            // A letter, or `_`: a trait's receiver, named so no written letter
            // is taken for it.
            if (type->name == "_" ||
                (type->name.size() == 1 && type->name[0] >= 'A' && type->name[0] <= 'Z')) {
                auto [it, _] = vars.try_emplace(type->name, -static_cast<int>(vars.size() + 1));
                genericId = it->second;
            }
            return Type::constrained(type->name, type->traitName, genericId);
        }
        case KexiType::Never: return Type::never();
        case KexiType::Unknown: return Type::unknown();
        case KexiType::Any: return Type::any();
        case KexiType::App: {
            auto head = semanticType(type->result, vars);
            return Type::app(std::move(head), convertAll(type->typeArgs));
        }
    }
    return Type::unknown();
}

// An interface writes a tied `Number` (decision 4) as the `Number` it was
// written as, so it is tied again here, by the rule the checker used: the
// signature was checked against the tie where it was compiled.
auto tieImportedTraitResult(kex::semantic::Signature& signature) -> void {
    kex::semantic::tieTraitResult(
        signature, [](const kex::semantic::TypePtr& type) { return type; },
        [](const kex::semantic::Type*) { return true; });
}

auto importedFunction(
    const KexiExport& exported, const std::string& backendModule, const std::string& sourceModule)
    -> kex::semantic::ImportedFunction {
    kex::semantic::ImportedFunction result;
    result.sourceName = exported.name;
    result.backendFunction = exported.beamFunction;
    result.backendModule = backendModule;
    result.backendArity = exported.beamArity;
    result.sourceModule = sourceModule;
    result.paramNames = exported.paramNames;
    result.defaultSources = exported.defaultSources;
    TypeVarMap vars;
    std::vector<kex::semantic::TypePtr> params;
    for (const auto& param : exported.paramTypes) {
        params.push_back(semanticType(param, vars));
    }
    result.signature = {
        exported.name, std::move(params), semanticType(exported.returnType, vars), exported.isFoul};
    tieImportedTraitResult(result.signature);
    result.signature.paramNames = exported.paramNames;
    result.signature.requiredCapabilities = exported.requiredCapabilities;
    result.signature.reachedIntrinsics = exported.reachedIntrinsics;
    result.signature.declaredAt = declaredAt(exported.declaration);
    result.signature.typeParameters = exported.typeParameters;
    result.signature.overloadFunction = exported.overloadFunction;
    if (exported.defaultedParams > 0) {
        result.signature.requiredParams = result.signature.params.size() - exported.defaultedParams;
    }
    return result;
}

// Modules' type exports by source module.
using ModuleTypes = std::map<std::string, const std::vector<KexiTypeExport>*>;

// Whether `type`, written in `module`, names an alias there or in a module
// enclosing it (`FilePath` in FS.Path is FS's): a type export with neither
// constructors nor a distinct identity of its own (`type FilePath = String`);
// an opaque type (`type Date`, backed by Unknown) is nominal.
auto namesAlias(const KexiTypePtr& type, std::string module, const ModuleTypes& types) -> bool {
    if (!type || type->kind != KexiType::Named) {
        return false;
    }
    for (;;) {
        if (const auto found = types.find(module); found != types.end()) {
            for (const auto& exported : *found->second) {
                if (exported.name == type->name) {
                    return !exported.isDistinct && exported.constructors.empty() &&
                           exported.backingType && exported.backingType->kind != KexiType::Unknown;
                }
            }
        }
        const auto dot = module.rfind('.');
        if (dot == std::string::npos) {
            return false;
        }
        module.resize(dot);
    }
}

auto importedReceiverFunction(
    const KexiReceiverFunction& receiver,
    const std::string& backendModule,
    const std::string& sourceModule,
    const ModuleTypes& types = {}) -> kex::semantic::ImportedFunction {
    kex::semantic::ImportedFunction result;
    result.sourceName = receiver.name;
    result.backendFunction = receiver.beamFunction;
    // `name/Head` is the BEAM spelling of the function's implementation for
    // `Head`; the interface keeps only which type that is.
    if (const auto prefix = receiver.name + "/"; receiver.implementation.starts_with(prefix)) {
        result.implementationHead = receiver.implementation.substr(prefix.size());
    }
    for (const auto& copy : receiver.defaultImplementations) {
        if (const auto prefix = receiver.name + "/"; copy.starts_with(prefix)) {
            result.defaultHeads.push_back(copy.substr(prefix.size()));
        }
    }
    result.foreignTarget = receiver.foreignTarget;
    result.privateSlot = receiver.privateSlot;
    result.backendModule = backendModule;
    result.backendArity = receiver.beamArity;
    // Declared by an opt-in module the chunk was flattened over: that
    // module's, behind its `using`, not the automatically imported chunk's.
    result.sourceModule =
        receiver.declaringModule.empty() ? sourceModule : receiver.declaringModule;
    result.paramNames = receiver.paramNames;
    result.defaultSources = receiver.defaultSources;
    result.isReceiverFunction = !receiver.moduleFunction;
    TypeVarMap vars;
    auto receiverSemType = semanticType(receiver.receiverType, vars);
    // A builtin structure (`List`, which the stdlib also declares as an
    // alias) reads back as itself; only a bare alias name stays nominal.
    result.aliasReceiver =
        std::holds_alternative<kex::semantic::NamedType>(receiverSemType->kind) &&
        namesAlias(receiver.receiverType, sourceModule, types);
    std::vector<kex::semantic::TypePtr> params = {
        std::move(receiverSemType),
    };
    for (const auto& param : receiver.paramTypes) {
        params.push_back(semanticType(param, vars));
    }
    result.signature = {
        receiver.name, std::move(params), semanticType(receiver.returnType, vars), receiver.isFoul};
    tieImportedTraitResult(result.signature);
    result.signature.paramNames = receiver.paramNames;
    result.signature.requiredCapabilities = receiver.requiredCapabilities;
    result.signature.reachedIntrinsics = receiver.reachedIntrinsics;
    result.signature.declaredAt = declaredAt(receiver.declaration);
    result.signature.receiverBounds = receiver.receiverBounds;
    result.signature.overloadFunction = receiver.overloadFunction;
    if (receiver.defaultedParams > 0) {
        result.signature.requiredParams = result.signature.params.size() - receiver.defaultedParams;
    }
    return result;
}

auto importedTrait(const KexiTraitDef& trait, const KexiTypeInterface& interface)
    -> kex::semantic::TraitDef {
    kex::semantic::TraitDef result;
    result.name = trait.name;
    result.defaultBodies = trait.defaultBodies;
    result.paramKinds = trait.paramKinds;
    result.requiredTraits = trait.requiredTraits;
    // Every overload the trait received under a required name: a capability
    // can require `take(text: String)` beside `take(count: Integer)`, and
    // keeping the first alone held the Integer implementation to the String
    // one (kexhq/kex#623).
    std::unordered_set<std::string> requiredNames;
    for (const auto& required : trait.requirements) {
        if (!requiredNames.insert(required.name).second) {
            continue;
        }
        bool found = false;
        for (const auto& receiverFunction : interface.receiverFunctions) {
            if (receiverFunction.name != required.name || !receiverFunction.receiverType ||
                receiverFunction.receiverType->kind != KexiType::Constrained ||
                receiverFunction.receiverType->traitName != trait.name) {
                continue;
            }
            found = true;
            auto imported = importedReceiverFunction(receiverFunction, {}, {});
            auto params = std::move(imported.signature.params);
            if (!params.empty()) {
                params.erase(params.begin());
            }
            auto requiredResult = imported.signature.result;
            // Under `trait Functor<F<_>>` an `F<A>` reads back as a type named
            // F: it is the trait's parameter applied (§8.2), one variable per
            // letter across the signature.
            if (!trait.paramKinds.empty()) {
                std::unordered_map<std::string, kex::semantic::TypePtr> heads;
                int next = -1000;
                std::function<kex::semantic::TypePtr(const kex::semantic::TypePtr&)> applied =
                    [&](const kex::semantic::TypePtr& type) -> kex::semantic::TypePtr {
                    auto rebuilt = kex::semantic::mapTypeChildren(type, applied);
                    const auto* named =
                        rebuilt ? std::get_if<kex::semantic::NamedType>(&rebuilt->kind) : nullptr;
                    if (!named || named->name.size() != 1 || named->typeArgs.empty() ||
                        !kex::startsUppercase(named->name)) {
                        return rebuilt;
                    }
                    auto head = heads.find(named->name);
                    if (head == heads.end()) {
                        head =
                            heads.emplace(named->name, kex::semantic::Type::genericLetter(next--))
                                .first;
                    }
                    return kex::semantic::Type::app(head->second, named->typeArgs);
                };
                for (auto& param : params) {
                    param = applied(param);
                }
                requiredResult = applied(requiredResult);
            }
            result.requiredFunctions.push_back(
                kex::semantic::Signature{
                    required.name, std::move(params), requiredResult, required.isFoul});
        }
        if (!found) {
            result.requiredFunctions.push_back(
                kex::semantic::Signature{
                    required.name, {}, kex::semantic::Type::unknown(), required.isFoul});
        }
    }
    // The functions the trait defines a body for are in the interface too,
    // received by the trait itself. Without them a prebuilt trait had no
    // defaults at all: `Comparable`'s `<`, declared in comparable.kex, was
    // unknown to the checker, which then had to know it by name instead.
    for (const auto& receiverFunction : interface.receiverFunctions) {
        if (!receiverFunction.receiverType ||
            receiverFunction.receiverType->kind != KexiType::Constrained ||
            receiverFunction.receiverType->traitName != trait.name) {
            continue;
        }
        if (receiverFunction.isFoul) {
            result.foulDefaults.push_back(receiverFunction.name);
        }
        const bool required = std::any_of(
            trait.requirements.begin(), trait.requirements.end(),
            [&](const KexiTraitRequirement& r) { return r.name == receiverFunction.name; });
        if (!required && std::find(
                             result.defaultFunctions.begin(), result.defaultFunctions.end(),
                             receiverFunction.name) == result.defaultFunctions.end()) {
            result.defaultFunctions.push_back(receiverFunction.name);
        }
    }
    return result;
}

} // namespace

auto KexiRegistry::loadUnit(const std::string& beamPath) -> std::vector<LoadError> {
    namespace fs = std::filesystem;
    std::vector<LoadError> errors;

    if (!fs::exists(beamPath)) {
        errors.push_back({"file not found: " + beamPath});
        return errors;
    }

    BeamFile bf;
    try {
        bf = readBeamFile(beamPath);
    } catch (const std::exception& e) {
        errors.push_back({"cannot read BEAM file: " + std::string(e.what())});
        return errors;
    }

    auto* kexiChk = bf.findChunk(KEXI_CHUNK_ID);
    if (!kexiChk) {
        errors.push_back({"no KexI chunk found — recompile with current kex"});
        return errors;
    }

    KexiChunk entryChunk;
    try {
        entryChunk = deserializeKexi(kexiChk->data);
    } catch (const std::exception& e) {
        errors.push_back({"corrupt KexI chunk: " + std::string(e.what())});
        return errors;
    }

    if (computeArtifactHash(bf) != entryChunk.artifactHash) {
        errors.push_back({"entry implementation digest mismatch — rebuild the compiled unit"});
        return errors;
    }
    if (auto error = incompatibleBuild(entryChunk, "entry artifact")) {
        errors.push_back(std::move(*error));
        return errors;
    }

    if (entryChunk.metadata.role == KexiModuleRole::Companion) {
        errors.push_back(
            {"this is a companion module of '" + entryChunk.metadata.entryBackPointer +
             "'; load the entry module instead"});
        return errors;
    }

    LoadedUnit unit;
    unit.entryBeamAtom = entryChunk.metadata.moduleAtom;
    unit.entryPath = beamPath;
    // A program's entry (`kex_main`, the file with `main`) is no module.
    const bool program = entryChunk.metadata.sourceModule.empty();

    auto entryDir = fs::path(beamPath).parent_path();

    // Validate and load companions
    for (const auto& comp : entryChunk.metadata.companions) {
        auto compPath = (entryDir / comp.relativePath).string();

        if (comp.relativePath.find("..") != std::string::npos ||
            fs::path(comp.relativePath).is_absolute()) {
            errors.push_back({"companion path escapes entry directory: " + comp.relativePath});
            return errors;
        }

        if (!fs::exists(compPath)) {
            errors.push_back({"companion not found: " + comp.relativePath});
            return errors;
        }

        BeamFile compBf;
        try {
            compBf = readBeamFile(compPath);
        } catch (const std::exception& e) {
            errors.push_back({"cannot read companion " + comp.beamAtom + ": " + e.what()});
            return errors;
        }

        auto* compKexiChk = compBf.findChunk(KEXI_CHUNK_ID);
        if (!compKexiChk) {
            errors.push_back(
                {"companion " + comp.beamAtom + " has no KexI chunk — recompile with current kex"});
            return errors;
        }

        KexiChunk compChunk;
        try {
            compChunk = deserializeKexi(compKexiChk->data);
        } catch (const std::exception& e) {
            errors.push_back(
                {"companion " + comp.beamAtom + " has corrupt KexI chunk: " + e.what()});
            return errors;
        }

        if (computeArtifactHash(compBf) != compChunk.artifactHash) {
            errors.push_back(
                {"companion '" + comp.beamAtom +
                 "' implementation digest mismatch — rebuild the compiled unit"});
            return errors;
        }
        if (auto error = incompatibleBuild(compChunk, "companion '" + comp.beamAtom + "'")) {
            errors.push_back(std::move(*error));
            return errors;
        }

        if (compChunk.metadata.moduleAtom != comp.beamAtom) {
            errors.push_back(
                {"companion identity mismatch: expected '" + comp.beamAtom + "' but found '" +
                 compChunk.metadata.moduleAtom + "'"});
            return errors;
        }

        if (compChunk.metadata.unitId != entryChunk.metadata.unitId ||
            compChunk.metadata.entryBackPointer != entryChunk.metadata.moduleAtom) {
            errors.push_back(
                {"companion ownership mismatch: '" + comp.beamAtom + "' does not belong to unit '" +
                 entryChunk.metadata.unitId + "'"});
            return errors;
        }

        if (!compChunk.metadata.package.id.empty()) {
            errors.push_back(
                {"companion '" + comp.beamAtom +
                 "' carries package policy; only an entry module may declare it"});
            return errors;
        }

        if (compChunk.metadata.sourceModule.empty() && program) {
            // A file's own top level, which only the program's `main`
            // reaches: there is no name to call it by, so it is no part of
            // the interface. Its code loads from the program's directory as
            // a call needs it.
            continue;
        }
        if (compChunk.metadata.sourceModule.empty()) {
            errors.push_back({"companion '" + comp.beamAtom + "' has no source module identity"});
            return errors;
        }

        if (compChunk.interfaceHash != comp.expectedHash) {
            errors.push_back(
                {"companion '" + comp.beamAtom +
                 "' was recompiled independently — recompile the entry module"});
            return errors;
        }

        LoadedModule mod;
        mod.beamAtom = comp.beamAtom;
        mod.beamPath = compPath;
        mod.chunk = std::move(compChunk);
        unit.modules.push_back(std::move(mod));
    }

    // Add entry module last (companions first in the modules list for
    // load-order: companions should be loaded before the entry)
    LoadedModule entryMod;
    entryMod.beamAtom = entryChunk.metadata.moduleAtom;
    entryMod.beamPath = beamPath;
    entryMod.chunk = std::move(entryChunk);
    unit.modules.push_back(std::move(entryMod));

    auto key = unit.entryBeamAtom;
    auto package = unit.modules.back().chunk.metadata.package;

    // Make the complete candidate unit visible to package validation. Preserve
    // the previous unit until its replacement and embedded policy both pass.
    std::optional<LoadedUnit> previous;
    if (auto existing = m_units.find(key); existing != m_units.end()) {
        previous.emplace(std::move(existing->second));
        m_units.erase(existing);
    }
    m_units.emplace(key, std::move(unit));

    if (!package.id.empty()) {
        auto packageErrors = declarePackage(package);
        if (!packageErrors.empty()) {
            m_units.erase(key);
            if (previous) {
                m_units.emplace(key, std::move(*previous));
            }
            return packageErrors;
        }
    }

    m_lastLoaded = key;

    return errors;
}

auto KexiRegistry::isLoaded(const std::string& entryAtom) const -> bool {
    return m_units.count(entryAtom) > 0;
}

auto KexiRegistry::allLoadedModules() const -> std::vector<const LoadedModule*> {
    std::vector<const LoadedModule*> result;
    for (const auto& [_, unit] : m_units) {
        for (const auto& mod : unit.modules) {
            result.push_back(&mod);
        }
    }
    return result;
}

auto KexiRegistry::declarePackage(const kex::module::PackageMetadata& package)
    -> std::vector<LoadError> {
    std::vector<kex::module::PackageModuleIdentity> available;
    for (const auto& [_, unit] : m_units) {
        for (const auto& mod : unit.modules) {
            available.push_back({mod.chunk.metadata.unitId, mod.chunk.metadata.sourceModule});
        }
    }

    auto validation = kex::module::validatePackageMetadata(package, available);
    std::vector<LoadError> errors;
    for (auto& error : validation) {
        errors.push_back({std::move(error.message)});
    }
    for (const auto& [existingId, existing] : m_packages) {
        if (existingId == package.id) {
            continue;
        }
        std::unordered_set<std::string> existingUnits(
            existing.unitIds.begin(), existing.unitIds.end());
        for (const auto& unitId : package.unitIds) {
            if (existingUnits.count(unitId)) {
                errors.push_back(
                    {"compiled unit '" + unitId + "' is already owned by package '" + existingId +
                     "'"});
            }
        }
    }
    if (errors.empty()) {
        m_packages[package.id] = package;
    }
    return errors;
}

auto KexiRegistry::automaticImportModules() const -> std::vector<const LoadedModule*> {
    std::vector<const LoadedModule*> result;
    std::unordered_set<const LoadedModule*> seen;
    for (const auto& [_, package] : m_packages) {
        std::unordered_set<std::string> units(package.unitIds.begin(), package.unitIds.end());
        std::unordered_set<std::string> imports(
            package.automaticImports.begin(), package.automaticImports.end());
        for (const auto& [__, unit] : m_units) {
            for (const auto& mod : unit.modules) {
                if (units.count(mod.chunk.metadata.unitId) &&
                    imports.count(mod.chunk.metadata.sourceModule) && seen.insert(&mod).second) {
                    result.push_back(&mod);
                }
            }
        }
    }
    return result;
}

auto KexiRegistry::findReceiverFunctions(
    const std::string& functionName, const std::string& receiverTypeName) const
    -> std::vector<std::pair<std::string, const KexiReceiverFunction*>> {
    std::vector<std::pair<std::string, const KexiReceiverFunction*>> results;
    for (const auto& [_, package] : m_packages) {
        std::unordered_set<std::string> units(package.unitIds.begin(), package.unitIds.end());
        std::unordered_set<std::string> providers(
            package.receiverProviders.begin(), package.receiverProviders.end());
        for (const auto& [__, unit] : m_units) {
            for (const auto& mod : unit.modules) {
                if (!units.count(mod.chunk.metadata.unitId) ||
                    !providers.count(mod.chunk.metadata.sourceModule)) {
                    continue;
                }
                for (const auto& receiverFunction : mod.chunk.typeInterface.receiverFunctions) {
                    if (receiverFunction.name == functionName &&
                        typeNameStr(receiverFunction.receiverType) == receiverTypeName) {
                        results.emplace_back(mod.beamAtom, &receiverFunction);
                    }
                }
            }
        }
    }
    return results;
}

auto KexiRegistry::getUnit(const std::string& entryAtom) const -> const LoadedUnit* {
    auto it = m_units.find(entryAtom);
    return it != m_units.end() ? &it->second : nullptr;
}

auto KexiRegistry::registerUnit(LoadedUnit unit) -> void {
    m_lastLoaded = unit.entryBeamAtom;
    m_units[unit.entryBeamAtom] = std::move(unit);
}

void KexiRegistry::unloadUnit(const std::string& entryAtom) {
    auto it = m_units.find(entryAtom);
    if (it == m_units.end()) {
        return;
    }
    std::unordered_set<std::string> removedIds;
    for (const auto& mod : it->second.modules) {
        removedIds.insert(mod.chunk.metadata.unitId);
    }
    m_units.erase(it);
    for (auto package = m_packages.begin(); package != m_packages.end();) {
        bool referencesRemoved = false;
        for (const auto& unitId : package->second.unitIds) {
            if (removedIds.count(unitId)) {
                referencesRemoved = true;
                break;
            }
        }
        if (referencesRemoved) {
            package = m_packages.erase(package);
        } else {
            ++package;
        }
    }
}

auto KexiRegistry::buildExternalModules() const -> kex::ir::ExternalModules {
    kex::ir::ExternalModules ext;
    for (const auto& [_, unit] : m_units) {
        for (const auto& mod : unit.modules) {
            for (const auto& trait : mod.chunk.metadata.traitDefs) {
                auto& requirements = ext.traitFunctions[trait.name];
                for (const auto& required : trait.requirements) {
                    int arity = 1;
                    for (const auto& candidate : mod.chunk.typeInterface.receiverFunctions) {
                        if (candidate.name == required.name && candidate.receiverType &&
                            candidate.receiverType->kind == KexiType::Constrained &&
                            candidate.receiverType->traitName == trait.name) {
                            arity = candidate.beamArity;
                            break;
                        }
                    }
                    requirements.push_back({required.name, arity});
                }
            }
        }
    }
    for (const auto& [_, unit] : m_units) {
        for (const auto& mod : unit.modules) {
            const auto& shortName = mod.chunk.metadata.sourceModule;
            if (shortName.empty()) {
                continue;
            }

            ext.nameToAtom[shortName] = mod.beamAtom;
            if (mod.chunk.metadata.isCapability) {
                ext.capabilityModules.insert(shortName);
            }
            for (const auto& member : mod.chunk.metadata.capabilityMembers) {
                ext.capabilityMembers[shortName].insert(member);
            }

            for (const auto& receiverFunction : mod.chunk.typeInterface.receiverFunctions) {
                if (!receiverFunction.isSlot || !receiverFunction.receiverType) {
                    continue;
                }
                const auto type = typeNameStr(receiverFunction.receiverType);
                if (type.empty()) {
                    continue;
                }
                auto& serving = ext.servingSlots[type];
                serving.first = mod.beamAtom;
                if (std::find(
                        serving.second.begin(), serving.second.end(), receiverFunction.name) ==
                    serving.second.end()) {
                    serving.second.push_back(receiverFunction.name);
                }
            }

            for (const auto& exp : mod.chunk.typeInterface.exports) {
                auto qualKey = shortName + "." + exp.name;
                ext.exportToBeamFn[qualKey] = exp.beamFunction;
                ext.exportArity[qualKey] = exp.beamArity;
                // Per OVERLOAD, arity included: `ENV.get` is both `get(key)`
                // and `get(key, default)`, and `exportArity` keeps only one of
                // them. Recording just the name made the consumer thread a
                // capability context into whichever arity it happened to hold
                // and skip the other (kexhq/kex#143).
                if (exp.isFoul) {
                    ext.foulExports.insert(qualKey + "/" + std::to_string(exp.beamArity));
                }
                if (!exp.paramNames.empty()) {
                    ext.exportParamNames[qualKey] = exp.paramNames;
                }
                if (!exp.defaultSources.empty()) {
                    ext.exportDefaults[qualKey] = exp.defaultSources;
                }
            }
        }
    }

    for (const auto& [_, package] : m_packages) {
        std::unordered_set<std::string> units(package.unitIds.begin(), package.unitIds.end());
        std::unordered_set<std::string> providers(
            package.receiverProviders.begin(), package.receiverProviders.end());
        for (const auto& [__, unit] : m_units) {
            for (const auto& mod : unit.modules) {
                if (!units.count(mod.chunk.metadata.unitId) ||
                    !providers.count(mod.chunk.metadata.sourceModule)) {
                    continue;
                }
                for (const auto& receiverFn : mod.chunk.typeInterface.receiverFunctions) {
                    if (receiverFn.typeOnly) {
                        continue;
                    }
                    auto& vec = ext.receiverFunctions[receiverFn.name];
                    bool duplicate = false;
                    // Overloads that name their parameters differently stay
                    // apart: a labelled call is placed by the names, and the
                    // prelude's `to(String, in: TimeUnit)` shares its BEAM
                    // function and arity with `to(String, decimals: Integer)`.
                    // So do overloads for different receivers behind one
                    // dispatcher: lowering guards each receiver type, and
                    // keeping only the first routed the rest to the fallback
                    // (a `TextColumn == x` answered `false` by numeric
                    // equality). Appended after the first, so a positional
                    // lookup still finds what it did.
                    const auto receiverType = typeNameStr(receiverFn.receiverType);
                    for (const auto& existing : vec) {
                        if (existing.moduleAtom == mod.beamAtom &&
                            existing.beamFunction == receiverFn.beamFunction &&
                            existing.beamArity == receiverFn.beamArity &&
                            existing.paramNames == receiverFn.paramNames &&
                            existing.receiverType == receiverType) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (!duplicate) {
                        vec.push_back(
                            {mod.beamAtom, receiverFn.beamFunction, receiverFn.beamArity,
                             receiverFn.paramNames, receiverType, receiverFn.isFoul, false,
                             receiverFn.foreignTarget});
                    }
                }
            }
        }
    }
    return ext;
}

auto KexiRegistry::buildSemanticInterfaces() const -> kex::semantic::ImportedInterfaces {
    kex::semantic::ImportedInterfaces interfaces;
    std::unordered_set<std::string> automaticModules;
    for (const auto& [_, package] : m_packages) {
        automaticModules.insert(package.automaticImports.begin(), package.automaticImports.end());
    }

    for (const auto& [_, unit] : m_units) {
        for (const auto& module : unit.modules) {
            const auto& sourceModule = module.chunk.metadata.sourceModule;
            if (sourceModule.empty()) {
                continue;
            }
            auto& imported = interfaces.modules[sourceModule];
            imported.sourceModule = sourceModule;
            imported.backendModule = module.beamAtom;
            imported.automaticImport = automaticModules.count(sourceModule) > 0;
            imported.isCapability = module.chunk.metadata.isCapability;
            imported.capabilityMembers = module.chunk.metadata.capabilityMembers;
            imported.unit = module.chunk.metadata.unitId;
            for (const auto& exported : module.chunk.typeInterface.exports) {
                imported.exports[exported.name].push_back(
                    importedFunction(exported, module.beamAtom, sourceModule));
            }
            // A module's own ADT constructors are reached through it too
            // (`Shapes.Circle(3)`), as the source-derived interfaces have
            // them; a build unit's chunk does not list them as exports.
            for (const auto& adt : module.chunk.metadata.adts) {
                if (!adt.name.starts_with(sourceModule + ".") ||
                    adt.name.find('.', sourceModule.size() + 1) != std::string::npos) {
                    continue;
                }
                for (const auto& ctor : adt.constructors) {
                    if (imported.exports.count(ctor.name)) {
                        continue;
                    }
                    kex::semantic::ImportedFunction function;
                    function.sourceName = ctor.name;
                    function.sourceModule = sourceModule;
                    function.isConstructor = true;
                    function.constructorOwner = adt.name;
                    function.signature.name = ctor.name;
                    // A nullary one is its own singleton (`Shapes.Dot`); one
                    // with a payload builds its type (`Harmat.Schema.Text(id)`
                    // is a `Harmat.Schema.Value`), or a list of them was a
                    // list of `Text`.
                    std::vector<kex::semantic::TypePtr> typeArgs;
                    for (size_t i = 0; i < adt.typeParams.size(); ++i) {
                        typeArgs.push_back(
                            kex::semantic::Type::genericLetter(-(static_cast<int>(i) + 1)));
                    }
                    function.signature.result =
                        ctor.arity == 0 ? kex::semantic::Type::named(ctor.name)
                                        : kex::semantic::Type::named(adt.name, std::move(typeArgs));
                    for (int i = 0; i < ctor.arity; ++i) {
                        const int slot = i < static_cast<int>(ctor.typeParamSlots.size())
                                             ? ctor.typeParamSlots[i]
                                             : -1;
                        // A payload that is no type parameter has the type it was
                        // declared with (`Assign(String, Expression)`).
                        TypeVarMap payloadVars;
                        for (std::size_t p = 0; p < adt.typeParams.size(); ++p) {
                            payloadVars.emplace(adt.typeParams[p], -(static_cast<int>(p) + 1));
                        }
                        const auto declared =
                            i < static_cast<int>(ctor.payloadTypes.size()) && ctor.payloadTypes[i]
                                ? semanticType(ctor.payloadTypes[i], payloadVars)
                                : kex::semantic::Type::unknown();
                        function.signature.params.push_back(
                            slot >= 0 ? kex::semantic::Type::genericLetter(-(slot + 1)) : declared);
                    }
                    function.backendModule = module.beamAtom;
                    function.backendFunction = ctor.name;
                    function.backendArity = ctor.arity;
                    imported.exports[ctor.name].push_back(std::move(function));
                }
            }
            for (const auto& trait : module.chunk.metadata.traitDefs) {
                interfaces.traits.push_back(importedTrait(trait, module.chunk.typeInterface));
            }
        }
    }

    // Every module's types: a receiver's alias can be another module's
    // (`FS.Path.join` over `FS`'s `FilePath`).
    ModuleTypes allTypes;
    for (const auto& [_, unit] : m_units) {
        for (const auto& module : unit.modules) {
            allTypes.emplace(module.chunk.metadata.sourceModule, &module.chunk.typeInterface.types);
        }
    }
    for (const auto& [_, package] : m_packages) {
        std::unordered_set<std::string> units(package.unitIds.begin(), package.unitIds.end());
        std::unordered_set<std::string> providers(
            package.receiverProviders.begin(), package.receiverProviders.end());
        for (const auto& [__, unit] : m_units) {
            for (const auto& module : unit.modules) {
                if (!units.count(module.chunk.metadata.unitId) ||
                    !providers.count(module.chunk.metadata.sourceModule)) {
                    continue;
                }
                for (const auto& receiver : module.chunk.typeInterface.receiverFunctions) {
                    // A declared-only function on a type (`find :> (K -> V -> Bool) ->
                    // (K, V)?` in `make Map<K, V>`, whose body is Enumerable's default)
                    // is part of that type's contract: without it a program typed
                    // `m.find` by the trait default alone, and left it Unknown. One
                    // on a trait is that trait's requirement (`showValue :> String`
                    // in `trait Showable`), which the trait carries (importedTrait);
                    // as a function too it stood beside the prelude's
                    // `showValue(value: Showable)` and made every call ambiguous.
                    // Lowering skips both (buildExternalModules): no body here.
                    if (receiver.typeOnly && receiver.receiverType &&
                        receiver.receiverType->kind == KexiType::Constrained) {
                        continue;
                    }
                    auto function = importedReceiverFunction(
                        receiver, module.beamAtom, module.chunk.metadata.sourceModule, allTypes);
                    // A slot is called on the running server as well, as
                    // the checker's own `remoteSlotSignature` has it.
                    if (receiver.isSlot && !function.signature.params.empty()) {
                        auto remote = function;
                        auto& signature = remote.signature;
                        signature.params.front() =
                            kex::semantic::Type::named("Server", {signature.params.front()});
                        // A slot whose sender waits answers `T or! MessageError`,
                        // `T` being what it answers (`Reply<T>`'s `T`); an
                        // `async slot` returns at once.
                        const auto* reply =
                            std::get_if<kex::semantic::NamedType>(&signature.result->kind);
                        const auto answer =
                            reply && reply->name == "Reply" && reply->typeArgs.size() == 1
                                ? reply->typeArgs.front()
                                : signature.result;
                        // A slot that can refuse: one level, `T or! SlotError<E>`.
                        const auto* refusable =
                            std::get_if<kex::semantic::NamedType>(&answer->kind);
                        const bool refuses = refusable &&
                                             refusable->name == kex::names::kResultType &&
                                             refusable->typeArgs.size() == 2;
                        if (receiver.asyncSlot) {
                            signature.result = kex::semantic::Type::voidType();
                        } else if (refuses) {
                            signature.result = kex::semantic::Type::named(
                                kex::names::kResultType,
                                {refusable->typeArgs[0],
                                 kex::semantic::Type::named(
                                     kex::names::kSlotErrorType, {refusable->typeArgs[1]})});
                        } else {
                            signature.result = kex::semantic::Type::named(
                                "Result", {answer, kex::semantic::Type::named("MessageError")});
                        }
                        signature.isFoul = true;
                        remote.remoteSlot = true;
                        interfaces.receiverFunctions[receiver.name].push_back(std::move(remote));
                    }
                    interfaces.receiverFunctions[receiver.name].push_back(std::move(function));
                }
            }
        }
    }

    // Collect trait conformances and expand them to ADT constructors.
    // When `make Optional<X>, implement: Showable`, constructors
    // Just and None also satisfy Showable.
    std::unordered_map<std::string, std::vector<std::string>> adtConstructors;
    for (const auto& [_, unit] : m_units) {
        for (const auto& module : unit.modules) {
            for (const auto& adt : module.chunk.metadata.adts) {
                std::vector<std::string> ctors;
                std::unordered_map<std::string, int> arities;
                for (const auto& ctor : adt.constructors) {
                    adtConstructors[adt.name].push_back(ctor.name);
                    ctors.push_back(ctor.name);
                    arities[ctor.name] = ctor.arity;
                }
                interfaces.typeNames.insert(adt.name);
                kex::semantic::ImportedADT imported{adt.name, std::move(ctors), std::move(arities)};
                imported.module = adt.module;
                // What a generic constructor builds: `Just(1)` is an
                // `Integer?` only if `Just` is known to fill `X`.
                imported.typeParamCount = adt.typeParams.size();
                imported.typeParamNames = adt.typeParams;
                TypeVarMap payloadVars;
                for (std::size_t p = 0; p < adt.typeParams.size(); ++p) {
                    payloadVars.emplace(adt.typeParams[p], -(static_cast<int>(p) + 1));
                }
                for (const auto& ctor : adt.constructors) {
                    if (!ctor.typeParamSlots.empty()) {
                        imported.constructorTypeParamSlots[ctor.name] = ctor.typeParamSlots;
                    }
                    auto& payloads = imported.constructorParamTypes[ctor.name];
                    for (const auto& payload : ctor.payloadTypes) {
                        payloads.push_back(
                            payload ? semanticType(payload, payloadVars)
                                    : semantic::Type::unknown());
                    }
                }
                interfaces.adts.push_back(std::move(imported));
            }
        }
    }

    // A module can export a constructor of an ADT declared in another
    // module (a `let Hour = TimeUnit.Hour` re-export). Resolve against
    // all loaded ADTs, preserving the singleton refinement source interfaces
    // provide, rather than widening Hour to TimeUnit before overload lookup.
    for (auto& [_, module] : interfaces.modules) {
        for (auto& [name, functions] : module.exports) {
            for (auto& function : functions) {
                const auto* result =
                    std::get_if<kex::semantic::NamedType>(&function.signature.result->kind);
                if (!result) {
                    continue;
                }
                for (const auto& adt : interfaces.adts) {
                    if (result->name != adt.name) {
                        continue;
                    }
                    const auto constructor = adt.constructorArities.find(name);
                    if (constructor == adt.constructorArities.end()) {
                        continue;
                    }
                    function.isConstructor = true;
                    function.constructorOwner = adt.name;
                    if (constructor->second == 0 && adt.typeParamCount == 0) {
                        function.signature.result = kex::semantic::Type::named(name);
                    }
                    break;
                }
            }
        }
    }

    // `metadata.adts` only holds types that have constructors. The type
    // interface lists every declared type, so aliases such as
    // `type List<X> = [X]` are picked up here rather than being invisible.
    // Generic aliases are recorded too (their parameters bind in declared
    // order to the negative slots `substituteInterfaceGenerics` fills, as in
    // `TypeChecker::typeDefToType`); without them the compile path never
    // learns `List`/`Map` while the Run path (sources parsed) does, so a
    // static `List.first(x)` failed with "Unknown module `List`" on BEAM
    // only (risk #1). The signature expander below must not splice these:
    // a bare name carries no arguments to substitute.
    std::unordered_set<std::string> genericAliasNames;
    for (const auto& [_, unit] : m_units) {
        for (const auto& module : unit.modules) {
            for (const auto& te : module.chunk.typeInterface.types) {
                // Signatures spell a module's own type by its qualified name
                // (`Metro.WebRequest.Plug`), so it is known by that name too.
                std::vector<std::string> names = {te.name};
                if (!te.module.empty()) {
                    names.push_back(te.module + "." + te.name);
                }
                for (const auto& name : names) {
                    interfaces.typeNames.insert(name);
                    interfaces.typeArities[name] = te.genericParams.size();
                    if (te.isDistinct && te.backingType) {
                        TypeVarMap vars;
                        interfaces.distinctTypes[name] = {
                            te.genericParams, semanticType(te.backingType, vars)};
                    }
                }
                if (te.isDistinct || !te.backingType || !te.constructors.empty()) {
                    continue;
                }
                TypeVarMap vars;
                for (size_t i = 0; i < te.genericParams.size(); ++i) {
                    vars.try_emplace(te.genericParams[i], -static_cast<int>(i + 1));
                }
                auto body = semanticType(te.backingType, vars);
                // Artifacts written before alias bodies were recorded store an
                // Unknown placeholder; that is not an alias. An alias is
                // carried by its identity only, with the module that declares
                // it, so a module's alias is written bare only where a `using`
                // reaches it.
                if (body && !std::holds_alternative<semantic::UnknownType>(body->kind)) {
                    const auto identity = semantic::aliasIdentity(te.module, te.name);
                    interfaces.typeAliases.try_emplace(
                        identity, semantic::ImportedTypeAlias{te.module, te.name, body});
                    if (!te.genericParams.empty()) {
                        genericAliasNames.insert(identity);
                    }
                }
            }
        }
    }

    for (const auto& [_, unit] : m_units) {
        for (const auto& module : unit.modules) {
            for (const auto& record : module.chunk.metadata.records) {
                const auto qualified = record.identity.empty() ? record.name : record.identity;
                interfaces.recordArities[qualified] = record.fields.size();
                auto& fieldNames = interfaces.recordFieldNames[qualified];
                // The record's parameters are its slots in declared order (-1
                // for the first), whatever order its fields name them in.
                TypeVarMap recordVars;
                for (const auto& type : module.chunk.typeInterface.types) {
                    if ((type.module.empty() ? type.name : type.module + "." + type.name) ==
                        qualified) {
                        for (std::size_t i = 0; i < type.genericParams.size(); ++i) {
                            recordVars.emplace(type.genericParams[i], -static_cast<int>(i + 1));
                        }
                        break;
                    }
                }
                auto& fieldTypes = interfaces.recordFields[qualified];
                for (const auto& field : record.fields) {
                    fieldNames.insert(field.name);
                    fieldTypes[field.name] = semanticType(field.type, recordVars);
                }
                interfaces.typeNames.insert(record.name);
                interfaces.typeNames.insert(qualified);
            }
        }
    }

    for (const auto& [_, unit] : m_units) {
        for (const auto& module : unit.modules) {
            for (const auto& c : module.chunk.metadata.traitConformances) {
                interfaces.traitConformances.push_back(
                    {c.typeName, c.traitName, c.bounds, c.holes});
                if (auto it = adtConstructors.find(c.typeName); it != adtConstructors.end()) {
                    for (const auto& ctorName : it->second) {
                        interfaces.traitConformances.push_back({ctorName, c.traitName});
                    }
                }
            }
        }
    }

    // A signature spells an alias by name (`plug : Plug -> Plug`); the
    // source-derived interfaces give its body, so these do too. Left a name,
    // a block handed to `plug` was never read as a `Plug`. A module's own
    // alias spelled bare in its signatures is given its identity first.
    kex::semantic::qualifyModuleTypeIdentities(interfaces);
    // An alias that names itself (`type Value = Integer | [Value]`) stays
    // named: expanded here it is cut off eight levels down, and every
    // message about it spelled those levels out. The checker expands it
    // where it compares it, as it does an alias of its own program.
    std::unordered_set<std::string> recursiveAliases;
    for (const auto& [identity, alias] : interfaces.typeAliases) {
        bool selfNamed = false;
        std::function<semantic::TypePtr(const semantic::TypePtr&)> look =
            [&](const semantic::TypePtr& type) -> semantic::TypePtr {
            if (const auto* named = type ? std::get_if<semantic::NamedType>(&type->kind) : nullptr;
                named && named->name == identity) {
                selfNamed = true;
            }
            return type ? semantic::mapTypeChildren(type, look) : type;
        };
        look(alias.body);
        if (selfNamed) {
            recursiveAliases.insert(identity);
        }
    }
    std::function<semantic::TypePtr(const semantic::TypePtr&, int)> expand =
        [&](const semantic::TypePtr& type, int depth) -> semantic::TypePtr {
        if (!type || depth > 8) {
            return type;
        }
        if (const auto* named = std::get_if<semantic::NamedType>(&type->kind);
            named && recursiveAliases.count(named->name)) {
            return type;
        }
        if (const auto* named = std::get_if<semantic::NamedType>(&type->kind);
            named && named->typeArgs.empty() && !genericAliasNames.count(named->name)) {
            if (auto alias = interfaces.typeAliases.find(named->name);
                alias != interfaces.typeAliases.end()) {
                return expand(alias->second.body, depth + 1);
            }
        }
        return semantic::mapTypeChildren(
            type, [&](const semantic::TypePtr& inner) { return expand(inner, depth + 1); });
    };
    auto expandSignature = [&](semantic::Signature& signature) {
        for (auto& param : signature.params) {
            param = expand(param, 0);
        }
        signature.result = expand(signature.result, 0);
    };
    if (!interfaces.typeAliases.empty()) {
        // An alias body names other aliases too (`type Plug = Handler ->
        // Handler`, `type Handler = Context -> Reply`). Left names, a
        // signature written against the alias in an importing unit
        // (`marked : String -> Lib.Plug`) held `Lib.Handler` where every
        // imported signature, expanded below, holds its body, and the two
        // never matched.
        for (auto& [_, alias] : interfaces.typeAliases) {
            alias.body = expand(alias.body, 0);
        }
        for (auto& [_, module] : interfaces.modules) {
            for (auto& [__, functions] : module.exports) {
                for (auto& function : functions) {
                    expandSignature(function.signature);
                }
            }
        }
        for (auto& [_, functions] : interfaces.receiverFunctions) {
            for (auto& function : functions) {
                expandSignature(function.signature);
            }
        }
    }

    // And the types the spliced bodies spell.
    kex::semantic::qualifyModuleTypeIdentities(interfaces);
    return interfaces;
}

auto KexiRegistry::findEntryByShortName(const std::string& shortName) const -> std::string {
    for (const auto& [entryAtom, unit] : m_units) {
        for (const auto& mod : unit.modules) {
            if (mod.chunk.metadata.sourceModule == shortName) {
                return entryAtom;
            }
        }
    }
    return "";
}

auto KexiRegistry::generateDisplayRegistration(const LoadedUnit& unit) const -> std::string {
    std::string records;
    std::string variants;

    for (const auto& mod : unit.modules) {
        const auto& sn = mod.chunk.metadata.sourceModule;
        if (sn.empty()) {
            continue;
        }

        for (const auto& rec : mod.chunk.metadata.records) {
            std::string fields;
            for (size_t i = 0; i < rec.fields.size(); i++) {
                if (i) {
                    fields += ", ";
                }
                fields += "'" + rec.fields[i].name + "'";
            }
            // Keyed by the value's RUNTIME tag: a record declared inside a
            // `module` block is tagged with its qualified identity, one
            // declared at a file's top level with its bare name even though
            // the file itself is a module.
            if (!records.empty()) {
                records += ", ";
            }
            records +=
                "'" + (rec.tagAtom.empty() ? rec.name : rec.tagAtom) + "' => [" + fields + "]";
        }

        for (const auto& adt : mod.chunk.metadata.adts) {
            for (const auto& ctor : adt.constructors) {
                if (!variants.empty()) {
                    variants += ", ";
                }
                variants += "'" + ctor.tagAtom + "' => {" + std::to_string(ctor.arity) + ", '" +
                            adt.name + "'}";
            }
        }
    }

    if (records.empty() && variants.empty()) {
        return "";
    }

    return "kex_io:register_display(#{" + records + "}, #{" + variants + "})";
}

auto KexiRegistry::generateCompletionStubs(const LoadedUnit& unit) const -> std::string {
    std::string stubs;

    for (const auto& mod : unit.modules) {
        const auto& sn = mod.chunk.metadata.sourceModule;
        if (sn.empty()) {
            continue;
        }

        stubs += "module " + sn + " do\n";

        for (const auto& te : mod.chunk.typeInterface.types) {
            stubs += "  type " + te.name;
            if (!te.constructors.empty()) {
                stubs += " = ";
                for (size_t i = 0; i < te.constructors.size(); i++) {
                    if (i) {
                        stubs += " | ";
                    }
                    stubs += te.constructors[i];
                }
            }
            stubs += "\n";
        }

        for (const auto& exp : mod.chunk.typeInterface.exports) {
            stubs += "  let " + exp.name + "(";
            for (int i = 0; i < exp.beamArity; i++) {
                if (i) {
                    stubs += ", ";
                }
                stubs += "x" + std::to_string(i);
            }
            stubs += ") = ()\n";
        }

        // Functions as module-level functions for completion
        std::unordered_set<std::string> seen;
        for (const auto& receiverFunction : mod.chunk.typeInterface.receiverFunctions) {
            if (!seen.insert(receiverFunction.name).second) {
                continue;
            }
            stubs += "  let " + receiverFunction.name + "(";
            for (int i = 0; i < receiverFunction.beamArity; i++) {
                if (i) {
                    stubs += ", ";
                }
                stubs += "x" + std::to_string(i);
            }
            stubs += ") = ()\n";
        }

        stubs += "end\n";
    }

    return stubs;
}

auto isEntryUnit(const std::string& beamPath) -> bool {
    try {
        const auto file = readBeamFile(beamPath);
        const auto* chunk = file.findChunk(KEXI_CHUNK_ID);

        return chunk && deserializeKexi(chunk->data).metadata.role != KexiModuleRole::Companion;
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace kex::beam
