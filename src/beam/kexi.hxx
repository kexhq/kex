#pragma once
// KexI chunk: combined type interface + structural metadata for one Kex
// module, stored as a custom BEAM chunk in ETF format.
#include "../module/package_metadata.hxx"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kex::beam {

static constexpr const char* KEXI_CHUNK_ID = "KexI";
// The schema is reset to 1: it had accreted to 8 across development, but
// nothing was ever released, so every one of those bumps carried back-compat
// branches for chunks that no consumer holds. Until there is a release, a
// format change edits the format — it does not bump this. The reader still
// rejects a chunk claiming a version it does not know.
static constexpr int KEXI_SCHEMA_VERSION = 1;

using Hash128 = std::array<uint8_t, 16>;

// ── Type terms (structural, not strings) ─────────────────────────────

struct KexiType;
using KexiTypePtr = std::shared_ptr<KexiType>;

struct KexiType {
    enum Kind {
        Primitive,    // name: "Integer", "Bool", "Char", "String", "Void", "Atom"
        Named,        // name + typeArgs
        Func,         // params + result
        Tuple,        // elements
        List,         // element
        Map,          // key + value
        Optional,     // inner
        Union,        // members
        Intersection, // members
        Record,       // fieldNames + field types
        Constrained,  // varName + traitName
        Never,
        Unknown,
        Any, // `Any` as written: UnknownType::written
        App, // a type variable applied, `F<A>` (TypeApp): head in `result`, args in typeArgs
    };
    Kind kind;
    std::string name;
    std::string traitName; // for Constrained
    std::string variant;   // for Named: one nullary variant of the ADT `name` (`FileMode.Write`)
    std::vector<KexiTypePtr> typeArgs;
    std::vector<std::string> fieldNames; // for Record, parallel to typeArgs
    KexiTypePtr result;                  // for Func
    bool foul = false;                   // for Func: FuncType::foul
};

auto kexiPrimitive(const std::string& name) -> KexiTypePtr;
auto kexiNamed(const std::string& name, std::vector<KexiTypePtr> args = {}) -> KexiTypePtr;
auto kexiFunc(std::vector<KexiTypePtr> params, KexiTypePtr result) -> KexiTypePtr;
auto kexiTuple(std::vector<KexiTypePtr> elems) -> KexiTypePtr;
auto kexiList(KexiTypePtr element) -> KexiTypePtr;
auto kexiMap(KexiTypePtr key, KexiTypePtr value) -> KexiTypePtr;
auto kexiOptional(KexiTypePtr inner) -> KexiTypePtr;
auto kexiUnion(std::vector<KexiTypePtr> members) -> KexiTypePtr;
auto kexiIntersection(std::vector<KexiTypePtr> members) -> KexiTypePtr;
auto kexiRecord(std::vector<std::string> names, std::vector<KexiTypePtr> types) -> KexiTypePtr;
auto kexiConstrained(const std::string& var, const std::string& trait) -> KexiTypePtr;
auto kexiApp(KexiTypePtr head, std::vector<KexiTypePtr> args) -> KexiTypePtr;
auto kexiNever() -> KexiTypePtr;
auto kexiUnknown() -> KexiTypePtr;
auto kexiAny() -> KexiTypePtr;

// ── Type interface section ───────────────────────────────────────────

// Where a function is declared: its name in its source. A standard-library
// file is given relative to the library's root, so a toolchain built
// elsewhere still finds it under its own; any other file as it was written.
// Tooling reads what the declaration says there (its documentation).
// `line` 0 when unknown, as in chunks written before it existed.
struct KexiDeclaration {
    std::string file;
    bool inStandardLibrary = false;
    int line = 0;
    int column = 0;
};

struct KexiExport {
    std::string name;
    std::string beamFunction; // emitted function name
    int beamArity = 0;
    bool isFoul = false;
    std::vector<KexiTypePtr> paramTypes;
    std::vector<std::string> paramNames;
    KexiTypePtr returnType;
    // How many trailing parameters have a default, so a call may leave
    // them out. Absent in chunks written before it existed.
    int defaultedParams = 0;
    // Each parameter's default as source text, "" for one with none. A
    // caller compiled apart passes the sentinel for a missing argument that
    // has one, and the callee fills it (names::kDefaultArgument).
    std::vector<std::string> defaultSources;
    // The capabilities calling it needs (docs/typechecker-hm-plan.md §9), by
    // qualified module name. Absent in chunks written before it existed.
    std::vector<std::string> requiredCapabilities;
    // The letters a call passes the types of (Signature::typeParameters).
    std::vector<std::string> typeParameters;
    // The intrinsics calling it reaches (Signature::reachedIntrinsics).
    std::vector<std::string> reachedIntrinsics;
    KexiDeclaration declaration;
    // This overload's own emitted function, when no value tells it from its
    // siblings (Signature::overloadFunction). Absent in chunks written
    // before it existed.
    std::string overloadFunction;
};

struct KexiConstant {
    std::string name;
    KexiTypePtr type;
};

struct KexiTypeExport {
    std::string name;
    // The module that declares it, "" at top level: its identity is
    // `module.name`.
    std::string module;
    std::vector<std::string> genericParams;
    std::vector<std::string> constructors;
    bool isDistinct = false;
    KexiTypePtr backingType;
};

struct KexiReceiverFunction {
    std::string name;
    KexiTypePtr receiverType;
    int beamArity = 0;
    bool isFoul = false;
    bool typeOnly = false; // annotation-only, no BEAM implementation
    std::vector<KexiTypePtr> paramTypes;
    // Source parameter names excluding the receiver.
    std::vector<std::string> paramNames;
    KexiTypePtr returnType;
    std::string beamFunction; // emitted BEAM function name
    // As KexiExport::defaultedParams; the receiver never has a default.
    int defaultedParams = 0;
    // A `serving` slot: callers reach it through a `Server<T>` too.
    bool isSlot = false;
    // An `async slot`: its sender does not wait, and calling it returns at once.
    bool asyncSlot = false;
    // A slot of a `private` block: exported so its server can be started and
    // reached from elsewhere, but sent only by its own module.
    bool privateSlot = false;
    // A module function reached by UFCS (`"x".text` for `text(String)`),
    // visible only where its module is imported, unlike a `make` function.
    bool moduleFunction = false;
    // As KexiExport::defaultSources, the receiver left out.
    std::vector<std::string> defaultSources;
    // The per-type implementation the emitter wrote for this receiver
    // (`showValue/Box` at `beamArity`), when it wrote one: read from the
    // emitted module (recordImplementations), never re-derived. "" when the
    // function is reached only through its dispatcher.
    std::string implementation;
    // A trait's default: the per-type copies of it the dispatcher routes
    // to (`max/Number`), one for each implementor in the module that did not
    // write its own. Read from the emitted module, as `implementation` is.
    std::vector<std::string> defaultImplementations;
    // The capabilities calling it needs, as KexiExport::requiredCapabilities.
    std::vector<std::string> requiredCapabilities;
    // As KexiExport::reachedIntrinsics.
    std::vector<std::string> reachedIntrinsics;
    // The receiver's type argument bounds, for a function of a bounded
    // `make` (Signature::receiverBounds).
    std::vector<std::pair<std::size_t, std::string>> receiverBounds;
    // Declared by a `make` for a type its module does not declare (`Units.SI`'s
    // `to` on `Measure`): reached only where that module is `using`-imported.
    // A `make` for one of the module's own types travels with its values.
    bool foreignTarget = false;
    // The opt-in module that declared it, when the chunk is the prelude's,
    // flattened over the opt-in modules beside it: `Blankable` for `make
    // String, implement: Blankable`. Its importers reach it only through a
    // `using` of that module. "" when the chunk's own module declared it.
    std::string declaringModule;
    KexiDeclaration declaration;
    // As KexiExport::overloadFunction, for a module function reached by UFCS.
    std::string overloadFunction;
};

struct KexiTypeInterface {
    std::vector<KexiExport> exports;
    std::vector<KexiConstant> constants;
    std::vector<KexiTypeExport> types;
    std::vector<KexiReceiverFunction> receiverFunctions;
};

// ── Structural metadata section ──────────────────────────────────────

enum class KexiModuleRole { Entry, Companion };

struct KexiCompanion {
    std::string beamAtom;
    std::string relativePath;
    Hash128 expectedHash;
};

struct KexiRecordField {
    std::string name;
    KexiTypePtr type;
    // Its default as source text, "" for none (KexiExport::defaultSources).
    std::string defaultSource;
};

struct KexiRecord {
    std::string name;
    // Which record this is, in Kex terms: its module path and name
    // (`Parsing.Input`, a top-level one's bare name). What a checker and an
    // importer know the record as, whatever a backend tags it with.
    std::string identity;
    // The BEAM backend's tag: the atom this record's tuples are tagged with. A record
    // declared inside a `module` block carries its module-qualified identity
    // (`Parsing.Input`) so same-named records in sibling modules stay
    // distinct; one declared at a file's top level keeps its bare name even
    // though the file itself compiles to a module. Consumers that must match
    // a RUNTIME tuple — display registration, lowering's record layouts —
    // key on this, not on `name`.
    std::string tagAtom;
    std::vector<KexiRecordField> fields;
};

struct KexiConstructor {
    std::string name;
    std::string tagAtom;
    std::vector<std::string> fieldNames; // empty = positional
    int arity = 0;
    // For each payload, the ADT type parameter it is (`Just(X)` -> {0}), or
    // -1. Without it an imported generic constructor had no result type:
    // `Just(1)` from the prelude typed as Unknown, so `Just(1) + Just(2)`
    // passed the checker. Absent in chunks written before it existed.
    std::vector<int> typeParamSlots;
    // Each payload's type as declared (`Assign(String, Expression)`), for one
    // that is not a type parameter. Absent in chunks written before it existed.
    std::vector<KexiTypePtr> payloadTypes;
};

struct KexiADT {
    std::string name;
    // The module that declares it (`FS` for `FS.FileMode`), "" at top level:
    // where its constructors are in scope by their bare names.
    std::string module;
    std::vector<std::string> typeParams;
    std::vector<KexiConstructor> constructors;
};

struct KexiFunctionOwnership {
    std::string functionName;
    std::string beamFunction;
};

struct KexiTraitConformance {
    std::string typeName;
    std::string traitName;
    // Where it holds, for a bounded `make` (#651): type argument positions and
    // the trait each must satisfy. Empty for an unconditional conformance.
    std::vector<std::pair<std::size_t, std::string>> bounds;
    // The positions its type lambda leaves open (`make Tagged<_, E>`: {0}), so an
    // importer can apply the constructor (§8.2). Empty for a whole type.
    std::vector<std::size_t> holes;
};

struct KexiTraitRequirement {
    std::string name;
    bool isFoul = false;
};

struct KexiTraitDef {
    std::string name;
    std::vector<KexiTraitRequirement> requirements;
    // The functions the trait's body defines: spliced into every implementor,
    // so an implementor's own module emits them. A function over the trait
    // declared elsewhere (`inspected(value: Inspectable)`) is not one.
    std::vector<std::string> defaultBodies;
    // Each type parameter's holes: `Functor<F<_>>` is {1} (TraitDef::paramKinds).
    std::vector<std::size_t> paramKinds;
    // The traits it builds on, by identity (TraitDef::requiredTraits).
    std::vector<std::string> requiredTraits;
};

struct KexiStructuralMetadata {
    // Durable ownership within a compiled package/unit. `unitId` identifies
    // the artifact group; `sourceModule` is the Kex-facing qualified module;
    // `moduleAtom` is its backend identity.
    std::string unitId;
    std::string sourceModule;
    std::string moduleAtom;
    KexiModuleRole role = KexiModuleRole::Entry;
    std::string entryBackPointer;          // for companions: the entry module's atom
    std::vector<KexiCompanion> companions; // for entries: the companion manifest
    std::vector<KexiRecord> records;
    std::vector<KexiADT> adts;
    std::vector<KexiFunctionOwnership> functionOwnership;
    std::vector<KexiTraitConformance> traitConformances;
    std::vector<KexiTraitDef> traitDefs;
    std::vector<std::string> publicExports;
    // Declared `capability`, so an importer may replace it with `with` and
    // implement it. Stdlib interfaces reach a consumer through this chunk
    // rather than from source, so without carrying the flag here a stdlib
    // capability is invisible to every program that imports it
    // (kexhq/kex#143).
    bool isCapability = false;
    // The members the capability itself declares. A module of the same name
    // may add helpers beside them (`capability Vault` next to `module
    // Vault`), and only the members are replaced by `with`. Empty when the
    // writer did not say, as for the prelude's.
    std::vector<std::string> capabilityMembers;
    // Present only on a package entry module. An empty id means that this
    // compilation unit does not carry package policy.
    kex::module::PackageMetadata package;
};

// ── KexI chunk (both sections) ───────────────────────────────────────

struct KexiChunk {
    int version = KEXI_SCHEMA_VERSION;
    Hash128 interfaceHash{};
    // Digest of the complete BEAM container with its KexI chunk removed.
    // Separate from interfaceHash so implementation-only changes do not
    // masquerade as public contract changes.
    Hash128 artifactHash{};
    // Digest of the authoritative source set used to build this entry unit.
    // Companions and units without available sources leave it zeroed.
    Hash128 sourceHash{};
    int intrinsicAbiVersion = 0;
    int backendRepresentationVersion = 0;
    KexiTypeInterface typeInterface;
    KexiStructuralMetadata metadata;
};

// ── Serialization ────────────────────────────────────────────────────

auto serializeKexi(const KexiChunk& chunk) -> std::vector<uint8_t>;
auto deserializeKexi(const std::vector<uint8_t>& data) -> KexiChunk;

auto computeInterfaceHash(const KexiChunk& chunk) -> Hash128;
auto computeContentHash(const std::vector<uint8_t>& bytes) -> Hash128;

struct BeamFile;
auto computeArtifactHash(const BeamFile& beam) -> Hash128;

} // namespace kex::beam
