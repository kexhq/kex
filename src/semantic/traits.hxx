#pragma once

#include "../lexer/token.hxx"
#include "types.hxx"

namespace kex::ast {
struct Expr;
struct FunctionClause;
} // namespace kex::ast
#include <algorithm>
#include <optional>
#include <span>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace kex::semantic {

// A named function signature — used for trait required functions
// (TraitDef::requiredFunctions) and imported interface signatures.
// Bounds on a generic type's arguments, by position: `make A is Discrete =>
// Range<A>` (#651) is {{0, "Discrete"}}.
using TypeArgBounds = std::vector<std::pair<std::size_t, std::string>>;

struct Signature {
    std::string name;
    std::vector<TypePtr> params;
    TypePtr result;
    bool isFoul = false;
    // How many of `params` the caller must actually pass. Trailing parameters
    // with a default are optional, so `let greet(name, punct = "!")` accepts
    // one argument or two. `nullopt` means "not recorded" and is read as
    // `params.size()` — every signature that does not come from a FunctionDef
    // (trait requirements, imported interfaces) leaves it that way. A real
    // zero must remain representable for functions whose every parameter has
    // a default.
    std::optional<std::size_t> requiredParams;
    // Source parameter names, in order, for a signature that came from a
    // FunctionDef; empty when the signature came from a `:>` annotation, a
    // trait requirement or an imported interface, none of which name their
    // parameters. A receiver prepended to `params` gets no entry here, so a
    // shorter list than `params` means the first parameter is the receiver.
    // Named arguments at a call site need these to place their values.
    std::vector<std::string> paramNames;
    // The module whose `make` block defines this function, "" for a top-level
    // one. A module-scoped `make` is import-gated exactly like every other
    // module member (spec/module_scoped_make.kex), so a call site
    // may only see it with a matching `using` in scope.
    std::string makeModule;
    // For a function of a `make Type<Point>`: the owner it is kept under, that
    // type's alone (TypeChecker::typeValueOwner). "" for any other.
    std::string typeValueOwner;
    // The module whose body declares this free function, "" for a top-level
    // one or one known only through an imported interface. The bare-name
    // table holds every module's functions, so a plain call keeps only the
    // ones its module may see (kexhq/kex#496, #494).
    std::string declaringModule;
    // For one known only through an imported interface: the function of
    // its own that the unit declaring it emits for this overload, when no
    // value tells it from its siblings (`label@2`, semantic::InseparableOverloads).
    // A call the checker bound to it goes there; "" otherwise
    // (kexhq/kex#1495).
    std::string overloadFunction;
    // The capabilities a call to it needs, for one known only through an
    // imported interface (KexI). A function of this program has its
    // requirements computed from its body instead
    // (Analyzer::computeCapabilityRequirements).
    std::vector<std::string> requiredCapabilities;
    // The intrinsics a call to it reaches, transitively, for one known only
    // through an imported interface (ModuleFunctionInfo::intrinsics). A
    // function of this program has them computed from its body instead
    // (Analyzer::computeReachedIntrinsics).
    std::vector<std::string> reachedIntrinsics;
    // For a function of a bounded `make` (`make A is Discrete => Range<A>`,
    // #651): each receiver type argument, by position, and the trait it must
    // satisfy for the function to apply.
    TypeArgBounds receiverBounds;
    // The letters a call must pass the types of (§12 step 7: `A` of `total(A
    // is Monoid => …)` when its body says `A.identity`), for a function known
    // only through its interface. Passed after its other arguments.
    std::vector<std::string> typeParameters;
    // Where the function is declared, its name in its source: a clause of
    // this program's, or what an imported interface says (KexiDeclaration).
    // Tooling reads its documentation there. `line` 0 when unknown.
    SourceLocation declaredAt;
    // The clause it was made from, for a signature of a FunctionDef: lowering
    // places a call's arguments into it (hir::Program::selectedSignatureOf).
    const ast::FunctionClause* clause = nullptr;

    // Whether a call with `given` arguments is one for it: any parameter with a default may be
    // left out.
    auto takes(std::size_t given) const -> bool {
        return given >= requiredParams.value_or(params.size()) && given <= params.size();
    }

    // For each parameter after the first `receivers`, whether it has a default.
    auto defaulted(std::size_t receivers) const -> std::vector<bool> {
        std::vector<bool> result;
        for (auto i = receivers; i < params.size(); ++i) {
            result.push_back(i >= requiredParams.value_or(params.size()));
        }
        return result;
    }
};

// Decision 4 of docs/typechecker-hm-plan.md: a bare `Number` written as the
// result is the type the one parameter written as `Number` received.
// `twice(x: Number) -> Number` on an Integer answers an Integer, and on
// `make [Number]`, `sum :> Number` answers the element's type. Ties the
// parameter's and the result's `Number` into one per-call generic (below
// every generic the signature already uses), which call sites bind as they
// bind any. With no such parameter, or several, it leaves the signature as it
// is: with several, what the result is remains open (the plan's §14).
//
// `resolveType` sees through inference variables (identity for a signature
// read from an interface). `justified` is asked with the parameter's
// occurrence before tying: a checked body must answer that type, while a
// declared or imported signature is tied unconditionally, its body being
// checked against the tie. The single rule, for the checker's own signatures
// and for those an interface brings in, so the two agree.
auto tieTraitResult(
    Signature& signature,
    const std::function<TypePtr(const TypePtr&)>& resolveType,
    const std::function<bool(const Type* occurrence)>& justified) -> void;

// By call: each argument position given for a `Showable` parameter with a
// value of a distinct type, and that type (TypeChecker::shownThroughDistinct).
using ShownThrough =
    std::unordered_map<const ast::Expr*, std::vector<std::pair<std::size_t, std::string>>>;

// Do two signatures take the same parameters? One declaration registered
// twice must read as one: a parameter declared `Any` is Unknown, which
// `typesEqual` never equates, so it counts as equal to another Unknown here.
auto sameParameters(const Signature& left, const Signature& right) -> bool;

struct TraitDef {
    std::string name; // "Number", "Comparable", user-defined names too
    std::vector<Signature>
        requiredFunctions; // e.g. Comparable requires `compare : This -> Comparison`
    // Names of functions the trait DEFINES a default body for. They have no
    // signature of their own and are not registered per implementing type, so
    // without this list `bot.shout` (an inherited default) is indistinguishable
    // from a call to a function that does not exist.
    std::vector<std::string> defaultFunctions;
    // The defaults the trait's BODY defines, a subset of `defaultFunctions`:
    // emitted with each implementor (KexiTraitDef::defaultBodies). The rest
    // are functions over the trait, implemented once where they are declared.
    std::vector<std::string> defaultBodies;
    // How many holes each type parameter writes: `Functor<F<_>>` is {1}, the
    // kind of what implements it (docs/typechecker-hm-plan.md §8.2). Last, so
    // the aggregate initializers above keep their meaning.
    std::vector<std::size_t> paramKinds;
    // Their names, as the trait's signatures write them: `T` in `trait
    // Enumerable<T>`, which an implementor's claim fills (`Enumerable<Char>`).
    std::vector<std::string> paramNames;
    // The traits it builds on (`trait Monoid, require: Semigroup`), by
    // identity: a type implementing it implements them too.
    std::vector<std::string> requiredTraits;
    // The defaults defined `foul`, by name: a call on a value known only by
    // the trait has no other place to learn its effect (kexhq/kex#1646).
    std::vector<std::string> foulDefaults;
    // How many of `requiredFunctions` and `defaultFunctions` are its own: the
    // registry appends those of the traits it builds on after them, so a
    // bound on it, its defaults and its dictionary have them all.
    std::size_t ownRequired = 0;
    std::size_t ownDefaults = 0;
};

// The requirements a trait declares itself, without those it has from the
// traits it builds on: what a type answers for it in particular.
inline auto ownRequirements(const TraitDef& trait) -> std::span<const Signature> {
    return {
        trait.requiredFunctions.data(),
        std::min(trait.ownRequired, trait.requiredFunctions.size())};
}

// Open, name-keyed registry of traits and which types implement them.
// Irreducible structural traits (Number, Integer, Float, Equatable,
// Comparable, Showable) are registered here. Package-defined traits arrive
// through ImportedInterfaces or local `trait ... end` declarations.
class TraitRegistry {
public:
    auto define(TraitDef def) -> void;
    auto get(const std::string& name) const -> const TraitDef*;
    // Whether `trait`, or one it builds on, declares or defines `function`.
    auto hasFunction(const std::string& trait, const std::string& function) const -> bool;
    // Whether calling `function` on a value typed by `trait` is an effect: what
    // the trait, or one it builds on, declares or defines `foul`.
    auto functionIsFoul(const std::string& trait, const std::string& function) const -> bool;
    // A trait as an `implement:` list writes it, without the scope to
    // resolve it properly (see kex::resolveTraitName): its identity, or the
    // end of exactly one (`Pricing` for `Shop.Rules.Pricing`).
    auto lookup(const std::string& written) const -> const TraitDef*;
    // Every trait `name` builds on, directly or through another, each once,
    // nearest first; not `name` itself. A cycle (reported where the traits
    // are declared) ends where it comes back round.
    auto requiredClosure(const std::string& name) const -> std::vector<std::string>;
    // Sets the traits `name` builds on, by identity, and gives every type
    // already implementing it those too.
    auto setRequiredTraits(const std::string& name, std::vector<std::string> required) -> void;

    // Is `type` a member of `traitName`? Number/Integer/Float are checked
    // structurally against the type's shape (any SizedIntType/SizedFloatType,
    // or the arbitrary-precision PrimitiveType::Integer); compound types
    // (list/tuple/map/optional) recurse into their component types for
    // Equatable/Showable. Everything else is checked against types
    // registered via registerImplementation, keyed by the type's NamedType
    // name or (for built-in primitives/sized types) its canonical printed
    // name from typeToString.
    auto satisfies(const TypePtr& type, const std::string& traitName) const -> bool;

    // Record that `typeName` implements `traitName`. Coherence: at most
    // one registration per (typeName, traitName) pair — a duplicate is a
    // programmer error (asserts) rather than a silent override, since
    // dispatch needs to resolve to exactly one implementation with no
    // priority/ordering rule to fall back on.
    auto registerImplementation(const std::string& typeName, const std::string& traitName) -> void;
    // `typeName` implements `traitName` where its arguments satisfy `bounds`.
    auto registerConditionalImplementation(
        const std::string& typeName, const std::string& traitName, TypeArgBounds bounds) -> void;

    // Does any trait `type` implements declare `function` — as a requirement or
    // as a default body? An inherited default has no per-type signature, so
    // this is the only way to know the call is legitimate.
    // Whether `type`'s own module implements `function`: a function a trait it
    // claims requires, or a default from that trait's body.
    auto implementsInHome(const std::string& type, const std::string& function) const -> bool;
    auto declaresFunction(const std::string& type, const std::string& function) const -> bool;
    // The traits `type` implements that declare `function`, as declaresFunction
    // finds them.
    auto declaringTraits(const std::string& type, const std::string& function) const
        -> std::vector<std::string>;
    // Whether `type` implements `trait` in a `make` of its own, not through
    // what backs it or a trait it gets structurally.
    auto implementsDirectly(const std::string& type, const std::string& trait) const -> bool {
        const auto found = m_implementations.find(type);
        return found != m_implementations.end() && found->second.count(trait) > 0;
    }
    // The function a trait `type` claims requires under `function`'s name, and
    // that trait; nulls when no claimed trait requires one.
    auto requiredFunction(const TypePtr& type, const std::string& function) const
        -> std::pair<const TraitDef*, const Signature*>;
    // Every function the traits `type` claims require under `function`'s name:
    // a capability can require same-arity overloads (`take(text: String)`
    // beside `take(count: Integer)`), and each implementation answers one.
    auto requiredOverloads(const TypePtr& type, const std::string& function) const
        -> std::vector<const Signature*>;

    // A registry with Number/Integer/Float/Equatable/Comparable/Showable
    // pre-registered, plus implementations for built-in primitive/sized types.
    static auto withBuiltins() -> TraitRegistry;

    // Every registered trait, for whole-registry questions such as "does any
    // trait declare a function by this name?" (see reportUnknownFunctions).
    auto all() const -> const std::unordered_map<std::string, TraitDef>& {
        return m_traits;
    }

    auto implementorKey(const TypePtr& type) const -> std::string;
    // The name a type's family registers conformances under (`List`, `Float`
    // for a sized float, ...), or "".
    static auto familyKey(const TypePtr& type) -> std::string;
    auto hasConformances(const std::string& key) const -> bool {
        return m_implementations.count(key) > 0;
    }
    // Whether `traitName` holds by a type's shape (satisfiesStructurally)
    // rather than by the `make` blocks that claim it.
    static auto isStructural(const std::string& traitName) -> bool;
    // The types a `make` claims `traitName` for, conditionally or not, by
    // their implementor keys, sorted.
    auto implementorsOf(const std::string& traitName) const -> std::vector<std::string> {
        std::set<std::string> found;
        for (const auto& [type, traits] : m_implementations) {
            if (traits.count(traitName)) {
                found.insert(type);
            }
        }
        for (const auto& [type, traits] : m_conditionalImplementations) {
            if (traits.count(traitName)) {
                found.insert(type);
            }
        }
        return {found.begin(), found.end()};
    }

private:
    std::unordered_map<std::string, TraitDef> m_traits;
    // Whether any trait builds on another: until one does, defining one
    // links nothing.
    bool m_anyRequired = false;
    std::unordered_map<std::string, std::set<std::string>> m_implementations;
    // typeName -> trait -> each conditional claim's bounds.
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<TypeArgBounds>>>
        m_conditionalImplementations;

    auto satisfiesStructurally(const TypePtr& type, const std::string& traitName) const -> bool;
    // Gives every type implementing a trait the traits it builds on.
    auto implyRequiredTraits() -> void;
    // Whether each argument `bounds` names satisfies its trait; an argument
    // not known yet is not judged against.
    auto boundsHold(const TypePtr& type, const TypeArgBounds& bounds) const -> bool;
};

} // namespace kex::semantic
