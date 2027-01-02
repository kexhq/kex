#pragma once

#include "../ast/ast.hxx"
#include "../common/diagnostic_codes.hxx"
#include "decided_call.hxx"
#include "declared_type.hxx"
#include "intrinsics.hxx"
#include "imported_interfaces.hxx"
#include "traits.hxx"
#include "type_test.hxx"
#include "value_test.hxx"
#include "constructors.hxx"
#include "types.hxx"
#include "undefined_codes.hxx"
#include <algorithm>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kex::semantic {

struct Diagnostic;

class ModuleSymbols;

class TypeChecker {
public:
    explicit TypeChecker(const ImportedInterfaces* importedInterfaces = nullptr)
        : m_importedInterfaces(importedInterfaces) {}

    // `entryFiles`: the program's own files (Analyzer::setEntryFiles); what
    // any other merged file declares at its top level is that file's own.
    auto check(
        const ast::Program& program,
        std::vector<Diagnostic>& diagnostics,
        const std::vector<std::string>& entryFiles = {}) -> void;
    auto linkModules(std::set<std::string> modules) -> void {
        m_linkedModules = std::move(modules);
    }

    // Query the inferred type of any expression node after check() has run.
    // Returns nullptr for nodes not visited (e.g. unreachable code).
    auto typeOf(const ast::Expr* expr) const -> TypePtr;
    // `typeOf` widened for presentation: a nullary constructor's type is its
    // own name (`Red`), but what a reader wants to see is the ADT it belongs
    // to (`Colour`). Checking is unaffected — this is display only, and it is
    // the same constructor→owner relation `satisfiesTrait` uses.
    auto displayTypeOf(const ast::Expr* expr) const -> TypePtr;
    // The type a `let` or `var` binds its name to (the declared one, when
    // written), widened as `displayTypeOf` widens. Null when `pattern` binds
    // no single name, or the checker recorded none for it.
    auto displayBindingTypeOf(const ast::Pattern& pattern) const -> TypePtr;
    auto typeMap() const -> const std::unordered_map<const ast::Expr*, TypePtr>&;
    // The type whose implementation answers a trait dictionary for `value`,
    // as printed: the ADT for a constructor's value; "" for a value known
    // only by a trait or a type variable, which its own type answers when it
    // runs.
    auto dictionaryTypeOf(const ast::Expr& value) const -> std::string;
    // The trait a declared parameter type names, or "".
    auto declaredTraitOf(const TypePtr& type) const -> std::string;
    // The binding being mutated by an assignment. Assignment expressions
    // themselves are Void, but tooling still needs the receiver type for
    // hover and member completion on `binding.field = value`.
    auto assignmentTargetTypeOf(const ast::Expr* expr) const -> TypePtr;

    // Names introduced by a PATTERN, with where they were written. Patterns
    // are not expressions, so nothing about `Boxed(b)`'s `b` appears in
    // typeMap and an editor had nothing to say about the binding itself —
    // only about later uses of it.
    struct PatternBinding {
        std::string name;
        SourceLocation location;
        TypePtr type;
    };
    auto patternBindings() const -> const std::vector<PatternBinding>& {
        return m_patternBindings;
    }
    // A field read on an optional whose value has it (`menu.first.name`), which
    // is refused: the record and the field's type, for tooling to show what the
    // refusal is about.
    struct OptionalField {
        std::string record;
        TypePtr type;
    };
    auto optionalFields() const -> const std::unordered_map<const ast::Expr*, OptionalField>& {
        return m_optionalFields;
    }
    // Each key of a record construction, `x` in `Point { x: 1 }`: the record
    // the checker resolved the construction to and the field it names.
    struct RecordKey {
        SourceLocation location;
        std::string record;
        std::string field;
        TypePtr type;
    };
    auto recordKeys() const -> const std::vector<RecordKey>& {
        return m_recordKeys;
    }
    // Each type name written in an annotation, at the name: the type the
    // checker resolved it to (`This` in a `make Box` block is `Box`).
    struct TypeReference {
        SourceLocation location;
        std::string written;
        TypePtr type;
        // The type of the `make` block it is written in, if any: a slot's
        // `Reply<T>` installs a new value of it.
        TypePtr makeType = nullptr;
    };
    auto typeReferences() const -> const std::vector<TypeReference>& {
        return m_typeReferences;
    }
    // The alias `name` is, as the check resolved it: by its identity
    // (`Net.HTTP.Handler`). Null when it is none.
    auto declaredTypeAlias(const std::string& name) const -> TypePtr {
        if (const auto alias = m_typeAliases.find(name); alias != m_typeAliases.end()) {
            return alias->second;
        }
        return nullptr;
    }

    // One `using`: its module as written, and what it brings in.
    struct ImportSelection {
        std::string module;
        std::vector<std::string> onlyNames;
        std::vector<std::string> exceptNames;
        // `using Module, as: Alias`'s alias, so a qualified reference
        // written through it (`Alias.Member`) can be resolved back to
        // `Module.Member` — the identity every other lookup (record fields,
        // function ownership, ...) is keyed by.
        std::optional<std::string> alias;
        // Where it is written.
        SourceLocation location;
    };
    // What tooling reads of a program's names (name_index.hxx), kept only
    // when asked for (setRecordsNames): a build has no use for it.
    // The module an expression is written in and the `using`s in force there.
    struct ScopeContext {
        std::string module;
        std::vector<ImportSelection> imports;
    };
    // The names bound around an expression, and its context.
    struct ScopeNames {
        std::vector<std::string> bound;
        std::size_t context = 0;
    };
    auto setRecordsNames(bool records) -> void {
        m_recordsNames = records;
    }
    // Each expression that names something no scope binds (an identifier, a
    // bare call, a constructor, a tag, a capture), with its context.
    auto nameUses() const -> const std::unordered_map<const ast::Expr*, std::size_t>& {
        return m_nameUses;
    }
    auto scopeNames() const -> const std::unordered_map<const ast::Expr*, ScopeNames>& {
        return m_scopeNames;
    }
    auto scopeContexts() const -> const std::vector<ScopeContext>& {
        return m_scopeContexts;
    }
    // Where the local each name use (an Identifier) means is bound, and the
    // places locals are bound: what go-to-definition answers a local with.
    auto localDefinitions() const -> const std::unordered_map<const ast::Expr*, SourceLocation>& {
        return m_localDefinitions;
    }
    auto bindingSites() const -> const std::vector<std::pair<std::string, SourceLocation>>& {
        return m_bindingSites;
    }
    // What a member completion may offer after a value of `receiver` written
    // where `at` is (an expression whose names were recorded): each name the
    // checker's tables hold for which a call there — `receiver.name(...)`,
    // checked by checkCall under the module and `using`s in force at `at` —
    // is accepted, with the signature it was probed at and the result the
    // call would have. The checker's own answer, not a second lookup by name:
    // an offer is exactly what a check of the call would accept. Runs after
    // the check and leaves no trace of the probes (diagnostics, deferred
    // function reports, bindings).
    struct MemberCompletion {
        std::string name;
        Signature signature;
        TypePtr result;
        bool field = false;
        // A serving slot, called on the Server<State> that runs it.
        bool slot = false;
        // Whether it is declared `foul`. A slot's call is always foul (it
        // sends), so its signature says foul whatever the slot declares.
        bool declaredFoul = false;
    };
    auto memberCompletions(const TypePtr& receiver, const ast::Expr& at)
        -> std::vector<MemberCompletion>;
    // What a completion of a bare name may offer where `at` is: the names
    // bound around it and every name the checker's tables hold that a bare
    // use there reaches (bareNameDeclared, under the module and `using`s in
    // force at `at`). Lowercase locals first is the caller's to decide.
    auto bareCompletions(const ast::Expr& at) -> std::vector<std::string>;
    // An arm a `match` still owes: a member of the subject's sum type or
    // union that no unguarded arm takes. A constructor is written with its
    // payloads (`Circle(r)`), a type member as a type pattern (`s : String`).
    struct OwedArm {
        std::string name;
        std::size_t arity = 0;
        bool type = false;
    };
    // The arms `node` still owes on a subject of type `subject`, in the order
    // its type declares them. Empty when the subject is no sum type or union,
    // or when an unguarded arm takes every value. Completion reads this to
    // write the arms out; it is what the exhaustiveness checks weigh.
    auto owedArms(const ast::MatchExpr& node, const TypePtr& subject) -> std::vector<OwedArm>;
    // A function a `make … implement:` block owes a trait it claims: one the
    // trait requires, gives no default and no block of the type defines (what
    // MissingRequiredFunction reports), its types as written in source.
    // `params` leaves out the receiver; `result` is "" when not determined.
    struct OwedFunction {
        std::string name;
        std::string trait;
        bool foul = false;
        std::vector<std::string> params;
        std::string result;
    };
    // The parameters a call expects of the block it was given, by type: what
    // its signature passed inferBlock, a lone tuple spread across its
    // elements the way a block's parameters take one (`|k, v|` over a Map's
    // entries). Completion reads this to name them. "" for a type not
    // determined; empty when the call expects a block of no parameters, or
    // nothing is known.
    auto blockParameterTypes(const ast::Expr& block) const -> std::vector<std::string>;
    // What each checked `make` block owes, in the order its traits list them.
    // Completion reads this to write the stubs out.
    auto owedFunctions() const
        -> const std::unordered_map<const ast::MakeDef*, std::vector<OwedFunction>>& {
        return m_owedFunctions;
    }
    // What `.try` on a value of `operand` yields: an Optional's or a Result's
    // success payload; null when `.try` does not apply.
    auto tryPayload(const TypePtr& operand) const -> TypePtr;
    // What `candidates` take between them at argument `position`: the union
    // of their parameter types there, or null when one of them is open
    // (generic) there and so takes anything (kexhq/kex#643).
    // The branch type a conditional takes when one branch is known only in
    // part (`[]`, a list of unknown elements) and the next one fully, and
    // fits it: the known one. Null otherwise. Kept as `[Unknown]`, `if c
    // then [] else xs.map {..}` let every later use of the list through.
    auto moreKnownBranch(const TypePtr& held, const TypePtr& next) const -> TypePtr;
    auto overloadsTake(const std::vector<const Signature*>& candidates, std::size_t position) const
        -> TypePtr;
    // The result of a call none of `candidates` takes whole, when an argument
    // is a union each of whose members one of them takes; none otherwise
    // (kexhq/kex#647).
    auto unionArgumentCovered(
        const std::vector<const Signature*>& candidates, const std::vector<TypePtr>& argTypes) const
        -> std::optional<TypePtr>;
    // The list patterns that take a String apart into its characters
    // (`[c | rest]` against a String): the elements bind Chars, the tail the
    // rest of the String. Pattern sugar, decided here; a String is no list.
    // The arguments passed wrapped in `Just`: a plain `T` given for a
    // defaulted `T?` parameter (kexhq/kex#446).
    auto justArguments() const -> const std::unordered_set<const ast::Expr*>& {
        return m_justArguments;
    }
    auto calledTypeValues() const -> const std::unordered_set<const ast::Expr*>& {
        return m_calledTypeValues;
    }
    auto stringPatterns() const -> const std::unordered_set<const ast::Pattern*>& {
        return m_stringPatterns;
    }
    // Type patterns of a list, map or tuple that take every member of their
    // subject's union with that form: tested at run time by the form alone.
    // The patterns that name a constant (`LIMIT =>`): each matches the values
    // equal to it.
    auto constantPatterns() const -> const std::unordered_set<const ast::Pattern*>& {
        return m_constantPatterns;
    }
    auto formOnlyTypePatterns() const -> const std::unordered_set<const ast::Pattern*>& {
        return m_formOnlyTypePatterns;
    }
    auto isTrait(const std::string& name) const -> bool {
        return m_traits.get(name) != nullptr;
    }
    // How much a parameter's type says about what it takes: the one scale
    // every overload rule ranks candidates by (kexhq/kex#1588). Resolved
    // first, so a variable already bound is what it is bound to.
    enum class ParameterKind {
        // A type variable or an unknown: takes anything.
        Open,
        // A trait bound however written (`Number`, `x: Showable`) or a
        // higher-kinded trait's `F<A>`: takes what satisfies it.
        Bound,
        // A type (`Integer`, `[A]`, `Clock`, `A?`): takes that type.
        Concrete,
    };
    auto parameterKind(const TypePtr& type) const -> ParameterKind;
    // The traits `name` builds on, directly (`require:`), by identity.
    auto requiredTraitsOf(const std::string& name) const -> std::vector<std::string> {
        const auto* definition = m_traits.get(name);
        return definition ? definition->requiredTraits : std::vector<std::string>{};
    }
    auto traitRequires(const std::string& trait, const std::string& function) const -> bool {
        const auto* definition = m_traits.get(trait);
        if (!definition) {
            return false;
        }
        return std::any_of(
            definition->requiredFunctions.begin(), definition->requiredFunctions.end(),
            [&](const auto& required) { return required.name == function; });
    }
    // Does the trait declare this function, or define its default, `foul`? A
    // trait-typed receiver dispatches dynamically, so such a call has no single
    // resolved target — the trait is the only place its effect is stated.
    auto traitFunctionIsFoul(const std::string& trait, const std::string& function) const -> bool {
        return m_traits.functionIsFoul(trait, function);
    }
    auto traitNeedsDictionary(const std::string& trait) const -> bool {
        const auto* definition = m_traits.get(trait);
        return definition && !definition->requiredFunctions.empty();
    }
    auto functionSignatures(const ast::FunctionDef* function) const
        -> const std::vector<Signature>*;
    // Canonical source-facing rendering. Internal inference variable IDs are
    // deliberately normalized to A, B, C, ... for diagnostics and tooling.
    auto displaySignature(const std::string& name, const Signature& sig) const -> std::string;
    // The types of that rendering one by one, under the same letters.
    struct DisplayedTypes {
        std::vector<std::string> params;
        std::string result;
    };
    auto displayTypes(const Signature& sig) const -> DisplayedTypes;
    // A function NAMED, not called (`f`, `Geo.area`, `List.first`): every
    // clause the name has, found in the tables `Type.of(f)` reads — the
    // program's own signatures, then the imported functions — and, for
    // `Type.name`, the `make Type` functions of this program. `owner` is
    // where the function is declared: its module, or the type a `make` gives
    // it ("" for a top-level function). Empty when the name is no function's.
    struct NamedFunction {
        std::string name;
        std::string owner;
        Signature signature;
    };
    auto functionsNamed(const std::string& written) const -> std::vector<NamedFunction>;
    auto resolvedCalls() const
        -> const std::unordered_map<const ast::DotCall*, ResolvedCallTarget>&;
    // The module of the imported function a call by name runs (`Math` for
    // `sqrt(x)` under `using Math`), for tooling to document that one.
    auto calledModules() const -> const std::unordered_map<const ast::Expr*, std::string>& {
        return m_calledModules;
    }
    // A bare capture of a function (`~digit?` passed where a Char -> Bool is
    // expected), decided as the call it stands for: `__capture.digit?` on
    // the expected parameter type, checked like any call so lowering reads
    // its target (kexhq/kex#667). The call is the checker's own.
    auto captureCalls() const -> const std::unordered_map<const ast::Expr*, const ast::Expr*>& {
        return m_captureCalls;
    }
    // What a `make` block's conformances are claimed for: the type name, or
    // each concrete instantiation (`Range<Integer>`), under its bounds (#651).
    struct MakeConformance {
        std::vector<std::string> keys;
        TypeArgBounds bounds;
    };
    // The trait each `A is Trait` bound names (#651), where it is written.
    auto boundTraitSites() const -> const std::vector<std::pair<SourceLocation, std::string>>& {
        return m_boundTraitSites;
    }
    auto requiredTraitSites() const -> const std::vector<std::pair<SourceLocation, std::string>>& {
        return m_requiredTraitSites;
    }
    auto makeConformance(const ast::MakeDef* def) const -> const MakeConformance* {
        const auto found = m_makeConformances.find(def);
        return found == m_makeConformances.end() ? nullptr : &found->second;
    }
    auto resolvedTraits() const
        -> const std::unordered_map<const ast::MakeDef*, std::vector<std::string>>& {
        return m_resolvedTraits;
    }
    auto selectedCallSignatures() const -> const std::unordered_map<const ast::Expr*, Signature>& {
        return m_selectedCallSignatures;
    }
    // A zero-parameter function named bare, which calls it (`let g = banner`):
    // the function called. Apart from selectedCallSignatures, which the
    // backends read as call sites.
    auto bareCalls() const -> const std::unordered_map<const ast::Expr*, Signature>& {
        return m_bareCalls;
    }
    // The function each `~name` capture names, as settled: its effect too.
    auto captureSignatures() const -> const std::unordered_map<const ast::Expr*, Signature>& {
        return m_captureSignatures;
    }
    // The captures passed where a foul function type is expected (#640).
    auto capturesIntoFoul() const -> const std::unordered_set<const ast::Expr*>& {
        return m_capturesIntoFoul;
    }
    // Arguments of a distinct type given for a `Showable` parameter, by call:
    // each one's parameter position and the type, whose own `showValue`
    // shows it (at run time the value is its erased backing value).
    auto shownThroughDistinct() const -> const ShownThrough& {
        return m_shownThroughDistinct;
    }
    // Calls `visit` with the declared type of each field of each record the
    // program knows, its own and those of the units it uses, by the record's
    // identity.
    auto forEachRecordField(
        const std::function<void(const std::string&, const std::string&, const TypePtr&)>& visit)
        const -> void;
    // Whether the program declares the record of that identity itself.
    auto declaresRecord(const std::string& identity) const -> bool {
        return m_recordFields.contains(identity);
    }
    // The identity of the distinct type `type` is (`Ids.User.UserId`), or ""
    // when it is not one.
    auto distinctIdentity(const TypePtr& type) const -> std::string;
    // What a call-shaped expression turned out to be, when that is neither a
    // call with a selected signature nor an imported function (the two tables
    // above). Every such decision is recorded
    // here, so no later pass has to resolve the call again (src/hir/).
    using CallKind = semantic::CallKind;
    using DecidedCall = semantic::DecidedCall;
    auto decidedCalls() const -> const std::unordered_map<const ast::Expr*, DecidedCall>& {
        return m_decidedCalls;
    }
    // The parameters written as a bare type name, which take that type as a
    // value (typeSelectorParameter): `let to(String)`, each with the
    // `Type<X>` it takes.
    auto typeSelectorPatterns() const -> const std::unordered_map<const ast::Pattern*, TypePtr>& {
        return m_typeSelectorPatterns;
    }
    // The type each binding the program writes was given: a named
    // parameter's, and the name a pattern binds (`x` in `(x, _)`). Neither
    // is an expression, so typeMap has none of them. Resolved once checking
    // ends, as typeMap's are.
    auto parameterTypes() const -> const std::unordered_map<const ast::Param*, TypePtr>& {
        return m_parameterTypes;
    }
    auto boundPatternTypes() const -> const std::unordered_map<const ast::Pattern*, TypePtr>& {
        return m_boundPatternTypes;
    }
    // What each function clause takes and returns, resolved as those are.
    auto clauseTypes() const -> const std::unordered_map<const ast::FunctionClause*, ClauseTypes>& {
        return m_clauseTypes;
    }
    // The trait each parameter declared as one names, which the parameter
    // takes a dictionary for.
    auto traitTypedParameters() const -> const std::unordered_set<const ast::Param*>& {
        return m_traitTypedParameters;
    }
    auto parameterTraits() const -> const std::unordered_map<const ast::Param*, std::string>& {
        return m_parameterTraits;
    }
    // The trait a type spelling written in module `scope` names, or "".
    auto traitWrittenAs(const std::string& scope, const std::string& written) const -> std::string;
    // An annotation's declared type, for run-time reflection (`Type.fields`):
    // as written, with the program's transparent aliases followed.
    auto declaredTypeOf(const ast::TypeExpr& type) const -> StructuredType;
    auto expandDeclared(StructuredType type) const -> StructuredType;
    // An annotation as the run-time dispatchers test it: the record it was
    // resolved to, else as written.
    auto annotationSpelling(const ast::TypeExpr& type) const -> std::string;
    // A standalone contract as the checker resolved it, or nullptr.
    auto quantifiedContract(const Signature& contract) const -> Signature;
    // A record field's type as resolved when the record was registered, its
    // parameters as slots (-1 for the first); null when there is none.
    auto recordFieldType(const std::string& record, const std::string& field) const -> TypePtr {
        const auto found = m_recordFields.find(record);
        if (found == m_recordFields.end()) {
            return nullptr;
        }
        const auto type = found->second.find(field);
        return type == found->second.end() ? nullptr : type->second;
    }
    // What the constructor `name` of the type `adt` holds, as resolved where
    // the type is declared, its parameters as slots; null for a payload that
    // names nothing known, empty when there is no such constructor.
    auto constructorPayloads(const std::string& adt, const std::string& name) const
        -> std::vector<TypePtr> {
        const auto* declared = constructorOf(adt, name);
        return declared ? declared->payloadTypes : std::vector<TypePtr>{};
    }
    // The same with the record's parameters by their declared names
    // (`value : V`), as an editor shows it.
    auto recordFieldType(
        const std::string& record,
        const std::string& field,
        const std::vector<std::string>& typeParams) const -> TypePtr;
    auto inheritedDefaults() const
        -> const std::unordered_map<const ast::MakeDef*, std::vector<InheritedDefault>>& {
        return m_inheritedDefaults;
    }
    auto inseparableOverloads() const -> const InseparableOverloads& {
        return m_inseparableOverloads;
    }
    // What a value of the written type has to be, or null for a type this
    // checker did not resolve.
    auto valueTestOf(const ast::TypeExpr& type) const -> ValueTestPtr;
    auto rivalFunctions() const -> const RivalFunctions& {
        return m_rivalFunctions;
    }
    auto contractSignatureOf(const ast::TypeAnnotation& contract) const -> const Signature* {
        const auto found = m_contractSignatures.find(&contract);
        return found == m_contractSignatures.end() ? nullptr : &found->second;
    }
    // What a type spelled `written` in module `scope` says about a value's
    // form (type_test.hxx).
    auto typeTestOf(const std::string& scope, const std::string& written) const -> TypeTest;
    auto typeIdentity(const std::string& scope, const std::string& name) const -> std::string;
    // An owner of make functions (makeTargetIdentities) as a message names it.
    auto ownerSpelling(const std::string& owner) const -> std::string {
        const auto typeValue = m_typeValueOwners.find(owner);
        return typeValue == m_typeValueOwners.end() ? owner : "Type<" + typeValue->second + ">";
    }
    auto valueFormOf(const std::string& scope, const std::string& written) const -> TypeTest;
    auto registerDeclaredAliases(const ast::Program& program) -> void;
    // The declaration each `make` function is made for, and the record each
    // named record pattern names.
    // Of a call written `x.f(a)` only where it is the plain `f` while a function called on a value
    // has the name too: it runs as `f(x, a)` (ast::callPlainFunction).
    auto calledFunctions() const -> const std::unordered_map<const ast::Expr*, std::string>& {
        return m_calledFunctions;
    }
    auto referencedConstants() const -> const std::unordered_map<const ast::Expr*, std::string>& {
        return m_referencedConstants;
    }
    // Integer literals a Float takes (noteFloatLiteral, decision 2).
    auto floatLiterals() const -> const std::unordered_set<const ast::Expr*>& {
        return m_floatLiterals;
    }
    // The types each `make` block is for, by identity (makeOwnerNames).
    auto makeTargetIdentities() const
        -> const std::unordered_map<const ast::MakeDef*, std::vector<std::string>>& {
        return m_makeTargetIdentities;
    }
    auto annotatedRecords() const -> const std::unordered_map<const ast::TypeExpr*, std::string>& {
        return m_annotatedRecords;
    }
    auto annotatedTypes() const -> const std::unordered_map<const ast::TypeExpr*, std::string>& {
        return m_annotatedTypes;
    }
    auto annotatedAliases() const -> const std::unordered_map<const ast::TypeExpr*, std::string>& {
        return m_annotatedAliases;
    }
    auto recordPatterns() const
        -> const std::unordered_map<const ast::RecordPattern*, std::string>& {
        return m_recordPatterns;
    }
    // The type whose constructor each constructor pattern matches, by identity.
    auto patternConstructors() const
        -> const std::unordered_map<const ast::Pattern*, std::string>& {
        return m_patternConstructors;
    }
    // The record each construction builds: the one it is typed as, or the
    // record behind the distinct type it is typed as (`PublicKey { … }`).
    auto constructedRecords() const -> const std::unordered_map<const ast::Expr*, std::string>& {
        return m_constructedRecords;
    }
    // The trait each function of a `make` for one is made for.
    auto makeTargetTraits() const
        -> const std::unordered_map<const ast::FunctionDef*, std::string>& {
        return m_makeTargetTraits;
    }
    // `Type.of(x)` call sites whose argument the checker typed concretely.
    // Both backends materialize the recorded shape instead of asking the
    // value, which is what lets `Type.of` see a Result's unused half and an
    // empty list's element type. Absent entry (or no analysis at all, as with
    // `--no-check`) means "ask the value".
    auto staticTypeOfCalls() const
        -> const std::unordered_map<const ast::DotCall*, StaticTypeAnswer>& {
        return m_staticTypeOfCalls;
    }
    // Each `X.module` (#857), with the module it names, resolved.
    auto moduleInfoCalls() const -> const std::unordered_map<const ast::DotCall*, std::string>& {
        return m_moduleInfoCalls;
    }
    // The ones of them naming BEAM interop (`BEAM.module`, `BEAM.crypto.module`).
    auto foreignModuleInfoCalls() const -> const std::unordered_set<const ast::DotCall*>& {
        return m_foreignModuleInfoCalls;
    }
    // Each `info.supports?(:f)` (#856), with the function it names.
    auto supportsCalls() const -> const std::unordered_map<const ast::DotCall*, std::string>& {
        return m_supportsCalls;
    }
    auto referencedModules() const -> const std::unordered_set<std::string>& {
        return m_referencedModules;
    }

private:
    // `shown` as a reader wants to see it: what `displayTypeOf` and
    // `displayBindingTypeOf` show.
    auto widenForDisplay(const TypePtr& shown) const -> TypePtr;
    // Top-level
    auto checkTopLevel(const ast::TopLevelItem& item) -> void;
    auto checkModule(const ast::ModuleDef& mod) -> void;
    auto checkUsingBlock(const ast::UsingBlock& block) -> void;

    // ADT registry (sum types with a known, closed constructor set), for
    // match exhaustiveness checking. Populated in a pass over the whole
    // program before any function body is checked, so forward references
    // work the same way `m_globals` already does.
    auto
    registerAdt(const ast::TypeDef& def, const std::string& modulePath = "", bool isPublic = true)
        -> void;
    // Refuses `name`, a constructor `def` declares, when it is one of the prelude's
    // `Optional` or `Result`: the ones `T?`, `or!` and `.try` build and match.
    auto reportReservedConstructor(
        const ast::TypeDef& def, const std::string& name, const SourceLocation& at) -> void;
    auto registerAdtsInModule(const ast::ModuleDef& mod) -> void;

    // Type alias registry: `type X = <type_expr>` where the RHS is not
    // constructor-shaped (no UpperIdent variants) — the aliased type is
    // expanded inline whenever X appears in a type annotation.
    auto registerTypeAliases(const ast::Program& program) -> void;
    // Each `type` the program declares, in source order, with
    // m_currentModulePath set to the module it is in.
    auto eachTypeDef(
        const ast::Program& program,
        const std::function<void(const ast::TypeDef&, bool isPrivate)>& visit) -> void;
    // Reports every alias whose expansion, followed from alias to alias,
    // comes back around (`type Alpha = Beta`, `type Beta = Alpha`): it names
    // no type, and a walk that expands it never ends (kexhq/kex#1234). Each
    // such alias then stands for an unknown type.
    auto reportAliasCycles(const ast::Program& program) -> void;
    auto typeDefToType(const ast::TypeDef& def) -> TypePtr;
    auto distinctBacking(const TypePtr& type) const -> TypePtr;
    // Whether a value of `type` can be spread into a list: it is a list, or
    // nothing says yet that it is not.
    auto maySpread(const TypePtr& type) const -> bool;
    // Two members of `type` (a union) the run time cannot tell apart: a
    // distinct type and what backs it, or two distinct types backed alike
    // (§14 item 4, decided: an error).
    auto runtimeType(const TypePtr& type) const -> TypePtr;
    // The type an alias stands for, its arguments filled in; null for any
    // other type.
    auto aliasedType(const TypePtr& type) const -> TypePtr;
    auto sameAtRunTime(const TypePtr& left, const TypePtr& right) const -> bool;
    auto indistinguishableMembers(const TypePtr& type) const
        -> std::optional<std::pair<TypePtr, TypePtr>>;
    auto reportIndistinguishable(const TypePtr& type, SourceLocation location) -> void;
    // The trait a distinct type implements in its own `make` that `param`
    // asks for as a value: empty when `arg` is no such case (§14 item 4).
    auto distinctTraitClash(const TypePtr& arg, const TypePtr& param) const -> std::string;
    auto innermostDistinct(const TypePtr& type) const -> TypePtr;
    std::set<std::string> m_reportedIndistinguishable;
    // While a file module (`module Name` as a file's header) is checked: its
    // public functions are what other units reach.
    bool m_inFileModule = false;
    auto resolveDistinctName(const std::string& name) const -> std::string;
    auto representationsCompatible(const TypePtr& from, const TypePtr& to) -> bool;
    auto checkRecordDef(const ast::RecordDef& def) -> void;

    // Standalone type signatures (`fact : Integer -> Integer`) — registered
    // before function bodies are checked so the annotation acts as a declared
    // contract rather than competing with body inference.
    auto registerDeclaredSignatures(const ast::Program& program) -> void;
    auto registerDeclaredSignaturesInModule(
        const ast::ModuleDef& mod, const std::string& parentPath = "") -> void;
    // Reports `ann` when its scope (`key`) already declares the name with the
    // same type: a repeat is no overload, and says nothing new (kexhq/kex#882).
    auto checkRepeatedDeclaration(
        const ast::TypeAnnotation& ann, const Signature& sig, const std::string& key) -> void;
    auto annotationToSignature(
        const ast::TypeAnnotation& ann,
        std::unordered_map<std::string, TypePtr>* genericVars = nullptr)
        -> std::optional<Signature>;
    auto registerMakeSignatures(const ast::Program& program) -> void;
    auto noteOwnFunctions(const ast::MakeDef& def, const std::string& modulePath) -> void;
    auto makeTargetKey(const TypePtr& receiver) const -> std::string;
    // The key a `make` block's own functions are filed under: makeTargetKey,
    // but one for every list, optional or map, whose key would name its type
    // variables, different in every block (`make Optional<X>` twice).
    auto ownTargetKey(const TypePtr& receiver) const -> std::string;
    static auto ownFunctionKey(const ast::FunctionDef& function) -> std::string;
    // Collects every `export M[, as: Alias]` in the program into
    // m_moduleReexports, keyed by the re-namespaced path it creates
    // ("App.Geometry" for `module App do export Geometry end`) mapping to
    // the module it actually names ("Geometry") — see resolveRecordName's
    // alias-resolution step, which consults this the same way it does a
    // `using M, as: Alias`.
    auto registerExports(const ast::Program& program) -> void;
    auto registerExportsInModule(const ast::ModuleDef& mod, const std::string& parentPath) -> void;
    auto registerMakeSignature(const ast::MakeDef& def, const std::string& modulePath) -> void;
    auto makeModuleVisible(const std::string& module) const -> bool;
    // The module of an out-of-scope `make` whose function `name` takes these
    // arguments (receiver first), or empty: what a call no visible candidate
    // fits is `Hidden` by.
    auto hiddenMakeTaking(const std::string& name, const std::vector<TypePtr>& argTypes)
        -> std::string;
    // The type of the constant `name` names here: a member without
    // parameters of an enclosing module, innermost first, or of the top
    // level (`let LIMIT = 100`). Null when it names none.
    auto constantType(const std::string& name) const -> TypePtr;
    auto constantDeclaration(const std::string& name) const -> std::string;
    // Whether `receiver` is, or goes on from, a constant in scope by its bare
    // name (`OPTIONS`, `OPTIONS.first`).
    auto startsAtConstant(const ast::Expr& receiver) const -> bool;
    // The type of the nullary constructor `name` names here, or null.
    auto nullaryConstructorType(const std::string& name) -> TypePtr;
    // Notes that `expr` builds a value of `built` with its constructor `name`.
    auto decideConstructor(const ast::Expr& expr, const TypePtr& built, const std::string& name)
        -> const NamedType*;
    // The type a `using` brings in as `name` when the only constructor of
    // that spelling is the prelude's: `using App.Models.Answer, only:
    // [Answer]` names the record, not `Reply`'s `Answer`. Null otherwise.
    auto importedTypeOverPrelude(const std::string& name) const -> TypePtr;
    // How many payloads the constructor `name` in scope here takes, when one is.
    auto constructorArityInScope(const std::string& name) -> std::optional<size_t>;
    auto reportConstructorOutOfScope(const std::string& name, const SourceLocation& at) -> bool;
    // The module declaring constructor `name` when only a module does and
    // its bare name is out of scope here (not inside it, no `using` brings
    // it in); "" when the bare name may be used.
    auto moduleOfUnreachableConstructor(const std::string& name) const -> std::string;
    static auto typeScopedModule(const std::string& module, const std::string& type) -> bool;
    // A top-level module named like the type it declares (`module MessageError do
    // type MessageError = ... end`, in the prelude): unless a `using` names the
    // module, its type's constructors are written with the type,
    // `MessageError.Timeout`, never bare.
    auto topLevelTypeScoped(const std::string& module, const std::string& adt) const -> bool;
    // The type of a module of its own name that `name` aliases (`TimeUnit.TimeUnit`
    // for `type TimeUnit = TimeUnit.TimeUnit`), whose values a `make TimeUnit`
    // block describes; "" for any other name.
    auto aliasedModuleType(const std::string& name) const -> std::string;
    // The type a `@Constructor` parameter pattern (`@Hour`, `@TimeUnit.Hour`)
    // builds; "" for any other pattern.
    auto receiverPatternAdt(const ast::Pattern& pattern) const -> std::string;
    // A name nothing in scope declares: the one report of it, for every
    // consumer of the check.
    auto reportUndefined(UndefinedKind kind, const std::string& name, const SourceLocation& at)
        -> void;
    // Whether a free function of the program named `name` is in reach here.
    auto bareFunctionReachable(const std::string& name) const -> bool;
    // What the functions a bare name reaches take: the fewest values one of
    // them cannot do without (`required`), and the fewest parameters one
    // declares (`declared`). A bare name is a call (kexhq/kex#1164), so one
    // needing values is an error (BareFunctionValue), and one whose
    // parameters all have defaults is called with them.
    struct BareArity {
        std::size_t required = std::numeric_limits<std::size_t>::max();
        std::size_t declared = std::numeric_limits<std::size_t>::max();
        auto add(std::size_t needed, std::size_t written) -> void;
        // Itself, once a function was counted; none before.
        auto reached() const -> std::optional<BareArity>;
    };
    // For the free functions of the program a bare `name` reaches; none when
    // it reaches none.
    auto bareFunctionArguments(const std::string& name) const -> std::optional<BareArity>;
    // The same for `module.name`, the function a qualified name resolved to:
    // a local module's (`local`) or an imported one's export.
    auto
    qualifiedFunctionArguments(const std::string& module, const std::string& name, bool local) const
        -> std::optional<BareArity>;
    // The same for a bare `name` a `using` brings in from a module compiled
    // apart, which only its interface describes.
    auto apartFunctionArguments(const std::string& name) const -> std::optional<BareArity>;
    // The fewest values an imported function cannot do without: its
    // interface records no `requiredParams`, but says which parameters have a
    // default (`defaultSources`).
    static auto importedRequired(const ImportedFunction& function) -> std::size_t;
    // The result of a body with no declared result: its last value joined
    // with what each early `return` of it (`returns`) leaves with, as the
    // branches of an `if` are joined.
    auto joinedReturns(
        const TypePtr& bodyType,
        const std::vector<ast::ExprPtr>& body,
        const std::vector<std::pair<const ast::Expr*, TypePtr>>& returns,
        int firstOwnVar) const -> TypePtr;
    // The result a body with no declared result gets from its failing
    // `.try`s (`T?` or `T or! E`), or `type` itself; `who` names the body in
    // a refusal. Nothing is wrapped: a body ending in a plain value is refused,
    // unless a test function takes the block (`BodyKind::Test`).
    enum class BodyKind { Function, Block, Test, Constant };
    auto inferredFailingResult(
        const std::string& who,
        const std::vector<ast::ExprPtr>& body,
        const std::vector<std::pair<SourceLocation, TypePtr>>& tries,
        const TypePtr& type,
        BodyKind kind) -> TypePtr;
    // `body`, a Result, with the errors of `tries` joined into its own.
    auto withTriedErrors(
        const TypePtr& body, const std::vector<std::pair<SourceLocation, TypePtr>>& tries) const
        -> TypePtr;
    // Each of `tries` refused where `declared` cannot hold its failure.
    auto refuseUnheldTries(
        const std::string& who,
        const TypePtr& declared,
        const std::vector<std::pair<SourceLocation, TypePtr>>& tries) -> void;
    // A block's result after its `.try`s: inferred as above where it
    // declares none, refused where it declares one that cannot hold them.
    // The `.try`s whose failure leaves each block as its result. One passed
    // where the result is thrown away (`each` takes `X -> Void`) loses it
    // (noteCaptureFlow, kexhq/kex#1407).
    std::unordered_map<const ast::Lambda*, std::vector<SourceLocation>> m_blockFailures;
    auto refuseDiscardedTries(const ast::Expr& value, const TypePtr& expected) -> void;
    // The block a test function (`it`, `describe`, a hook) is given, while its
    // call is checked: the test takes its outcome, so it needs no `Ok`.
    const ast::Lambda* m_testBlock = nullptr;
    // Whether `signature`, reached by the bare `name`, is one of the prelude's
    // test functions.
    static auto isTestBuiltin(const std::string& name, const Signature& signature) -> bool;
    // Whether a bare call of `name` here can only be one of them.
    auto reachesTestBuiltin(const std::string& name) const -> bool;
    auto blockFailingResult(
        const ast::Lambda& block,
        const std::vector<std::pair<SourceLocation, TypePtr>>& tries,
        const TypePtr& type) -> TypePtr;
    // Whether a bare `name` no scope binds still names something here: a
    // top-level value, a function in reach, a sibling of the `make` block
    // being checked, or a function a `using` brings in.
    auto bareNameDeclared(const std::string& name) const -> bool;
    // Whether a `~name` passed as an argument could name something besides a
    // function: a trait's required or default function, or a record field.
    auto captureNameKnown(const std::string& name) const -> bool;
    auto namesDeclaredType(const std::string& qualified, const std::string& last) const -> bool;
    auto declaredWithoutConstructors(const std::string& name) const -> bool;
    auto reportUnknownType(const ast::TypeName& name, const SourceLocation& at) -> void;
    // Whether an unknown type written here is one to report: not reported before.
    auto firstReportOfUnknownType(const ast::TypeName& name, const SourceLocation& at) -> bool;
    // Reports a bare type name that names only `unreached` (imported types
    // out of reach, unreachedImportedTypes); whether there were any.
    auto reportUnreachedType(
        const ast::TypeName& name,
        const std::vector<std::string>& unreached,
        const SourceLocation& at) -> bool;
    auto reportPendingUnknownTypes() -> void;
    // How many values `adt`'s own constructor `name` takes.
    auto constructorArityOf(const std::string& adt, const std::string& name) const
        -> std::optional<std::size_t>;
    // Whether a free function is this module's own, or an enclosing one's.
    auto ownFreeFunction(const Signature& signature) const -> bool;
    // Reports a bare call that this module's own function of the name does not
    // take and an imported one it hides does; whether there was one.
    auto reportHiddenImport(
        const ast::Expr& expr, const ast::FunctionCall& call, const std::vector<TypePtr>& argTypes)
        -> bool;
    auto bareCallOnThis(
        const ast::Expr& expr, const ast::FunctionCall& call, const std::vector<TypePtr>& argTypes)
        -> TypePtr;
    auto ownFunctionOnThis(
        const ast::Expr& expr, const std::string& name, const std::vector<TypePtr>& argTypes)
        -> TypePtr;
    auto takenOnThis(const std::string& name, std::size_t given) -> bool;
    auto ownFunctionOfMake(const std::string& name) const -> bool;
    auto takesThis(const Signature& function) -> bool;
    auto ownFunctionArguments(const std::string& name) -> std::optional<BareArity>;
    auto withinModule(const std::string& module) const -> bool;
    // Whether `name` is a private function of some module this code is not
    // within (m_privateFreeFunctions).
    auto privateElsewhere(const std::string& name) const -> bool;
    // Whether a bare call to `name` may reach a free function declared in
    // `module`: from inside it, or — unless it is private there — under a
    // `using` of it whose `only:` / `except:` admit the name.
    auto freeFunctionVisible(const std::string& module, const std::string& name) const -> bool;
    // The free functions a bare `name` reaches from here (a call's or a
    // capture's); see the definition.
    // What a `~name` capture names (see the definitions).
    auto captureModule(const ast::CurryExpr& capture) const -> std::string;
    auto decideCapture(const ast::Expr& expr, const ast::CurryExpr& capture) -> void;
    // A `~name` capture in `value` (or a list literal's element) flowing where
    // `expected` is: noted when that is a foul function type (#640).
    auto noteCaptureFlow(
        const ast::Expr* value, const TypePtr& expected, const TypePtr& declared = nullptr) -> void;
    auto reachableFreeFunctions(
        const std::string& name,
        bool isDotCall,
        std::vector<Signature>& visible,
        std::set<std::string>& hidden) const -> const std::vector<Signature>*;
    // "module\nname" for each free function declared in a `private do`.
    std::unordered_set<std::string> m_privateFreeFunctions;
    auto reportUnknownFunctions() -> void;
    // Decides `call` is dispatched on its value, and, when one imported module
    // in scope answers it by name and arity, files its dispatcher as the
    // resolved target.
    auto decideDispatch(const ast::Expr* call, const std::string& name) -> void;
    static auto dispatcherTarget(const ImportedFunction& dispatcher) -> ResolvedCallTarget;
    auto importedFunctionChoice(const ast::DotCall& call, const std::string& name)
        -> std::optional<ResolvedCallTarget>;
    auto
    publishQualifiedSignatures(const std::string& name, const std::vector<Signature>& signatures)
        -> void;
    std::unordered_set<std::string> m_qualifiedPublished;
    // Dot calls that resolved to nothing, judged after the whole program is
    // registered (a make block below the call registers its functions later).
    struct UnresolvedFunction {
        std::string name;
        SourceLocation location;
        std::string receiver;
        // False when the receiver is a type whose fields are fully known (a
        // primitive, an ADT, a record already searched): a field of some
        // OTHER record with this name then says nothing about the call.
        bool fieldMayExist = true;
        // The receiver's type, for what only a type can answer: whether it
        // implements the trait that declares a function of this name.
        TypePtr receiverType;
        // Where the receiver is written, for a field it lacks.
        SourceLocation receiverLocation;
        // The opt-in module out of scope here that adds a function of this
        // name for the receiver (`Blankable` for `"".blank?`), or "".
        std::string optInModule;
    };
    std::vector<UnresolvedFunction> m_unresolvedFunctions;
    // Types an unknown receiver was bound to by a function's name alone.
    std::unordered_set<std::string> m_guessedReceiverTypes;
    // Every name any `make` block defines, private functions included.
    std::unordered_set<std::string> m_makeFunctionNames;
    // The receiver types each of those names answers on, recorded when the
    // block is registered — before the function's own signature exists. Call
    // sites inside the block reach siblings defined lower in it through this
    // (kexhq/kex#292).
    std::unordered_map<std::string, std::vector<TypePtr>> m_makeFunctionReceivers;
    // How many arguments, the receiver included, each of those names takes:
    // one [fewest, most] range per clause, since defaulted parameters may be
    // left out. A call with any other count reaches none of them.
    std::unordered_map<std::string, std::vector<std::pair<std::size_t, std::size_t>>>
        m_makeFunctionArities;

    // Pre-register provisional signatures (param types from inline annotations,
    // TypeVar result) for all non-annotation-declared FunctionDefs before any
    // body is checked. This makes recursive and forward-reference calls
    // checkable: a call to `fact` inside `fact`'s own body, or a call to `b`
    // defined after `a`, finds a signature in m_userSignatures.
    auto preRegisterFunctionSigs(const ast::Program& program) -> void;
    auto preRegisterFunctionDef(const ast::FunctionDef& def) -> void;
    // Each answers whether it reached a verdict on the match (reported, or
    // proved it whole); what neither decides is the pattern matrix's.
    auto
    checkMatchExhaustiveness(const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc)
        -> bool;
    // A match subject's members, named: a union's, or a sum type's variants.
    auto unionMemberNames(const TypePtr& subject) -> std::vector<std::string>;
    // Which of `members` a pattern takes whole: all of them for a variable or
    // a wildcard, its type for a type pattern, its record for a record pattern
    // that binds every field whole, none for a literal. nullopt when it is not
    // known (a constructor, a structural record, a list, a tuple). Shared by
    // the coverage check and the narrowing of a later arm's variable. A type
    // pattern takes a member of a union `subject` every value of which it
    // admits.
    // Records a type pattern whose run-time test is its form alone
    // (formOnlyTypePatterns).
    auto noteFormOnlyTypePattern(const ast::Pattern& pattern, const TypePtr& subject) -> void;
    auto unionMembersTaken(
        const ast::Pattern& pattern,
        const std::vector<std::string>& members,
        const TypePtr& subject) -> std::optional<std::vector<bool>>;
    auto checkUnionCoverage(const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc)
        -> bool;
    // A match on one type, no union, whose arms are type patterns: covered
    // only when one of them takes the subject's type (kexhq/kex#1159).
    auto
    checkTypePatternCoverage(const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc)
        -> bool;
    auto checkPatternMatrix(const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc)
        -> void;
    // One row of a pattern matrix: a pattern for each column (null takes
    // everything) and whether a guard narrows the row.
    struct CoverageRow {
        std::vector<const ast::Pattern*> patterns;
        bool guarded;
    };
    // The values no row takes, each shown as its columns joined by ", ", when
    // the columns hold `subjects`: a match's one, or a function's arguments.
    // Empty when every value is taken, or a pattern is past what it can judge.
    auto uncoveredCases(const std::vector<CoverageRow>& arms, const std::vector<TypePtr>& subjects)
        -> std::vector<std::string>;
    // The type the literals of a column of clause patterns take, when they
    // are all it has to go on.
    auto literalColumnType(const std::vector<CoverageRow>& arms, std::size_t column) const
        -> std::optional<TypePtr>;
    // One arm of a coverage question: its pattern (null takes everything),
    // whether a guard narrows it, and whether a pattern other than a
    // constructor leaves the question open rather than being skipped.
    struct CoverageArm {
        const ast::Pattern* pattern;
        bool guarded = false;
        bool strict = false;
    };
    // The sum type the arms' constructors belong to, and the constructors no
    // unguarded arm takes; nothing when no verdict is possible or none is
    // missing.
    auto uncoveredConstructors(const std::vector<CoverageArm>& arms, const TypePtr& subject)
        -> std::optional<std::pair<std::string, std::vector<std::string>>>;
    // Notes a function whose clauses leave a constructor of an argument's
    // sum type untaken (kexhq/kex#749), and reports what was noted once
    // every definition is seen.
    auto noteClauseCoverage(const ast::FunctionDef& def) -> void;
    auto checkClauseCoverage() -> void;

    // Defines every variable a pattern introduces (VarPattern, shorthand
    // record fields, nested constructor/list/tuple args) in the current
    // scope as a fresh type var — mirrors how checkFunctionDef already
    // treats untyped params, just recursing into pattern structure.
    auto bindPatternVars(const ast::Pattern& pat, TypePtr expected = nullptr) -> void;
    // A type no tuple pattern matches.
    auto isNeverTuple(const TypePtr& type) const -> bool;
    // The members of a union a tuple pattern matches, as one tuple type; none
    // where there is none, or one is open. Reports a pattern that matches no
    // member, and a block's parameter that does not match them all.
    auto tupleMembersMatched(
        const ast::TuplePattern& pattern, SourceLocation location, const TypePtr& either)
        -> TypePtr;
    // A destructuring `let`/`var` against its value's type: arity first,
    // then an early constructor-mismatch error (so `var` and `let` agree),
    // then the bindings a `match` arm gets from its subject.
    auto bindDestructuredPattern(const ast::Pattern& pat, const TypePtr& valueType) -> void;
    auto registerTraits(const ast::Program& program) -> void;
    // Resolves what each trait of `program` requires (`trait Monoid, require:
    // Semigroup`) once every trait is defined, and refuses an unknown one, one
    // taking other parameters, or a cycle.
    auto linkRequiredTraits(const ast::Program& program) -> void;
    auto registerCapabilityTraits(const ast::Program& program) -> void;
    // Qualified names of every module declared `capability`. `with` may only
    // name one of these, which is what keeps the substitutable vocabulary
    // closed and enumerable (kexhq/kex#180).
    std::unordered_set<std::string> m_capabilities;
    auto registerLocalConformances(const ast::Program& program) -> void;
    auto checkFunctionDef(const ast::FunctionDef& def) -> void;
    // The steps of check and checkFunctionDef, in order
    // (typechecker_program.cxx, _definition.cxx, _clause.cxx).
    struct DefinitionCheck;
    struct ClauseCheck;
    auto resetForCheck() -> void;
    auto noteFileLocalNames(const ast::Program& program) -> void;
    auto collectImports(const ast::Program& program) -> void;
    auto collectModulesAndConstructors(const ast::Program& program) -> void;
    auto notePreludeShadows(const ast::Program& program) -> void;
    auto declareTypesAndFunctions(const ast::Program& program) -> void;
    auto importAliases() -> void;
    auto noteTopLevelValueNames(const ast::Program& program) -> void;
    auto checkInOrder(const ast::Program& program) -> void;
    auto decideCaptures() -> void;
    auto settleTypes() -> void;
    auto checkDefinitionShape(const ast::FunctionDef& def) -> void;
    auto checkDefinitionHeader(DefinitionCheck& definition) -> void;
    auto definedWithArity(const ast::FunctionDef& def, std::size_t arity) const -> bool;
    auto isMakeTarget(const TypePtr& receiver) -> bool;
    auto findContract(DefinitionCheck& definition) -> void;
    auto findRequirement(DefinitionCheck& definition) -> void;
    auto findClauseContracts(DefinitionCheck& definition) -> void;
    auto compareClauseResults(DefinitionCheck& definition) -> void;
    auto registerMakeFunction(DefinitionCheck& definition) -> void;
    auto publishFreeFunction(DefinitionCheck& definition) -> void;
    auto enterClause(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto bindClauseParameters(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto checkClauseBody(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto checkClauseExits(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto checkClauseReturns(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto checkClauseResult(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto recordClause(DefinitionCheck& definition, ClauseCheck& body) -> void;
    auto checkClause(DefinitionCheck& definition, std::size_t ci) -> void;
    auto declaredParameterTypes(
        const ast::FunctionDef& def, const std::vector<const Signature*>& contracts)
        -> std::vector<std::vector<TypePtr>>;
    auto refuseShadowedClauses(
        const ast::FunctionDef& def, const std::function<bool(size_t, size_t)>& sameTypes) -> void;
    auto noteRivalFunctions() -> void;
    auto
    decideOverloads(const ast::FunctionDef& def, const std::vector<std::vector<TypePtr>>& written)
        -> void;
    auto checkClauseDefaults(
        const ast::FunctionDef& def, const std::vector<std::vector<TypePtr>>& written) -> void;
    auto settleVoidResult(const ast::Expr& result) -> void;
    // Refuses a name bound by two parameters of one clause or block
    // (`{ |a, b, b| ... }`, `let g(a: Integer, a: Integer)`): BEAM's compiler
    // rejects the repeated variable and the walker would take the last one.
    // `names` holds each parameter's bound names and where it is written.
    auto refuseRepeatedParameters(const std::vector<std::pair<std::string, SourceLocation>>& names)
        -> void;
    // A `serving` block's declarations and slots fit together: `::>` over slot
    // clauses only, clauses that agree, a declaration for several, and a result
    // that fits the kind of slot (kexhq/kex#1023, Decision 2).
    auto checkServingDeclarations(const ast::MakeDef& serving) -> void;
    auto checkMakeDef(const ast::MakeDef& def) -> void;
    // A function redefining what an import already gives its receiver type at
    // that arity (kexhq/kex#637), in a `make` or outside one. The first answers
    // whether it reported one.
    auto rejectRedefinedImport(
        const ast::FunctionDef& function,
        const TypePtr& receiver,
        const Signature* own,
        std::size_t arity,
        bool checkOrphan) -> bool;
    auto
    rejectRedefinedImports(const ast::FunctionDef& def, const std::vector<Signature>& signatures)
        -> void;
    auto rejectRedefinedImports(const ast::MakeDef& def) -> void;
    // A `make` whose target names no type, module or capability anything but
    // `make` itself declares (`make Usr` for `record User`), reported as
    // KEXET-0145 at the target (kexhq/kex#772).
    auto rejectUndeclaredMakeTarget(const ast::MakeDef& def) -> void;
    auto checkTraitDef(const ast::TraitDef& def) -> void;
    auto checkTraitImplementation(const ast::MakeDef& def) -> void;
    auto checkMainBlock(const ast::MainBlock& block) -> void;

    // Resolves a parsed `ast::TypeExpr` (param/signature annotation syntax)
    // into a semantic::Type. `genericVars` is scoped to one function clause
    // so repeated occurrences of the same single-letter generic name (e.g.
    // `zip(a : [A], b : [B])`) resolve to the same TypeVar within that
    // clause, not a fresh one per occurrence.
    // The name a `make` block's conformances register under: `typeName`, or
    // each member of a union of instantiations, or
    // the instantiation in full (`Range<Integer>`) for a target whose type
    // arguments are all concrete, so only that instantiation conforms.
    auto conformanceKeys(const ast::MakeDef& def, const std::string& typeName)
        -> std::vector<std::string>;
    // The bounds of `make A is Discrete => Range<A>` (#651), as receiver type
    // argument positions and the traits they must satisfy.
    // `def` claims `traitName` for `key`: under its bounds, when it has any.
    auto registerConformance(
        const ast::MakeDef& def, const std::string& key, const std::string& traitName) -> void;
    // `let larger(A is Comparable => a: A, b: A)` (#651): the traits each
    // bounded single-letter type node of a clause names, found before any
    // signature is built (collectTypeBounds). Its first occurrence in a
    // signature is a bound placeholder (boundedPlaceholder), shared by the
    // rest through the clause's variables: one `A`, bound, that a call binds.
    std::unordered_map<const ast::TypeExpr*, std::vector<std::string>> m_typeNodeBounds;
    // The placeholders boundedPlaceholder made for a written letter (`M` of
    // `M is Monad =>`), unlike a trait written as a type (`-> Showable`): a
    // letter only the result mentions is still one type per call
    // (generalizeSignature), which the call fills from how its result is used.
    std::unordered_set<const Type*> m_letterPlaceholders;
    // A call's letter only its result mentions, as a fresh variable: what it
    // must implement, and where to report it if nothing fills it.
    struct PendingLetter {
        TypePtr variable;
        std::string letter;
        std::string trait;
        std::string callee;
        SourceLocation location;
    };
    std::vector<PendingLetter> m_pendingLetters;
    auto reportUninferredLetters() -> void;
    // Each bound's trait where it is written, as resolved: what hover shows.
    std::vector<std::pair<SourceLocation, std::string>> m_boundTraitSites;
    // Where each trait a `require:` names is written, with what it resolves to.
    std::vector<std::pair<SourceLocation, std::string>> m_requiredTraitSites;
    auto collectTypeBounds(const ast::Program& program) -> void;
    // `name` written with `given` type arguments where it declares `declared`
    // (#648; §8.1 fix 3 for a bare name, which meant any instantiation).
    auto reportTypeArgumentCount(
        const ast::TypeExpr& at, const std::string& name, std::size_t declared, std::size_t given)
        -> void;
    // An error reported once at `at`, though the declaration it is about is
    // resolved by several passes.
    auto errorOnce(diag::Code code, const SourceLocation& at, diag::Args slots) -> void;
    // `make Point, implement: Functor`: the target must leave open as many
    // type arguments as the trait's parameter takes (its kind, §8.2), and say
    // which, where it has more than that (kexhq/kex#1169).
    auto checkImplementingKind(
        const ast::MakeDef& def, const TraitDef& trait, const std::string& written) -> void;
    // The targets of `make` blocks: there a bare generic name means every
    // instantiation (`make Measure do`), and is not a missing argument.
    std::unordered_set<const ast::TypeExpr*> m_makeTargetNodes;
    // The positions each constructor's type lambda leaves open (`Tagged<_, E>`).
    std::unordered_map<std::string, std::vector<std::size_t>> m_constructorHoles;
    // The same, from imported conformances; kept apart because m_constructorHoles
    // is rebuilt from the program on each check.
    std::unordered_map<std::string, std::vector<std::size_t>> m_importedConstructorHoles;
    // `application` as one taking `arity` arguments: a constructor's type lambda
    // (`Tagged<_, E>`) keeps the rest in its head.
    auto reshapedApplication(Application application, std::size_t arity) const -> Application;
    auto boundedPlaceholder(const ast::TypeExpr& node, const std::string& letter) -> TypePtr;
    // A letter bounded by a trait over constructors (`M is Monad`) written
    // bare, as `m: M`: it stands for a constructor and needs its arguments.
    auto checkBareConstructorLetter(
        const ast::TypeExpr& node, const std::string& letter, const TypePtr& placeholder) -> void;
    auto makeReceiverBounds(const ast::MakeDef& def)
        -> std::vector<std::pair<std::size_t, std::string>>;
    // The first bound `receiver` fails, as (argument, trait); none when all hold.
    auto unmetReceiverBound(const Signature& signature, const TypePtr& receiver)
        -> std::optional<std::pair<TypePtr, std::string>>;
    // Two members of a union that `<` cannot order, a pair at a time: `left`
    // against `right`, each union taken member by member. None when every
    // pair has an order, or either side is not yet known.
    auto unorderedPair(const TypePtr& left, const TypePtr& right)
        -> std::optional<std::pair<TypePtr, TypePtr>>;
    // For a list function bounded by `X is Comparable`, two of the receiver's
    // element types that have no order between them.
    auto unorderedElements(const Signature& signature, const TypePtr& receiver)
        -> std::optional<std::pair<TypePtr, TypePtr>>;
    auto resolveTypeExpr(
        const ast::TypeExpr& typeExpr, std::unordered_map<std::string, TypePtr>& genericVars)
        -> TypePtr;
    auto resolveTypeExprNode(
        const ast::TypeExpr& typeExpr, std::unordered_map<std::string, TypePtr>& genericVars)
        -> TypePtr;
    // As resolveTypeExprNode, for a type node made only to ask: nothing keeps
    // its address, which the tables of annotations would hold after it is gone.
    auto resolveTemporaryType(
        const ast::TypeExpr& typeExpr, std::unordered_map<std::string, TypePtr>& genericVars)
        -> TypePtr;
    auto normalizeIntersection(TypePtr type) const -> TypePtr;
    // Imported record field types arrive from KexI with alias names left as
    // written (`FS.FilePath`); the local path expands them via m_typeAliases.
    // Without this the same declaration compared unequal across the module
    // boundary and record construction reported `{FS.FilePath: String}` vs
    // `{String: String}`.
    auto expandTypeAliases(const TypePtr& type, int depth = 0) const -> TypePtr;

    // Type inference for expressions
    auto inferExpr(const ast::Expr& expr) -> TypePtr;
    // One for each kind of expression, chosen by overload, so a kind added to
    // the tree without one does not compile (typechecker_infer_*.cxx).
    auto inferKind(const ast::Expr& expr, const ast::IntLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::FloatLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::StringLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::BoolLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::CharLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::AtomLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::TaggedLiteral& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::Identifier& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::UpperIdentifier& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ThisExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ErrorNode& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::LetExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::VarExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::AssignExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::UsingExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::WithExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::GeneratedDecl& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::BinaryOp& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::UnaryOp& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ListExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::MapExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::TupleExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::RangeExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::SpreadExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::RecordConstruction& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::IfExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ThenElseExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::TrailingIf& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::MatchExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ReceiveExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::LoopExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::WhileExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::BreakExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::NextExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ReturnExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::BlockExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::TryExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::TryingExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::SpawnExpr& node) -> TypePtr;
    auto callOnFirstArgument(const ast::Expr& expr) -> bool;
    auto inferKind(const ast::Expr& expr, const ast::FunctionCall& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::Lambda& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::ShorthandLambda& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::CurryPlaceholder& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::CurryExpr& node) -> TypePtr;
    auto inferKind(const ast::Expr& expr, const ast::DotCall& node) -> TypePtr;
    // Refuses an assignment in a part of `expr` that may not run: the right
    // of `&&`/`||`, a branch of `cond then a else b`. Lowering has no form
    // for a change that may not happen (KEXEB-0019 at build time, after the
    // check had passed it).
    auto refuseConditionalAssignments(const ast::Expr& expr) -> void;
    // Refuses a `let` or `var` where `expr` uses a value (an argument, an
    // operand, a branch of `then ... else`): it binds for the statements after
    // it and has none, and lowering has no form for one there (KEXEB-0020).
    auto refuseBindingsAsValues(const ast::Expr& expr) -> void;
    // Check mode for a condition: infers `condition` and requires Bool,
    // reporting `code` at the condition itself. Every place the language
    // decides on a Bool goes through here (`if`, `elif`, `while`, the inline
    // `then`/`else`, a trailing `if`, a `when` guard, a collection guard), so
    // none of them can skip the check. An unknown type is not reported: it is
    // either an error already reported, or unknown for a reason fixed
    // elsewhere.
    auto checkCondition(const ast::Expr& condition, diag::Code code) -> void;
    auto inferBody(const std::vector<ast::ExprPtr>& body, const TypePtr& expected = nullptr)
        -> TypePtr;
    // Infer a construct's body in a scope of its own, so a `let` or `var`
    // made inside it ends at its `end` and may shadow an outer name. Every
    // construct whose body has no binders of its own goes through here
    // (`if`/`elif`/`else`, `while`, `trying`, `spawn`, `using`, a `receive`
    // timeout), so a new one cannot forget the scope (kexhq/kex#999).
    auto inferScopedBody(const std::vector<ast::ExprPtr>& body, const TypePtr& expected = nullptr)
        -> TypePtr;

    // Infer an expression whose value is wanted as `expected`, when one is: a
    // conditional checks its branches against it, and a block written there
    // takes its parameters' types from it.
    auto inferValue(const ast::Expr& expr, const TypePtr& expected) -> TypePtr;
    // Infer a trailing block (Lambda or BlockExpr) with optional hint param
    // types so the call site constrains the lambda's params before the body
    // is checked. Returns a FuncType wrapping inferred param and body types.
    auto inferBlock(const ast::Expr& blockExpr, const std::vector<TypePtr>& hintParams) -> TypePtr;
    // Its body: inferBlock records what it answers as the block's type, so a
    // capture or block passed as an argument is typed like any other argument
    // (recordTypeArguments reads `f: A -> M<B>` given `~spread` from it).
    auto inferBlockAt(const ast::Expr& blockExpr, const std::vector<TypePtr>& hintParams)
        -> TypePtr;

    // Look up matching signatures for `name` with `nonBlockArgTypes` as the
    // non-block args, take those that have a FuncType as their last param,
    // and resolve any negative-ID generic placeholders against the actual arg
    // types. Returns the block param types they agree on, or empty if none.
    // `skippedTo` receives the block parameter's name when every candidate
    // reaches it only by skipping defaulted parameters (kexhq/kex#554).
    // Arguments as they are written, beside their types; empty where they do not
    // line up one for one.
    using WrittenArgs = std::vector<const ast::Expr*>;
    // Those of `call`, laid out as its types are: the receiver if it is passed,
    // the positional arguments, the named ones.
    template <typename Call>
    static auto writtenArgs(const Call& call, const ast::Expr* receiver = nullptr) -> WrittenArgs {
        WrittenArgs written;
        if (receiver) {
            written.push_back(receiver);
        }
        for (const auto& arg : call.args) {
            written.push_back(arg.get());
        }
        for (const auto& [_, arg] : call.namedArgs) {
            written.push_back(arg.get());
        }
        return written;
    }
    // How an argument goes where `param` is wanted, from worst to best: not, as
    // a literal the type is written for (literalCoercesTo), by its type, or as
    // exactly the type wanted.
    enum class ArgFit { None, Literal, Type, Exact };
    auto
    argFit(const TypePtr& type, const TypePtr& param, const WrittenArgs& written, std::size_t index)
        const -> ArgFit;
    auto resolveBlockHints(
        const std::string& name,
        const std::vector<TypePtr>& nonBlockArgTypes,
        const WrittenArgs& written,
        bool isDotCall = false,
        bool* collection = nullptr,
        std::string* skippedTo = nullptr,
        std::optional<std::size_t> writtenParams = std::nullopt,
        bool* undecided = nullptr) -> std::vector<TypePtr>;
    // What a hint is for: a block, which takes what its function's parameters
    // are, or a value holding blocks, which takes the whole type.
    enum class HintFor { Block, Value };
    // The parameter types a block passed by label (`named(from: { |t| … })`)
    // should take: those of the labelled parameter's function type.
    auto namedArgHints(
        const std::string& name,
        const std::string& label,
        const std::vector<TypePtr>& positional,
        const std::vector<std::pair<std::string, TypePtr>>& labelled,
        const WrittenArgs& written,
        bool isDotCall,
        HintFor hintFor = HintFor::Block) -> std::vector<TypePtr>;
    // Like resolveBlockHints but for an inline lambda at a specific arg index.
    // Returns the FuncType param hints for that position, applying generic substitution
    // from the other (already-known) arg types.
    auto resolveArgHints(
        const std::string& name,
        const std::vector<TypePtr>& argTypes,
        const WrittenArgs& written,
        size_t slArgIdx,
        bool isDotCall = false,
        HintFor hintFor = HintFor::Block) -> std::vector<TypePtr>;
    // The hints every candidate signature agrees on, position by position;
    // Unknown where they differ (see its definition).
    auto agreedHints(const std::vector<std::vector<TypePtr>>& hintSets) -> std::vector<TypePtr>;
    // A variable, Unknown, or trait-bounded type: one that accepts anything.
    auto isOpenType(const TypePtr& type) const -> bool;
    // A letter the function being checked writes (`x: A`): one fixed type in
    // its body, not a hole to fill.
    auto isRigidLetter(const TypePtr& type) const -> bool {
        const auto id = typeVariableId(type);
        return id && m_rigidVars.contains(*id);
    }

    // Signatures of `name` visible through the imported package interfaces:
    // receiver functions for bare names, qualified module exports for
    // `Module.name`, and automatic-import module exports otherwise.
    auto importedCandidateSignatures(const std::string& name) const -> std::vector<Signature>;
    // The ones a block or a function passed to the call is typed from: those
    // of the type the dot call goes through (`receiver`) too, as the call
    // itself is matched against them.
    auto importedHintSignatures(const std::string& name, const TypePtr& receiver) const
        -> std::vector<Signature>;
    // Those, and the functions a `using` brings in from units compiled apart:
    // every imported form a block or a function passed to `name` may go to.
    auto importedCallHints(
        const std::string& name, const std::vector<TypePtr>& argTypes, bool isDotCall) const
        -> std::vector<Signature>;
    // The same, as the imported functions that carry them; `receiver`, the
    // checked type of the value a dot call or an operator goes through.
    auto importedCandidates(const std::string& name, const TypePtr& receiver = nullptr) const
        -> std::vector<const ImportedFunction*>;
    // The functions named `name` of the modules `using` brings in from units
    // compiled apart; `asFunction`, only those with a first parameter to be
    // the receiver.
    auto usingImportedFunctions(const std::string& name, bool asFunction = true) const
        -> std::vector<const ImportedFunction*>;
    // `throughReceiver`: the call goes through a value of the function's
    // receiver type (`set.add(x)`), which reaches its own type's functions
    // without a `using`; a bare call (`add(set, x)`) does not. `receiver`,
    // that value's checked type when the call site has it.
    auto importedFunctionVisible(
        const ImportedFunction& function,
        bool throughReceiver = true,
        const TypePtr& receiver = nullptr) const -> bool;
    // Whether a `using` in scope brings `module`'s `member` in; `bare`, for
    // a call by the bare name, which `using M, as: A` alone does not.
    auto moduleMemberImported(
        const std::string& module, const std::string& member, bool bare = false) const -> bool;

    // Binary operator type resolution
    // `==` or `!=` between an Optional (or a Result) and a settled plain
    // value, which is never equal: refused.
    auto checkNeverEqual(const TypePtr& lhs, const TypePtr& rhs, SourceLocation loc) -> void;
    // Whether a value of `lhs` could equal one of `rhs` (checkNeverEqual).
    auto mayEqual(const TypePtr& lhs, const TypePtr& rhs) const -> bool;
    // Whether `value` is an atom literal that `expected`, a set of atoms
    // (`:ok | :error`), does not admit (kexhq/kex#641).
    auto literalOutsideSet(const ast::Expr& value, const TypePtr& expected) const -> bool;
    // `rightExpr`, when given, is the right operand itself: `^` types an
    // Integer power by its exponent (a negative one answers a Float).
    auto inferBinaryOp(
        TokenType op,
        const TypePtr& left,
        const TypePtr& right,
        SourceLocation loc,
        const ast::Expr* rightExpr = nullptr) -> TypePtr;

    // Call checking (FunctionCall and DotCall, the latter desugared to
    // the same path with the receiver prepended as the first argument).
    // Resolves `name` against imported package interfaces and the user-defined
    // top-level/module-level function table (m_userSignatures) — not
    // make-block functions, whose implicit `this` receiver isn't a regular
    // param, so the "receiver is argument 0" UFCS desugaring used here
    // would mis-count arity for them (see checkMakeDef).
    auto checkCall(
        const std::string& name,
        const std::vector<TypePtr>& argTypes,
        SourceLocation loc,
        bool isDotCall = false,
        const ast::DotCall* dotCall = nullptr,
        const ast::Expr* callExpr = nullptr,
        // A call with neither node (`&.to(Float)`): its arguments,
        // receiver slot first when `isDotCall`.
        const std::vector<const ast::Expr*>* argumentExprs = nullptr) -> TypePtr;
    auto checkCallCore(
        const std::string& name,
        const std::vector<TypePtr>& argTypes,
        SourceLocation loc,
        bool isDotCall,
        const ast::DotCall* dotCall,
        const ast::Expr* callExpr,
        const std::vector<const ast::Expr*>* argumentExprs) -> TypePtr;
    // The steps of checkCallCore, in order (typechecker_call*.cxx). One that
    // returns a type has decided the call.
    struct CallSite;
    auto typeOfOpenReceiver(CallSite& site) -> std::optional<TypePtr>;
    auto layOutArguments(CallSite& site) -> void;
    auto selectedTypeArgument(CallSite& site, std::size_t i, const TypePtr& param) -> TypePtr;
    // How argument `i` of the call goes where `writtenParam` is wanted, and whether it does.
    auto argumentFit(CallSite& site, std::size_t i, const TypePtr& writtenParam) -> ArgFit;
    auto argumentFits(CallSite& site, std::size_t i, const TypePtr& writtenParam) -> bool;
    auto typeFromReceiver(CallSite& site) -> std::optional<TypePtr>;
    auto typeFromScope(CallSite& site) -> std::optional<TypePtr>;
    auto findUserFunctions(CallSite& site) -> std::optional<TypePtr>;
    // Where a candidate is from: a plain function in scope, or a `make` not of the library's.
    enum class CandidateOrigin { Plain, Make, Other };
    auto candidateOrigin(const CallSite& site, const Signature& signature) const -> CandidateOrigin;
    // That the call runs the plain function of its name in `module`, "" for the top level.
    auto noteCalledFunction(const CallSite& site, const std::string& module) -> void;
    // Whether the standard library declares it.
    auto fromLibrary(const Signature& signature) const -> bool;
    auto typeOfField(CallSite& site) -> std::optional<TypePtr>;
    auto findImportedFunctions(CallSite& site) -> void;
    auto narrowImportedFunctions(CallSite& site) -> std::optional<TypePtr>;
    auto mergeCandidates(CallSite& site) -> std::optional<TypePtr>;
    auto typeWithoutCandidates(CallSite& site) -> TypePtr;
    auto placeNamedArguments(CallSite& site) -> std::optional<TypePtr>;
    auto typeBeforeMatching(CallSite& site) -> std::optional<TypePtr>;
    auto matchCandidates(CallSite& site) -> void;
    auto narrowMatches(CallSite& site) -> void;
    auto chooseMatch(CallSite& site) -> std::optional<TypePtr>;
    auto recordDotTarget(CallSite& site, const Signature& matched) -> void;
    auto bindArguments(CallSite& site, const Signature& matched) -> void;
    auto bindLetters(CallSite& site, const Signature& matched) -> std::unordered_map<int, TypePtr>;
    auto applyLetters(
        CallSite& site,
        const Signature& matched,
        std::unordered_map<int, TypePtr>& genericSubst,
        const TypePtr& type) -> TypePtr;
    auto checkChosen(
        CallSite& site, const Signature& matched, std::unordered_map<int, TypePtr>& genericSubst)
        -> void;
    auto recordChosen(
        CallSite& site,
        const Signature& matched,
        std::unordered_map<int, TypePtr>& genericSubst,
        const TypePtr& selectedResult) -> void;
    auto reportArityMismatch(CallSite& site) -> TypePtr;
    auto reportMismatch(CallSite& site) -> TypePtr;
    auto typeOfChosen(CallSite& site) -> TypePtr;
    auto genericConflictAt(CallSite& site, const Signature& sig)
        -> std::optional<std::pair<std::size_t, TypePtr>>;
    // Whether some record, the program's or an imported one, has a field
    // `name`: what a call of that name on a value of unknown type may read.
    auto someRecordHasField(const std::string& name) const -> bool;
    // The one concrete result every function `name` may reach at `arity`
    // declares (`showValue` is a String whatever it is called on), or null.
    auto commonCandidateResult(const std::string& name, const std::vector<TypePtr>& argTypes)
        -> TypePtr;
    auto argMatchesParam(const TypePtr& argType, const TypePtr& paramType) const -> bool;
    // The alias comparisons argMatchesParam has under way, so that a recursive
    // alias meeting itself again matches rather than expands without end.
    mutable std::vector<std::pair<TypePtr, TypePtr>> m_aliasMatchesInProgress;
    // Where a function passed for `expected` returns what it may not, once
    // the other arguments fixed that: the result wanted, then the one given.
    // The parameters a block or capture takes from the function the position it
    // is written in expects (m_branchExpectation), which it consumes. Empty
    // when none is expected there.
    auto expectedBlockHints(const ast::Expr& expr) -> std::vector<TypePtr>;
    // The type of `expr`, a function or a value holding one, written where
    // `expected` is wanted. Any other expression is inferred on its own.
    auto inferHolding(const ast::Expr& expr, const TypePtr& expected) -> TypePtr;
    // What value `i` of `count` is expected to be in a call of the constructor
    // `name` (of the module `scope`, when written with it), itself written where
    // `expected` is wanted. Null when nothing says.
    auto expectedPayload(
        const std::string& name,
        const std::string& scope,
        std::size_t i,
        std::size_t count,
        const TypePtr& expected) -> TypePtr;
    // The function a record field `name` holds, as the signature a call through
    // it is matched against (the record first), and the record's name. None
    // when the receiver has no such field holding a function.
    auto calledFieldSignature(const std::string& name, const std::vector<TypePtr>& argTypes)
        -> std::optional<std::pair<Signature, std::string>>;
    auto blockResultMismatch(const TypePtr& expected, const TypePtr& given) const
        -> std::optional<std::pair<TypePtr, TypePtr>>;
    // `type` for a message: the letters the function being checked writes by
    // their written names (`T`), not as a renamed variable.
    auto withWrittenLetters(const TypePtr& type) const -> TypePtr;
    // Whether `letter` is one the current `make` bounds: the `A` of `make A is
    // Comparable => Span<A>`.
    auto hasMakeBound(const TypePtr& letter) const -> bool;
    // `name` is a record's, and nothing callable has it: `Point(x: 1)` means
    // `Point { x: 1 }`.
    auto recordCalledLikeFunction(const std::string& name) const -> bool;
    // Whether `value` is a literal the target takes as written: an integer
    // literal as a Float, a number as a sized number, `[1, 2.5]` as `[Float]`.
    // A distinct type takes none: it needs `.as` (kexhq/kex#874).
    auto literalCoercesTo(const ast::Expr& value, const TypePtr& target) const -> bool;
    // The values `value` is made of, each with the type `target` expects of it:
    // a list's elements, a tuple's, a map's keys and values, what a constructor
    // of the type holds, the two sides of a `then ... else`, the last value of
    // a `do` block. None when `value` is no such expression, or not one of
    // `target`'s shape.
    using LiteralPart = std::pair<const ast::Expr*, TypePtr>;
    auto literalParts(const ast::Expr& value, const TypePtr& target) const
        -> std::optional<std::vector<LiteralPart>>;
    // What follows from `value` going where a `target` is expected, for each
    // literal in it: an error when a sized integer cannot hold it, and a note
    // for both backends when it is a float there (decision 2: `let x: Float =
    // 1`). Every place that takes a value calls it, once the target is final:
    // literalCoercesTo is also asked while overloads are still being chosen,
    // and must stay a question.
    auto settleLiterals(const ast::Expr& value, const TypePtr& target) -> void;
    // Whether `send`/`sendFrom` on this receiver is process messaging. A
    // user type with its own `send` (a WebSocket `Connection`, say) goes
    // through ordinary overload resolution instead (kexhq/kex#398).
    // Whether `name` has an EXPLICIT `:>` contract for a receiver matching
    // `receiverType`, taking `arity` arguments past it (see
    // m_annotatedReceiverKeys). m_annotatedFunctions only
    // tracks NAMES, so an unrelated type's `:>` contract (Char's
    // `string :> String`) must not stop a different type's own plain `let`
    // function of the same name (Input's `string(expected: String)`) from
    // registering — receiver, not name, is what makes two functions the same.
    // Deliberately NOT a lookup into m_receiverSignatures: that table also
    // holds this same function's OWN provisional/plain-`let` registrations
    // (a type may overload one name several times, e.g. Date's `+(Duration)`
    // and `+(Period)`), so checking "any signature already there" would make
    // the first overload block every sibling one from ever registering.
    auto hasAnnotatedSignatureForReceiver(
        const std::string& name,
        const TypePtr& receiverType,
        std::size_t arity,
        const std::string& module) const -> bool;
    // Files `signature`, a `:>` contract for `name` on `receiverType`, under
    // each arity it takes, as the `make` blocks of `module` declare it.
    auto noteAnnotatedReceiver(
        const std::string& name,
        const TypePtr& receiverType,
        const Signature& signature,
        const std::string& module) -> void;
    // A receiver type and an arity as m_annotatedReceiverKeys files them:
    // `Set<A>` by its head, since each pass spells its variables apart;
    // `[Integer]` whole.
    auto annotatedReceiverKey(const TypePtr& receiverType, std::size_t arity) const -> std::string;
    auto resolveTypeQuery(const ast::TypeQuery& query) -> TypePtr;
    auto namedFunctionSignature(const ast::Expr& expr) -> const Signature*;
    // Why `written.function(...)` names nothing callable, if it does not: an
    // unknown module, or a local module without that member.
    auto namespaceCallProblem(
        const std::string& written, const std::string& resolved, const std::string& function)
        -> std::optional<std::pair<diag::Code, diag::Args>>;
    // Whether module `path` shares its name with a type (`DateTime`,
    // `Map`): its calls then also reach that type's static functions, which
    // `make` blocks declare, so its own members are not all it answers.
    auto moduleNamesType(const std::string& path) const -> bool;
    auto typeNameReference(const ast::Expr& expr) -> TypePtr;
    // The type `name` names when written where a value or pattern goes, or
    // null when it is a constructor (`World` is a value of type `Hello`).
    auto typeNamed(const std::string& name, SourceLocation location) -> TypePtr;
    // `Type<X>` for a parameter that selects a type by name (`let to(String,
    // in: TimeUnit)`), or null for any other parameter.
    auto namesKnownType(const std::string& name) const -> bool;
    auto typeSelectorParameter(const ast::Param& param) -> TypePtr;
    // What a function's or a block's body is about to bind: the scope it
    // binds in and the names already there (its parameters). Taken just
    // before the body is checked, for its `rescue`.
    struct BodyBindings {
        bool tracked = false;
        std::size_t scope = 0;
        std::unordered_set<std::string> before;
    };
    auto bodyBindings() const -> BodyBindings;
    // A `rescue` cannot read what the body it rescues binds: the failure can
    // come before the binding, and BEAM's `try` has no such value to give
    // it. One frame per rescue being checked: the scope the body bound in
    // and the names it bound there.
    struct RescueBlind {
        std::size_t scope = 0;
        std::unordered_set<std::string> names;
    };
    std::vector<RescueBlind> m_rescueBlind;
    // Reports `name` read at `at` inside a rescue that cannot see it, a
    // local of the body it rescues; true when it did.
    auto rescueCannotSee(const std::string& name, SourceLocation at) -> bool;
    // A `rescue` block's arms, each in its own scope; `onArm` gets the type and
    // the value of every arm that does not leave the enclosing function. A
    // `rescue return x` leaves it: `x` is one of the clause's `return`s.
    // `tries`, where given, are the `.try`s the rescue answers for: each
    // error a sum type of theirs can fail with needs an arm (kexhq/kex#879).
    // `ownBlock`: the rescue of a `do ... end` block itself, where `rescue
    // return x` makes `x` the block call's value and leaves no function.
    // `body`: what the rescued body bound, which the arms cannot read; null
    // for `trying`, whose body's scope is gone by then.
    auto checkRescue(
        const ast::RescueBlock& rescue,
        const BodyBindings* body,
        const std::function<void(const TypePtr&, const ast::Expr&)>& onArm = {},
        const std::vector<std::pair<SourceLocation, TypePtr>>* tries = nullptr,
        bool ownBlock = false) -> void;
    // Whether `trait`'s functions answer here: an opt-in module's trait
    // (`Blankable.Blankable`) only where that module is in scope.
    auto traitInReach(const std::string& trait) const -> bool;
    // Whether a trait in reach that `type` implements declares `function`.
    auto traitFunctionInReach(const TypePtr& type, const std::string& function) const -> bool;
    // The opt-in module out of scope here whose function `name` would take
    // `receiver` (`Blankable` for `"".blank?`), or "" when none would.
    auto hiddenOptInModule(const std::string& name, const TypePtr& receiver) const -> std::string;
    // The result of `name` on a receiver whose type claims a trait requiring
    // it, recorded as dispatched through that trait; null when none does.
    auto claimedTraitAnswers(
        const std::vector<TypePtr>& argTypes, const std::string& name, const ast::Expr* callExpr)
        -> TypePtr;
    // Reports a call to a trait requirement with a count of values the
    // requirement does not take, receiver included; true when it did.
    auto missesRequiredArity(
        const Signature& required, std::size_t given, const std::string& name, SourceLocation loc)
        -> bool;
    // Whether a call reaching a function a trait gives the receiver's type (a
    // requirement or a default body) passes a count it is not declared with;
    // reported when so.
    auto missesTraitArity(
        const std::vector<TypePtr>& argTypes, const std::string& name, SourceLocation loc) -> bool;
    // Compile-time intrinsic handlers (intrinsics.hxx; typechecker_intrinsics.cxx).
    friend auto findCompileTimeIntrinsic(std::string_view, std::size_t)
        -> const CompileTimeIntrinsic*;
    auto checkAs(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    // Notes a call of `value.to(T)` between two types no conversion joins:
    // `matched` is the declaration it chose.
    auto noteConversion(
        const ast::Expr* call,
        SourceLocation loc,
        const Signature& matched,
        const std::vector<TypePtr>& argTypes) -> void;
    auto mayConvert(const TypePtr& source, const TypePtr& target) -> bool;
    // Whether a `make` of `source` declares a `to` for `target`.
    auto declaresConversion(const TypePtr& source, const TypePtr& target) -> bool;
    auto checkIs(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    auto checkTypeReturnedBy(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    auto checkTypeOf(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    // Who owns a dot call once the overload rules chose its winner — the
    // one place a call's target is decided, so no later pass re-decides it:
    //   ReceiverType — the receiver's own type answers the function itself,
    //     and the winner is not its own module: its `make` function, or a
    //     trait default it inherits (inheriting a default makes it the
    //     type's function). The type is this program's or a unit's compiled
    //     apart, whose module holds what it inherits;
    //   Value — the receiver is erased (unknown, a type variable, `Any`) and
    //     another module answers the function too: the candidates disagree, so
    //     the value decides at run time (a sole provider still owns it);
    //   Winner — otherwise the winner's module owns it.
    enum class CallOwner { Winner, ReceiverType, Value };
    // What the receiver's own type answers a function with: its `make` block
    // (or an inherited trait default), or its home module's function over it.
    struct OwnAnswer {
        // The receiver's type, as the checker names it.
        std::string type;
        // "" for this program's types; a unit's compiled apart: its module.
        std::string home;
        // The home module's function (`Shop.Socket.TCP.close`), or "" when
        // the type's `make` block answers.
        std::string moduleFunction;
        auto decision() const -> DecidedCall {
            return moduleFunction.empty() ? DecidedCall{CallKind::MakeFunction, type}
                                          : DecidedCall{CallKind::ModuleFunction, moduleFunction};
        }
    };
    struct OwnerDecision {
        CallOwner owner = CallOwner::Winner;
        // With ReceiverType: what the type answers with.
        OwnAnswer own;
    };
    // `competing`: another module answers the function at the winner's arity.
    auto ownerOfCall(
        const std::vector<TypePtr>& argTypes,
        const std::string& function,
        const std::string& winnerModule,
        bool competing) -> OwnerDecision;
    auto ownTypeAnswers(const std::vector<TypePtr>& argTypes, const std::string& function)
        -> std::optional<OwnAnswer>;
    auto typeHomeModule(const std::string& type) const -> std::optional<std::string>;
    auto ownTypeIdentity(const std::string& name) const -> std::string;
    auto foldTypeOf(
        const ast::Expr& expr, const ast::DotCall& call, const std::vector<TypePtr>& argTypes)
        -> void;
    auto checkProcessSpawn(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    auto foldProcessSpawn(
        const ast::Expr& expr, const ast::DotCall& call, const std::vector<TypePtr>& argTypes)
        -> void;
    auto foldSupervisorRegister(
        const ast::Expr& expr, const ast::DotCall& call, const std::vector<TypePtr>& argTypes)
        -> void;
    // Backing store for the pointer namedFunctionSignature returns when the
    // match came from imported interfaces.
    std::vector<Signature> m_importedSignatureCache;
    // `type X = Type.returnedBy(f)` declarations, held until the builtin type
    // names exist.
    // Each with the module it is declared in, whose names its query reads
    // (`Type.of(handlerType)`, a private function of `Net.HTTP`).
    struct ComputedAlias {
        std::string identity;
        const ast::TypeQuery* query;
        std::string module;
    };
    std::vector<ComputedAlias> m_computedAliases;
    // Declared functions by name, so `type X = Type.returnedBy(f)` can read a
    // return annotation before signature registration has run.
    std::unordered_multimap<std::string, const ast::FunctionDef*> m_functionDeclarations;
    // `value`, when it is a foreign call (`BEAM.wxImage.getAlpha(image)`), as
    // the type the place it flows into expects: a call with no type of its
    // own has the one its annotation, parameter or declared result gives it.
    // Lowering reads it to bring the Erlang value into the Kex
    // representation of that type (a raw binary into a `Binary`).
    void adoptForeignResult(const ast::Expr* value, const TypePtr& expected);
    // The foreign calls already reported for a `Binary`/`Char` inside the
    // type expected of them, so a call checked again is reported once.
    std::unordered_set<const ast::Expr*> m_nestedForeignReported;
    auto declaredBindingType(
        const std::optional<ast::TypeExprPtr>& annotation,
        const TypePtr& valueType,
        SourceLocation loc,
        const ast::Expr* value = nullptr) -> TypePtr;
    auto declaredConstantType(
        const std::string& name,
        const TypePtr& valueType,
        SourceLocation loc,
        const ast::Expr* value) -> TypePtr;
    bool m_inSyntheticMain = false;
    // Trait conformance for a value type, lifting a nullary ADT constructor
    // (`Dog`) to the ADT that declares the conformance (`Animal`).
    auto satisfiesTrait(const TypePtr& type, const std::string& traitName) const -> bool;
    // Scope management
    auto pushScope() -> void;
    auto popScope() -> void;
    auto defineVar(const std::string& name, TypePtr type, TypeEnv::Binding binding = {}) -> void;
    // A binding the program writes (`let`, `var`, a pattern's name): a name
    // the current scope already binds is a redeclaration, reported at
    // `where`; the first binding's kind is kept. `named` is where the name
    // itself is written (`p` in `var p = ...`), which tooling records; it
    // defaults to `where`.
    auto declareVar(
        const std::string& name,
        TypePtr type,
        bool isVar,
        SourceLocation where,
        SourceLocation named = {},
        std::optional<ConstantNumber> constant = std::nullopt,
        bool calledBare = false) -> void;
    auto lookupVar(const std::string& name) const -> TypePtr;
    // How the nearest binding of `name` was made, or null.
    auto bindingOf(const std::string& name) const -> const TypeEnv::Binding*;
    // The index in m_scopeStack of the scope binding `name`; none for a global.
    auto bindingScope(const std::string& name) const -> std::optional<std::size_t>;
    // Whether a pattern being bound is a `var`'s (set by `var` destructuring).
    bool m_patternBindsVar = false;
    // Binding a block's tuple parameter, which has no other pattern to take
    // what it does not match.
    bool m_patternIsParameter = false;
    // The concrete declared result of a zero-parameter binding, which a bare
    // reference to it auto-calls; nullptr when there is none (#329).
    auto zeroArgBindingResult(const std::string& name) -> TypePtr;
    // The one zero-parameter function `name` names here, or null: what a bare
    // reference to it calls.
    auto zeroParameterSignature(const std::string& name) const -> const Signature*;
    // The FuncType of a bare reference to a one-or-more-parameter function
    // used as a VALUE (`check(addPair)`, no `~`); nullptr when there is no
    // single concrete signature to answer with (#350).
    auto functionValueType(const std::string& name) -> TypePtr;

    // Error reporting
    // A diagnostic of a registered kind (kexhq/kex#656). Inference variables
    // in the values are named the way error(loc, msg) names them.
    auto error(diag::Code code, SourceLocation loc, diag::Args args = {}) -> void;
    auto warning(diag::Code code, SourceLocation loc, diag::Args args = {}) -> void;
    auto typeMismatch(SourceLocation loc, const TypePtr& expected, const TypePtr& actual) -> void;
    // Labels the diagnostic just reported (kexhq/kex#657): what its primary
    // span is, and another place it involves with what that place is.
    auto labelLast(std::string primary, SourceLocation other, std::string otherLabel) -> void;
    // The expression a clause answers with: its last, through a `return`.
    static auto resultExpressionOf(const ast::FunctionClause& clause) -> const ast::Expr*;
    // A conditional without `else` (`if … end`, `x if cond`): allowed as a
    // statement, but it has no value, so a place that needs one reports
    // IfWithoutElseHasNoValue instead of a Void mismatch (#809).
    static auto hasNoValue(const ast::Expr* expr) -> bool;
    // The one place where a value meets the type it must have: a result, an
    // assignment, a field, a default, a branch. True when `type` fits, or is
    // not known well enough to say; what it leaves open is then filled from
    // `expected`. False once the mismatch is reported, by `mismatch` where the
    // place words it itself. `value` is the expression, where there is one: a
    // literal takes the type of its place. With `firstOwnVar`, a type holding a
    // variable from before it is not filled: that one is someone else's.
    using MismatchReport = std::function<void(const TypePtr& actual)>;
    auto expect(
        const ast::Expr* value,
        const TypePtr& type,
        const TypePtr& expected,
        SourceLocation loc,
        const MismatchReport& mismatch = nullptr,
        int firstOwnVar = 0) -> bool;
    // True, and the check is left until the body answers, when `actual` is a
    // make-block function's result its body has not decided yet
    // (m_pendingResults): `main` above the make block cannot know it.
    auto deferIfPending(const TypePtr& actual, const TypePtr& expected, SourceLocation loc) -> bool;
    // A pending result has its answer: bind it, then run every check that
    // was waiting for it (m_pendingChecks).
    auto answerPending(int id, const TypePtr& answer) -> void;

    std::vector<Diagnostic>* m_diagnostics = nullptr;
    // The type a typed binding asks of the conditional or `match` it is bound
    // to (`let answer : Any = match …`). Each arm is checked against it
    // rather than against the first arm (kexhq/kex#506). Taken — and so
    // cleared — by the construct it was set for, which passes it on to the
    // values of its branches (inferValue).
    TypePtr m_branchExpectation;
    TypeEnv m_globals;
    // Analyzer::setLinkedModules.
    std::optional<std::set<std::string>> m_linkedModules;
    // The program's top-level `let name = expr` values. Functions are checked
    // before the synthetic main blocks that bind these, so a call through one
    // (`layout(live)`) has no type for it yet — but it is still the program's
    // own name, and an import of the same name must not answer the call.
    std::unordered_set<std::string> m_topLevelValueNames;
    std::vector<TypeEnv> m_scopeStack;
    std::vector<std::vector<ImportSelection>> m_importScopeStack;
    // The program's modules and their members, for what a `using` brings in.
    std::shared_ptr<const ModuleSymbols> m_programModules;
    // Reports each bare name the newest of `active` (the `using`s in force
    // in module `within`) brings in that an earlier one already did, from
    // another module (resolve_core::mergeImportOrigin).
    auto
    reportAmbiguousImports(const std::vector<ImportSelection>& active, const std::string& within)
        -> void;
    // A `using` written in a body: in force for the rest of the scope.
    auto pushImport(ImportSelection selection) -> void;
    // Reports made once per place, however often the place is checked.
    std::unordered_set<std::string> m_reportedOnce;
    std::vector<std::string> m_entryFiles;
    // The functions and constructors a merged dependency's file declares
    // outside its module, by name, with that file: its own, not the program's.
    std::unordered_map<std::string, std::string> m_fileLocalTopLevel;
    // Reports a bare `name` no scope binds that only another file's top level
    // declares; false when it is not one.
    auto
    reportOtherFilesTopLevel(UndefinedKind kind, const std::string& name, const SourceLocation& at)
        -> bool;
    // What recordNames keeps (setRecordsNames).
    bool m_recordsNames = false;
    // For tooling (setRecordsNames): where each local a name uses is bound,
    // and every place one is bound.
    std::unordered_map<const ast::Expr*, SourceLocation> m_localDefinitions;
    std::vector<std::pair<std::string, SourceLocation>> m_bindingSites;
    std::unordered_map<const ast::Expr*, std::size_t> m_nameUses;
    std::unordered_map<const ast::Expr*, ScopeNames> m_scopeNames;
    std::vector<ScopeContext> m_scopeContexts;
    std::unordered_map<std::string, std::size_t> m_scopeContextIds;
    // A module path's root (`Util` of `Util.twice()`): no use of a name.
    std::unordered_set<const ast::Expr*> m_namespaceRoots;
    auto recordNames(const ast::Expr& expr) -> void;
    auto scopeContext() -> std::size_t;
    std::vector<ImportSelection> m_declarationImports;
    // The imports in force at each of `m_unresolvedFunctions`' calls, in step
    // with it: whether a function name is in reach depends on the call's own
    // file and block, not on what some other module of the program imports.
    std::vector<std::vector<ImportSelection>> m_unresolvedFunctionImports;
    auto resolveTraitReference(
        const std::string& written,
        const std::string& scope,
        const std::vector<ImportSelection>* imports,
        bool lastResort = true,
        std::vector<std::string>* ambiguous = nullptr) const -> std::string;
    std::unordered_map<const ast::FunctionDef*, std::vector<ImportSelection>> m_functionImports;
    std::unordered_map<const ast::MakeDef*, std::vector<ImportSelection>> m_makeImports;
    std::unordered_map<const ast::TraitDef*, std::vector<ImportSelection>> m_traitImports;
    std::unordered_map<const ast::MainBlock*, std::vector<ImportSelection>> m_mainImports;
    std::unordered_map<const ast::RecordDef*, std::vector<ImportSelection>> m_recordImports;
    std::unordered_map<const ast::TypeDef*, std::vector<ImportSelection>> m_typeImports;
    // A standalone contract (`prefixed : String -> Wrap`) reads its types
    // against the `using`s above it, as its definition does.
    std::unordered_map<const ast::TypeAnnotation*, std::vector<ImportSelection>>
        m_annotationImports;
    // Every module path any `using` in this program names, wherever it sits.
    // Not what decides whether a function name is in reach: that is the call's
    // own imports (`m_unresolvedFunctionImports`), since a union over the whole
    // program let one module's `using` reach every other file (kexhq/kex#570).
    std::unordered_set<std::string> m_importedModulePaths;
    // "App.Geometry" -> "Geometry" for `module App do export Geometry end`
    // — every `export` in the program, global rather than scope-stacked
    // like m_declarationImports/m_importScopeStack, since a re-export's
    // path is reachable from anywhere, not just where it was declared.
    // See resolveRecordName's alias-resolution step.
    std::unordered_map<std::string, std::string> m_moduleReexports;
    // `"Receiver#function"` -> the modules whose `make` blocks declared it inside
    // a `private do ... end`. Such a function is callable only from within its
    // module; `docs/modules.md` says so, and nothing enforced it — a private
    // make function travelled with the type into every importer
    // (rodolfo docs/kex-issues.md #13, kexhq/kex#281). Two modules may each
    // have their own (kexhq/kex#1444).
    std::unordered_map<std::string, std::set<std::string>> m_privateMakeFunctions;
    int m_nextTypeVar = 0;
    // `m_nextTypeVar` as it stood when the clause being checked started, so a
    // variable can be told apart from one an enclosing — or an already
    // finished — inference owns. `checkCall` uses it to decide whether calling
    // a variable-typed binding may bind that variable to a function type;
    // outside any clause nothing qualifies, which is what the initial value
    // says.
    int m_clauseVarMark = std::numeric_limits<int>::max();
    // Whether the clause being checked has a parameter no type is written for.
    // What its body passes on is not settled yet: `n - 1` reads as an Integer
    // before `n` is known to be any number.
    bool m_openParameters = false;
    TraitRegistry m_traits = TraitRegistry::withBuiltins();
    std::unordered_map<const ast::MakeDef*, std::vector<OwedFunction>> m_owedFunctions;
    // The parameter types each block was expected to take (inferBlock's hints).
    std::unordered_map<const ast::Expr*, std::vector<TypePtr>> m_blockHints;
    const ImportedInterfaces* m_importedInterfaces = nullptr;
    // resolveRecordName's last guess, by bare name: the records a name is a
    // suffix of, sorted, before the `using`s in scope narrow them. It depends
    // on nothing but the records known, and a name that nothing else claims
    // (`String`, a type parameter) asked it on every use.
    mutable std::unordered_map<std::string, std::vector<std::string>> m_recordSuffixes;
    std::unordered_map<const ast::DotCall*, ResolvedCallTarget> m_resolvedCalls;
    std::unordered_map<const ast::Expr*, const ast::Expr*> m_captureCalls;
    std::vector<std::unique_ptr<ast::Expr>> m_captureCallNodes;
    // Function captures waiting for the end of the check, when the parameter
    // type they flowed into is as known as it will be: a generic function's
    // (List's `filter(A -> Bool)`) is only a variable when the argument is
    // matched.
    struct PendingCaptureCall {
        const ast::Expr* value;
        const ast::CurryExpr* capture;
        TypePtr receiver;
        // The program's own functions the name reaches where it is written: one
        // taking the receiver is what it names, as `name(x)` is, before a
        // function `x.name`.
        std::vector<Signature> functions;
    };
    std::vector<PendingCaptureCall> m_pendingCaptureCalls;
    // `~(+)` types as `(T, T) -> T`, its `T` decided by the function it is
    // passed as (`[true].reduce(false, ~(+))` makes it Bool). Once the program
    // is checked, each operand is checked as `a + b` on it would be: `Bool + Bool`
    // was accepted, and both backends failed when it ran.
    struct PendingOperatorCapture {
        TokenType op;
        const ast::Expr* capture;
        TypePtr expected;
    };
    std::vector<PendingOperatorCapture> m_pendingOperatorCaptures;
    // `extra`: the types of the arguments after the receiver, for a capture
    // passed where a function of more than one parameter is expected
    // (`reduce(0, ~Integer.combine)` is `__capture.combine(__capture1)`).
    // The type a qualified capture's module names (`~String.split` names
    // String), resolved as a type annotation is, or null when it names none.
    // Reports nothing: most qualified captures name a module, not a type.
    auto captureOwnerType(const ast::CurryExpr& capture, SourceLocation location) -> TypePtr;
    auto decideCaptureAsCall(
        const ast::Expr& value,
        const ast::CurryExpr& capture,
        const TypePtr& receiver,
        const std::vector<TypePtr>& extra = {}) -> void;
    // `~Optional.wrap`: a requirement with no receiver of its own, of a trait
    // over constructors, captured on a type that implements it. Decided as
    // the call `Optional.wrap(__capture1)`; answers the capture's type, or
    // null when the capture is no such requirement.
    auto decideCaptureAsOwnerCall(const ast::Expr& value, const ast::CurryExpr& capture) -> TypePtr;
    // The values `P.function(...)` takes through the bounded type letter whose
    // placeholder is `variable`: its bound trait's requirement of that name,
    // receiver included (`T.combine(a, b)`, then `receiverFirst`), or none.
    auto letterRequirementArity(
        const TypePtr& variable, const std::string& function, bool& receiverFirst)
        -> std::optional<std::size_t>;
    auto constructorRequirementArity(const std::string& type, const std::string& function)
        -> std::optional<std::size_t>;
    std::unordered_set<const ast::Expr*> m_ownerCaptureCalls;
    // A call by name (`sqrt(x)`) that runs an imported function: its module.
    std::unordered_map<const ast::Expr*, std::string> m_calledModules;
    // `implement:` identities per make block, in written order — the
    // lowerer's `inheritedDefaults` consumes these instead of
    // re-resolving from its pre-pass usings (whose import order,
    // aliases, and only/except filtering differ from the checker's).
    std::unordered_map<const ast::MakeDef*, std::vector<std::string>> m_resolvedTraits;
    // Each default a trait's body defines, by clause: the trait's identity
    // (registerTraits). Its checked signature takes `This`.
    std::unordered_map<const ast::FunctionClause*, std::string> m_traitDefaultClauses;
    // Each trait's default definitions, by trait identity: a type implementing
    // the trait has them as its own functions (registerMakeSignature).
    std::unordered_map<std::string, std::vector<const ast::FunctionDef*>> m_traitDefaults;
    // A trait default written with its requirement (`into : F<A> -> (A -> F<B>)
    // -> F<B>` beside `let into(f) = ...`), by trait and name: the declaration
    // types each implementor's copy, its `F<A>` being the implementing type.
    std::map<std::pair<std::string, std::string>, const ast::TypeAnnotation*>
        m_traitDefaultDeclarations;
    // Per trait and requirement, the variable each trait parameter is in its
    // signature (`T` in `fold :> A -> (A -> T -> A) -> A`): a default calling
    // the requirement on `this` passes its own `T` there.
    std::map<std::pair<std::string, std::string>, std::unordered_map<std::string, int>>
        m_traitParameterLetters;
    // `signature`, whose receiver is a constructor applied (`F<A>`), at the
    // implementing type (`[X]`, `Box`): `F` its constructor and the
    // receiver's letters its arguments throughout. None when it is no such
    // signature.
    auto atImplementingType(Signature signature, const TypePtr& implementingType)
        -> std::optional<Signature>;
    // A requirement over a constructor at the implementing type, in fresh
    // letters and without its receiver: what an implementation's parameters
    // take. None for any other requirement.
    auto constructorRequirementAt(const Signature& required, const TypePtr& implementingType)
        -> std::optional<Signature>;
    // A requirement of the trait whose default is being checked, as called on
    // `this` there: the trait's parameters in the default's own letters, the
    // rest fresh, and the receiver first.
    auto traitRequirementInDefault(const Signature& required) -> Signature;
    // An inherited default's result, per implementing type, left for the
    // trait's body to answer: that type, and the result's variable.
    std::unordered_multimap<const ast::FunctionClause*, std::pair<TypePtr, int>>
        m_inheritedPendingResults;
    // `type` with each `This` in it the implementing type `receiver`: a trait
    // default as that type has it.
    static auto bindThis(const TypePtr& type, const TypePtr& receiver) -> TypePtr;
    // Whether two registrations are one function: the same parameters, and not
    // the defaults of two different traits (`Geo.Shape`'s and `Ui.Shape`'s
    // `describe`, both `This -> String`).
    auto sameFunction(const Signature& left, const Signature& right) const -> bool;
    // Whether a call here means another module's function than `function`, one of
    // `declared`: this module's own of the same parameters comes first
    // (kexhq/kex#1457).
    auto outrankedFunction(const std::vector<Signature>& declared, const Signature& function) const
        -> bool;
    std::unordered_map<const ast::Expr*, Signature> m_selectedCallSignatures;
    std::unordered_map<const ast::Expr*, Signature> m_bareCalls;
    // A `~name` capture of a function, as the checker settled it (#640).
    std::unordered_map<const ast::Expr*, Signature> m_captureSignatures;
    // Captures passed where a foul function type is expected.
    std::unordered_set<const ast::Expr*> m_capturesIntoFoul;
    ShownThrough m_shownThroughDistinct;
    std::unordered_map<const ast::Expr*, DecidedCall> m_decidedCalls;
    std::unordered_map<const ast::Pattern*, TypePtr> m_typeSelectorPatterns;
    std::unordered_map<const ast::Param*, TypePtr> m_parameterTypes;
    std::unordered_map<const ast::Pattern*, TypePtr> m_boundPatternTypes;
    std::unordered_map<const ast::FunctionClause*, ClauseTypes> m_clauseTypes;
    std::unordered_map<const ast::Param*, std::string> m_parameterTraits;
    std::unordered_set<const ast::Param*> m_traitTypedParameters;
    std::unordered_map<const ast::FunctionDef*, std::string> m_makeTargetTraits;
    std::unordered_map<const ast::MakeDef*, std::vector<std::string>> m_makeTargetIdentities;
    // Each owner of a `make Type<Point>` (typeValueOwner), with the name its
    // type values carry.
    std::unordered_map<std::string, std::string> m_typeValueOwners;
    // The function each bare call names, as resolved in its scope.
    std::unordered_map<const ast::Expr*, std::string> m_calledFunctions;
    // The module constant each bare name names, as resolved in its scope.
    std::unordered_map<const ast::Expr*, std::string> m_referencedConstants;
    // Integer literals a Float takes (noteFloatLiteral).
    std::unordered_set<const ast::Expr*> m_floatLiterals;
    std::unordered_map<const ast::RecordPattern*, std::string> m_recordPatterns;
    // The type whose constructor each constructor pattern matches.
    std::unordered_map<const ast::Pattern*, std::string> m_patternConstructors;
    std::unordered_map<const ast::Expr*, std::string> m_constructedRecords;
    std::unordered_map<const ast::TypeExpr*, std::string> m_annotatedRecords;
    // Every declared type (record or not) a written type name means.
    std::unordered_map<const ast::TypeExpr*, std::string> m_annotatedTypes;
    // The alias a written type name is, by identity: its type is what the
    // alias stands for, which no longer says so.
    std::unordered_map<const ast::TypeExpr*, std::string> m_annotatedAliases;
    // Each standalone contract (`open : FilePath -> FileMode.Read -> ...`) as
    // annotationToSignature resolved it.
    std::unordered_map<const ast::TypeAnnotation*, Signature> m_contractSignatures;
    // Each `make` target's own functions, across all its blocks (ownFunctionKey),
    // and the trait defaults each block inherits for its target: the type's
    // own function of a name and arity beats a default, whichever block it is in.
    std::unordered_map<std::string, std::set<std::string>> m_ownFunctionsByTarget;
    std::unordered_map<const ast::MakeDef*, std::vector<InheritedDefault>> m_inheritedDefaults;
    // Each function's overloads no value tells apart (decideOverloads).
    InseparableOverloads m_inseparableOverloads;
    // Each written type as resolved where it stands, and the test made of it
    // when first asked (valueTestOf).
    std::unordered_map<const ast::TypeExpr*, TypePtr> m_writtenTypes;
    mutable std::unordered_map<const ast::TypeExpr*, ValueTestPtr> m_valueTests;
    RivalFunctions m_rivalFunctions;
    // The declared parameter types of the functions of the `make` block being
    // checked, for noteRivalFunctions.
    std::vector<std::pair<const ast::FunctionDef*, std::vector<std::vector<TypePtr>>>>
        m_makeFunctionTypes;
    // Every transparent alias the program declares, by name, and what each
    // one a run-time dispatcher tests stands for, as written.
    DeclaredAliases m_declaredAliases;
    std::unordered_map<std::string, std::string> m_structuralAliases;
    // The types modules declare: each by its identity, and the module that
    // declares each name first.
    std::unordered_set<std::string> m_moduleTypeIdentities;
    // The identities of the opaque types modules declare (`type Shared<X>` in
    // `Process`): no alias, no constructors, so nominal by identity alone.
    std::unordered_set<std::string> m_opaqueModuleTypes;
    // Every type name the program declares (kex::collectDeclaredTypeNames).
    std::set<std::string> m_declaredTypeNames;
    // The same, before `make` targets are added: a `make` declares its
    // target as a type, so a `make` for a name nothing else declares (a typo
    // of a record's name) is found against this one (kexhq/kex#772).
    std::set<std::string> m_declaredBeforeMakes;
    // Whether resolving an annotation reports a name it cannot resolve (off
    // while probing a prefix, `FileMode` of `FileMode.Write`), and the
    // written names already reported.
    bool m_reportUnknownTypes = true;
    // By where and what was written, not by node: `Type.of(X)` resolves a
    // temporary, whose address the next one has again.
    std::set<std::tuple<std::string, int, int, std::string>> m_reportedUnknownTypes;
    // Type splices already reported outside a generated declaration (KEXEC-0058).
    std::unordered_set<const ast::TypeExpr*> m_reportedTypeSplices;
    bool m_declarationsRegistered = false;
    // Each with the imported types it named out of reach where it was written
    // (unreachedImportedTypes), which the `using`s there decided.
    struct PendingUnknownType {
        ast::TypeName name; // a copy: the one written may be a temporary
        SourceLocation at;
        std::vector<std::string> unreached;
    };
    std::vector<PendingUnknownType> m_pendingUnknownTypes;
    std::unordered_map<std::string, std::string> m_typeDeclaringModules;
    // Types declared at the top level, outside any module. A top-level
    // `ParseError` is itself, even where a module (`Parsing`) declares a type
    // of the same name.
    std::unordered_set<std::string> m_topLevelTypeNames;
    // The trait each type spelling names in the module it was written in
    // (writtenKey), as resolveTypeExpr resolved it.
    std::unordered_map<std::string, std::string> m_writtenTraits;
    static auto writtenKey(const std::string& scope, const std::string& written) -> std::string {
        return scope + "\n" + written;
    }
    // The imported overloads of each binary operator (and of `==` for a
    // `!=`) its scope could see when it was checked: decideOperators runs
    // after the scope (its `using`s) is gone.
    std::unordered_map<
        const ast::Expr*,
        std::unordered_map<std::string, std::vector<const ImportedFunction*>>>
        m_operatorImports;
    // The same, through the right operand: for a `+` or `*` its type's overload
    // may apply to the operands swapped (`2 * z`, kexhq/kex#894).
    std::unordered_map<const ast::Expr*, std::vector<const ImportedFunction*>>
        m_swappedOperatorImports;
    // A plain number meeting a `Numeric` type (`2 - z`), decided as the expression
    // it stands for: `__liftRight.fromNumber(__liftLeft) - __liftRight`, the
    // operands bound by those names (kexhq/kex#894). The checker's own nodes.
    std::unordered_map<const ast::Expr*, const ast::ExprPtr*> m_liftedOperators;
    // A deque: its elements stay where they are as others are added.
    std::deque<ast::ExprPtr> m_liftedOperatorNodes;
    static auto comparesValues(TokenType op) -> bool;
    auto liftedOperator(
        const ast::Expr& expr, TokenType op, const TypePtr& leftType, const TypePtr& rightType)
        -> TypePtr;

public:
    auto liftedOperators() const
        -> const std::unordered_map<const ast::Expr*, const ast::ExprPtr*>& {
        return m_liftedOperators;
    }

private:
    std::unordered_map<const ast::DotCall*, StaticTypeAnswer> m_staticTypeOfCalls;
    std::unordered_map<const ast::DotCall*, std::string> m_moduleInfoCalls;
    std::unordered_set<const ast::DotCall*> m_foreignModuleInfoCalls;
    std::unordered_map<const ast::DotCall*, std::string> m_supportsCalls;
    // `X.module` and `info.supports?(:f)` (#857, #856): their type, or null
    // for any other call.
    auto checkModuleInfoCall(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    auto checkSupportsCall(const ast::Expr& expr, const ast::DotCall& call) -> TypePtr;
    auto moduleThroughImports(
        const std::string& written, const std::function<bool(const std::string&)>& isModule) const
        -> std::optional<std::string>;
    std::unordered_set<std::string> m_referencedModules;
    // Source module identities declared by the current compilation unit.
    // Local modules take precedence over package interfaces with the same name.
    std::unordered_set<std::string> m_localModules;
    // Every constructor in reach of the program, and what a bare one means.
    ConstructorTable m_constructors;

    // typeName -> constructor names.
    std::unordered_map<std::string, std::vector<std::string>> m_adtVariants;
    // Where a sum type of this program is declared, by identity: what a
    // diagnostic about the type points back at (kexhq/kex#719).
    std::unordered_map<std::string, SourceLocation> m_adtDeclarations;
    // What checkClauseCoverage found, each under its definition's scope,
    // name and arity; and where each definition of those is written, since
    // only the sole definition of them is judged.
    // A definition's module, the type its `make` is for ("" for none), its name
    // and arity, and where one is written.
    using ClauseCoverageKey = std::tuple<std::string, std::string, std::string, std::size_t>;
    using ClauseCoverageSite = std::tuple<std::string_view, int, int>;
    struct ClauseCoverageGap {
        ClauseCoverageKey key;
        std::string name;
        SourceLocation location;
        std::string type;
        std::vector<std::string> missing;
    };
    std::vector<ClauseCoverageGap> m_clauseCoverageGaps;
    // The definitions noteClauseCoverage judged, with the types checking
    // their first clause gave each parameter: what the clauses together must
    // take, asked once every type is known.
    std::vector<std::pair<ClauseCoverageKey, const ast::FunctionDef*>> m_clauseCoverageDefs;
    std::unordered_map<const ast::FunctionDef*, std::vector<TypePtr>> m_clauseParamTypes;
    std::map<ClauseCoverageKey, std::set<ClauseCoverageSite>> m_clauseCoverageSites;
    // The program's own top-level types whose names a prelude type also has:
    // their values carry NamedType::shadowsPrelude.
    std::unordered_set<std::string> m_preludeShadows;
    // `type` as the program's own when it names one of m_preludeShadows.
    auto ownType(const TypePtr& type) const -> TypePtr;
    // Whether `type` is a record or variant type whose `==` is Comparable's,
    // from its own `compare`: no `=:=` for it, at any depth.
    auto equalByCompare(const TypePtr& type) const -> bool;
    // Whether every value of `type` holds no number Kex compares by value (no
    // Float, `Number` or Measure, nothing unknown), so two of them are `==`
    // exactly when they are the same term (BuiltinOperands::Exact).
    // `typeArgs` fill a generic record's or ADT's parameters; `seen` holds the
    // declared types already being looked into, which a recursive type meets
    // again.
    auto comparedExactly(
        const TypePtr& type,
        const std::vector<TypePtr>& typeArgs,
        std::unordered_set<std::string>& seen) const -> bool;
    // The fields of the record `named` is: the program's own, or the
    // prelude's under a name the program reuses (none for a prelude variant
    // type). m_recordFields.end() when it is no record.
    auto findRecordFields(const NamedType& named) const -> std::
        unordered_map<std::string, std::unordered_map<std::string, TypePtr>>::const_iterator;
    // Where m_recordFields keeps a shadowed prelude record's fields.
    static auto preludeRecordKey(const std::string& name) -> std::string {
        return "<prelude>." + name;
    }
    // How many type parameters this program's records and sum types declare,
    // by identity: `Box<A, B>` written for a `record Box<A>` is refused.
    std::unordered_map<std::string, std::size_t> m_declaredTypeArity;
    std::vector<PatternBinding> m_patternBindings;
    std::vector<RecordKey> m_recordKeys;
    std::unordered_map<const ast::Expr*, OptionalField> m_optionalFields;
    std::vector<TypeReference> m_typeReferences;
    std::unordered_set<const ast::Pattern*> m_stringPatterns;
    // Type patterns whose run-time test is the form alone (unionMembersTaken).
    std::unordered_set<const ast::Pattern*> m_formOnlyTypePatterns;
    std::unordered_set<const ast::Pattern*> m_constantPatterns;
    // Whether `pattern` names a constant in reach, and no constructor or type.
    auto namesConstant(const ast::ConstructorPattern& pattern) -> bool;
    // Whether `pattern` is one of m_constantPatterns or holds one: what it
    // takes is known only at run time, so it covers nothing, like a guard.
    auto comparesConstant(const ast::Pattern& pattern) const -> bool;
    // Make-block functions that carry a `:>` declaration. That declaration is
    // authoritative, so the inferred signature of its `let` must not be
    // registered alongside it as a second, permissive overload.
    std::unordered_set<std::string> m_annotatedFunctions;
    // Same idea, scoped by RECEIVER and arity as well as name: function name ->
    // the receiver types (as typeToString) and arities that have their OWN
    // explicit `:>` contract, as `String/1`. m_annotatedFunctions alone cannot answer "does THIS type's
    // function have a contract" — only "does ANY type's function by this name"
    // — which let one type's annotation (Char's `string :> String`) block a
    // same-named plain `let` function on an unrelated type (Input's
    // `string(expected: String)`) from ever registering (#251).
    std::unordered_map<std::string, std::set<std::pair<std::string, std::string>>>
        m_annotatedReceiverKeys;
    // The arities each receiver type's make blocks define a function with,
    // filed as m_annotatedReceiverKeys files its declarations.
    std::unordered_map<std::string, std::set<std::pair<std::string, std::string>>>
        m_definedReceiverKeys;
    // Declarations in a make block written with `:` whose first parameter is
    // not the receiver.
    std::unordered_set<const ast::TypeAnnotation*> m_receiverlessSignatures;
    auto checkPatternArity(const ast::Pattern& pattern) -> void;
    // The ADT a scrutinee type belongs to ("Optional", "Result", …), or ""
    // when the type is not a closed ADT (a type variable, Any, a record).
    auto adtNameOfType(const TypePtr& type) const -> std::string;
    // Whether an expression always exits the enclosing function, so the
    // match arm / branch it forms hands no value to its surroundings.
    static auto alwaysReturns(const ast::Expr& expr) -> bool;
    static auto alwaysReturns(const std::vector<ast::ExprPtr>& body) -> bool;
    // The type `Ctor(args...)` produces, or nullptr when the name is not a
    // registered ADT constructor.
    auto siblingConstructorJoin(const TypePtr& a, const TypePtr& b) const -> TypePtr;
    // The type a collection's elements so far (`joined`) and the next one
    // (`next`) share, for a list's elements and a map's keys and values: an
    // undetermined one adopts the other, a function type is kept as it is, and
    // anything else goes through joinBranchType, so `[1, "a"]` is
    // `[Integer | String]`. No trait is ever picked as the joined type
    // (docs/typechecker-hm-plan.md, decision 3): a trait type is only written.
    auto joinElementType(TypePtr joined, const TypePtr& next, int firstOwnVar = kEveryVarOwn)
        -> TypePtr;
    // `a | b`, flattened and without duplicates.
    static auto unionOf(const TypePtr& a, const TypePtr& b) -> TypePtr;
    // The one join for conditional branches and list elements (§4.5 rule 3):
    // a branch that never returns drops out, an undetermined side adopts the
    // other, sibling constructors join into their ADT, of two that fit the
    // wider one wins (whichever comes first), Void beside a value has no
    // value, and anything else joins into the union.
    //
    // `firstOwnVar` is the first inference variable made while checking what
    // joins. Only those are holes the other side may fill. One made before
    // is a parameter or binding still being inferred, a value of its own:
    // it joins as a member, so `let pick(c, x) = c then x else "s"` is
    // `A | String` and `[x, "s"]` an `[A | String]`, not a String
    // (kexhq/kex#1236). Left out, every variable is a hole.
    static constexpr int kEveryVarOwn = std::numeric_limits<int>::min();
    auto
    joinBranchType(const TypePtr& joined, const TypePtr& next, int firstOwnVar = kEveryVarOwn) const
        -> TypePtr;
    // A conditional's or a match's branches: each branch's type, and where
    // its value comes from (for an error at that branch).
    struct Branch {
        TypePtr type;
        SourceLocation location;
        // The value as written, where it is one expression: a literal there
        // goes into a distinct type the way it would on its own.
        const ast::Expr* value = nullptr;
    };
    // With `expected` (a declared result, a typed `let`), each branch is
    // checked against it and a wrong one is reported at that branch; the
    // result is `expected`. Without, the branches join (joinBranchType).
    // `firstOwnVar` is the first inference variable made while checking the
    // branches (fillBranchHoles).
    auto joinBranches(const std::vector<Branch>& branches, const TypePtr& expected, int firstOwnVar)
        -> TypePtr;
    // A branch or element built with holes (`Ok(n / 2)` is `Result<Integer,
    // T7>`, `None` is `T3?`) takes them from the type the whole came to, so
    // what is recorded for it (hovers, `-t`) is that type. Only a branch whose
    // variables are all its own (made at `firstOwnVar` or later) is filled,
    // and nothing is bound when the two do not unify. A bare variable is left
    // alone: it may be a parameter whose type is still being inferred.
    auto fillBranchHoles(const TypePtr& branch, const TypePtr& result, int firstOwnVar) -> void;
    // The type a conditional's branches are checked against: the one expected
    // of it, unless that is Void. A Void result discards the value, so the
    // conditional is a statement there and its branches may produce anything.
    auto branchCheckTarget(const TypePtr& expected) const -> TypePtr;
    // `scope`: a module the call names (`Model.RecordDecl(entry)`), looked in
    // first; otherwise the enclosing modules, innermost first.
    // The constructor `name` resolves to there, by the same rules.
    // `values`: how many it is given, which picks among several.
    auto constructorInfo(
        const std::string& name,
        const std::string& scope = {},
        std::optional<std::size_t> values = std::nullopt) const -> const Constructor*;
    // What the bare `name` means here (ConstructorTable::resolve).
    auto resolveConstructor(
        const std::string& name, std::optional<std::size_t> values = std::nullopt) const
        -> ResolvedConstructor;
    auto constructorResultType(
        const std::string& name,
        const std::vector<TypePtr>& argTypes,
        const std::string& scope = {}) -> TypePtr;
    // Payload `i` of `info` as declared, resolved again in the declaring
    // module now that its records and aliases are known: an ADT is
    // registered before them.
    // The constructor `name` of the type `adt`, whatever others share its
    // spelling.
    auto constructorOf(const std::string& adt, const std::string& name) const -> const Constructor*;
    auto settleConstructorPayloads() -> void;
    auto declaredPayload(const Constructor& info, std::size_t i) -> TypePtr;
    // Errors when a constructor is applied to the wrong number of payloads
    // (`Broken(5)` for a nullary `Broken`).
    // The first argument of a call to `sig` that disagrees with what earlier
    // arguments bound a shared generic to, and the type it had to be.
    auto genericConflict(
        const Signature& sig,
        const std::vector<TypePtr>& argTypes,
        const std::function<TypePtr(std::size_t, const TypePtr&)>& selectedType)
        -> std::optional<std::pair<std::size_t, TypePtr>>;
    // What a generic parameter's letters bind to in `type`: a union of one
    // constructor applied several ways, `Integer? | String?`, as that
    // constructor applied to the joined arguments, `(Integer | String)?`. Any
    // other type as it is.
    auto mergedApplications(const TypePtr& type) const -> TypePtr;
    // The type a `var` holds that starts as `[]`, `{}` or `None` (in a tuple
    // too): what its elements are is a variable, fixed by the first value
    // written to it (fixEmptyVar), rather than the unknown every write fits
    // (kexhq/kex#1374).
    auto emptyVarType(const ast::Expr& value, const TypePtr& type) -> TypePtr;
    auto fixEmptyVar(const TypePtr& held, const TypePtr& written) -> void;
    // The type of such a `var` with what a write has fixed since filled in, so
    // that the next one is checked against it.
    auto emptyVarAsKnown(const TypePtr& type) const -> TypePtr;
    // The variables emptyVarType made.
    std::unordered_set<int> m_emptyVarHoles;
    auto checkConstructorPayloads(
        const std::string& name,
        const std::vector<TypePtr>& argTypes,
        const WrittenArgs& written,
        SourceLocation loc,
        const std::string& scope = {}) -> void;
    // Errors when a constructor pattern names an arm of a DIFFERENT ADT than
    // the value being matched — `if let Ok(x) = anOptional`.
    auto checkPatternConstructorOwner(const ast::Pattern& pattern, const TypePtr& expected) -> void;
    // `Shape.Box`: how `name`, a constructor of the type `typePath` names,
    // is written instead (`Box`, `Geo.Square` for `Geo.Area.Square`), or
    // nullopt when that type declares no such constructor. A constructor is
    // written with its module, never with its type (KEXET-0537).
    auto constructorThroughType(const std::string& typePath, const std::string& name) const
        -> std::optional<std::string>;
    // Each ADT's nullary variants, by the ADT's identity: what a variant type
    // (`FileMode.Write`, NamedType::variant) may name.
    std::unordered_map<std::string, std::unordered_set<std::string>> m_nullaryVariants;
    auto isNullaryVariant(const std::string& adt, const std::string& name) const -> bool {
        const auto variants = m_nullaryVariants.find(adt);
        return variants != m_nullaryVariants.end() && variants->second.contains(name);
    }

    // Record field types: typeName -> { fieldName -> TypePtr }.
    // Populated by a pre-pass over all RecordDefs so field access in function
    // chains (`user.name`, `point.x`) returns the declared field type.
    std::unordered_map<std::string, std::unordered_map<std::string, TypePtr>> m_recordFields;
    // Each record's field names in declared order: a positional pattern
    // `Point(x, y)` takes them in this order.
    std::unordered_map<std::string, std::vector<std::string>> m_recordFieldOrder;
    // The records the checked program itself declares, as opposed to the
    // imported ones seeded into m_recordFields from interfaces.
    std::unordered_set<std::string> m_programRecords;
    std::unordered_map<const ast::MakeDef*, MakeConformance> m_makeConformances;
    // The bounds of the `make` block whose bodies are being checked (#651).
    TypeArgBounds m_currentMakeBounds;
    // The positions the current `make` target leaves open (`make Tagged<_, E>`),
    // which `This<B>` fills.
    std::vector<std::size_t> m_currentMakeHoles;
    // This program's distinct types, by name and by qualified name.
    std::unordered_set<std::string> m_programDistinctTypes;
    // Type variables standing for unannotated FUNCTION PARAMETERS. The
    // field-read rule of kexhq/kex#242 infers a record for these and nothing
    // else: a variable bound by a pattern over an imported constructor
    // (`MainDef(info)`) is untyped only because interfaces carry no payload
    // types, and guessing a record for it misread `info.body`.
    std::unordered_set<int> m_unannotatedParamVars;
    // What an unannotated function asks of its unannotated parameters
    // (kexhq/kex#782). `let describe(x) = x.upperCase` checked clean, and
    // `describe(1)` failed at run time on both backends: nothing tied `x` to a
    // type, so nothing at the call knew `Integer` has no `upperCase`.
    // Each such parameter's variable, to its function ("name/arity") and
    // position; the functions called on each, by function and position; and
    // the calls to judge once every function has been checked.
    std::unordered_map<int, std::pair<std::string, std::size_t>> m_unannotatedParamOwner;
    std::unordered_map<std::string, std::map<std::size_t, std::set<std::string>>>
        m_parameterDemands;
    struct DemandedCall {
        std::string function;
        std::string key;
        std::vector<TypePtr> argTypes;
        SourceLocation location;
    };
    std::vector<DemandedCall> m_demandedCalls;
    // The calls of this program's functions, by the clause of the signature
    // each selected, with what each passes its parameters (none where it is
    // not known): judged against the clauses' patterns once every type is.
    struct PatternCall {
        const ast::Expr* call = nullptr;
        Signature selected;
        std::string name;
        std::vector<TypePtr> argTypes;
        SourceLocation location;
    };
    std::vector<PatternCall> m_patternCalls;
    std::unordered_map<const ast::FunctionClause*, const ast::FunctionDef*> m_definitionOfClause;
    // Whether no value of `type` matches `pattern`; false for what is open.
    auto neverMatches(const ast::Pattern& pattern, const TypePtr& type) const -> bool;
    // Whether every clause of the function `signature` is made from has a
    // pattern its argument never matches.
    auto noClauseMatches(const Signature& signature, const std::vector<TypePtr>& argTypes) const
        -> bool;
    auto reportUnmatchedCalls() -> void;
    // The calls of the prelude's `to` that no built-in conversion answers:
    // judged once every `make` has declared its own.
    struct ConversionCall {
        const ast::Expr* call = nullptr;
        TypePtr source;
        TypePtr target;
        SourceLocation location;
    };
    std::vector<ConversionCall> m_conversionCalls;
    auto reportNeverConverting() -> void;
    // Whether `type` has a function or field `name`: a field of its record,
    // or a function whose first parameter takes it.
    auto typeHasFunction(const TypePtr& type, const std::string& name) -> bool;
    // The calls of m_demandedCalls whose argument lacks what the function
    // calls on it.
    auto reportUnmetDemands() -> void;
    // Decision 1: an unannotated function is checked at each call, with the
    // types that call passes. Its body is checked once with fresh variables
    // (checkFunctionDef); this checks a copy of it again for each distinct
    // set of argument types a call settles, keeping only the errors and
    // leaving every answer as the first check gave it.
    auto checkUnannotatedCalls(const ast::Program& program) -> void;
    // Decision 1 at the call: the function a call reaches, when it is one
    // checked per call, and the type its body has for these arguments.
    auto unannotatedFunction(const std::string& name) -> const ast::FunctionDef*;
    auto settledArguments(const ast::FunctionDef& def, const std::vector<TypePtr>& argTypes)
        -> std::optional<std::vector<TypePtr>>;
    struct BodyCheck {
        TypePtr type;
        std::vector<Diagnostic> diagnostics;
        std::vector<DemandedCall> calls;
    };
    auto checkBodyAt(const ast::FunctionDef& def, const std::vector<TypePtr>& arguments)
        -> BodyCheck;
    auto callResultAt(const std::string& name, const std::vector<TypePtr>& argTypes) -> TypePtr;
    auto traitParameter(const ast::Param& param) const -> bool;
    auto traitResultFunction(const std::string& name) -> const ast::FunctionDef*;
    const ast::Program* m_checkedProgram = nullptr;
    bool m_unannotatedFunctionsReady = false;
    std::unordered_map<std::string, const ast::FunctionDef*> m_unannotatedFunctions;
    std::unordered_map<std::string, TypePtr> m_callResults;
    std::set<std::string> m_bodiesInProgress;
    // The copies those checks ran on: kept, so no later node reuses an
    // address a table still names.
    std::vector<std::unique_ptr<ast::FunctionDef>> m_callChecks;
    // Drops what checking `copy` recorded for its nodes.
    auto forgetAnswers(const ast::FunctionDef& copy) -> void;
    // Fields without a default whose declared type is not Optional.
    std::unordered_map<std::string, std::unordered_set<std::string>> m_requiredRecordFields;
    auto registerRecordFields(const ast::Program& program, bool namesOnly = false) -> void;
    // A dotted type name's nominal identity — the record or ADT it spells,
    // through an alias or a `using`-relative path if need be — or nullopt
    // when it names no declared type.
    // The type a function declared `name` has by its written annotations,
    // where the name is written; null when it is not fully annotated.
    auto declaredFunctionType(const std::string& name) -> TypePtr;
    // What an imported module's alias written here as `written` (its
    // segments) resolves to, through scope: the enclosing modules, the
    // prelude's automatic imports, the `using`s in reach (`only:`,
    // `except:`, `as:`), or a qualifier naming the module. `identity` is the
    // one alias reached, a key of m_typeAliases; with none, `unreached` holds
    // the aliases of that bare name declared by modules nothing here reaches.
    struct AliasReach {
        std::optional<std::string> identity;
        std::vector<std::string> unreached;
    };
    auto reachImportedAlias(const std::vector<std::string>& written) const -> AliasReach;
    // The alias `written` names from here: one in scope, else the prelude's.
    auto aliasNamed(const std::string& written) const -> std::optional<std::string>;
    // Its body; while the aliases are being registered, a name for it.
    auto aliasBody(const std::string& identity) const -> TypePtr;
    // Whether the module being checked may name it: a `private` one only from
    // inside the module that declares it.
    auto aliasVisible(const std::string& identity) const -> bool;
    // Whether `name` is only another module's `private` alias here.
    auto privateAliasElsewhere(const std::string& name) const -> bool;
    // The body of the alias `written` reaches through scope, or null.
    auto importedAliasReached(const std::vector<std::string>& written) const -> TypePtr;
    auto qualifiedNominalType(const std::string& qualified) const -> std::optional<std::string>;
    auto resolveRecordName(const std::string& name) const -> std::string;
    // The two modules whose record a bare `name` could be, when two imports
    // offer it equally and nothing nearer declares it.
    auto ambiguousRecordImport(const std::string& name) const
        -> std::optional<std::pair<std::string, std::string>>;
    // How strongly a `using` claims a bare name (resolve_core::mergeImportOrigin):
    // one naming it in `only:`, then a whole-module one. One with `as:` alone
    // claims none, and is asked last.
    enum class ImportClaim { Named, Whole, AliasOnly };
    static auto importClaim(const ImportSelection& import) -> ImportClaim;
    // The imports in scope, strongest claim first, each from the innermost
    // scope and the last `using` out, until `visit` answers true.
    auto anyImport(const std::function<bool(const ImportSelection&)>& visit) const -> bool;
    auto isRecordOrAdt(const std::string& identity) const -> bool;
    // The record a construction's written name reaches through a type alias
    // (`OtherGreeter { … }` for `type OtherGreeter = Greet`), with any type
    // arguments the alias applies; null when the name aliases no record.
    auto recordThroughAlias(const std::string& written) const -> TypePtr;
    // `type`, its aliases expanded, when that is a record; null otherwise.
    auto recordTarget(const TypePtr& type) const -> TypePtr;
    // The distinct type a construction's written name spells and the record
    // behind it (`PublicKey { … }` for `distinct type PublicKey = Key`), the
    // record carrying the arguments the distinct type applies to it.
    struct DistinctRecord {
        std::string distinctName;
        std::size_t typeParamCount = 0;
        TypePtr record;
    };
    auto distinctOverRecord(const std::string& written) const -> std::optional<DistinctRecord>;
    // The record a distinct type `type` stands for, its arguments applied
    // (`Box<String>` for `Tagged<String>`, `distinct type Tagged<A> =
    // Box<A>`); `type` itself when it is no distinct type over a record.
    auto recordBehindDistinct(const TypePtr& type) const -> TypePtr;
    // Whether the built-in `op` cannot apply to `type`: a record or ADT,
    // declared here or imported, a tuple, map or open record, a list for
    // anything but `+`, a distinct type over one of those, or a value typed
    // only by a non-structural trait. Such a type has only the operators
    // declared for it.
    auto lacksBuiltinOperator(const TypePtr& type, const std::string& op) const -> bool;
    // Whether such a type gets `op` from a trait: one it implements, or the
    // trait it is typed as, requiring or defaulting it.
    auto traitDeclaresOperator(const TypePtr& type, const std::string& op) const -> bool;
    // What an operator the receiver's trait requires answers (`+ :> This ->
    // Integer`), its right operand checked against it. None when the trait
    // requires no such operator.
    // The type a parameter matched by a constructor (`Circle(r)`) is of: the
    // ADT it builds, when that takes no type parameters. Empty otherwise.
    auto constructorPatternType(const ast::Pattern& pattern) const -> std::string;
    // A unary `-` the operand's type declares (taking only the receiver), its
    // call decided on `expr`; None for any other operand.
    auto unaryOperatorResult(const ast::Expr& expr, const TypePtr& operand) -> TypePtr;
    // Whether the stack is nearly spent (src/common/stack_guard.hxx): then the
    // program is reported, once, as nested too deeply to check, and the caller
    // stops recursing.
    auto outOfStack(SourceLocation location) -> bool;
    bool m_reportedOutOfStack = false;
    auto traitOperatorResult(
        const TypePtr& receiver, const std::string& op, const TypePtr& right, SourceLocation loc)
        -> TypePtr;
    // Whether anything declares `op` for `type`: its own make block, an
    // imported one, or a trait.
    auto declaresOperatorFor(const TypePtr& type, const std::string& op) const -> bool;
    // An overload of an operator: its signature, and the imported function
    // that implements it (null for one of this unit's own make blocks).
    struct OperatorOverload {
        Signature signature;
        const ImportedFunction* imported = nullptr;
    };
    // The overloads of `op` the type of a left operand declares itself: a
    // make block for it, local or imported, not a generic one.
    auto operatorOverloadsFor(
        const TypePtr& left,
        const std::string& op,
        const std::vector<const ImportedFunction*>& imported) -> std::vector<OperatorOverload>;
    auto swappedOperatorOverload(
        const std::string& op,
        const TypePtr& leftType,
        const TypePtr& rightType,
        const std::vector<const ImportedFunction*>& imports) -> std::optional<OperatorOverload>;
    // Decides every binary operator of `program` once its operands are typed
    // (m_decidedCalls): the left type's own overload (Operator, naming the
    // implementation and, for an imported one, its backend function), dispatch
    // on the value at run time (Dispatch, when the left type is not known), or
    // the built-in operator (Builtin, with what its operands are). The one
    // place an operator is decided; lowering and the walker read it.
    auto decideOperators(const ast::Program& program) -> void;
    // Whether a value of `type` is of one type the check can name, rather than
    // whichever type it turns out to be when it runs.
    auto knownWhenChecked(const TypePtr& type) const -> bool;
    // Resolves a bare module segment written at a call site (`Set.from(…)`)
    // against the modules `using` brought into scope, when the literal name
    // is not itself a registered module. See the .cxx for the precedence
    // rules (kexhq/kex#229).
    auto resolveModulePath(const std::string& name, const std::string& member) const -> std::string;
    // The same, without the enclosing module's own nested modules.
    // When `written` names more than one module with `call.name` (a module a
    // `using` brings in under the name of another, `Culture.Float` beside the
    // prelude's `Float`, adds to it): the one whose function takes the call's
    // arguments, `resolved` (the one the name reaches first) before the
    // others, and `resolved` when none does. Empty when only one has it.
    auto sameNameModuleFitting(
        const std::string& written, const std::string& resolved, const ast::DotCall& call) const
        -> std::optional<std::string>;
    // The modules besides `resolved` that `written` also names, as one
    // namespace with it (sameNameModuleFitting): a `using`'s module's child of
    // that name, and the name itself when `resolved` is another module.
    auto sameNameModules(const std::string& written, const std::string& resolved) const
        -> std::vector<std::string>;
    auto resolveImportedModulePath(const std::string& name, const std::string& member) const
        -> std::string;
    // Whether an imported `module` may be named here by its last segment
    // alone: it is the prelude's, this code is inside it, or a `using` of the
    // program loaded it (named it, a module enclosing it, or a module of its
    // unit). What both runtimes can reach: the walker looks a short name up
    // among the modules it has loaded, and BEAM calls what the checker chose.
    // A module no interface describes is not this rule's to refuse.
    auto shortNameReaches(const std::string& module) const -> bool;
    // The same for the name of a module a function is called on, which a `using`
    // in force here has to bring in: under one written in another module only,
    // `Limits.TOP` checked clean and was undefined on BEAM.
    auto moduleNameReaches(const std::string& module) const -> bool;
    // The same for an imported type: its own module's, or else the module
    // declaring it (`Parsing` for `Parsing.Input`).
    auto shortTypeNameReaches(const std::string& type) const -> bool;
    // The imported types a bare type name could be guessed to mean, none of
    // them in reach (shortTypeNameReaches); empty when the name means a type
    // here, or no module's type ends in it. Sorted.
    auto unreachedImportedTypes(const std::string& name) const -> std::vector<std::string>;
    // Whether a type is declared under the bare `name` itself: one of this
    // program's, or one at the top level of an imported file.
    auto bareTypeDeclared(const std::string& name) const -> bool;
    // Reports the bare `name` that names only `candidates` out of reach:
    // "`Parsing.Input` is not imported here", or the list of them.
    auto reportUnreachedName(
        UndefinedKind kind,
        const std::string& name,
        const std::vector<std::string>& candidates,
        const SourceLocation& at) -> void;

    // Type alias map — populated before function bodies are checked. Keyed
    // by identity, the module that declares it and its name (`Mock.Tick`).
    std::unordered_map<std::string, TypePtr> m_typeAliases;
    // The aliases this program declares, by identity.
    struct ProgramAlias {
        std::string module;
        std::string name;
        std::string file;
        bool isPrivate = false;
    };
    std::unordered_map<std::string, ProgramAlias> m_programAliases;
    // The file each of the program's modules is written in.
    std::unordered_map<std::string, std::string> m_moduleFiles;
    // The alias whose body, a single type name, is being read.
    std::string m_aliasBeingNamed;
    // The aliases each module declares, by the name it declares
    // them under (`Mock` -> `Tick` -> `Mock.Tick`): the scope a written name
    // is resolved through (reachImportedAlias).
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
        m_moduleAliasMembers;
    // Those of them every program reaches bare: the modules the prelude
    // imports automatically.
    std::vector<std::string> m_automaticAliasModules;
    std::unordered_map<std::string, ImportedDistinctType> m_distinctTypes;

    // Functions whose signatures came from a standalone TypeAnnotation
    // (`fact : Integer -> Integer`) — these are "declared" and checkFunctionDef
    // uses them to validate the body.  Pre-registered provisional sigs (for
    // forward-reference/recursion support) are NOT in this set, so they
    // don't accidentally gate body param-type overrides.
    std::set<std::string> m_annotationDeclared;
    // Exact lexical owner -> declared contracts. The unqualified call table
    // remains separate; this map prevents `A.get`'s annotation from being
    // used to validate `B.get` merely because their source names coincide.
    std::unordered_map<std::string, std::vector<Signature>> m_scopedDeclaredSignatures;

    // Per-clause signatures for top-level/module-level user functions,
    // built as each FunctionDef is checked — so a call to a function
    // defined earlier in the file gets real argument checking, the same
    // way the existing forward-reference limit already applies uniformly
    // (a call to a function defined *later*, or a self/mutually-recursive
    // call within a not-yet-finished FunctionDef, isn't in here yet and
    // checkCall falls back to Type::unknown() for it — no regression vs.
    // today, just not yet improved; that's call-graph SCC ordering,
    // phase 5b, not attempted here).
    std::unordered_map<std::string, std::vector<Signature>> m_userSignatures;
    // Local variable name -> the plain top-level function it was bound from
    // via a bare `~name` capture (`let f = ~greet`). A curried reference's
    // type is just a FuncType — positional parameter TYPES, no names — so
    // without this, a named-argument call through such a local (`f(loud:
    // true, name: "Ada")`) has no param names to match against and falls
    // back to matching by the call site's written order, which silently
    // swaps same-typed arguments (kexhq/kex#309). Best-effort: keyed by bare
    // variable name, so a shadowing rebind in a nested scope can leave a
    // stale entry for an outer same-named binding; harmless since the
    // lookup is only consulted after confirming the CURRENT binding really
    // is a FuncType.
    std::unordered_map<std::string, std::string> m_curryOrigin;
    // Receiver-aware signatures declared inside `make T do` blocks. Their
    // first parameter is the implicit receiver, matching UFCS call checking.
    std::unordered_map<std::string, std::vector<Signature>> m_receiverSignatures;
    // The requirements of higher-kinded traits (`map` on any `F<A>`, §8.2), by
    // name: the candidates for a receiver whose head is still a variable, and
    // for nothing else.
    std::unordered_map<std::string, std::vector<Signature>> m_higherKindedRequirements;
    // The type variables of the clause whose body is being checked, by letter:
    // `A` in `A.identity` (§12 step 7).
    std::unordered_map<std::string, TypePtr> m_bodyTypeVars;
    // Calls through a bounded type variable, and the letter each goes through.
    std::unordered_map<const ast::Expr*, std::string> m_typeVariableReceivers;
    // `T.combine(a, b)` through `T is Monoid`: a requirement that takes a
    // receiver, called through the letter. It is `a.combine(b)`, so the call
    // decided is `__letterSelf.combine(__letterArg1)` with the arguments bound
    // to those names, the first a T (kexhq/kex#907).
    std::unordered_map<const ast::Expr*, const ast::Expr*> m_letterReceiverCalls;
    std::vector<std::unique_ptr<ast::Expr>> m_letterReceiverCallNodes;
    // A bare name of a function whose parameters all have defaults, in reach
    // (`greet` for `greet(name = "you")`): a call, as every bare name is
    // (kexhq/kex#1164), so the checker decided `greet()` for it, and both
    // backends run that.
    std::unordered_map<const ast::Expr*, const ast::Expr*> m_defaultedCalls;
    std::vector<std::unique_ptr<ast::Expr>> m_defaultedCallNodes;
    auto defaultedBareCall(const ast::Expr& expr, const std::string& name) -> TypePtr;
    // A bare `name` reaching functions of `arity`: an error when they need
    // values (BareFunctionValue, typed Unknown), the call with every default
    // when they have parameters and all are defaulted, and null otherwise (a
    // function of no parameters, or none at all), for the caller to go on.
    auto bareNameCall(
        const ast::Expr& expr, const std::string& name, const std::optional<BareArity>& arity)
        -> TypePtr;
    auto reportBareFunctionValue(const ast::Expr& expr, const std::string& name, std::size_t count)
        -> void;
    auto letterReceiverCall(const ast::Expr& expr, const ast::DotCall& call, const TypePtr& letter)
        -> TypePtr;
    // A call of `function` on its first value, the rest its arguments
    // (`values`, typed `argTypes`): `__letterSelf.function(__letterArg1, ...)`,
    // checked aside and recorded in m_letterReceiverCalls when clean, its
    // errors then reported as the call's own.
    auto decideCallOnFirstValue(
        const ast::Expr& expr,
        const std::string& function,
        const std::vector<const ast::Expr*>& values,
        const std::vector<TypePtr>& argTypes) -> TypePtr;
    // The owner of the functions `make Type<Point>` declares, for `type` such a
    // `Type<Point>`. Empty for any other type, and for `Type<T>`.
    auto typeValueOwner(const TypePtr& type) -> std::string;
    // The type a call of `function` through the type name `written` is on, where a
    // `make Type<X>` declares it; else null.
    auto typeValueReceiver(const TypePtr& written, const std::string& function) -> TypePtr;
    // `Komplex.of(10, 22)` through the alias `type Komplex = (Number,
    // Number)`: a call on the first argument, which must be of the alias's
    // type (`shape`). Null for a call with labels or a `!`, which the caller
    // checks as before.
    auto aliasNameCall(
        const ast::Expr& expr,
        const ast::DotCall& call,
        const std::string& alias,
        const TypePtr& shape) -> TypePtr;
    // `function` through the type variable `variable` (its bound placeholder):
    // the bound trait's requirement at that type, or none.
    auto boundTypeCall(const TypePtr& variable, const ast::DotCall& call) -> TypePtr;
    // `List.wrap(1)`: a receiverless requirement of a trait over constructors,
    // called on a type named by its constructor; null when it is not one.
    auto
    namedConstructorCall(const std::string& name, const ast::Expr& expr, const ast::DotCall& call)
        -> TypePtr;
    // A call whose receiver is a type, not a value (`A.identity`, `List.wrap(1)`):
    // dispatched on the type, through the prelude's dispatcher for the name,
    // which takes a type's atom.
    auto answerThroughTypeDispatcher(const ast::Expr& expr, const ast::DotCall& call) -> void;
    // The functions that need their bounded types passed, each with its letters
    // in order, and what every call of one passes.
    std::unordered_map<const ast::FunctionDef*, std::vector<std::string>> m_typeParameters;
    std::unordered_map<const ast::Expr*, std::vector<TypeArgument>> m_typeArguments;
    // The same by the dot call node, which lowering holds.
    std::unordered_map<const ast::DotCall*, std::vector<TypeArgument>> m_functionTypeArguments;
    // What each call of a function known by its interface bound its letters to.
    std::unordered_map<const ast::Expr*, std::vector<std::pair<std::string, TypePtr>>>
        m_importedTypeBindings;
    auto recordTypeArguments(const ast::Program& program) -> void;

public:
    auto typeParameters() const
        -> const std::unordered_map<const ast::FunctionDef*, std::vector<std::string>>& {
        return m_typeParameters;
    }
    auto typeArguments() const
        -> const std::unordered_map<const ast::Expr*, std::vector<TypeArgument>>& {
        return m_typeArguments;
    }
    auto functionTypeArguments() const
        -> const std::unordered_map<const ast::DotCall*, std::vector<TypeArgument>>& {
        return m_functionTypeArguments;
    }
    auto typeVariableReceivers() const -> const std::unordered_map<const ast::Expr*, std::string>& {
        return m_typeVariableReceivers;
    }
    auto letterReceiverCalls() const
        -> const std::unordered_map<const ast::Expr*, const ast::Expr*>& {
        return m_letterReceiverCalls;
    }
    auto defaultedCalls() const -> const std::unordered_map<const ast::Expr*, const ast::Expr*>& {
        return m_defaultedCalls;
    }

private:
    // Protocol entry names declared with `slot`, used to recognize the
    // compiler-owned `within:` call option on a Server<X> receiver.
    std::unordered_set<std::string> m_slotFunctionNames;
    // Each serving type's slots (by the type's name as `typeToString` shows
    // it), and whether the sender of each waits: `false` for an `async slot`.
    std::unordered_map<std::string, std::unordered_map<std::string, bool>> m_servingSlots;
    // Whether `name` is a slot of `receiver`'s serving type, and whether its
    // sender waits; nullopt when it is no slot of it.
    auto servingSlotWaits(const TypePtr& receiver, const std::string& name) const
        -> std::optional<bool>;
    // A slot declared in a `private do ... end` block of its `serving`
    // declaration is sent only by the state type's own code: its serving
    // and make blocks, and the module declaring it. Anywhere else is
    // PrivateSlot.
    auto checkPrivateSlot(const std::string& name, const TypePtr& state, const ast::DotCall* call)
        -> void;
    // Whether a slot call answers `T or! SlotError<E>`: a slot that can refuse,
    // whose answer the call flattens.
    auto refusableSlotResult(const TypePtr& result) const -> bool;
    // Checked interface attached to its exact syntax declaration. Unlike the
    // call-resolution table above, this preserves ownership when separate
    // modules or overload declarations reuse the same unqualified name.
    std::unordered_map<const ast::FunctionDef*, std::vector<Signature>> m_functionSignatures;
    // Names whose provisional pre-registration has been replaced by the first
    // real checkFunctionDef call. Subsequent calls for the same name append
    // rather than replace, building the overload set incrementally.
    std::set<std::string> m_checkedFunctions;
    // Purity is a property of an overload set, not an individual candidate:
    // dispatch must never decide whether a call is foul.
    std::unordered_map<std::string, bool> m_overloadPurity;
    // Lexical module qualification keeps same-named overload sets independent.
    std::string m_currentModulePath;
    std::unordered_map<std::string, std::set<size_t>> m_annotationArities;
    bool m_inMakeBlock = false;
    // How deeply the current expression sits inside blocks/lambdas, and how
    // many `.try`s have been seen below the block depth a `trying` body
    // started at. A block is a function boundary, so a `.try` inside one
    // never reaches the enclosing rescue — see the TryingExpr case.
    int m_blockDepth = 0;
    // The blocks being checked, innermost last: the scope each binds its
    // parameters in, and whether the statement it is passed in carries the
    // `var`s it assigns back out (kexhq/kex#872).
    struct BlockFrame {
        std::size_t scope;
        bool threaded;
    };
    std::vector<BlockFrame> m_blockFrames;
    struct BlockFrameGuard {
        std::vector<BlockFrame>& frames;
        ~BlockFrameGuard() {
            frames.pop_back();
        }
    };
    auto enterBlock(const ast::Lambda& block) -> BlockFrameGuard;
    // The blocks passed straight to a call by a statement that carries their
    // assignments back out (markThreadedBlocks).
    std::unordered_set<const ast::Lambda*> m_threadedBlocks;
    auto markThreadedBlocks(const ast::Expr& statement) -> void;
    // Refuses an assignment to a `var` bound outside a block whose
    // assignments no statement carries back out: the change would be lost.
    auto checkCapturedAssignment(const ast::Expr& assignment, const std::string& name) -> void;
    int m_tryingBlockDepth = -1;
    // Where the function clause being checked collects the `.try`s of its own
    // body, and the block depth that body is at.
    std::vector<std::pair<SourceLocation, TypePtr>>* m_clauseTries = nullptr;
    int m_clauseTriesDepth = 0;
    // The `return`s of the clause being checked (not a block's), each with its
    // value's type, for the check against the declared result.
    std::vector<std::pair<const ast::Expr*, TypePtr>>* m_clauseReturns = nullptr;
    // Arguments a defaulted `T?` parameter takes as `Just(value)` (justArguments).
    std::unordered_set<const ast::Expr*> m_justArguments;
    // The receivers of calls through a type's name that go to the type value
    // X: a function `make Type<X>` declares, as `Point` in `Point.origin`.
    std::unordered_set<const ast::Expr*> m_calledTypeValues;
    // A plain `T` argument where every candidate of this arity takes a
    // defaulted `T?` in its slot is passed as `Just(value)` (kexhq/kex#446):
    // its type becomes the Optional, and the argument is recorded for the
    // backends. `slots` are the argument expressions laid out as `argTypes`.
    auto wrapDefaultedOptionals(
        const std::vector<Signature>& candidates,
        std::vector<TypePtr>& argTypes,
        const std::vector<const ast::Expr*>& slots) -> void;
    // The number `expr` always evaluates to, when the checker knows it: a
    // literal, `+`, `-` and `*` of known numbers, or a `let` bound to one.
    auto constantNumber(const ast::Expr& expr) const -> std::optional<ConstantNumber>;
    // Warns on a `/`, `%`, `div`, `modulo` or `divmod` whose divisor is a
    // known 0 (kexhq/kex#702).
    auto warnDivisionByZero(const ast::Expr& expr) -> void;
    // `Integer.pow` answers `Integer | Rational`: a Rational for a negative
    // exponent. With a known exponent the call has the one member it answers,
    // so `2.pow(10)` stays an Integer and `2.pow(-1)` is a Rational.
    auto narrowIntegerPow(const ast::Expr& expr, const TypePtr& result) -> TypePtr;
    int m_tryBelowBlock = 0;
    // The complete receiver type of the current `make X do` block, used for
    // `this`, `This`, and receiver-aware body inference.
    TypePtr m_currentMakeType;
    // The trait whose default bodies are being checked: what `this` there
    // must answer to.
    const TraitDef* m_currentTrait = nullptr;
    // The make target's type variables by name (the `D` of `make Qty<D>`), for the
    // length of the block: its functions' annotations name the same `D`.
    std::unordered_map<std::string, TypePtr> m_currentMakeTargetVars;
    // Module owning the `make` block being checked, "" at top level.
    std::string m_currentMakeModule;
    bool m_inCastSlot = false;
    // The slot whose body is being checked: its name, and whether it may
    // answer later (`-> Reply<T>`). Empty outside a slot.
    std::string m_currentSlot;
    bool m_currentSlotReplies = false;

    // Populated by inferExpr; maps each visited Expr node to its inferred type.
    std::unordered_map<const ast::Expr*, TypePtr> m_typeMap;
    std::unordered_map<const ast::Expr*, TypePtr> m_assignmentTargetTypes;
    // Assignments standing as operands (`send(total = total + i)`), typed as
    // the value assigned; any other is a statement and Void (kexhq/kex#614).
    std::unordered_set<const ast::Expr*> m_valueAssignments;
    // Those refused by `refuseConditionalAssignments`, each said once though
    // the operators nest and an expression may be inferred again.
    std::unordered_set<const ast::Expr*> m_conditionalAssignments;

    // Unification substitution: TypeVar id → the concrete/constrained type it
    // was unified with during body inference. Never cleared between functions
    // because TypeVar IDs are globally unique (monotonically incrementing).
    std::unordered_map<int, TypePtr> m_subst;
    // While a function's body is checked: the type variables its signature
    // writes, by id, with the names written. They stand for every type, so
    // the body may not use them as one (kexhq/kex#644).
    std::unordered_map<int, std::string> m_rigidVars;
    // While set, every binding unifyVar adds is noted here, so a probe
    // (memberCompletions) can take its bindings back.
    std::vector<int>* m_substJournal = nullptr;

    // The result variable the pre-pass gives a make-block function with no
    // return annotation, per clause, until that clause's body is checked.
    // Only the body may bind it: a call checked first used to, and pinned it
    // to whatever it met — `IO.printLine(a + b)` made `+` answer `Showable`.
    std::unordered_map<const ast::FunctionClause*, int> m_pendingResults;
    std::unordered_set<int> m_pendingResultVars;
    // Checks a use made of a pending result before the body decided it, run
    // with what it decided.
    std::unordered_map<int, std::vector<std::function<void(const TypePtr&)>>> m_pendingChecks;

    // Walk m_subst to find the concrete type behind a TypeVar, following any
    // chain of substitutions. Returns `t` unchanged for non-TypeVar types.
    auto resolve(TypePtr t) const -> TypePtr;

    // Whether inference variable `id` occurs anywhere in `type`, through the
    // substitution: binding it there would make an infinite type.
    auto occursIn(int id, const TypePtr& type) const -> bool;

    // Record that TypeVar `id` equals `concrete`, and answer whether it now
    // does. No-op if `id` already has a binding (first writer wins), and
    // refused, answering false, when `id` occurs in `concrete`.
    auto unifyVar(int id, TypePtr concrete) -> bool;
    // HM unification: binds inference variables so `a` and `b` are one type,
    // or binds nothing and answers false.
    // `bindRight`: whether variables in `b` may be bound too; at a call they
    // are the callee's own, and only the argument's are the call's to bind.
    auto unify(const TypePtr& a, const TypePtr& b, bool bindRight = true) -> bool;
    bool m_unifyBindsRight = true;
    auto unifyStep(const TypePtr& a, const TypePtr& b) -> bool;
    auto fixNestedVariables(const TypePtr& argument, const TypePtr& parameter) -> void;
    auto resolvedThroughout(const TypePtr& type) const -> TypePtr;

    auto freshTypeVar() -> TypePtr;

    // Let-polymorphism. Rewrites the inference variables a definition left
    // free — those created while checking it, hence `varMark` — into the
    // per-signature generic placeholders (negative ids) that call sites
    // already instantiate afresh. See the definition for why this is the
    // whole of the fix.
    //
    // With `body` (the type a checked function's body answers), it also ties
    // a bare trait written as the result to the one parameter written with
    // the same trait (docs/typechecker-hm-plan.md, decision 4), when the body
    // answers that parameter's own type or cannot be checked (an intrinsic).
    // With `declared`, a declared contract (`sum :> Number`, `f : Number ->
    // Number`) ties it the same way: its body is checked against the tied result
    // afterwards, which is what keeps it sound.
    auto generalizeSignature(
        Signature& signature, int varMark, const TypePtr& body = nullptr, bool declared = false)
        -> void;
    // The most parts an inferred signature may have written out as a tree
    // (generalizeSignature, kexhq/kex#1243). Written types stay far below it;
    // a type past it is one only repeated self-application builds.
    static constexpr std::size_t kInferredTypeLimit = 100'000;
    // Whether a signature was found too large: the expressions it made too
    // large then need no message of their own.
    bool m_reportedTypeTooLarge = false;
    auto inferredTypeTooLarge(const Signature& signature) const -> bool;
    auto
    writtenTypeSize(const TypePtr& type, std::unordered_map<const Type*, std::size_t>& sizes) const
        -> std::size_t;
    // The make target's own variables (the `D` of `make Qty<D>`: the free
    // variables of `receiver`) in a signature, as per-call generics: shared
    // across the block, the first call bound them for every other. Only
    // those: a plain `let`'s unannotated parameters and pending result stay
    // the variables the body answers.
    auto generalizeTargetVariables(Signature& signature, const TypePtr& receiver) -> void;
};

// A slot as its sender sees it, a foul function on the running server
// (`Server<receiver>`): a slot whose sender waits answers `T or! MessageError`,
// `T` being what it answers (the `T` of `Reply<T>`), a slot answering
// `T or! E` answers `T or! SlotError<E>`, and an `async slot` returns at once.
// `resolve` follows the checker's substitution; outside it, the identity.
auto senderSignature(
    const Signature& handler,
    const TypePtr& receiver,
    bool waits,
    const std::function<TypePtr(const TypePtr&)>& resolve) -> Signature;

} // namespace kex::semantic
