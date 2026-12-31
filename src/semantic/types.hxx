#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace kex::semantic {

struct Type;
using TypePtr = std::shared_ptr<Type>;

struct PrimitiveType {
    // String is its OWN kind, not `[Char]`. Modelling it as a list of Char
    // made the two indistinguishable to the checker, so `contains? : String ->
    // Bool` silently accepted a Char and `[Char]` reported itself as "String".
    enum Kind { Integer, Char, String, Bool, Atom, Void }; // Integer = arbitrary precision
    Kind kind;
    // For an Integer, the one value a clause's literal parameter takes (`let
    // ^(2)`): two of them are two types, and either is still an Integer.
    // For an Atom, and for DISPLAY only: the literal an atom type was
    // written as (`:macos`), empty for a plain `Atom`. Without it a union of
    // atom literals printed as "Atom | Atom | ...", one indistinguishable
    // member per variant. Every comparison ignores it (typesEqual looks at
    // `kind` alone), so `:macos` stays interchangeable with any other atom.
    std::string literal;
};

struct SizedIntType {
    int bits;      // 8, 16, 32, 64
    bool isSigned; // Byte == SizedIntType{8, false}
    // Whether the program wrote `Byte` rather than `UInt8`: the two are one
    // type, and a diagnostic names the one the program declared. Display
    // only; equality ignores it.
    bool byte = false;
};

struct SizedFloatType {
    int bits; // 32, 64
    // Whether the program wrote `Float64`. A 64-bit float is a `Float`, as
    // an integer is an `Integer`: the sized name shows only where it was
    // written. Display only; equality ignores it.
    bool written = false;
};

struct NamedType {
    std::string name;
    std::vector<TypePtr> typeArgs;
    // A refinement to one nullary variant of the ADT `name` (`Write` of
    // `FS.FileMode`): the type of that constructor's value, and of
    // `FileMode.Write` written as a type. Empty for the ADT itself; code that
    // ignores it sees the ADT, which every variant value is.
    std::string variant;
    // A program's own type whose name a prelude type also has (its
    // `record NumberParseError` beside the prelude's `NumberParseError<T>`): the two
    // are different types with one spelling, kept apart by this mark. The
    // prelude's keeps the bare identity every imported signature names.
    bool shadowsPrelude = false;
};

struct FuncType {
    std::vector<TypePtr> params;
    TypePtr result;
    // True only for source-level Block<T>; ordinary function types remain
    // false even when they have the same parameters and result.
    bool block = false;
    // A function that may perform effects: what `Type.of` gives for a `foul`
    // one (`type Handler = Type.of(handlerType)`). A foul function captured
    // in pure code may be passed only where one is expected (#640). Not part
    // of the type's identity: two types differing only here unify.
    bool foul = false;
    // The capabilities what it runs requires (`FS`, `Clock`), inferred for a
    // block and never written (§8.3, decided 2026-11-24: shown only). The
    // block's definer requires them too, so it adds no obligation; hover
    // shows it. Not part of the type's identity either.
    std::vector<std::string> capabilities;
};

struct TupleType {
    std::vector<TypePtr> elements;
};

struct ListType {
    TypePtr element;
};

struct MapType {
    TypePtr key;
    TypePtr value;
};

struct OptionalType {
    TypePtr inner;
};

struct UnionType {
    std::vector<TypePtr> members;
};

struct IntersectionType {
    std::vector<TypePtr> members;
};

struct RecordType {
    std::vector<std::pair<std::string, TypePtr>> fields;
};

// The two things a TypeVar is (docs/typechecker-hm-plan.md §12 step 2): a
// signature's own letter (`A` of `first : [A] -> A?`), instantiated afresh at
// each call; or a variable inference makes for one unknown, which unification
// binds. Made only by `Type::genericLetter` and `Type::inferenceVariable`.
enum class TypeVarKind { GenericLetter, Inference };

// Both kinds share one id space, so a map keyed by id never confuses them:
// letters are numbered -1, -2, ... per signature, inference variables 0, 1,
// ... per checker.
struct TypeVar {
    int id;
    TypeVarKind kind;
};

inline auto isGenericLetter(const TypeVar& var) -> bool {
    return var.kind == TypeVarKind::GenericLetter;
}
inline auto isInferenceVariable(const TypeVar& var) -> bool {
    return var.kind == TypeVarKind::Inference;
}

// The TypeVar an id names where only the id was kept (a serialized interface,
// `ConstrainedType::genericId`). The one place the numbering is read.
inline auto typeVarFromId(int id) -> TypeVar {
    return {id, id < 0 ? TypeVarKind::GenericLetter : TypeVarKind::Inference};
}

// A type the checker does not know. `written` marks one the source wrote as
// `Any`: a declared contract, not a gap in inference, so a parameter of it is
// one the checker learned (mentionsUnknown), and an interface carries it as
// `any`. It is the top type (docs/typechecker-hm-plan.md, decision 7), so the
// two are opposites: ask isAny or isGap, never for UnknownType itself.
struct UnknownType {
    bool written = false;
};

// The source's `Never`: the bottom type, for expressions that never return
// (`return`, an infinite loop, `die`). Unifies with any type as a universal
// subtype: a Never-typed branch is compatible with any other branch type because
// it never produces a value at run time. Not the source's `Void`, which is
// PrimitiveType::Void ("produces nothing useful") and fits nothing else.
struct NeverType {
    // Empty for ordinary non-returning expressions. Set when Never is the
    // normalization of an intersection of two different nominal records, so
    // a diagnostic can still name them.
    std::string leftRecord;
    std::string rightRecord;
};

// A signature-table placeholder meaning "any type satisfying `traitName`"
// (e.g. `even? : T -> Bool` where T is constrained to Integer). `varName`
// is for display only ("T"); the constraint itself is consulted via
// TraitRegistry::satisfies, not stored structurally on the Type.
struct ConstrainedType {
    std::string varName;
    std::string traitName;
    // Negative interface-generic id when this bound participates in a public
    // relationship such as `(A: Inspectable) -> A`; zero for ordinary
    // structural constraints that do not bind a result placeholder.
    int genericId = 0;
};

// A type applied to arguments whose head is not a declared type but a type
// variable: `F<A>` under `trait Functor<F<_>>` (docs/typechecker-hm-plan.md
// §8.2). Once the head is known (`Box`, `Result<_, E>`), the application is
// the type it names (applyConstructor); `[X]`, `X?` and `Map<K, V>` read
// back as applications through applicationOf.
struct TypeApp {
    TypePtr head;
    std::vector<TypePtr> args;
};

struct Type {
    std::variant<
        PrimitiveType,
        SizedIntType,
        SizedFloatType,
        NamedType,
        FuncType,
        TupleType,
        ListType,
        MapType,
        OptionalType,
        UnionType,
        IntersectionType,
        RecordType,
        TypeVar,
        UnknownType,
        NeverType,
        ConstrainedType,
        TypeApp>
        kind;

    static auto integer() -> TypePtr; // arbitrary precision
    static auto charT() -> TypePtr;
    static auto string() -> TypePtr;
    static auto boolean() -> TypePtr;
    static auto atom(std::string literal = "") -> TypePtr;
    // The Integer a clause's literal parameter takes (`let ^(2)`): itself only.
    static auto integerLiteral(std::string digits) -> TypePtr;
    static auto voidType() -> TypePtr;
    static auto unknown() -> TypePtr;
    // `Any` as written: an UnknownType the source declared (see UnknownType).
    static auto any() -> TypePtr;
    static auto never(std::string leftRecord = {}, std::string rightRecord = {}) -> TypePtr;
    static auto named(const std::string& name, std::vector<TypePtr> args = {}) -> TypePtr;
    // The type of the nullary variant `variant` of the ADT `adt` (NamedType::variant).
    static auto variantOf(const std::string& adt, const std::string& variant) -> TypePtr;
    static auto
    func(std::vector<TypePtr> params, TypePtr result, bool block = false, bool foul = false)
        -> TypePtr;
    static auto list(TypePtr element) -> TypePtr;
    static auto tuple(std::vector<TypePtr> elements) -> TypePtr;
    static auto map(TypePtr key, TypePtr value) -> TypePtr;
    static auto optional(TypePtr inner) -> TypePtr;
    static auto intersection(std::vector<TypePtr> members) -> TypePtr;
    static auto record(std::vector<std::pair<std::string, TypePtr>> fields) -> TypePtr;
    // A signature's letter; `id` is negative (-1 for its first letter).
    static auto genericLetter(int id) -> TypePtr;
    // An inference variable; `id` is the checker's counter, from 0.
    static auto inferenceVariable(int id) -> TypePtr;
    static auto app(TypePtr head, std::vector<TypePtr> args) -> TypePtr;
    // The hole of a type lambda: `_` in `make Result<_, E>`.
    static auto hole() -> TypePtr;
    static auto
    constrained(const std::string& varName, const std::string& traitName, int genericId = 0)
        -> TypePtr;

    // Sized integers — explicit opt-ins for fixed width.
    static auto byte() -> TypePtr; // UInt8
    static auto int8() -> TypePtr;
    static auto int16() -> TypePtr;
    static auto int32() -> TypePtr;
    static auto int64() -> TypePtr; // "Int" is a name alias for this
    static auto uint8() -> TypePtr;
    static auto uint16() -> TypePtr;
    static auto uint32() -> TypePtr;
    static auto uint64() -> TypePtr;

    // Sized floats — Float64 is the default for a plain float literal.
    // There is no arbitrary-precision float and no bare "Float" Type
    // (it exists only as a trait name in the TraitRegistry).
    static auto float32() -> TypePtr;
    static auto float64() -> TypePtr;
    static auto float64Written() -> TypePtr;
};

auto typeToString(const TypePtr& type) -> std::string;
// `type` as hovers and `kex -t` show it (kexhq/kex#1168): a variable inference
// left undetermined is `?` (`Result<Integer, ?>`), not an invented `T11`; one
// that occurs more than once keeps a letter, so `T3 -> T3` reads `A -> A`.
// Diagnostics keep the variables apart, where comparing needs them.
auto undeterminedShown(const TypePtr& type) -> TypePtr;
// What a type passed to a function is (docs/typechecker-hm-plan.md §12 step 7):
// `letter` (`A`) as a concrete type, or the caller's own type variable (`via`)
// when the caller is generic too.
struct TypeArgument {
    std::string letter;
    TypePtr type;
    std::string via;
};
// A type as a constructor applied to arguments (§8.2, #342): `[X]` is `List`
// applied to X, `X?` `Optional`, `Map<K, V>` `Map`, `Box<A>` `Box`, and a
// `TypeApp` its own head. None for a type that applies nothing.
struct Application {
    TypePtr head;
    std::vector<TypePtr> args;
};
auto applicationOf(const TypePtr& type) -> std::optional<Application>;
// The name a type is passed by, to a function that takes its bounded types
// (`T.identity` with `T` bound): its own, or for a constructor applied to
// arguments its constructor's, as `List.identity` names it (`List` for
// `[Integer]`, `Map` for `{String: Integer}`).
auto passedTypeName(const TypePtr& type) -> std::string;
// `head` applied to `args`: a constructor's holes filled (`Result<_, E>`), or
// its arguments given, as the type that names (`[X]` for `List`). A head that
// is still a variable stays a TypeApp.
auto applyConstructor(const TypePtr& head, std::vector<TypePtr> args) -> TypePtr;
auto isTypeHole(const TypePtr& type) -> bool;
// The name a primitive kind is written with in Kex and printed with by
// typeToString (`Void` for the unit kind), and the kind a name is. One
// table, which the interface cache reads too rather than keeping its own.
auto primitiveKindName(PrimitiveType::Kind kind) -> std::string_view;
auto primitiveKindNamed(std::string_view name) -> std::optional<PrimitiveType::Kind>;
// How many arguments a value of the type takes when run: a tuple that is the
// only parameter is a parameter list.
auto takenArguments(const FuncType& function) -> size_t;

// Structural traversal: the one place that knows which alternatives nest other
// types. Spell out only the kinds a walk treats specially; hand the rest here.
//
// Each type directly nested in `type`, in order (a child may be null).
auto forEachTypeChild(const TypePtr& type, const std::function<void(const TypePtr&)>& visit)
    -> void;
// `type` rebuilt with each directly nested type replaced by `map(child)`. A
// leaf, or a type none of whose children changed, comes back as the same
// object.
auto mapTypeChildren(const TypePtr& type, const std::function<TypePtr(const TypePtr&)>& map)
    -> TypePtr;
// What a missing (null) type counts as, for walks that must decide.
enum class NullType { Known, Unknown };
// Whether `predicate` holds for `type` or any type nested in it, pre-order;
// stops at the first hit. A null type is a hit only for NullType::Unknown.
auto anyType(
    const TypePtr& type,
    const std::function<bool(const TypePtr&)>& predicate,
    NullType nullType = NullType::Known) -> bool;

// Does a type contain an Unknown anywhere? On a signature PARAMETER this
// marks a contract the checker never learned — the shape-only entries the
// source-derived interface path records for un-annotated `make` functions,
// where compiled artifacts would supply real types. Type variables are not
// this: `[A]` is a known, genuinely generic contract.
auto mentionsUnknown(const TypePtr& type, NullType nullType) -> bool;
// The same for a signature parameter, where a missing type is a known one.
inline auto mentionsUnknownParam(const TypePtr& type) -> bool {
    return mentionsUnknown(type, NullType::Known);
}

// A type flattened to name + arguments, the shape `Type.of` hands back to Kex
// code. Backend-neutral on purpose: the interpreter builds a record from it
// and the BEAM lowering emits a literal, without either depending on the
// checker's type representation.
struct StructuredType {
    std::string name;
    std::vector<StructuredType> args;
    // Functions only: `Function` carries the parameters followed by the
    // result in `args`. `pure` is false when calling it is a side effect —
    // the question `foul` answers in source, phrased positively because
    // everything is pure by default.
    bool pure = true;
};

// What one clause of a function takes, in order and without its receiver, and
// what it returns: null where its body alone does not say (a `rescue` whose arms
// no written result holds to it).
struct ClauseTypes {
    std::vector<TypePtr> params;
    TypePtr result;
};

// A recorded answer for a `Type.of`/`Type.returnedBy` call site. The argument
// of `Type.of(someValue)` still runs (it may have effects); one that NAMES a
// function does not — `Date.parse` on its own is a call missing its argument.
struct StaticTypeAnswer {
    StructuredType type;
    bool evaluateArgument = true;
};

// The checked type in that shape, or nullopt when it is not fully determined
// (a gradual expression checks as `?`/`A`/`N`, where the VALUE is the better
// source and the runtime fallback should answer instead).
auto structuredTypeOf(const TypePtr& type) -> std::optional<StructuredType>;

// The name the type value of `type` carries: `Point`, `List` of `[A]`,
// `Number` of the trait. Empty where no one name stands for it: a type
// parameter, a union.
auto typeValueName(const TypePtr& type) -> std::string;

// True for the language's built-in type names — the spellings typeToString
// produces for primitives, plus the structural types that have no source
// declaration. These are the type names that resolve without any `type`
// declaration behind them; everything else must be declared.
auto isPrimitiveTypeName(const std::string& name) -> bool;
// An Integer or a Float of any width: the numeric tower, where `0` is `0.0`.
auto isNumericType(const TypePtr& type) -> bool;
// What the checker knows of a type, asked of its outermost part; resolve it
// first. Ask one of these, never for UnknownType itself, which holds two
// opposites: a type inference failed to find, and a written `Any`.
//
// A written `Any`: known, and the top type. Nothing narrower takes it.
auto isAny(const TypePtr& type) -> bool;
// A type inference did not find.
auto isGap(const TypePtr& type) -> bool;
// Not known yet: a gap, or an inference variable nothing has bound. A check
// that waits for more to be known asks this one.
auto isNotKnownYet(const TypePtr& type) -> bool;
// A gap or a written `Any`.
auto isUnknown(const TypePtr& type) -> bool;
// Undetermined, or bounded by a trait only: it takes any value a caller
// passes, or any the trait allows.
auto isOpen(const TypePtr& type) -> bool;
// Says nothing of what the value is: a gap, a written `Any` or a variable. A
// check that must still hold for an `Any` asks isNotKnownYet.
auto isUndetermined(const TypePtr& type) -> bool;
// Whether `type` is Void, the type of `()`; false for null.
auto isVoidType(const TypePtr& type) -> bool;
// A type a failed `.try` can be the value of: a Result or an Optional, or one
// not known yet.
auto holdsFailure(const TypePtr& type) -> bool;

// A trait's `This` left as written (`NamedType("This")`), which only a
// receiver's type substitutes.
auto isThisPlaceholder(const TypePtr& type) -> bool;
// `type` with every `This` in it replaced by `with`: a requirement's `This` is
// the receiver it is called on (`combine :> This -> This` on an `A` answers A).
auto substituteThis(const TypePtr& type, const TypePtr& with) -> TypePtr;

// The type a built-in type NAME denotes, or null when the name is not one: the
// one table every name-to-type lookup reads — the checker's globals, the
// source-derived interfaces and the KexI reader. `Int` is `Integer`
// (arbitrary precision); the fixed widths are spelled `Int8` … `UInt64` and
// `Float32`/`Float64`. Copies of this list used to disagree: the KexI reader
// read `Int` as Int64 while the checker read it as Integer.
auto builtinType(std::string_view name) -> TypePtr;
// Every name builtinType knows, in table order.
auto builtinTypeNames() -> std::vector<std::string_view>;
// The same, plus the names a SIGNATURE may use that are not concrete types:
// the numeric traits `Number` and `Float` (constrained) and `Void` (unit).
// Exactly the names compiled metadata writes as primitives.
auto signatureBuiltinType(std::string_view name) -> TypePtr;

// Whether two named-type identities denote the same type. Record and ADT
// identity is module-qualified (`Tey.Manifest.Dependency`), so two qualified
// names must match in full — that is what keeps same-named records in sibling
// modules apart. A BARE name is an identity the checker could not qualify
// (an interface signature it read back, a type it never saw declared), so it
// matches any qualified name ending in that segment rather than spuriously
// mismatching against the qualified spelling of the same type.
auto namedTypesMatch(const std::string& a, const std::string& b) -> bool;
// Whether two named types are one type: the same name (namedTypesMatch) and
// both the program's own or both not (NamedType::shadowsPrelude).
auto sameNamedType(const NamedType& a, const NamedType& b) -> bool;
auto typesEqual(const TypePtr& a, const TypePtr& b) -> bool;

// True when a type is fully determined — no Unknown, no type variable, and no
// trait-bound placeholder anywhere inside it. Two callers ask it for the same
// underlying reason, "does the checker actually KNOW this type?":
//   - display, where a gradual `?`/`A`/`N` means the VALUE is the better
//     source of a type name than the checked type;
//   - diagnostics, where a mismatch against a determined receiver is provable
//     and one against a gradual receiver is not.
auto isFullyConcrete(const TypePtr& type) -> bool;
// The negation: a type variable, an unknown, a trait constraint or a missing
// type somewhere inside. Checks that would otherwise report a mismatch use
// this to stay quiet rather than invent an error from incomplete information.
auto containsOpenType(const TypePtr& type) -> bool;
// The same, but for a written `Any`, which is known: a check of a value against
// the type it must have asks this one, or an `Any` passes as anything.
auto leavesTypeOpen(const TypePtr& type) -> bool;
// The tag of `type`'s representation on the BEAM, when that is a plain Erlang
// value wrapped (`Binary` is `{'Binary', Bin}`, `Char` is `{'Char', N}`);
// nullopt for a type Erlang sees as it is. A `BEAM.*` call takes such a value
// unwrapped and gives one back to be wrapped.
auto foreignWrapperTag(const TypePtr& type) -> std::optional<std::string>;
// Whether `type` is a map whose keys may equal others written differently (`1`
// and `1.0`), which the BEAM runtime stores in another form than Erlang's: any
// map but one keyed by String or Atom. False for null.
auto storesKeysByValue(const TypePtr& type) -> bool;
// A type variable or an unknown somewhere inside: a hole inference has not
// filled. Unlike containsOpenType, a trait constraint does not count, since a
// bound is a type a value has, not a missing one.
auto containsUnsolved(const TypePtr& type) -> bool;
// A type variable or a trait constraint somewhere inside: a generic type.
// Unlike containsOpenType, an unknown (`Any`) does not count.
auto containsTypeVariable(const TypePtr& type) -> bool;
// The type of a value an expression actually answers: fully concrete, and
// not Never (which answers nothing).
auto isConcreteValue(const TypePtr& type) -> bool;
// A Duration: a time Measure, `Measure<Quantity.Time>`. Timeouts take one or
// Integer milliseconds.
auto isDurationType(const TypePtr& type) -> bool;
// What a timeout takes: Integer milliseconds, a Duration, or a union of the two
// (`Duration | Integer`, as `Task.sleep` declares).
auto isTimeoutType(const TypePtr& type) -> bool;
// A type a contract holds a value to: a concrete one, or a bare trait bound
// (`area :> Float` takes any Float, never a String).
auto isConcreteOrBound(const TypePtr& type) -> bool;
// The id of a type variable, or none for any other type.
auto typeVariableId(const TypePtr& type) -> std::optional<int>;

// How a name was bound: `var` (so `=` and `!` may rebind it) or not, and
// whether the language bound it (`new`, `from`) rather than the program,
// which an explicit binding then shadows instead of redeclaring.
// A number the checker knows while checking: a literal, literal arithmetic,
// or a `let` bound to one (kexhq/kex#702).
struct ConstantNumber {
    bool floating = false;
    std::int64_t integer = 0;
    double real = 0.0;
    auto zero() const -> bool {
        return floating ? real == 0.0 : integer == 0;
    }
};

struct VarBinding {
    bool isVar = false;
    bool implicit = false;
    // Where the name is bound (1-based; 0 when the binding was not written,
    // as a parameter's), for tooling: a local is bound in the file it is
    // used in.
    int line = 0;
    int column = 0;
    // The number a `let` binds, when the checker knows it.
    std::optional<ConstantNumber> constant = std::nullopt;
    // A local function with no parameters (`let total -> Integer = ...` in a
    // body): named bare, it is called, as a top-level one is (kexhq/kex#1192).
    bool calledBare = false;
};

class TypeEnv {
public:
    using Binding = VarBinding;
    auto set(const std::string& name, TypePtr type, Binding binding = {}) -> void;
    auto get(const std::string& name) const -> TypePtr;
    // How `name` was bound here, or null when it is not bound here.
    auto binding(const std::string& name) const -> const Binding*;
    // Removes `name` from here, answering its type and binding to put back
    // with `set`; nothing when it is not bound here.
    auto take(const std::string& name) -> std::optional<std::pair<TypePtr, Binding>>;
    // Every name bound here, for a hint beside an undefined one.
    auto names() const -> std::vector<std::string> {
        std::vector<std::string> result;
        for (const auto& [name, _] : m_entries) {
            result.push_back(name);
        }
        return result;
    }

private:
    struct Entry {
        TypePtr type;
        Binding binding;
    };
    std::unordered_map<std::string, Entry> m_entries;
};

} // namespace kex::semantic
