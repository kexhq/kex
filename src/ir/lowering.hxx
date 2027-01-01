#pragma once

#include "lower.hxx"
#include "lower_internal.hxx"
#include "../hir/hir.hxx"
#include "../ast/function_groups.hxx"
#include "../ast/type_text.hxx"
#include "../lexer/token.hxx"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace kex::ir {

// The types a `make` function's symbol and its dispatcher guards are spelled
// from: its receiver as given, then each parameter's annotation as the
// checker resolved it (`Any` where none is written).
auto functionSignatureTypes(
    const hir::Program& hir, const ast::FunctionDef& function, const std::string& receiver)
    -> std::vector<std::string>;
// The identities the checker gives the types a module declares.
auto ownTypeIdentities(
    const hir::Program& hir, const std::string& module, const std::set<std::string>& declared)
    -> std::unordered_set<std::string>;

using namespace kex::ir::detail;

using ast::separableOverloadSignatures;

// The record and variant tags a module's code constructs (collectBuiltTags).
struct BuiltTags {
    // Tags leading a tuple it builds: records, and variants with a payload.
    std::unordered_set<std::string> tuples;
    // Every atom it writes, a nullary variant among them.
    std::unordered_set<std::string> atoms;
};

struct Lowering {
    int counter = 0;
    // `__loopN` -> the Kex name of its `loop do |i|` iteration counter, for the
    // loop functions that bind one. The counter rides along as a loop-carried
    // parameter, but its tail-call argument is bumped instead of threaded.
    std::unordered_map<std::string, std::string> loopCounters;
    std::string sourceFile;
    std::string outputModule;
    // Exact externally-callable protocol surface for each serving state.
    // Ordinary helpers share the compiled module but must never become OTP
    // request handlers merely because erlang:apply/3 can see them.
    std::unordered_map<std::string, std::vector<std::string>> servingSlotsByType;
    // Slots declared to return Void: asynchronous casts, the rule the
    // checker's `isServingCast` applies.
    std::unordered_set<std::string> servingCastSlots;
    // Serving types whose block declares an `upgrade` function — the hook the
    // serving runtime runs on a live state after a hot reload.
    std::set<std::string> servingUpgradeTypes;
    // Serving types whose block declares a `starting` or `stopping` hook, by
    // hook name (the `kex_serving_hooks` attribute).
    std::map<std::string, std::set<std::string>> servingHookTypes;
    const SourceLocation* currentLoc = nullptr;
    // Names bound with `let` (immutable) — a mutating `!` call on one is a
    // runtime error matching the walker's behaviour.
    std::unordered_set<std::string> immutableBindings;
    // Record layout, by record name: field names in declared order (tuple
    // position = index + 2, since element 1 is the 'Name' tag) and their
    // default-value exprs (nullptr = no default). Drives construction (fields
    // in declared order, defaults filled) and field access.
    struct RecordInfo {
        std::vector<std::string> fields;
        std::vector<const ast::ExprPtr*> defaults;
        // The module that DECLARED the record: a default is lowered there,
        // not wherever the record happens to be constructed.
        std::string owner;
        // A record of a unit compiled apart: the BEAM module whose
        // `__kex_record_default` answers its defaults, and which fields have one.
        std::string defaultsModule;
        std::vector<bool> defaultedApart;
    };
    std::unordered_map<std::string, RecordInfo> records;
    // Records that came in from a separately compiled module (the prelude's)
    // under their bare name, as opposed to ones this unit declares.
    std::unordered_set<std::string> externalRecordNames;
    // Records this unit declares, by the name `records` keys them under.
    std::unordered_set<std::string> localRecordNames;
    // Names this unit declares a record under that an interface lays out
    // differently (collectRecord).
    std::unordered_set<std::string> conflictingRecordLayouts;
    // A record or ADT of a unit compiled apart, by name: the module holding
    // its `make` functions (ExternalRecordLayout::functionOwner).
    std::unordered_map<std::string, std::string> externalFunctionOwners;
    // What `Type.fields` and `Type.constructors` answer with at runtime: each
    // record's fields and each sum type's variants as declared, in order,
    // with their declared types. Ordered maps keep the emitted Core
    // reproducible.
    struct FieldLayout {
        std::string name;
        semantic::StructuredType type;
        bool hasDefault = false;
    };
    std::map<std::string, std::vector<FieldLayout>> recordLayouts;
    struct VariantLayout {
        std::string name;
        std::vector<semantic::StructuredType> argTypes;
        // What it is at run time: `Lamps.On` for the `On` of module Lamps.
        std::string tag;
    };
    std::map<std::string, std::vector<VariantLayout>> adtLayouts;
    // Every constructor this unit declares, with the identity of its type.
    struct DeclaredConstructor {
        std::string type;
        std::string name;
        std::string tag;
        int arity;
        // What its type is written with: `Light`, whatever module declares it.
        std::string typeName;
    };
    std::vector<DeclaredConstructor> declaredConstructors;
    auto valueShapes(const std::string& moduleName, const std::vector<FunDef>& functions) const
        -> std::vector<ValueShape>;

    auto traitIdentityOf(const std::string& written) const -> std::string;
    // field name → the record slots holding it. A field can live in several
    // records at (possibly different) positions; the emitted accessor
    // dispatches on the tag when they differ. Mirrors the string emitter.
    //
    // `tupleSize` is the record's Core Erlang tuple size (fields + tag), which
    // is what tells two layouts of the SAME tag apart — a local `record
    // Request` next to the prelude's. Tag alone cannot: reading the local
    // 2-element layout's position out of the prelude's 6-element Request
    // returned the wrong field silently on BEAM, where the walker read both
    // correctly.
    struct FieldSlot {
        std::string record;
        int position;
        int tupleSize;
    };
    std::unordered_map<std::string, std::vector<FieldSlot>> fieldAccessors;
    // Names that resolve to a local function (top-level fn, make-block function,
    // or record field accessor). Only these may use the "UFCS → local apply,
    // receiver-first" fallback; any other `.function` is an unported builtin and
    // must error, not silently become a call to a nonexistent function.
    std::unordered_set<std::string> localFunctions;
    // "name/arity" for every locally defined function, including the receiver.
    // A UFCS call may only take the local path when a local definition exists
    // at that arity — otherwise it emits `apply 'get'/3` for a function that
    // was never defined (the make block only had get/2), which erlc rejects.
    std::unordered_set<std::string> localFunctionArities;
    // Field names whose `name/1` in this module is the SYNTHESIZED record
    // accessor rather than a function someone wrote. Such a call never takes
    // a capability context, whatever else the name means at another arity.
    std::unordered_set<std::string> accessorFields;
    // Every make-block function by name, with the type its block targets and the
    // module that block is written in. A receiver call that labels arguments
    // or leaves defaulted ones out places them against the function it binds.
    // A `make` function, by the identity of the type it is for (`owner`).
    struct MakeFunction {
        std::string owner;
        std::string modulePath;
        const ast::FunctionDef* def;
    };
    std::unordered_map<std::string, std::vector<MakeFunction>> makeFunctions;
    // Cross-type function-name collisions: a function name → the make-block type
    // names that define it, in order. When more than one type defines the
    // same name, each type's version is emitted mangled (`name/Type`) and a
    // dispatcher under the bare name selects at runtime on the receiver's tag
    // (element 1). Mirrors the string emitter's collision handling.
    std::unordered_map<std::string, std::vector<std::string>> makeFunctionOwners;
    // The owners above that are a `make` for a trait (the checker's
    // makeTargetTraitOf), whose dispatcher clause is the trait's fallback.
    std::unordered_set<std::string> traitOwners;
    std::unordered_set<std::string> collidingFunctions;
    // Prefix calls and receiver dispatch have distinct symbols even when
    // their source name and arity coincide.
    std::unordered_map<std::string, std::string> freeFunctionSymbols;
    // Overloads no value can choose between (`conv(x: [Integer])` beside
    // `conv(x: [String])`, semantic::InseparableOverloads) are each emitted as a
    // function of their own besides the whole function, and a call the
    // checker bound to one goes straight to it (kexhq/kex#1409). Each typed
    // clause of such an overload maps to that function's symbol.
    std::unordered_map<const ast::FunctionClause*, std::string> overloadSymbols;
    struct InseparableOverloads {
        std::string symbol;
        std::vector<std::vector<const ast::FunctionClause*>> overloads;
    };
    std::unordered_map<const ast::FunctionDef*, InseparableOverloads> inseparableFunctions;
    // While one overload's own function is lowered, the clauses it takes.
    const std::vector<const ast::FunctionClause*>* clauseFilter = nullptr;
    auto noteInseparableOverloads(const ast::FunctionDef& function, const std::string& symbol)
        -> void;
    // A free function. One whose overloads only their traits tell apart is a
    // dispatcher: the concrete types are tried first, then the traits.
    auto lowerFreeFunction(const ast::FunctionDef& function, const std::string& symbol) -> FunDef;
    // The test a declared type makes of the value in `subject`, or null when
    // it cannot tell values apart.
    struct AtomicRef;
    auto declaredTypeTest(const ast::TypeExpr& type, const AtomicRef& subject) -> ExprPtr;
    // What the checker says a value of the written type has to be.
    auto writtenTest(const ast::TypeExpr& type) const -> const semantic::ValueTest&;
    // The functions of `function`'s overloads, one each; none when its
    // overloads can be told apart by their values.
    auto lowerInseparableOverloads(const ast::FunctionDef& function) -> std::vector<FunDef>;
    // A function takes a dictionary for each of its trait parameters after the
    // others, so `f(a: Sized)` had the name and arity of an `f(a, b)` and the
    // two were merged. Such a one moves to a name of its own, and a wrapper at
    // its source arity keeps the name every call uses.
    auto separateDictionaryArities(std::vector<FunDef>& functions) -> void;
    // The function of the overload the checker selected for `call`, or "".
    auto selectedOverloadSymbol(const ast::FunctionCall& call) const -> std::string;
    auto selectedOverloadSymbol(const ast::DotCall& call) const -> std::string;
    auto overloadSymbolOf(const semantic::Signature* selected) const -> std::string;

    auto prefixSymbol(const std::string& name) const -> std::string;

    auto prefixCall(const std::string& name, std::vector<ExprPtr> args) -> Call;
    // Same receiver + name + BEAM arity, but distinct checked parameter
    // signatures. These implementations need their full signature in the
    // local symbol rather than the receiver-only collision spelling.
    std::unordered_set<std::string> argumentOverloadedFunctions;
    // Local overload key -> (emitted exact symbol, receiver-first dispatch
    // types). Operators use this to build a guarded bare-symbol dispatcher;
    // named calls select the exact symbol directly from semantic analysis.
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::vector<std::string>>>>
        argumentOverloadSignatures;
    // Exact symbol -> its parameters with a default, counted receiver first. A
    // dispatcher lets an argument left out through where one is.
    std::unordered_map<std::string, std::set<std::size_t>> defaultedParameters;
    // Operator symbols overloaded by a make block (`make T do let +(o) ...`).
    // The corresponding binary-op Intrinsic then dispatches at runtime: a
    // tuple (record) receiver → the user's `'+'/2`, otherwise the builtin.
    std::unordered_set<std::string> overloadedOps;
    // `distinct type Tuplex = (Number, Number)`: erased at run time, so no
    // dispatch guard can tell a Tuplex from any other pair. An operator on
    // one is called by its static type instead.
    std::unordered_set<std::string> distinctTypes;
    // This unit's types whose values are other types' own: the distinct ones,
    // aliases and unions of types.
    std::unordered_set<std::string> untaggedTypes;
    // Its other types with variants, and what each variant written as a bare
    // name is if it names a type: `type Answer = Point | String` is written as
    // `type Shape = Round | Square` is, and holds Points and Strings (typeNamed).
    std::unordered_map<std::string, std::vector<std::string>> sumTypes;
    // What each transparent alias stands for, for the field and constructor
    // Record/make type names (so a namespace call can be recognized as a
    // static function dispatch, not an unknown module).
    std::unordered_set<std::string> knownTypes;
    // Top-level `let name = expr` bindings become 0-arity functions; a bare
    // reference to one compiles to `apply 'name'/0()`, not a variable.
    std::unordered_set<std::string> topLevelConstants;
    // Top-level zero-parameter functions (e.g. `foul name do ... end`). A bare
    // reference to one (no parens) is a call `apply 'name'/0()`, not a var.
    std::unordered_set<std::string> zeroArgFns;
    // `Module.name` for every parameterless module member. A bare reference
    // from inside that module is a call to it — the only way to reach one
    // that `private do` keeps out of the module's exports.
    std::unordered_set<std::string> moduleZeroArgFns;
    // The EMITTED (mangled) symbols of those same members, so an import site
    // holding only the emitted name can tell a zero-arg constant from an
    // ordinary function without unmangling. `using Limits` + a bare `LIMIT`
    // is a call to the constant, not a nullary ADT constructor (kexhq/kex#282).
    std::unordered_set<std::string> emittedModuleZeroArg;
    // Capability substitution threads one context — a map from capability
    // name to implementation — through foul functions instead of keeping
    // per-process state (kexhq/kex#181). Nothing is emitted unless the unit
    // declares a capability, so a program using none compiles unchanged.
    std::unordered_set<std::string> foulFns;
    // "name/arity" for every NON-foul definition in this unit. `foulFns` is
    // keyed by name alone, so a foul function anywhere in the file makes every
    // same-named call take a context — including calls to a pure function of
    // that name at a different arity, in a different module of the same file.
    // Net.HTTP is the case: `make Client do foul request(…)` put "request" in
    // foulFns, and `module HTTP`'s pure `request/4` was then called as
    // `request/5`, which erlc rejects. A definition that IS pure at exactly
    // the arity being called settles it.
    std::unordered_set<std::string> pureFnArities;
    // The program's own top-level foul functions, as `name/arity`. A module's
    // public pure function records its BARE name in `pureFnArities` too (for
    // calls that reach it through a `using`), and that entry used to win over
    // the program's own foul function of the same name and arity: the stdlib's
    // `Random.seeded/1` made a top-level `foul seeded(store)` go out as
    // `seeded/1` against a defined `seeded/2` (kexhq/kex#494).
    std::unordered_set<std::string> topLevelFoulArities;
    // The same for the unit's own foul `make` functions, as `name/arity` with
    // the receiver counted, and the pure definitions of its own (top-level and
    // `make`) that may share such a key: a module function's bare entry in
    // `pureFnArities` does not decide the context of a call this unit's own
    // foul `make` function answers (callNeedsContext).
    std::unordered_set<std::string> foulMakeArities;
    std::unordered_set<std::string> ownPureArities;
    std::unordered_set<std::string> capabilityModules;
    // Each capability declared in this unit and the foul members it declares.
    std::unordered_map<std::string, std::unordered_set<std::string>> capabilityMembers;
    // Name of the context variable in scope; empty means there is none, and
    // a call from there passes a fresh empty map.
    std::string currentContextVar;
    auto threadsCapabilities() const -> bool;
    // Top-level free function → its ordered parameter names ("" for an
    // unnamed/pattern param). Lets a call with named args reorder them into
    // positional slots.
    std::unordered_map<std::string, std::vector<std::string>> fnParamNames;
    std::unordered_map<std::string, std::vector<const ast::FunctionClause*>> fnNamedClauses;
    // Every parameter name ANY overload of that function declares. fnParamNames
    // keeps one clause set, which is all the positional reordering needs but
    // not enough to judge a label unknown: `render(text:)` is valid for the
    // 1-param overload even when the 2-param one was recorded.
    std::unordered_map<std::string, std::set<std::string>> fnAllParamNames;
    // Top-level trailing defaults, used to expand omitted arguments at local
    // call sites.
    std::unordered_map<std::string, std::vector<const ast::ExprPtr*>> fnDefaults;
    // The parameters of a top-level function that are declared as traits, by
    // each of its clauses: a call the checker bound to one passes a dictionary
    // for each.
    std::unordered_map<const ast::FunctionClause*, std::vector<std::pair<std::size_t, std::string>>>
        fnTraitParams;
    // Names that are real functions in this module (top-level + make functions).
    // A call to a name NOT in here is an indirect apply through a variable
    // holding a fun (e.g. a `block` parameter).
    std::unordered_set<std::string> knownFns;
    // "name/arity" for every function DEFINED in this unit, at the arity it is
    // emitted with — a make function's counts its receiver. `knownFns` is
    // name-only, so it cannot tell a bare call that matches no definition's
    // arity from one that does.
    std::unordered_set<std::string> definedFnArities;
    // Qualified Kex module function (`Util.Math.double`) -> local BEAM name.
    // Modules in a single source file still flatten into one BEAM module, so
    // this preserves qualification without a cross-module call.
    std::unordered_map<std::string, std::string> moduleFunctions;
    // Receiver type -> source module path for make blocks compiled into a
    // companion module in this same unit, by the identity the checker gives
    // it.
    std::unordered_map<std::string, std::string> localTypeModules;
    // Every module path (empty for the top level) holding a make block for
    // a type, by the same identity. A type declared here with a make block
    // beside its declaration keeps its functions there even when another
    // module of the unit extends it (see ownerModuleFor).
    std::unordered_map<std::string, std::unordered_set<std::string>> makePathsByType;
    // The functions this unit's `make` blocks give each type (inherited trait
    // defaults too), with the module path of the block, and the types a block
    // here claims a trait for: what `registryOf` tells the runtime another
    // module's generic function may call.
    std::map<std::pair<std::string, std::string>, std::set<std::string>> makeFunctionPaths;
    std::unordered_set<std::string> traitClaimants;
    // Bare names of module-scoped free functions acting as receiver functions
    // for a type their own module declares (see preModuleFn).
    std::unordered_set<std::string> moduleReceiverNames;
    // Current module path while lowering a module body. Nested module-relative
    // qualified calls (`Router.get` inside `module Http`) resolve against it.
    std::string currentModulePath;
    // The emitted symbol of the function being lowered right now. A module
    // constant must not resolve to ITSELF from inside its own body: `let
    // Monday = Monday` in `module Days` aliases the OUTER `Monday`, and
    // resolving the right-hand side to `Days.Monday/0` makes it read itself
    // forever (spec/module_self_alias.kex).
    std::string currentFunctionSymbol;
    // Receiver type of the make block currently being lowered. Record field
    // names are not globally unique, so `this.field` must select the layout
    // owned by this type rather than the first same-named field in the file.
    std::string currentMakeType;
    // Whether the checker's types hold for every call of the clause being
    // lowered (typesHoldThroughout). Where they do not, provenOf proves
    // nothing.
    bool trustsTypes = true;
    // The `serving` block whose functions are being lowered, for a slot's `::>`
    // declaration; null elsewhere.
    const ast::MakeDef* currentServing = nullptr;
    // While a slot's body is lowered: its exit tag (`kex_slot`, `kex_reply`,
    // `kex_async`, `kex_async_stop`), the statement list whose last statement
    // leaves the slot, and what that statement's value becomes there. Every
    // exit leaves as {Tag, Value, New}, New being `new` as it is at that exit
    // (kex_intrinsic_process:slot_result).
    std::string slotExitTag;
    const std::vector<ast::ExprPtr>* slotTailBody = nullptr;
    std::function<ExprPtr(ExprPtr)> slotTail;
    // Loaded external modules from KexI registry (/load).
    const ExternalModules* externalModules = nullptr;
    // Lowering the prelude itself: its `to` conversions are what other
    // units' fall back to, so they forward among themselves instead.
    bool lowersPrelude = false;
    // See LowerContext: `checked`, `forBeam`.
    bool typesHold = true;
    bool forBeam = true;
    // The checked program (src/hir/): what each call is, decided once by
    // semantic analysis. Null when lowering an unchecked program.
    const hir::Program* hir = nullptr;
    // An operator the checker decided on the left operand's own type
    // (`decision`, an Operator target): that type's implementation, called
    // directly.
    auto lowerDecidedOperator(const ast::BinaryOp& n, const hir::Target& decision) -> ExprPtr;
    // The checker's static type for `expr` (null when it has none).
    // Lexical source binding -> trait -> hidden dictionary IR binding.
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> traitDictionaries;
    // The types the function being lowered was passed, by letter (`A` in
    // `total(A is Monoid => …)`): each a hidden parameter holding the type's
    // atom, which `A.identity` dispatches on (§12 step 7).
    std::unordered_map<std::string, std::string> typeParameterVars;
    // One hidden parameter of a function, after its explicit ones. A
    // function's list keeps the order every call passes them in: trait
    // dictionaries, types, the capability context (§12 step 7).
    struct ImplicitParameter {
        enum class Kind { Dictionary, ReceiverDictionary, Type, Context };
        Kind kind;
        // A dictionary's trait, or a type's letter.
        std::string name;
        // A Dictionary's explicit parameter, by position.
        std::size_t parameter = 0;
    };
    std::unordered_map<std::string, std::vector<ExternalModules::TraitFunction>> traitFunctions;
    // ADT/variant type → its tag names (e.g. Optional → {"Just","None"}). Used
    // by the dispatcher to wildcard-match any variant of a type, not just the
    // type name itself (which isn't set as element(1) on any variant value).
    std::unordered_map<std::string, std::vector<std::string>> typeVariantTags;
    // Nullary variant tags (no payload) — dispatched as atoms, not tuples.
    std::unordered_set<std::string> nullaryVariantTags;
    // Each ADT's own payload arity per tag, keyed by (type identity, tag).
    // `nullaryVariantTags` and `variantArity` hold one answer per tag, but two
    // types may share a constructor name with different payloads (the
    // prelude's `WriteFailed(String)` and `FS.WriteFailed(path, reason)`):
    // a dispatcher clause for one type must match that type's shape.
    std::map<std::pair<std::string, std::string>, int> typeVariantArity;
    // The tags of each type an imported unit declares (the prelude's
    // `Ordering`, `TimeUnit.TimeUnit`), each with whether it is nullary. Kept
    // apart from `typeVariantTags`, which says what this module declares: an
    // overload on one of them guards with these, where it took every value.
    std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> externalTypeVariants;
    // Every variant tag of every ADT (flat).
    std::unordered_set<std::string> variantTagSet;
    // What the constructor `name` written at `site`, a call or a name, is at run
    // time: with the module of the type the checker decided it builds.
    template <class Site>
    auto constructorTag(const Site& site, const std::string& name) const -> std::string {
        const auto& target = hir->targetOf(site);
        return target.kind == hir::TargetKind::Constructor
                   ? kex::mangle::constructorTag(target.owner, name)
                   : name;
    }
    auto structuredTypeLiteral(const semantic::StructuredType& type) -> ExprPtr;

    auto runtimeError(const std::string& msg) -> ExprPtr;
    // `file:line:col: ` for the expression being lowered, which a fault raised
    // there starts with; "" in the stdlib's own source, whose faults name the
    // place of the program's call that led there instead (locateLibraryCall).
    auto faultPrefix() const -> std::string;
    // Whether the expression at `at` is the program's, not the stdlib's.
    auto lowersProgramSource(const SourceLocation* at) const -> bool;
    // `lowered`, the lowering of a call the program wrote at `at` (a function
    // call, a tagged literal, a type's operator), with the call it ends in
    // marked with that place when it leads into library code
    // (Call::faultSite).
    auto locateLibraryCall(ExprPtr lowered, const SourceLocation* at) -> ExprPtr;
    auto locateCapture(ExprPtr lowered, const SourceLocation* at) -> ExprPtr;

    // `overloadKey` spells the parameter types of the overload the checker
    // selected (`String`), so a stand-in's same-arity overloads each have a
    // runtime name (kexhq/kex#623); empty when the call names none.
    auto capabilityDispatchLowered(
        const std::string& capability,
        const std::string& function,
        std::vector<ExprPtr> loweredArgs,
        std::vector<Binding>& binds,
        const std::function<ExprPtr(std::vector<ExprPtr>)>& directCall,
        const std::string& overloadKey = {}) -> ExprPtr;

    auto isCapabilityModule(const std::string& name) const -> bool;
    auto checkedCallModule(const ast::DotCall& n) const -> std::string;

    auto capabilityInterfaceHas(const std::string& capability, const std::string& function) const
        -> bool;

    auto currentContext() -> ExprPtr;
    auto callNeedsContext(const std::string& name, int arity) const -> bool;
    auto externalConstant(const ast::Expr& reference, const std::string& name) -> ExprPtr;

    auto externalCallExpr(
        const std::string& qualKey,
        const std::string& atom,
        const std::string& beamFunction,
        int arity,
        std::vector<ExprPtr> args) -> ExprPtr;
    // A call to the overload of another unit's function the checker selected,
    // when no value tells it from its siblings (Signature::overloadFunction):
    // emitted at its source arity, and given the capability context when it
    // is foul, as the unit that declares it calls it. Null for any other
    // selection (kexhq/kex#1495).
    auto overloadCallExpr(
        const semantic::Signature* selected, const std::string& atom, std::vector<ExprPtr>& args)
        -> ExprPtr;
    auto localCallExpr(const std::string& name, std::vector<ExprPtr> args) -> ExprPtr;
    auto ownsFunction(const std::string& typeName, const std::string& function) const -> bool;

    auto localCall(const std::string& name, std::vector<ExprPtr> args) -> Call;

    auto
    undefinedFunction(const std::string& function, ExprPtr receiver, const std::string& hint = {})
        -> ExprPtr;

    auto undefinedFunctionOrField(const ast::DotCall& n, ExprPtr receiver) -> ExprPtr;

    auto unknownNamedArgument(const std::string& qualified, const std::string& label) -> ExprPtr;

    static auto opSymbol(TokenType t) -> std::string;

    // Every type a `make` block is for, each by its identity as the checker
    // resolved the target (`Units.SI.SIPrefix`; one per member of a union
    // target). Never empty: an unnameable target yields "".
    static auto makeTargetNameList(const hir::Program& hir, const ast::MakeDef& make)
        -> std::vector<std::string>;
    // SSA renaming: Kex source name → its current IR variable name. A `let`/
    // `var`/reassignment introduces a fresh name and updates this; Identifier
    // lowering consults it. Function params map to themselves (the emitter
    // uppercases). This is the SSA construction the string emitter did via
    // m_varSubst, now done once in the lowering pass.
    std::unordered_map<std::string, std::string> subst;
    // A dynamic field read evaluates its receiver once, then shares that
    // value with the ordinary UFCS fallback without changing AST identities
    // used by the checker's resolved-call and expression-type tables.
    std::unordered_map<const ast::Expr*, std::string> loweredReceivers;
    // Local (Kex source) name -> the plain top-level function it was bound
    // from via a bare `~name` capture (`let f = ~greet`), so a named-arg
    // call through `f` can reorder by `greet`'s real parameter names instead
    // of the call site's written order (kexhq/kex#309). Best-effort: not
    // snapshotted alongside `subst` at branch points, so a stale entry can
    // leak across sibling branches — harmless, since it is only consulted
    // for a name that is ALSO still a lexical local at the call site.
    std::unordered_map<std::string, std::string> curryOrigin;

    auto fresh(const std::string& hint = "T") -> std::string;

    auto currentName(const std::string& kexName) -> std::string;

    // Clone an ATOMIC expr (Var/Lit) — used when an operand must appear in
    // several positions (e.g. operator-overload dispatch). Only atomic nodes
    // are ever cloned, so this stays trivial.
    // Produce a fresh copy of an atomic (Var/Lit) expression. All call sites
    // pass a result of atomize/atomize_ir, which is guaranteed to be Var or Lit.
    // To work around a GCC-specific issue where a unique_ptr argument appears
    // null due to indeterminate function-parameter initialization ordering, we
    // store the atomic identity (name or lit value) eagerly and reproduce it on
    // demand rather than reading through the pointer at clone-time.
    struct AtomicRef {
        std::string name;
        std::optional<Lit> lit;
        auto get() const -> ExprPtr {
            if (!name.empty()) {
                return var(name);
            }
            if (lit) {
                auto e = std::make_unique<Expr>();
                e->node = *lit;
                return e;
            }
            return var("_clone_bug");
        }
    };
    auto snap(const ExprPtr& e) -> AtomicRef;

    auto clone(const ExprPtr& e, const char* site = "?") -> ExprPtr;

    auto wrapLets(std::vector<Binding>& binds, ExprPtr body) -> ExprPtr;

    static auto isAtomic(const Expr& e) -> bool;

    auto atomize(const ast::ExprPtr& e, std::vector<Binding>& binds) -> ExprPtr;

    auto opOf(TokenType t) -> Op;

    static auto isOrderingOp(Op op) -> bool;

    static auto orderingFunction(Op op) -> std::string;

    // The symbol of the module constant the checker resolved `reference` to
    // (referencedConstantOf), or "" when it names none, or the constant
    // being defined.
    auto constantSymbolOf(const ast::Expr& reference) const -> std::string;

    auto lowerFieldDefault(const RecordInfo& info, const ast::ExprPtr& e) -> ExprPtr;
    auto omittedField(
        const std::string& recordName,
        const RecordInfo& info,
        size_t field,
        std::vector<Binding>& binds) -> ExprPtr;

    // ---- Expression lowering ---------------------------------------------
    auto lower(const ast::ExprPtr& e) -> ExprPtr;
    // `lower` without the LowerError location bookkeeping.
    auto lowerNode(const ast::ExprPtr& e) -> ExprPtr;

    static auto curryOp(const std::string& name) -> std::optional<Op>;
    auto lowerNameAsUfcsFun(const std::string& name, const std::vector<ast::ExprPtr>& args)
        -> ExprPtr;

    auto lowerCurry(const ast::Expr& e, const ast::CurryExpr& n) -> ExprPtr;

    auto clauseNames(const ast::FunctionClause* clause, const std::vector<std::string>& fallback)
        -> std::vector<std::string>;

    auto blockFitsExactOverload(const std::string& key, size_t count) const -> bool;

    auto fillOmittedArguments(const std::vector<std::string>& defaults, std::vector<ExprPtr>& slots)
        -> void;

    // The arguments a call leaves out, which the callee fills in from its own
    // defaults: those of `clause`, or without one of the function `name`.
    auto fillDefaultSlots(
        const std::string& name,
        std::vector<ExprPtr>& slots,
        const ast::FunctionClause* clause = nullptr) -> void;

    // The same for a call of the function the checker selected, by position.
    // False when it selected none.
    // Whether a block written after `before` arguments goes to the next
    // parameter, those after it left to their defaults (`apply(3) { … }` of
    // `apply(x, f, by = 2)`).
    static auto blockTakesNext(const semantic::Signature& selected, std::size_t before) -> bool;
    auto passOmittedArguments(std::vector<ExprPtr>& args, const semantic::Signature* selected)
        -> bool;

    auto
    nextExtendingModule(const std::string& function, const std::string& typeName, int arity) const
        -> std::string;

    auto makeFunctionFor(const ast::DotCall& n) const -> const MakeFunction*;

    auto decidedFieldPosition(const ast::DotCall& n) -> std::optional<int>;
    auto staticFieldRead(const ast::DotCall& n) -> ExprPtr;
    auto staticFieldCall(const ast::DotCall& n) -> ExprPtr;

    auto typeOwnsStaticFunction(const std::string& type, const std::string& function) const -> bool;

    auto selectedMakeFunction(const ast::DotCall& n) const -> const MakeFunction*;
    auto lowerResolvedCall(
        const ast::DotCall& n,
        const semantic::ResolvedCallTarget& target,
        const std::string& capabilityTarget) -> ExprPtr;
    auto lowerServerSlotCall(const ast::DotCall& n, const semantic::ResolvedCallTarget& target)
        -> ExprPtr;
    auto serverFunctionCall(const ast::DotCall& n, const std::string& serverType) const -> bool;
    auto lowerValueReceiverCall(const ast::DotCall& n) -> ExprPtr;
    auto lowerRuntimeCall(const ast::DotCall& n, const std::string& path) -> ExprPtr;
    // A foreign call's result (`call`, the lowered `n`) in the Kex
    // representation of the type the checker gave `site`.
    static auto isRuntimeCall(const hir::Target& target) -> bool;
    auto wrapRuntimeResult(const ast::Expr& site, ExprPtr call) -> ExprPtr;
    auto lowerConversion(const ast::DotCall& n, const std::string& target) -> ExprPtr;
    // `x.is?(T)`: x against each of `tested` (comma-separated), as a type
    // pattern tests it.
    auto lowerTypeTest(const ast::DotCall& n, const std::string& tested) -> ExprPtr;
    auto lowerProcessSpawn(const ast::DotCall& n, const std::string& stateType) -> ExprPtr;
    auto lowerSupervisorRegister(const ast::DotCall& n, const std::string& stateType) -> ExprPtr;
    auto spawnServingCall(ExprPtr state, const std::string& stateType, ExprPtr context) -> ExprPtr;
    auto lowerTypeOf(const ast::DotCall& n, const semantic::StaticTypeAnswer& answer) -> ExprPtr;
    auto lowerTraitDictionaryCall(const ast::DotCall& n) -> ExprPtr;
    auto implementorTraitCall(const ast::DotCall& n) -> ExprPtr;
    auto thisFieldRead(const ast::DotCall& n) -> ExprPtr;
    auto lowerModuleFunctionCall(
        const ast::DotCall& n, const std::string& module, const std::vector<std::string>& path)
        -> ExprPtr;
    auto lowerTypeNamespaceCall(const ast::DotCall& n, const ast::UpperIdentifier& type) -> ExprPtr;

    auto receiverOwner(const ast::DotCall& n) const -> std::string;
    // The receiver type's own implementation of a call, where the run-time
    // dispatch cannot reach it (see the definition): which reason applied,
    // and the symbol to call.
    struct OwnImplementation {
        enum class Reason { None, DistinctType, ModuleFunction };
        Reason reason = Reason::None;
        std::string symbol;
    };
    auto ownImplementationOf(const ast::DotCall& n) const -> OwnImplementation;
    // Whether `owner`'s own `make` declares `function` foul at `arity`, the
    // receiver counted: a call to its implementation by name then takes the
    // capability context.
    auto makeFunctionIsFoul(const std::string& owner, const std::string& function, int arity) const
        -> bool;
    auto ownerNameOf(const std::string& type) const -> std::string;
    // The symbol a `make` function of `typeName` is emitted under, from its
    // declaration; definitions and the calls the checker bound to it alike.
    auto makeFunctionSymbol(
        const ast::FunctionDef& function, const std::string& typeName, size_t sourceArity) const
        -> std::string;
    // The name `owner`'s implementation of `function` is emitted under when
    // several types define it (`count/List`), or nullopt when it keeps the
    // bare name or an argument-overloaded one. Definitions and direct calls
    // both name it through this, so the two cannot disagree.
    auto collidingImplementationName(
        const std::string& function, const std::string& owner, size_t sourceArity) const
        -> std::optional<std::string>;
    // Whether every clause of `function` binds its parameters by plain name —
    // none matches on an argument (`to(String)`), so calling its
    // implementation directly means the same as going through the dispatcher.
    auto takesPlainParameters(const std::string& function, const std::string& owner) const -> bool;

    auto placeFunctionArguments(
        const ast::DotCall& n, const MakeFunction& function, std::vector<Binding>& binds)
        -> std::vector<ExprPtr>;

    auto lowerFunctionCall(const ast::Expr& e, const ast::FunctionCall& n) -> ExprPtr;

    // Receiver-call and stdlib compatibility resolution. Unknown forms fail
    // explicitly rather than silently emitting a nonexistent function.
    // Set while lowering a mutating `!` call's VALUE (the rebind itself is
    // handled by the enclosing statement — see lowerBodyFrom/loop handling).
    bool m_lowerMutatingAsValue = false;

    auto makeTraitDictionary(const std::string& trait, const ast::Expr& value) -> ExprPtr;
    // The value passed for a type a callee needs: the type's atom, or the one
    // this function was passed (§12 step 7).
    auto typeArgumentExpr(const semantic::TypeArgument& argument) -> ExprPtr;
    // `types` appended to the call `lowered` makes, found past the bindings
    // its arguments were atomized into.
    auto appendTypeArguments(ExprPtr& lowered, const std::vector<semantic::TypeArgument>& types)
        -> void;
    // The call whose types are being appended: lowered again without them,
    // that call alone (not the calls among its arguments, `inc(inc(m))`).
    const void* m_passingTypesFor = nullptr;

    auto makeTraitDictionaryFor(const std::string& trait, const std::string& concreteType)
        -> ExprPtr;

    auto makeDictionaryWrapper(const FunDef& def) -> std::optional<FunDef>;

    static auto modulePath(const ast::Expr& e, std::vector<std::string>& out) -> bool;

    auto lowerDotCall(const ast::DotCall& n) -> ExprPtr;
    auto lowerLetterReceiverCall(const ast::Expr& e, const ast::DotCall& n) -> ExprPtr;
    auto lowerLetterReceiverCall(
        const ast::Expr& e,
        const std::vector<ast::ExprPtr>& args,
        const std::optional<ast::ExprPtr>& block) -> ExprPtr;

    auto lowerDotCallImpl(const ast::DotCall& n) -> ExprPtr;
    auto lowerDotCallBody(const ast::DotCall& n) -> ExprPtr;
    // Marks the call `lowered` ends in with the record the checker proved
    // `n`'s receiver is (Call::receiver).
    static auto valueKindOf(const semantic::Type& type) -> ValueKind;
    // What a value of `type` is known to be (Proven): its kind, else the
    // record it is. Nothing for a null type.
    auto provenOf(const semantic::TypePtr& type) const -> Proven;
    // The Type of a value of `type`: Any for a type not known, a trait, a
    // union, a function or a tuple. Null is not known.
    auto typeOfValue(const semantic::TypePtr& type) const -> Type;
    // The same of a type by its identity, and of a record's field as its
    // declaration has it.
    auto typeNamed(const std::string& identity) const -> Type;
    auto typeOfField(const std::string& record, const std::string& field) const -> Type;
    // Puts what the checker typed `clause` as on `lowered`, whose first
    // `receivers` parameters the clause does not write.
    auto noteClauseTypes(
        const ast::FunctionDef& function,
        const ast::FunctionClause& clause,
        std::size_t receivers,
        FunClause& lowered) const -> void;
    static auto typesHoldThroughout(const ast::FunctionClause& clause) -> bool;
    static auto forgetProven(Pattern& p) -> void;
    auto noteProvenArgument(const ast::FunctionCall& n, Expr& lowered) -> void;
    auto noteProvenReceiver(const ast::DotCall& n, Expr& lowered) -> void;
    // A literal `X.module.supports?(:f)` / `X.module.supported?` folded for
    // the BEAM (#856); null for any other call, or when it cannot fold.
    auto foldModuleCall(const ast::DotCall& n) -> ExprPtr;

    auto lowerRecordConstruction(const ast::Expr& e, const ast::RecordConstruction& n) -> ExprPtr;
    // The record the checker typed `e` as, or "".
    auto recordTypeOf(const ast::Expr& e) const -> std::string;

    auto lowerParsedInterpolatedString(
        const std::vector<std::string>& stringParts, const std::vector<ast::ExprPtr>& values)
        -> ExprPtr;

    // ---- IR construction helpers -----------------------------------------
    auto litInt(std::int64_t v) -> ExprPtr;
    auto sourceLocationTuple() -> ExprPtr;
    auto one(ExprPtr a) -> std::vector<ExprPtr>;
    auto two(ExprPtr a, ExprPtr b) -> std::vector<ExprPtr>;
    auto three(ExprPtr a, ExprPtr b, ExprPtr c) -> std::vector<ExprPtr>;
    auto atomize_ir(ExprPtr e, std::vector<Binding>& binds) -> ExprPtr;
    mutable std::unordered_set<std::string> foulBackendTargets;
    // Module+function+arity combinations positively known to be PURE, which
    // veto the name-level foul mark above.
    mutable std::unordered_set<std::string> pureBackendTargets;
    mutable bool foulBackendTargetsBuilt = false;
    auto isFoulBackendTarget(const std::string& mod, const std::string& fn, int arity) -> bool;

    static auto foulKey(const std::string& mod, const std::string& fn) -> std::string;
    static auto foulKey(const std::string& mod, const std::string& fn, int arity) -> std::string;

    auto callE(std::string mod, std::string fn, int arity, std::vector<ExprPtr> args) -> ExprPtr;
    // A receive's `after timeout:` value as the milliseconds Core Erlang waits:
    // an Integer literal as it is, anything else (a Duration, an Integer
    // variable, `:infinity`) through `kex_intrinsic_time:timeout_ms`.
    auto lowerReceiveTimeout(const ast::ExprPtr& timeout) -> ExprPtr;
    auto intrin(Op op, std::vector<ExprPtr> args, Operands operands = Operands::Unknown) -> ExprPtr;

    auto withTestSummary(ExprPtr body) -> ExprPtr;

    // Payload arity per ADT variant tag (nullary variants lower to atoms and
    // never need display info).
    std::unordered_map<std::string, int> variantArity;
    std::unordered_map<std::string, std::string> variantOwner;
    // Every (tag, arity) a variant is declared with, and its type. Two types
    // may share a constructor name (`InvalidEscape` is JSON's and URI's), and
    // the two maps above keep only one of them; at run time the arity of the
    // value tells them apart.
    std::map<std::pair<std::string, int>, std::string> variantShapes;

    // `built`: the record and variant tags this module's code constructs
    // (collectBuiltTags), the only ones of another module's it registers.
    auto registryOf(
        const std::string& moduleName, const BuiltTags& built, const std::vector<FunDef>& functions)
        -> ExprPtr;
    // The entries of the registry's `kex_trait_functions` table.
    auto traitFunctionEntries(const std::string& moduleName, const std::vector<FunDef>& functions)
        -> std::vector<ExprPtr>;
    // `kex_io:call_field_or_fail`: a function of the receiver's type found at
    // run time, or its field holding one, or the fault.
    auto callByRuntimeType(
        ExprPtr receiver,
        const std::string& name,
        std::vector<ExprPtr> args,
        const std::string& location,
        ExprPtr context) -> ExprPtr;

    // ---- Constructors -----------------------------------------------------
    auto makeLet(std::string name, ExprPtr value, ExprPtr body) -> ExprPtr;
    // `test` is what the pattern leaves to a guard (withTypeGuards).
    auto makeMatch1(
        ExprPtr subject,
        PatternPtr pattern,
        ExprPtr body,
        std::optional<ExprPtr> test = std::nullopt) -> ExprPtr;
    // The pattern of a receive clause. A constant it names is read into
    // `constants`, for the receive to bind before it waits.
    auto lowerReceivePattern(
        const ast::MatchClause& clause, std::vector<Binding>& constants, ReceiveClause& out)
        -> void;
    static auto irIsBoolean(const ExprPtr& e) -> bool;

    auto truthyTest(ExprPtr cond) -> ExprPtr;

    auto matchBool(ExprPtr cond, ExprPtr thenE, ExprPtr elseE) -> ExprPtr;
    // Whether `v` is a tuple tagged `tag`, as a guard: each step runs once the
    // one before holds (`()` is a tuple with no tag to read).
    auto taggedTuple(const AtomicRef& v, const std::string& tag) -> ExprPtr;

    // ---- Patterns ---------------------------------------------------------
    auto wildPat() -> PatternPtr;

    // ---- Guards -------------------------------------------------------------
    // A match written in source, for the `guards` pass to expand.
    auto sourceMatch(std::vector<ExprPtr> subjects, std::vector<MatchClause> clauses) -> ExprPtr;

    // Rescue arms with `when` guards or type tests cannot stay native:
    // the emitter drops TryCatch clause guards, so wrap the arms in one
    // catch-all whose body is the guard expansion with a rethrow failure.
    // Guardless arms pass through untouched. Matches the walker, whose
    // rescue guards skip only on literal `false` (unlike match).
    auto expandRescueGuards(std::vector<MatchClause> clauses) -> std::vector<MatchClause>;

    auto fieldAccess(const std::string& fname, ExprPtr base) -> ExprPtr;
    auto fieldAccessIn(const std::string& typeName, const std::string& fname, ExprPtr base)
        -> ExprPtr;
    // Whether a record pattern only names fields, at any depth, which plain
    // reads bind: `{ x: 0, y }` tests one too.
    static auto bindsOnlyNames(const ast::RecordPattern& pattern) -> bool;
    void destructureRecordPattern(
        const std::string& baseVar,
        const ast::RecordPattern& rp,
        std::vector<std::pair<std::string, ExprPtr>>& prefix);
    void collectRecordBindings(const ast::RecordPattern& rp, std::vector<std::string>& names);
    auto wrapRecordPattern(const std::string& baseVar, const ast::RecordPattern& rp, ExprPtr body)
        -> ExprPtr;
    // The test a function head puts in its guard for `rp`'s refutable fields.
    auto recordFieldTest(const ast::RecordPattern& rp, const Expr& base) -> ExprPtr;
    auto anonymousRecordCandidates(const ast::RecordPattern& rp) -> std::vector<std::string>;
    auto anonymousRecordTest(const std::string& subject, const ast::RecordPattern& rp) -> ExprPtr;
    auto anonymousFieldRead(
        const std::string& subject, const std::vector<std::string>& tags, const std::string& field)
        -> ExprPtr;
    // Binds the pattern's fields around `body`. A field pattern that does not
    // match raises "pattern mismatch", or, given `onMiss`, answers it.
    auto wrapAnonymousRecordPattern(
        const std::string& subject,
        const ast::RecordPattern& rp,
        ExprPtr body,
        const std::function<ExprPtr()>& onMiss = nullptr) -> ExprPtr;
    // Whether a field pattern can fail to match (`{ name: "root" }`), so the
    // fields decide whether the record matches, not only its shape.
    static auto anonymousRecordCanMiss(const ast::RecordPattern& rp) -> bool;
    static auto anonymousRecordPattern(const std::vector<ast::PatternPtr>& pats)
        -> const ast::RecordPattern*;
    auto topLevelPatternBinding(const ast::LetExpr& le, const std::string& name) -> ExprPtr;
    // Type tests contributed by `name : Type` patterns in the clause being
    // lowered, waiting to be folded into its guard.
    std::vector<ExprPtr> pendingTypeGuards;
    // Within a receive clause's pattern: where the constants it names are
    // bound, and the comparisons with them (lowerReceivePattern).
    std::vector<Binding>* receiveConstants = nullptr;
    std::vector<ExprPtr> receiveTests;

    auto withTypeGuards(ExprPtr existing) -> std::optional<ExprPtr>;

    auto lowerPattern(const ast::PatternPtr& p) -> PatternPtr;

    // ---- Control flow -----------------------------------------------------
    auto lowerBodyScoped(const std::vector<ast::ExprPtr>& body) -> ExprPtr;

    auto lowerIf(const ast::IfExpr& n) -> ExprPtr;
    // `lowerBranch` lowers a branch's body in a scope of its own, and
    // `lowerNone` what an `if` without `else` gives when no branch is taken.
    using BranchLowering = std::function<ExprPtr(const std::vector<ast::ExprPtr>&)>;
    auto lowerIf(
        const ast::IfExpr& n,
        const BranchLowering& lowerBranch,
        const std::function<ExprPtr()>& lowerNone) -> ExprPtr;
    auto lowerIfLet(
        const ast::IfExpr& n,
        const std::function<ExprPtr()>& lowerThen,
        const std::function<ExprPtr()>& lowerElse) -> ExprPtr;

    // `lowerArm` lowers an arm's body, its pattern's names bound: `lower`, or
    // what a match that ends a slot or runs in a loop does with each arm.
    using ArmLowering = std::function<ExprPtr(const ast::ExprPtr&)>;
    auto lowerMatch(const ast::MatchExpr& n) -> ExprPtr;
    auto lowerMatch(const ast::MatchExpr& n, const ArmLowering& lowerArm) -> ExprPtr;

    auto lowerReceive(const ast::ReceiveExpr& n) -> ExprPtr;

    // The match without a range arm, and with one; `subject` is its subject,
    // lowered.
    auto lowerPlainMatch(const ast::MatchExpr& n, ExprPtr subject, const ArmLowering& lowerArm)
        -> ExprPtr;
    auto lowerRangeMatch(const ast::MatchExpr& n, ExprPtr subject, const ArmLowering& lowerArm)
        -> ExprPtr;
    // A range pattern on a number or a Char asks whether the value is within
    // its literal bounds (kexhq/kex#880): the test on `v`, a side written `_`
    // left open. Null when a bound is neither.
    auto rangeMembershipTest(const ast::RangePattern& range, const std::string& v) -> ExprPtr;
    // Whether the checker typed `subject` a number or a Char, so a range
    // pattern on it is a membership test rather than a Range taken apart.
    auto scalarRangeSubject(const ast::Expr& subject) const -> bool;

    // ---- Loops ------------------------------------------------------------
    void collectMutated(const ast::ExprPtr& e, std::unordered_set<std::string>& out);
    // A body's statements, in order: a name a `let` or `var` there declares
    // is the body's own from then on, so reassigning it mutates nothing
    // outside.
    void
    collectBodyMutated(const std::vector<ast::ExprPtr>& body, std::unordered_set<std::string>& out);
    // Assignments nested in a statement's plainly evaluated positions (call
    // arguments, operands, literals), bound ahead of it into `binds`; each
    // node then lowers as its bound name. Returns the (name, SSA name) the
    // statement leaves each assigned variable at, in assignment order.
    auto hoistNestedAssignments(const ast::ExprPtr& statement, std::vector<Binding>& binds)
        -> std::vector<std::pair<std::string, std::string>>;
    // `statement`, the assignment `assignment`, bound to a fresh name for
    // `rest`: an assignment nested in its value (`a = b = 1`) first.
    auto bindAssignment(
        const ast::ExprPtr& statement,
        const ast::AssignExpr& assignment,
        const std::function<ExprPtr()>& rest) -> ExprPtr;
    // A statement with its nested assignments hoisted, followed by `rest`
    // (null when it is the last statement, whose value it then is).
    auto lowerStatementThen(
        const ast::ExprPtr& statement,
        const std::function<ExprPtr()>& rest,
        const std::function<ExprPtr(ExprPtr)>& finish = {}) -> ExprPtr;
    std::unordered_map<const ast::AssignExpr*, std::string> hoistedAssignments;
    // A statement passing a block that reassigns variables of the code around
    // it, threaded through `kex_intrinsic_fun:threadState` (lowering_body).
    auto reassigningBlocks(const ast::Expr& e, std::vector<std::string>& vars)
        -> std::vector<const ast::Lambda*>;
    auto lowerStatefulBlock(const ast::Lambda& block, const std::vector<std::string>& vars)
        -> ExprPtr;
    auto lowerThreadedStatement(const ast::ExprPtr& e, const std::function<ExprPtr(ExprPtr)>& rest)
        -> ExprPtr;
    // The blocks lowerThreadedStatement passes, each as the variable it names.
    std::unordered_map<const ast::Lambda*, std::string> threadedBlocks;

    auto requireNoOuterMutation(const std::vector<ast::ExprPtr>& body, const char* what) -> void;

    auto stateExpr(const std::vector<std::string>& mutVars) -> ExprPtr;
    auto loopExit(const std::string& loopFn, const std::vector<std::string>& mutVars) -> ExprPtr;
    // The loops that are the last statement of their body.
    std::set<std::string> lastLoops;
    auto withoutValue(const ast::Expr& last, ExprPtr lowered) -> ExprPtr;
    // What is made of a value lowered in tail position.
    using ValueAnswer = std::function<ExprPtr(ExprPtr)>;
    static auto isConditional(const ast::Expr& e) -> bool;
    auto reassignedAround(const ast::ExprPtr& e) -> std::vector<std::string>;
    auto pairedWithState(const std::vector<std::string>& vars) -> ValueAnswer;
    auto bindPaired(ExprPtr paired, const std::vector<std::string>& vars, const ValueAnswer& rest)
        -> ExprPtr;
    auto lowerValueBody(
        const std::vector<ast::ExprPtr>& body,
        const std::vector<std::string>& vars,
        const ValueAnswer& answer) -> ExprPtr;
    auto lowerValue(
        const ast::ExprPtr& e, const std::vector<std::string>& vars, const ValueAnswer& answer)
        -> ExprPtr;
    auto lowerWithAround(const ast::WithExpr& e, const std::function<ExprPtr()>& lowerInner)
        -> ExprPtr;
    auto lowerTryingAround(
        const ast::TryingExpr& e, const BranchLowering& lowerBranch, const ArmLowering& lowerArm)
        -> ExprPtr;
    auto tailCall(const std::string& loopFn, const std::vector<std::string>& mutVars) -> ExprPtr;

    auto lowerBindingValue(const ast::LetExpr& le) -> ExprPtr;

    auto loopControl(
        const ast::ExprPtr& e, const std::string& loopFn, const std::vector<std::string>& mutVars)
        -> ExprPtr;

    auto lowerLoopBodyFrom(
        const std::vector<ast::ExprPtr>& body,
        size_t i,
        const std::string& loopFn,
        const std::vector<std::string>& mutVars,
        const std::function<ExprPtr()>& onEnd,
        size_t end = static_cast<size_t>(-1)) -> ExprPtr;

    auto lowerLoopArmU(
        const ast::ExprPtr& arm,
        const std::string& loopFn,
        const std::vector<std::string>& mutVars,
        const std::function<ExprPtr()>& armEnd) -> ExprPtr;

    auto lowerMutatingAsValue(const ast::DotCall& mc) -> ExprPtr;

    auto lowerAssignmentValue(const ast::AssignExpr& assignment) -> ExprPtr;

    auto lowerLoopCore(
        const std::vector<ast::ExprPtr>& loopBody,
        const ast::ExprPtr* cond,
        bool restIsLast,
        const std::function<ExprPtr()>& mkRest,
        const std::optional<std::string>* counterVar = nullptr) -> ExprPtr;
    auto lowerLoopStmt(
        const std::vector<ast::ExprPtr>& loopBody,
        const ast::ExprPtr* cond,
        const std::vector<ast::ExprPtr>& outer,
        size_t outerStart,
        const std::optional<std::string>* counterVar = nullptr) -> ExprPtr;

    auto lowerExternalImportCall(const ast::FunctionCall& n, const std::string& qualKey) -> ExprPtr;

    // ---- Body lowering ----------------------------------------------------
    auto lowerBody(const std::vector<ast::ExprPtr>& body) -> ExprPtr;
    auto lowerBodyFrom(const std::vector<ast::ExprPtr>& body, size_t i) -> ExprPtr;

    // ---- Rescue -----------------------------------------------------------
    auto lowerRescueClauses(const ast::RescueBlock& rescue, bool blockValue = false)
        -> std::vector<MatchClause>;

    auto wrapWithTryCatch(ExprPtr body, const ast::RescueBlock& rescue, bool blockValue = false)
        -> ExprPtr;

    static auto irHasEscapingTryThrow(const ExprPtr& e) -> bool;

    auto wrapPropagateTryError(ExprPtr body) -> ExprPtr;
    // A slot's exit: {Tag, Value, New}. And a `return`'s value, which is one
    // when a slot is being lowered.
    auto slotExit(ExprPtr value) -> ExprPtr;
    auto lowerSlotClause(const ast::FunctionDef& slot, const ast::FunctionClause& clause)
        -> ExprPtr;
    // An `async slot`'s message, `{Name, Args...}`, the request it takes.
    auto slotMessage(const std::string& slot, std::vector<ExprPtr> args) -> ExprPtr;
    // Whether `name` is an `async slot` of the `serving` block being lowered:
    // `~name(args)` there is its message.
    auto servingAsyncSlot(const std::string& name) const -> bool;
    // `self.after(d).slot(args)`: the message, scheduled through the prelude's
    // `Delayed.deliver`, which goes through `Process.Timers`.
    auto lowerDelayedSlotCall(const ast::DotCall& n) -> ExprPtr;
    auto slotReturn(ExprPtr value) -> ExprPtr;
    // The last statement of a slot's body, `if` or `match`: each branch leaves
    // the slot itself, so `new` needs no merging after it. Null for any other.
    auto lowerSlotTailBranching(const ast::ExprPtr& statement) -> ExprPtr;
    // A statement list, or one arm expression, ending the slot.
    auto lowerSlotTailBody(const std::vector<ast::ExprPtr>& body) -> ExprPtr;
    auto lowerSlotTailArm(const ast::ExprPtr& arm) -> ExprPtr;

    // ---- Function / program ----------------------------------------------
    auto lowerParam(const ast::Param& p) -> PatternPtr;
    auto typeNameParameter(const ast::Pattern& p) -> PatternPtr;

    // What a type spelled `written` in the module being lowered says about a
    // value's form, as the checker reads it.
    auto typeTestOf(const std::string& written) const -> semantic::TypeTest;
    // The identity of the type `name` declared in module `scope` (`""` at top
    // level): what every table of types here is keyed by.
    auto identityOf(const std::string& scope, const std::string& name) const -> std::string;
    auto discriminatingType(const std::string& written) const -> bool;

    auto lowerFunctionGroup(
        const std::vector<const ast::FunctionDef*>& group,
        const std::string& implicitThisName = "",
        const std::string& nameOverride = "") -> FunDef;

    // ---- Records ----------------------------------------------------------
    void addFieldAccessor(
        const std::string& field,
        const std::string& record,
        int position,
        int tupleSize,
        bool local);

    void collectRecordLayout(const std::string& name, const std::vector<std::string>& fields);

    void collectRecord(const ast::RecordDef& rec, const std::string& owner = {});

    auto externalPrefixCall(const std::string& name, int arity) const -> std::string;

    // A call the value decides among the providers the checker listed
    // (ResolvedCallTarget::alternatives).
    auto providerChoice(const ast::DotCall& n, const semantic::ResolvedCallTarget& target)
        -> ExprPtr;

    auto fieldAccessorDelegate(const std::string& field, bool& blocked) const
        -> const ExternalModules::ReceiverFunction*;

    auto makeAccessors(
        const std::unordered_set<std::string>& definedFns,
        const std::unordered_set<std::string>& definedFnArities) -> std::vector<FunDef>;

    // ---- Make blocks ------------------------------------------------------
    auto
    lowerMakeGroup(const std::vector<const ast::FunctionDef*>& group, const std::string& typeName)
        -> FunDef;

    static auto primTypeTests() -> const std::unordered_map<std::string, Op>&;
    // The runtime shapes a value of `owner` can have, as `typeGuard` tells
    // them apart (`integer`, `binary`, `tuple:Point`, `atom:None`, ...), or
    // nothing when they are not known. Two owners whose shapes meet cannot
    // both be routed by guard order alone.
    auto runtimeShapes(const std::string& owner) -> std::optional<std::set<std::string>>;
    static auto shapesMeet(
        const std::optional<std::set<std::string>>& a,
        const std::optional<std::set<std::string>>& b) -> bool;

    auto recordGuard(const FieldSlot& slot, ExprPtr v) -> ExprPtr;

    auto adtGuard(const std::vector<std::string>& tags, ExprPtr v) -> ExprPtr;
    // `adtGuard` for tags whose nullary-ness is given with each.
    auto adtGuard(const std::vector<std::pair<std::string, bool>>& tags, ExprPtr v) -> ExprPtr;

    auto typeGuard(const std::string& written, ExprPtr v) -> ExprPtr;
    // typeGuard, holding every element of a list, map, tuple or Optional to
    // its own type too: what a type pattern tests (kexhq/kex#1011).
    auto typePatternTest(const ast::TypeExpr& type, const std::string& v) -> ExprPtr;
    // Whether the value `v` holds passes `test` (semantic::ValueTest): the form
    // of a list, a map or an Optional alone, which a guard may ask, or each
    // value in it too when `whole`. Null when every value passes, or none can be
    // told to fail.
    auto valueTest(const semantic::ValueTest& test, const AtomicRef& v, bool whole) -> ExprPtr;
    // The functions running the tests met again inside themselves, by label.
    std::unordered_map<std::string, std::string> testFunctions;

    // `trustsReceiver`: no test on the first argument, for `name/Owner`,
    // which only a value of that owner reaches.
    auto makeArgumentDispatcher(
        const std::string& name,
        int arity,
        const std::vector<std::pair<std::string, std::vector<std::string>>>& overloads,
        const std::string& fallbackModule = {},
        bool trustsReceiver = false) -> FunDef;

    auto makeDispatcher(
        const std::string& name,
        int arity,
        const std::vector<std::string>& owners,
        const std::string& genericFallback = {},
        const std::string& genericFallbackModule = {},
        int genericFallbackArity = -1,
        bool contextualOwners = false) -> FunDef;

    auto makeListOf(ExprPtr first, ExprPtr second) -> ExprPtr;

    auto appendFieldClauses(const std::string& name, int arity, Match& m) -> void;
};

} // namespace kex::ir
