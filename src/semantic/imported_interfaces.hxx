#pragma once

#include "traits.hxx"
#include "../common/cow.hxx"
#include "../common/mangle.hxx"
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kex::semantic {

// The synthetic module holding the standard library's FILE-LEVEL declarations
// — `describe`, `it`, `assert`, and friends — as opposed to the named modules
// (Math, Bits, IO, …) that the same sources also declare. Both are flagged
// automaticImport, but only these are callable without qualification, so the
// two have to be told apart wherever "is this bare name in scope?" is decided.
inline constexpr std::string_view kFileLevelPreludeModule = "Prelude";

struct ImportedFunction {
    std::string sourceName;
    std::string backendFunction;
    // The receiver type its module emitted a per-type implementation of this
    // function for (`Date`, read from KexiReceiverFunction::implementation), or "".
    std::string implementationHead;
    // A trait's default: the receiver types whose dispatcher arm runs a copy
    // of it, `name/Head` (KexiReceiverFunction::defaultImplementations).
    std::vector<std::string> defaultHeads;
    std::string backendModule;
    int backendArity = 0;
    // Source parameter names excluding the receiver for receiver functions.
    std::vector<std::string> paramNames;
    // Each parameter's default as source text (KexiExport::defaultSources),
    // empty when its interface was read from source instead.
    std::vector<std::string> defaultSources;
    Signature signature;
    // Source module that owns this export. Receiver functions are copied into
    // a name-indexed table, so retaining ownership here is what lets semantic
    // analysis apply lexical `using` policy instead of making every opt-in
    // module globally visible.
    std::string sourceModule;
    // Declared in a `make T do` block, so this name is reached through a
    // typed receiver rather than as a bare call. `addReceiverSig` files such a
    // function under `exports` as well as `receiverFunctions`, and the import
    // scope must not let it compete for the bare name — see
    // resolve_core::mergeImportOrigin (kexhq/kex#272).
    bool isReceiverFunction = false;
    // Reached through its receiver wherever that type is, whatever the
    // caller imports: the rule for a `make` function of a unit of the same
    // build, as it is in a program checked whole. The standard library's
    // stay behind their `using`.
    bool visibleByReceiver = false;
    // As KexiReceiverFunction::foreignTarget: a `make` for a type its module does not
    // declare, so never visible by its receiver alone.
    bool foreignTarget = false;
    // A receiver function declared for a type alias (`FS.Path.join` over
    // `FilePath`): no value has that type at run time, so only a static type
    // reaches it, never the value's dispatch.
    bool aliasReceiver = false;
    // ADT constructors are represented as ordinary module exports so
    // qualified access follows the same visibility and backend-routing rules
    // as constants and functions.
    bool isConstructor = false;
    // A `serving` slot as called on the running server (`Server<T>`), which
    // lowers to a call to that server rather than to this function.
    bool remoteSlot = false;
    // A slot declared in a `private` block of its `serving`: only its own
    // module (`sourceModule`) may send it.
    bool privateSlot = false;
    // Owning ADT, retained when constructor spellings collide across modules.
    std::string constructorOwner;
};

struct ImportedModuleInterface {
    std::string sourceModule;
    std::string backendModule;
    bool automaticImport = false;
    // Declared `capability`, so an importer may replace it with `with` and
    // implement it with `make ..., implement:`. Without this crossing the
    // module boundary a stdlib capability is invisible to every consumer
    // (kexhq/kex#143).
    bool isCapability = false;
    // The members the capability itself declares, where the interface lists
    // them: a module of the same name may add helpers beside them, which no
    // stand-in has to define (kexhq/kex#1706).
    std::vector<std::string> capabilityMembers;
    // One of this build's own modules, checked apart from its importers:
    // `using` it brings its functions in as a merged module
    // of the program would, bare and by UFCS. The prelude's are reached
    // through its receiver functions instead.
    bool compiledApart = false;
    // What it is compiled with (KexiStructuralMetadata::unitId; the source
    // file, for an interface read from source), "" when unknown. A `using`
    // of one module loads its whole unit, so its siblings there are in reach
    // by their last segment as well: `UnorderedSet` under `using Data.Set`.
    std::string unit;
    // Shared by the copies every unit's interfaces make of the prelude's.
    Cow<std::unordered_map<std::string, std::vector<ImportedFunction>>> exports;
};

// Exact backend ownership selected by semantic analysis for an imported call.
// The AST remains backend-neutral; lowering consumes this side table.
// A provider a call may reach at run time instead of its target: a value of
// `receiverType` goes to `backendModule:backendFunction`. With no type, the
// provider is that module's own dispatcher, for a value whose registered
// owner is the module.
struct RuntimeAlternative {
    std::string receiverType;
    std::string backendModule;
    std::string backendFunction;
};

struct ResolvedCallTarget {
    // Source owner selected by overload resolution (for example `Optional`
    // rather than an unrelated same-named `Bits` export). Tooling uses this
    // identity for documentation and navigation.
    std::string sourceModule;
    std::string backendModule;
    std::string backendFunction;
    int backendArity = 0;
    bool passesReceiver = false;
    bool isFoul = false;
    // A serving slot with no Reply<T>: lower as asynchronous gen_server:cast.
    bool isServingCast = false;
    // Source parameter names excluding the receiver when passesReceiver is
    // true; otherwise names all function parameters.
    std::vector<std::string> paramNames;
    // Their defaults as source text, "" for none. A caller compiled apart reads
    // only whether one exists: it passes the sentinel and the callee fills it.
    std::vector<std::string> defaultSources;
    // For a make-block winner compiled in the current unit, lowering chooses
    // the local implementation name. The full checked signature keeps
    // same-receiver, same-name/arity overloads distinct without teaching the
    // semantic layer about backend symbol spelling.
    std::vector<std::string> localDispatchTypes;
    // Hidden trait dictionaries appended after the source arguments. Each
    // entry names the zero-based source argument whose concrete value chooses
    // the implementation and the trait contract the dictionary represents.
    std::vector<std::pair<std::size_t, std::string>> traitDictionaries;
    // The receiver type an imported make-block function is proven to run its
    // own implementation for (`resolve_core::staticReceiverHead`), empty to
    // keep the dispatcher. The backend names that implementation, unless
    // the receiver takes a trait dictionary (clause (10)).
    std::string staticReceiverHead;
    // Providers chosen by the value before this target, which takes every
    // value none of them does: several modules answer the call, and only the
    // receiver at run time says whose it is (`"${value}"` on a Showable).
    std::vector<RuntimeAlternative> alternatives;
    // A slot answering `T or! E`: its sender gets `T or! SlotError<E>`, one
    // level, and the call flattens the answer (kex_intrinsic_process:flatten_slot).
    bool servingRefusable = false;
    // A `serving` slot called on its running server: a message to it. A
    // function of `make Server<X>` is an ordinary call, though its receiver
    // is a `Server` too.
    bool servingSlot = false;
};

struct ImportedTraitConformance {
    std::string typeName;
    std::string traitName;
    // Where it holds (#651): type argument positions and their traits.
    TypeArgBounds bounds;
    // The positions its type lambda leaves open (KexiTraitConformance::holes).
    std::vector<std::size_t> holes;
};

struct ImportedADT {
    std::string name;
    std::vector<std::string> constructors;
    std::unordered_map<std::string, int> constructorArities;
    // Generic result reconstruction for source-derived interfaces. Each
    // constructor payload records the ADT type-parameter slot it fills, or -1
    // for a payload unrelated to a type parameter (`Just(X)` -> {0}).
    size_t typeParamCount = 0;
    std::unordered_map<std::string, std::vector<int>> constructorTypeParamSlots;
    // Source-derived interfaces retain spelling and complete payload types so
    // editor tooling can present the declaration rather than only its runtime
    // arity. Prebuilt interfaces may leave these empty; callers can still use
    // the generic-slot/arity information above as a faithful fallback.
    std::vector<std::string> typeParamNames;
    std::unordered_map<std::string, std::vector<TypePtr>> constructorParamTypes;
    // The module that declares it, "" at top level (KexiADT::module). Last, so
    // the aggregate initializers above keep their meaning.
    std::string module;
};

struct ImportedDistinctType {
    std::vector<std::string> typeParams;
    TypePtr backingType;
};

// A transparent alias another unit declares: `type Tick = Block<DateTime>`
// inside `module Mock`.
struct ImportedTypeAlias {
    // The module that declares it, "" at the top level of a file.
    std::string module;
    // The name it declares (`Tick`).
    std::string name;
    TypePtr body;
};

// The identity of the alias `module` declares as `name`: what an imported
// alias is keyed by, and what a type naming it holds (`Mock.Tick`; `Tick` at
// the top level of a file). Made only where the declaration is read.
inline auto aliasIdentity(const std::string& module, const std::string& name) -> std::string {
    return kex::mangle::qualify(module, name);
}

// Backend-neutral checked interface snapshot. Ordinary module exports retain
// their owner; receiver functions are populated separately and only after
// package policy has approved their provider module.
struct ImportedInterfaces {
    std::unordered_map<std::string, ImportedModuleInterface> modules;
    // Each name's functions shared between copies, as a module's exports are.
    std::unordered_map<std::string, Cow<std::vector<ImportedFunction>>> receiverFunctions;
    std::vector<ImportedTraitConformance> traitConformances;
    std::vector<ImportedADT> adts;
    // Field count per imported record, so a pattern that destructures the
    // wrong number of them is a compile error rather than an opaque runtime
    // failure (`if_clause` on BEAM).
    std::unordered_map<std::string, size_t> recordArities;
    // The field NAMES behind those counts. Without them a field read on an
    // imported record could not be told apart from an unrelated function of the
    // same spelling, and the function won: `moment.time.nanosecond` on the
    // prelude's Time resolved to units.kex's `Integer.nanosecond` Measure
    // constructor and failed to typecheck. Names alone settle that question —
    // the field's TYPE is not carried, so such a read stays gradual.
    std::unordered_map<std::string, std::unordered_set<std::string>> recordFieldNames;
    // Complete declared field types, used for open-record width/depth checks
    // across module boundaries. Keys include qualified runtime identities;
    // bare aliases are retained only where the existing record registry can
    // resolve them unambiguously.
    std::unordered_map<std::string, std::unordered_map<std::string, TypePtr>> recordFields;
    // Transparent aliases (`type FilePath = String`), keyed by identity
    // (aliasIdentity). The module that declares each, and the name it
    // declares, are carried beside it, so an importer resolves a written name
    // through the modules in its scope rather than by taking a key apart.
    // Distinct types are NOT here — those stay nominal and live in
    // `distinctTypes`.
    std::unordered_map<std::string, ImportedTypeAlias> typeAliases;
    // Every type NAME the imported sources declare: ADTs, records, and
    // constructor-less aliases such as `type List<X> = [X]`. `adts` only
    // carries types that have constructors, and it is indexed by those
    // constructors, so it cannot answer "is `List` a declared type?" — which
    // name resolution needs, because a bare type name is a legal value in a
    // type-directed call like `xs.to(List)`.
    std::unordered_set<std::string> typeNames;
    // How many type parameters each of those declares (`Measure`: 1), so a
    // name written bare is reported (docs/typechecker-hm-plan.md §8.1 fix 3).
    std::unordered_map<std::string, std::size_t> typeArities;
    std::unordered_map<std::string, ImportedDistinctType> distinctTypes;
    std::vector<TraitDef> traits;
};

// Whether `module.member` names a foul export.
//
// Per-export purity is the only source of truth: Kex has no module-level
// foulness, so a module full of foul functions never taints the pure ones
// beside it (kexhq/kex#130). An overload set counts as foul when ANY overload
// is foul — this is consulted before overload resolution has picked a winner,
// so the conservative answer is the correct one, and the post-typecheck
// enrichment pass narrows it to the resolved target.
inline auto
isExportFoul(const ImportedInterfaces& ifaces, const std::string& module, const std::string& member)
    -> bool {
    auto mod = ifaces.modules.find(module);
    if (mod == ifaces.modules.end()) {
        return false;
    }
    auto exported = mod->second.exports.find(member);
    if (exported == mod->second.exports.end()) {
        return false;
    }
    for (const auto& overload : exported->second) {
        if (overload.signature.isFoul) {
            return true;
        }
    }
    return false;
}

// Gives every module ADT and record its qualified identity inside the
// signatures that spell it. A signature is read from its spelling, so `BACKEND : Backend`
// inside `module Kex` carries a bare `Backend`, while the ADT, and the
// constructors it owns, are `Kex.Backend`. Left bare, that name could only be
// matched by spelling, and NetErrorKind has a constructor spelled `Backend`
// too. The same holds for records: `TCP.Endpoint.parse` spells its result
// `Endpoint`, which UDP declares as well. So does a module's alias: `Tick`
// in a signature of `module Mock` is `Mock.Tick`, the identity the alias is
// imported under. A bare name means the type declared
// by the innermost enclosing module of the signature's own module that
// declares one; anything else is left as written.
inline auto qualifyModuleTypeIdentities(ImportedInterfaces& ifaces) -> void {
    std::unordered_set<std::string> moduleAdts;
    for (const auto& adt : ifaces.adts) {
        if (adt.name.find('.') != std::string::npos) {
            moduleAdts.insert(adt.name);
        }
    }
    // Records only in a module function's own signature: a receiver function
    // of an opt-in module read from source has no backend of its own, and
    // matching its receiver exactly would choose it over the type's `make`
    // function (`cursor.peek` in template.kex, run at compile time).
    std::unordered_set<std::string> moduleRecords;
    for (const auto& [record, _] : ifaces.recordArities) {
        if (record.find('.') != std::string::npos) {
            moduleRecords.insert(record);
        }
    }
    // A module's aliases by the name it declares them under: the alias a
    // signature of the module, or of a module inside it, spells bare.
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> moduleAliases;
    for (const auto& [identity, alias] : ifaces.typeAliases) {
        if (!alias.module.empty()) {
            moduleAliases[alias.module].emplace(alias.name, identity);
        }
    }
    if (moduleAdts.empty() && moduleRecords.empty() && moduleAliases.empty()) {
        return;
    }
    bool withRecords = false;
    auto adtIn = [&](std::string scope, const std::string& name) -> std::string {
        while (!scope.empty()) {
            if (auto candidate = scope + "." + name;
                moduleAdts.count(candidate) || (withRecords && moduleRecords.count(candidate))) {
                return candidate;
            }
            if (const auto members = moduleAliases.find(scope); members != moduleAliases.end()) {
                if (const auto alias = members->second.find(name); alias != members->second.end()) {
                    return alias->second;
                }
            }
            const auto dot = scope.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            scope.resize(dot);
        }
        return "";
    };
    // A path written in an alias body (`Permission.Permission` in `type
    // Permission = Permission.Permission` inside `module FS`) is read from
    // the alias's module outward, as the checker reads one: the innermost
    // enclosing module under which it names a declared type, else as written.
    bool withPaths = false;
    const auto declaredBelow = [&](std::string scope, const std::string& path) -> std::string {
        for (; !scope.empty(); scope = kex::mangle::scopeOf(scope)) {
            if (auto candidate = kex::mangle::qualify(scope, path);
                moduleAdts.count(candidate) || moduleRecords.count(candidate) ||
                ifaces.typeAliases.count(candidate)) {
                return candidate;
            }
        }
        return "";
    };
    // Rebuilt, never edited in place: types are shared between signatures.
    std::function<TypePtr(const TypePtr&, const std::string&)> qualified =
        [&](const TypePtr& type, const std::string& scope) -> TypePtr {
        if (!type) {
            return type;
        }
        auto rebuilt =
            mapTypeChildren(type, [&](const TypePtr& child) { return qualified(child, scope); });
        if (const auto* named = std::get_if<NamedType>(&rebuilt->kind);
            named && named->name.find('.') == std::string::npos) {
            if (auto owned = adtIn(scope, named->name); !owned.empty()) {
                // A variant (`FileMode.Read`) keeps its refinement.
                return named->variant.empty() ? Type::named(owned, named->typeArgs)
                                              : Type::variantOf(owned, named->variant);
            }
        }
        if (const auto* named = std::get_if<NamedType>(&rebuilt->kind);
            withPaths && named && named->name.find('.') != std::string::npos) {
            if (auto owned = declaredBelow(scope, named->name); !owned.empty()) {
                return Type::named(owned, named->typeArgs);
            }
        }
        return rebuilt;
    };
    auto qualify = [&](TypePtr& type, const std::string& scope) { type = qualified(type, scope); };
    auto qualifySignature = [&](ImportedFunction& function) {
        if (function.sourceModule.empty()) {
            return;
        }
        for (auto& param : function.signature.params) {
            qualify(param, function.sourceModule);
        }
        qualify(function.signature.result, function.sourceModule);
    };
    for (auto& [_, module] : ifaces.modules) {
        for (auto& [__, functions] : module.exports) {
            for (auto& function : functions) {
                withRecords = !function.isReceiverFunction;
                qualifySignature(function);
            }
        }
    }
    withRecords = false;
    for (auto& [_, functions] : ifaces.receiverFunctions) {
        for (auto& function : functions) {
            qualifySignature(function);
        }
    }
    // A record's field types are spelled in the record's own module:
    // `operation : NetOperation` in `Net.NetError` is `Net.NetOperation`.
    for (auto& [record, fields] : ifaces.recordFields) {
        const auto dot = record.rfind('.');
        if (dot == std::string::npos) {
            continue;
        }
        const auto scope = record.substr(0, dot);
        for (auto& [__, fieldType] : fields) {
            qualify(fieldType, scope);
        }
    }
    // So are the values a constructor holds: `FunctionDef(FunctionInfo)` in
    // `Kex.AST` holds a `Kex.AST.FunctionInfo`.
    withRecords = true;
    for (auto& adt : ifaces.adts) {
        if (adt.module.empty()) {
            continue;
        }
        for (auto& [_, payloads] : adt.constructorParamTypes) {
            for (auto& payload : payloads) {
                qualify(payload, adt.module);
            }
        }
    }
    withRecords = false;
    // An alias body is spelled in its own module too: `type Plug = Handler
    // -> Handler` inside `Web` names `Web.Handler`.
    withPaths = true;
    for (auto& [_, alias] : ifaces.typeAliases) {
        if (!alias.module.empty()) {
            qualify(alias.body, alias.module);
        }
    }
    withPaths = false;
}

// Whether the prelude imports `module` into every program: its interface is
// already known, so its source is never merged in. So is a declaration of
// one (`NumberFormat.Layout`), which is no module of its own: the
// resolver would otherwise fall back to its first segment and merge in
// whatever `number_format.kex` a source root holds.
inline auto isAutomaticImport(const ImportedInterfaces* interfaces, const std::string& module)
    -> bool {
    if (!interfaces) {
        return false;
    }
    const auto imported = interfaces->modules.find(module);
    if (imported != interfaces->modules.end()) {
        return imported->second.automaticImport;
    }
    const auto dot = module.rfind('.');
    if (dot == std::string::npos) {
        return false;
    }
    const auto owner = interfaces->modules.find(module.substr(0, dot));
    return owner != interfaces->modules.end() && owner->second.automaticImport;
}

} // namespace kex::semantic
