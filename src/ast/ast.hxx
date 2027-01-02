#pragma once

#include "../lexer/token.hxx"
#include "../common/name_case.hxx"
#include "../common/string_utils.hxx"
#include <cctype>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace kex::ast {

struct Expr;
struct Pattern;
struct TypeExpr;

using ExprPtr = std::unique_ptr<Expr>;
using PatternPtr = std::unique_ptr<Pattern>;
using TypeExprPtr = std::unique_ptr<TypeExpr>;

// ===== Type Expressions =====

struct TypeName {
    std::vector<std::string> parts; // e.g. ["Html", "Element"]

    // The name as written: `Html.Element`.
    auto dotted() const -> std::string {
        return kex::join(parts, ".");
    }
};

struct GenericType {
    TypeName name;
    std::vector<TypeExprPtr> args;
    // `Name<args>` (an applied generic) or `Name(args)` (an ADT constructor).
    // Both parse to this node, and only the brackets tell them apart: in a
    // `type` declaration `Box(Integer)` declares a variant while
    // `FileHandle<CanRead, CannotWrite>` aliases an applied type. Discarding
    // the distinction made every such alias opaque (kexhq/kex#173).
    bool applied = true;
};

struct FunctionType {
    TypeExprPtr param;
    TypeExprPtr result;
};

struct TupleType {
    std::vector<TypeExprPtr> elements;
};

struct ListType {
    TypeExprPtr element;
};

struct MapType {
    TypeExprPtr key;
    TypeExprPtr value;
};

struct UnionType {
    TypeExprPtr left;
    TypeExprPtr right;
};

struct IntersectionType {
    TypeExprPtr left;
    TypeExprPtr right;
};

struct RecordType {
    std::vector<std::pair<std::string, TypeExprPtr>> fields;
};

struct OptionalType {
    TypeExprPtr inner;
};

struct BlockType {
    // What the block returns: the only argument of `Block<R>`, the last of
    // `Block<A, R>`.
    TypeExprPtr inner;
    // What the block is handed, in order — `Block<TableBuilder, [Column]>`
    // is a `do |table| ... end`. Empty for a block that takes nothing.
    std::vector<TypeExprPtr> params;
};

struct AtomType {
    std::string name;
};

struct GenericVar {
    std::string name; // single letter
};

// A type the COMPILER computes: `type Row = Type.returnedBy(parseRow)`,
// `type Item = Type.of(defaultItem)`. The argument is an ordinary expression —
// a function name for `returnedBy`, any expression for `of` — resolved during
// checking and erased afterwards, like every other type.
struct TypeQuery {
    std::string query; // "of" | "returnedBy"
    ExprPtr argument;
};

// A type a `compiled do` loop computes: `-> Measure<%{dimension}>` in a
// generated declaration, `%name` for a variable. The expression runs when
// the declaration is generated, and its value names the type, so the node is
// gone before anything checks the declaration.
struct TypeSplice {
    ExprPtr expr;
};

struct TypeExpr {
    SourceLocation location;
    // A type named as the argument of `.to(...)` / `.as(...)`: the type
    // itself, so a generic one written bare (`opt.to(Result, e)`,
    // `res.to(Optional)`) names the type constructor rather than missing its
    // arguments.
    bool namesType = false;
    // Whether the source wrapped this node in its own `(...)`. Grouping
    // parens are otherwise transparent — `(A -> B)` parses to the same
    // FunctionType as `A -> B` — so a nested `-> (C -> D)` result and a
    // naturally right-associated `-> C -> D` chain are indistinguishable
    // without this: both currying two parameters (which annotationToSignature
    // must unroll) and one parameter returning a function (which it must
    // not) parse to the identical FunctionType{param, result} shape.
    bool parenthesized = false;
    std::variant<
        TypeName,
        GenericType,
        FunctionType,
        TupleType,
        ListType,
        MapType,
        UnionType,
        IntersectionType,
        RecordType,
        OptionalType,
        BlockType,
        AtomType,
        GenericVar,
        TypeQuery,
        TypeSplice>
        kind;
};

// ===== Patterns =====

struct LiteralPattern {
    Token literal;
};

struct VarPattern {
    std::string name;
};

struct WildcardPattern {};

struct ThisPattern {
    PatternPtr inner;
};

struct ConstructorPattern {
    std::string name;
    std::vector<PatternPtr> args;
    // The module path written before it (`Shades` of `Shades.Light`), "" when
    // it is named bare. Only the checker reads it: the name is the tag.
    std::string module = {};
    // The same name read as an expression, when no payload is written: what a
    // constant (`LIMIT =>`) is compared with. Which of the two it is, the
    // checker decides (TypeChecker::constantPatterns).
    ExprPtr value = {};
    // Whether compile-time expansion put a `compiled` constant's value there.
    bool isExpanded = false;
};

struct FieldPattern {
    std::string name;
    std::optional<PatternPtr> pattern; // None = shorthand binding
    bool isStringKey = false;
};

struct RecordPattern {
    // Optional type name for a *named* record pattern (`Foo { x, y }`). When
    // absent, the pattern is purely structural — it matches any record (or map)
    // carrying the listed fields. When present, the match also asserts the
    // value's record type, so `ParseError { value, rest }` won't match any
    // other record that happens to share those field names.
    std::string typeName;
    std::vector<FieldPattern> fields;
};

struct ListPattern {
    std::vector<PatternPtr> elements;
    std::optional<PatternPtr> rest; // the | tail part
};

struct TuplePattern {
    std::vector<PatternPtr> elements;
};

struct RangePattern {
    PatternPtr start;
    PatternPtr end;
};

// `s : String => ...` in a match clause: matches when the value has that
// type, and binds it to `name` (empty for `_ : String`). A record
// alternative can be named with a RecordPattern; without this one there was
// no way to name the type of any other.
struct TypePattern {
    std::string name;
    TypeExprPtr type;
};

struct Pattern {
    SourceLocation location;
    std::variant<
        LiteralPattern,
        VarPattern,
        WildcardPattern,
        ThisPattern,
        ConstructorPattern,
        RecordPattern,
        ListPattern,
        TuplePattern,
        RangePattern,
        TypePattern>
        kind;
};

// ===== Expressions =====

struct IntLiteral {
    std::string value;
};
struct FloatLiteral {
    std::string value;
};
struct StringLiteral {
    std::string value;
    bool interpolating = true;
    std::vector<std::string> parts;
    std::vector<ExprPtr> values;
};
// A Unicode codepoint — `'é'` is one Char, not its two UTF-8 bytes.
struct CharLiteral {
    char32_t value;
};
struct BoolLiteral {
    bool value;
};
struct AtomLiteral {
    std::string name;
};

struct Identifier {
    std::string name;
};
struct UpperIdentifier {
    std::string name;
    // As FunctionCall::reifiedConstructor, for a variant that holds nothing.
    bool reifiedConstructor = false;
};
struct ThisExpr {};

struct TaggedLiteral;

struct DotCall {
    ExprPtr receiver;
    std::string name;
    std::vector<ExprPtr> args;
    std::vector<std::pair<std::string, ExprPtr>> namedArgs;
    std::optional<ExprPtr> block;
    bool mutating = false; // the ! suffix
    // Whether the source wrote `()`. `Time.midnight` and `Time.midnight()`
    // are otherwise the same node — a zero-argument DotCall — and
    // `Type.of` has to tell a function REFERENCE from a call to it.
    bool parenthesized = false;
    // Full type syntax supplied to `.to(T)` / `.as(T)`. The runtime argument
    // remains the erased head type value, while semantic analysis retains
    // generic/structural arguments here.
    TypeExprPtr targetType;
    // A module-qualified tagged literal, `Number.format`#.00``, is this call
    // to `Number.format(parts, values)` resolved like any other module call.
    // The literal is kept (without its values, which are the call's second
    // argument) so the compile-time validator can still find and check it.
    std::shared_ptr<const TaggedLiteral> tagged;
    // Where the function's name is written (the call's own location is past
    // it), for tooling that answers for the name.
    SourceLocation nameLocation = {};
    // As FunctionCall::reifiedConstructor, for one written with its module.
    bool reifiedConstructor = false;
    // Written `f(x, a)`: the same call, except that it never reads a field
    // named `f` of `x` (TypeChecker::callOnFirstArgument, kexhq/kex#1588).
    bool firstArgumentForm = false;
};

struct FunctionCall {
    std::string name;
    std::vector<ExprPtr> args;
    std::vector<std::pair<std::string, ExprPtr>> namedArgs;
    std::optional<ExprPtr> block;
    // Set only by constant reification for a known ADT constructor. Source
    // calls still need an explicit `compiled do` declaration to be folded.
    bool reifiedConstructor = false;
    // As DotCall::targetType, for `to(x, T)` and `as(x, T)`.
    TypeExprPtr targetType = {};
    // Written `x.f(a)` where `f` is a plain function: the same call
    // (callPlainFunction, kexhq/kex#1588). What only that form holds.
    struct DotForm {
        SourceLocation nameLocation;
        bool parenthesized = false;
    };
    std::optional<DotForm> dotForm = {};
};

// Kept distinct from FunctionCall until semantic analysis has resolved and
// checked the tag ABI. Backends lower it to tag(parts, values) afterward.
struct TaggedLiteral {
    std::string tag;
    std::vector<std::string> parts;
    std::vector<ExprPtr> values;
    bool interpolating = false;
    int bodyStartOffset = -1;
    int bodyEndOffset = -1;
};

struct RecordEntry {
    std::string name;
    ExprPtr value;
    // `Point { ...p, x: 1 }`. Entries remain ordered because later fields and
    // spreads override earlier ones.
    bool spread = false;
    // Where the key is written (`x` in `x: 1`); line 0 for a spread.
    SourceLocation keyLocation;
};

struct RecordConstruction {
    // `This` and `New` are retained here and resolved against the enclosing
    // make target by semantic analysis/backends. `New` additionally seeds the
    // construction from `this`.
    std::string typeName;
    std::vector<RecordEntry> fields;
};

struct BinaryOp {
    ExprPtr left;
    TokenType op;
    ExprPtr right;
};

struct UnaryOp {
    TokenType op;
    ExprPtr operand;
};

struct TupleExpr {
    std::vector<ExprPtr> elements;
};

struct ListExpr {
    std::vector<ExprPtr> elements;
    std::optional<ExprPtr> rest; // [x | rest] construction
    // A tagged literal's interpolated values: each keeps its own type and
    // the list is `[Any]`, where a written list needs one element type.
    bool anyElements = false;
};

struct MapEntry {
    ExprPtr key;
    ExprPtr value;
    // `{ ...other, "k": 1 }` — `value` is the map being spread and `key` is
    // null. Later entries win, so a spread can be overridden by what follows.
    bool spread = false;
};

struct MapExpr {
    std::vector<MapEntry> entries;
};

struct RangeExpr {
    ExprPtr start;
    ExprPtr end;
};

struct IfExpr {
    ExprPtr condition;
    std::vector<ExprPtr> thenBody;
    std::vector<std::pair<ExprPtr, std::vector<ExprPtr>>> elifs;
    std::optional<std::vector<ExprPtr>> elseBody;
    // `if let Pattern = expr` — set when the condition is a pattern match.
    // When set, `condition` holds the scrutinee expression and `letPattern`
    // holds the pattern to match against it.
    PatternPtr letPattern;
};

struct MatchClause {
    std::vector<PatternPtr> patterns;
    std::optional<ExprPtr> guard;
    ExprPtr body;
};

struct MatchExpr {
    ExprPtr subject;
    std::optional<std::string> subjectBinding; // |n|
    std::vector<MatchClause> clauses;
};

struct ReceiveExpr {
    std::vector<MatchClause> clauses;
    std::optional<ExprPtr> timeout;
    std::optional<ExprPtr> afterBody;
    // When present, every message is expected to be the conventional Erlang
    // sender pair {Sender, Payload} and this name is bound to Sender. Patterns in
    // `clauses` match against the Payload only.
    std::optional<std::string> senderBinding;
};

struct LoopExpr {
    std::vector<ExprPtr> body;
    // `loop do |i| ... end` binds a 0-based iteration counter.
    std::optional<std::string> counter;
};

struct WhileExpr {
    ExprPtr condition;
    std::vector<ExprPtr> body;
};

struct BreakExpr {};
struct NextExpr {};

struct LetExpr {
    PatternPtr pattern;
    ExprPtr value;
    // `let x: String? = None` — the declared type, when written. The checker
    // binds THIS rather than what the initializer happens to infer to, which
    // is the point of writing it (`let xs: [Colour] = []`).
    std::optional<TypeExprPtr> type;
    // Takes a block's tuple parameter apart (`{ |(a, b)| ... }`): it is given
    // every value the block is, so the pattern has to match all of them.
    bool parameter = false;
};

struct VarExpr {
    // A pattern like `let` takes, so `var (i, j) = pair` destructures with
    // each element mutable (kexhq/kex#602). Plain `var x = v` is a VarPattern.
    PatternPtr pattern;
    ExprPtr value;
    std::optional<TypeExprPtr> type;
};

struct AssignExpr {
    std::string name;
    // Empty for `x = value`; `{ "field" }` for `x.field = value`. Nested
    // paths are represented for forward compatibility but rejected for now.
    std::vector<std::string> path;
    ExprPtr value;
};

struct ReturnExpr {
    ExprPtr value;
};

struct SpawnExpr {
    std::vector<ExprPtr> body;
};

struct TryExpr {
    ExprPtr operand;
};

struct RescueBlock {
    std::vector<MatchClause> clauses;
    bool isCatchAll = false;
    std::string catchAllParam;
    std::vector<ExprPtr> catchAllBody;
    bool isInlineReturn = false;
    ExprPtr inlineReturnExpr;
};

struct LambdaParam {
    std::string name;
    std::optional<TypeExprPtr> type;
    // The name as written in `|name|`; unset for a parameter the compiler
    // made (`&.name`, a named function's).
    SourceLocation location;
};

struct Lambda {
    std::vector<LambdaParam> params;
    std::vector<ExprPtr> body;
    std::optional<TypeExprPtr> returnAnnotation;
    std::optional<RescueBlock> rescue;
    // Set by semantic analysis when this lambda is passed to Block<[A]>.
    // Both backends then collect body expressions instead of returning only
    // the final one.
    mutable bool collection = false;
    // A named local function (`let f(x) do ... end` inside a body), which
    // the parser represents as a let-bound lambda. It is a FUNCTION, so a
    // `return` in it leaves it — unlike a block, whose `return` leaves the
    // function it was written in (kexhq/kex#408).
    bool namedFunction = false;
};

// `&.function` / `&.function(args)` — receiver shorthand. Capturing a named
// function or an operator is spelled with `~` (CurryExpr), never `&`.
// `lambda` is what it means, `{ |__shorthand| __shorthand.function(args) }`,
// which every pass but reflection reads; the call holds the arguments.
struct ShorthandLambda {
    enum class Kind { Function, FunctionWithArgs };
    Kind kind;
    std::string name;
    ExprPtr lambda;
};

// The call inside a shorthand's lambda: `__shorthand.function(args)`.
inline auto shorthandCall(const ShorthandLambda& shorthand) -> const DotCall&;

struct SpreadExpr {
    ExprPtr inner;
};

struct TrailingIf {
    ExprPtr expr;
    ExprPtr condition;
};

struct ThenElseExpr {
    ExprPtr condition;
    ExprPtr thenExpr;
    ExprPtr elseExpr;
};

struct CurryPlaceholder {};

struct CurryExpr {
    std::string name;                            // function or operator name ("add", "+", etc.)
    bool isOperator;                             // true for ~(+), ~(*), etc.
    std::vector<std::vector<ExprPtr>> argGroups; // each (args) paren group
    std::string module;                          // namespace for ~Mod.fn; empty when unqualified
    // Where the function's name is written, when a receiver comes before it:
    // `startsWith?` of `~hello.startsWith?`, whose receiver is the first
    // argument. Otherwise the name follows the `~` (and the module).
    std::optional<SourceLocation> nameLocation;

    // Whether the name can be that of a local binding: `~Shop.price` is never
    // the local `price` (kexhq/kex#1501).
    auto mayNameLocal() const -> bool {
        return !isOperator && module.empty();
    }
};

struct BlockExpr {
    std::vector<ExprPtr> body;
};

struct TryingExpr {
    std::vector<ExprPtr> body;
    RescueBlock rescue;
};

// Placeholder inserted by the parser at a recovery point. Carries the
// original error message so downstream passes can skip this node without
// re-emitting the diagnostic.
struct ErrorNode {
    std::string message;
};

// `using Module` or `using Module do ... end` inside a function/main body.
// Brings the module's compiled-block definitions into the current scope.
// `let %name(...) -> T do ... end` inside a `compiled do` block: a declaration
// whose NAME is computed at compile time.
//
// It is an EXPRESSION rather than a declaration form so that generation can be
// driven by ordinary code — `NAMES.eachIndexed do |n, i| let %n(...) ... end`
// needs no new statement grammar, and loops, nesting and conditionals all work
// because the compile-time sandbox simply runs them. Evaluating one produces no
// value; it RECORDS a declaration for the expansion pass to splice in.
// The declaration a splice generates. Exactly one alternative is set; the
// variant is what keeps that an invariant rather than a convention.
// shared_ptr because one template yields N declarations, each an independent
// ast::clone of it.
using GeneratedTemplate = std::variant<
    std::shared_ptr<struct FunctionDef>,
    std::shared_ptr<struct TypeDef>,
    std::shared_ptr<struct RecordDef>,
    std::shared_ptr<struct MakeDef>>;

struct GeneratedDecl {
    ExprPtr name; // `%n` -> Identifier{"n"}
    GeneratedTemplate function;
};

struct UsingExpr {
    TypeName module;
    std::optional<std::string> alias;
    std::vector<std::string> onlyNames;
    std::vector<std::string> exceptNames;
    std::vector<ExprPtr> body; // empty for bare `using Module`
    // As UsingBlock::inlinedNames.
    std::vector<std::string> inlinedNames;
};

// `with FS.File = FakeFiles { ... } do ... end` — replaces a capability's
// implementation for the lexical region of the body. The substitute must
// provide what the capability declares; every call reaching the capability
// from inside the region, however deep, sees it (kexhq/kex#143).
struct WithExpr {
    TypeName capability; // e.g. FS.File
    ExprPtr value;       // the replacement implementation
    std::vector<ExprPtr> body;
};

struct Expr {
    SourceLocation location;
    std::variant<
        IntLiteral,
        FloatLiteral,
        StringLiteral,
        CharLiteral,
        BoolLiteral,
        AtomLiteral,
        Identifier,
        UpperIdentifier,
        ThisExpr,
        DotCall,
        FunctionCall,
        TaggedLiteral,
        RecordConstruction,
        BinaryOp,
        UnaryOp,
        TupleExpr,
        ListExpr,
        MapExpr,
        RangeExpr,
        IfExpr,
        MatchExpr,
        ReceiveExpr,
        LoopExpr,
        WhileExpr,
        BreakExpr,
        NextExpr,
        LetExpr,
        VarExpr,
        AssignExpr,
        ReturnExpr,
        SpawnExpr,
        Lambda,
        ShorthandLambda,
        SpreadExpr,
        TrailingIf,
        ThenElseExpr,
        BlockExpr,
        CurryPlaceholder,
        CurryExpr,
        TryExpr,
        TryingExpr,
        ErrorNode,
        GeneratedDecl,
        UsingExpr,
        WithExpr>
        kind;
};

// ===== Top-Level Declarations =====

struct TypeAnnotation {
    SourceLocation location;
    std::string name;
    TypeExprPtr type;
    // Bounds on its type variables (#651): `larger : A is Comparable => A -> A -> A`.
    std::vector<std::pair<std::string, TypeName>> typeParamBounds;
    // Where each bound's trait is written, for tooling.
    std::vector<SourceLocation> typeParamBoundLocations;
    bool implicitThis;         // :> vs :
    bool implicitFrom = false; // ::>
    bool isFoul = false;
};

struct Param {
    std::optional<PatternPtr> pattern;
    std::optional<std::string> name;
    std::optional<TypeExprPtr> type;
    std::optional<ExprPtr> defaultValue;
    // Where the name is written (`width` in `let area(width: Integer)`); line
    // 0 for a pattern. Tooling reads the binding there.
    SourceLocation location;
    // The type this parameter gets from a preceding standalone signature line
    // (`speak : Cat -> String` above `let speak(c) = ...`), when the parameter
    // itself is unannotated. NON-OWNING: the `TypeAnnotation` item in the same
    // body owns the node, and both live as long as the Program.
    //
    // Kept apart from `type` on purpose. `type` feeds trait-dictionary
    // insertion and arity computation in lowering; back-filling it from a
    // signature would silently change a function's BEAM arity. Only the
    // dispatch sites — which overload is this call — read this one.
    const TypeExpr* signatureType = nullptr;
};

struct FunctionClause {
    std::vector<Param> params;
    // Bounds on its type variables, before the parameters (#651):
    // `let larger(A is Comparable => a: A, b: A) -> A`.
    std::vector<std::pair<std::string, TypeName>> typeParamBounds;
    // Where each bound's trait is written, for tooling.
    std::vector<SourceLocation> typeParamBoundLocations;
    // The standalone signature line above it (`total : M is Monad => ...`),
    // whose bounded type variables its body may name. NON-OWNING, as
    // Param::signatureType is.
    const TypeAnnotation* signature = nullptr;
    // Its first pattern stands where an `@` clause before it matches the
    // receiver, and is written without the `@`. Set by groupFunctionClauses,
    // refused by validateDeclarations.
    bool missesReceiverAt = false;
    std::vector<ExprPtr> body;
    std::optional<TypeExprPtr> returnAnnotation;
    std::optional<RescueBlock> rescue;
    // Whether the source wrote a parameter list at all. `let x = 3` and
    // `let x() = 3` are otherwise the same node — an empty `params` — and they
    // are NOT the same thing: the first is a value binding, the second a
    // nullary function. `compiled do` has to tell them apart, since it
    // evaluates bindings at compile time and leaves functions alone. Same
    // distinction DotCall::parenthesized draws on the call side.
    bool hasParamList = false;
    // A constant of a `compiled do` block. It has nobody to hand a failure to:
    // a `.try` that fails in it fails the build (kexhq/kex#1460).
    bool isCompileTime = false;
    // It was written with a `when` guard, which the parser refused and skipped
    // (GuardOnFunctionClause): it is not known to take every value.
    bool refusedGuard = false;
    // Where THIS clause's own `let`/`foul` starts. `FunctionDef::location` is
    // only the FIRST clause's — a multi-clause function's later clauses
    // (kexhq/kex#262) need their own so a diagnostic about one clause points
    // at the `let` that wrote it, not always the first.
    SourceLocation location;
    // Where this clause writes the function's name.
    SourceLocation nameLocation;
};

// A `serving` block's lifecycle hooks: `starting` runs once before the first
// message, `stopping` once when the server stops.
enum class ServingHook { None, Starting, Stopping };

struct FunctionDef {
    SourceLocation location;
    std::string name;
    // Where the name itself is written (`area` in `let area(r) = ...`), which
    // tooling points at; `location` is the declaration's first token.
    SourceLocation nameLocation;
    // Set only while parsing `let %{expr}(...)`: the compile-time expression
    // that computes this declaration's name. Transient — parseLetExpr moves it
    // into a GeneratedDecl and clears it, so it never reaches a real
    // declaration or any backend.
    ExprPtr computedName;
    bool isFoul = false;
    bool isSlot = false;
    // `async slot`: the sender does not wait, and nothing is answered.
    bool isAsync = false;
    // A `serving` block's `starting` or `stopping` hook, named after it.
    ServingHook hook = ServingHook::None;
    bool isPredicate = false; // ends with ?
    std::vector<FunctionClause> clauses;
};

struct AbstractFunction {
    std::string name;
    TypeExprPtr type;
    bool implicitThis;
};

struct TypeDef {
    SourceLocation location;
    std::string name;
    // Where the name is written, as FunctionDef::nameLocation.
    SourceLocation nameLocation;
    bool isDistinct = false;
    std::vector<std::string> typeParams;
    std::vector<TypeName> parents;
    std::optional<std::vector<TypeExprPtr>> variants; // sum type
    // A leading `|` (`type E = | DivideByZero`) forces the ADT reading of an
    // otherwise ambiguous single bare name, which would otherwise be a
    // transparent alias like `type FilePath = String`.
    bool leadingPipe = false;
    // Every variant is the plain name of a type, so this is a union of types
    // and declares no constructors. Set by semantic analysis
    // (semantic::decideTypeUnions): the spelling does not tell.
    mutable bool namesTypes = false;
    std::optional<std::vector<AbstractFunction>> abstractFunctions;
};

struct RecordField {
    std::string name;
    TypeExprPtr type;
    std::optional<ExprPtr> defaultValue;
};

struct RecordDef {
    SourceLocation location;
    std::string name;
    // Where the name is written, as FunctionDef::nameLocation.
    SourceLocation nameLocation;
    std::vector<std::string> typeParams;
    std::vector<RecordField> fields;
};

struct UsingBlock;

struct VisibilityBlock {
    SourceLocation location;
    bool isPublic;
    std::vector<std::variant<
        std::unique_ptr<FunctionDef>,
        std::unique_ptr<TypeAnnotation>,
        std::unique_ptr<struct MakeDef>,
        std::unique_ptr<TypeDef>,
        std::unique_ptr<RecordDef>,
        std::unique_ptr<UsingBlock>>>
        items;
};

struct TraitDef {
    SourceLocation location;
    std::string name;
    std::vector<std::string> typeParams;
    // How many holes each of `typeParams` writes: 0 for a type, 1 for a
    // constructor `F<_>` (kind `* -> *`), and so on.
    std::vector<std::size_t> typeParamArities;
    // The traits it builds on, as written after `require:` (`trait Monoid,
    // require: Semigroup`), and where each is written. Implementing it
    // implements them too, and a bound on it has their functions.
    std::vector<std::string> requiredTraits;
    std::vector<SourceLocation> requiredTraitLocations;
    // required function signatures (TypeAnnotation) and optional default
    // implementations (FunctionDef) — mixed order is allowed.
    std::vector<std::variant<std::unique_ptr<TypeAnnotation>, std::unique_ptr<FunctionDef>>> body;
};

struct MakeDef {
    SourceLocation location;
    TypeExprPtr target;
    bool isFinal = false;
    bool isServing = false;
    std::vector<std::string> implements; // trait names claimed by this block
    // The type arguments each claim writes, beside `implements`: `Char` in
    // `make String, implement: Enumerable<Char>`. Empty for a bare claim.
    std::vector<std::vector<TypeExprPtr>> implementArgs;
    // The bound on a type parameter of the target: `make A is Discrete =>
    // Range<A>` (#651) applies only where the argument satisfies the trait, so
    // its functions and `implements` are conditional (a conditional instance).
    std::vector<std::pair<std::string, TypeName>> typeParamBounds;
    // Where each bound's trait is written, for tooling.
    std::vector<SourceLocation> typeParamBoundLocations;
    // Where each of `implements` is written, at its last segment (`Pricing`
    // in `Shop.Pricing`), where a reader points at it.
    std::vector<SourceLocation> implementLocations;
    // ExprPtr is only ever produced for a GENERATED `make %name do ... end`,
    // where the body may hold a driver loop declaring functions
    // (`OPS.each do |op| let %op(...) ... end end`). Expansion evaluates those
    // and replaces them with the functions they declare, so no `make` that
    // reaches a backend ever contains one — the ordinary `make Foo do ... end`
    // parser never produces one at all.
    std::vector<std::variant<
        std::unique_ptr<FunctionDef>,
        std::unique_ptr<TypeAnnotation>,
        std::unique_ptr<VisibilityBlock>,
        ExprPtr>>
        body;
};

// The type arguments of a type, in order, however it is written:
// `X` for `[X]` and `X?` as for `List<X>` and `Optional<X>`, `K` and `V` for `{K: V}`.
inline auto writtenTypeArguments(const TypeExpr& type) -> std::vector<const TypeExpr*> {
    if (const auto* generic = std::get_if<GenericType>(&type.kind)) {
        std::vector<const TypeExpr*> arguments;
        for (const auto& argument : generic->args) {
            arguments.push_back(argument.get());
        }
        return arguments;
    }
    if (const auto* list = std::get_if<ListType>(&type.kind)) {
        return {list->element.get()};
    }
    if (const auto* map = std::get_if<MapType>(&type.kind)) {
        return {map->key.get(), map->value.get()};
    }
    if (const auto* optional = std::get_if<OptionalType>(&type.kind)) {
        return {optional->inner.get()};
    }
    return {};
}

// The positions of the type arguments of a `make` block's target written as just `name`.
inline auto makeTargetPositions(const MakeDef& make, const std::string& name)
    -> std::vector<std::size_t> {
    std::vector<std::size_t> positions;
    const auto arguments =
        make.target ? writtenTypeArguments(*make.target) : std::vector<const TypeExpr*>{};
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto* written = arguments[i] ? std::get_if<TypeName>(&arguments[i]->kind) : nullptr;
        if (written && written->parts.size() == 1 && written->parts[0] == name) {
            positions.push_back(i);
        }
    }
    return positions;
}

// The positions a type lambda leaves open in a `make` target: `make Tagged<_,
// E>` is {0} (docs/typechecker-hm-plan.md §8.2).
inline auto makeTypeLambdaHoles(const MakeDef& make) -> std::vector<std::size_t> {
    return makeTargetPositions(make, "_");
}

// Each bound of `make A is Discrete => Range<A>` (#651) as the position of the
// type argument it names and the trait as written: {{0, "Discrete"}}.
inline auto makeTypeArgBounds(const MakeDef& make)
    -> std::vector<std::pair<std::size_t, std::string>> {
    std::vector<std::pair<std::size_t, std::string>> bounds;
    for (const auto& [variable, trait] : make.typeParamBounds) {
        for (const auto position : makeTargetPositions(make, variable)) {
            bounds.emplace_back(position, trait.dotted());
        }
    }
    return bounds;
}

// Items that can appear inside a compiled do...end block.
// Mirrors the subset of module items that carry runtime-evaluable semantics.
using CompiledItem = std::variant<
    std::unique_ptr<FunctionDef>,
    std::unique_ptr<MakeDef>,
    std::unique_ptr<RecordDef>,
    std::unique_ptr<TypeDef>,
    ExprPtr // constant assignments (NAME = value) and other expr stmts
    >;

struct CompiledBlock {
    SourceLocation location;
    std::vector<CompiledItem> items;
};

struct UsingBlock {
    SourceLocation location;
    TypeName module;
    std::optional<std::string> alias;
    std::vector<std::string> onlyNames;
    std::vector<std::string> exceptNames;
    std::vector<ExprPtr> body;
    // Those of `onlyNames` that are constants of the module's `compiled`
    // blocks. Each use of one is its literal by the time anything is checked,
    // and the module no longer has the name.
    std::vector<std::string> inlinedNames;
};

struct ExportDecl {
    SourceLocation location;
    TypeName module;
    std::optional<std::string> alias;
    std::vector<std::string> onlyNames;
    std::vector<std::string> exceptNames;
};

struct MainBlock {
    SourceLocation location;
    std::vector<Param> params;
    std::vector<ExprPtr> body;
    // True for synthetic wrappers created by parseTopLevelItem around plain
    // `let x = expr` bindings — these should NOT push a new env scope so
    // that bound names remain visible to subsequent top-level items.
    bool synthetic = false;
    // True only for explicit `main do ... end` blocks (parsed by parseMainBlock).
    // False for synthetic let-wrappers and bare top-level expression wrappers.
    bool isExplicitMain = false;
    std::optional<RescueBlock> rescue;
};

struct Pragma {
    SourceLocation location;
    std::vector<std::string> requirements;
};

struct ModuleDef;

using ModuleItem = std::variant<
    std::unique_ptr<ModuleDef>,
    std::unique_ptr<TypeDef>,
    std::unique_ptr<RecordDef>,
    std::unique_ptr<TraitDef>,
    std::unique_ptr<MakeDef>,
    std::unique_ptr<FunctionDef>,
    std::unique_ptr<CompiledBlock>,
    std::unique_ptr<VisibilityBlock>,
    std::unique_ptr<UsingBlock>,
    std::unique_ptr<ExportDecl>,
    std::unique_ptr<TypeAnnotation>>;

struct ModuleDef {
    SourceLocation location;
    std::string name;
    std::vector<ModuleItem> body;
    // `capability Name do ... end` — a module whose implementation may be
    // replaced for a lexical region by `with Name = value do ... end`, and
    // whose presence a compilation target may decline to provide. Every
    // later phase treats it as the module it is; only substitution and
    // requirement tracking consult this flag (kexhq/kex#143).
    bool isCapability = false;
    // Written as a file's header (`module Name`, no `do`): the module is the
    // file, a unit of its own, so what it exports other units reach.
    bool fileModule = false;
};

// The qualified path of a module written as `name` inside `parent` ("" at the
// top): `module Inner` in `Outer` is `Outer.Inner`, and a name already
// written under its parent (`module Outer.Inner`) stays as written.
inline auto nestedModulePath(const std::string& parent, const std::string& name) -> std::string {
    return parent.empty() || name.starts_with(parent + ".") ? name : parent + "." + name;
}

using TopLevelItem = std::variant<
    std::unique_ptr<ModuleDef>,
    std::unique_ptr<TypeDef>,
    std::unique_ptr<RecordDef>,
    std::unique_ptr<TraitDef>,
    std::unique_ptr<MakeDef>,
    std::unique_ptr<FunctionDef>,
    std::unique_ptr<CompiledBlock>,
    std::unique_ptr<UsingBlock>,
    std::unique_ptr<MainBlock>,
    std::unique_ptr<Pragma>,
    std::unique_ptr<TypeAnnotation>>;

// The node a top-level or module item holds; null once it has been moved out.
// What lends an item to another program finds it by (hir::checkReplInput,
// hir::checkCompileTime).
template <typename Item>
auto heldNode(const Item& item) -> const void* {
    return std::visit([](const auto& node) -> const void* { return node.get(); }, item);
}

struct Program {
    std::vector<TopLevelItem> items;
    // The companion files whose declarations were merged in (a `.spec.kex`'s
    // base): theirs is the entry's own `main` code, dropped by the merge, so a
    // dependency that turns out to be one of them is not a used module with a
    // `main` of its own.
    std::vector<std::string> companionFiles;
    // Its source has no code: nothing but blank lines and comments. Not the
    // same as no items, which is also what a file that failed to parse leaves.
    bool blank = false;
};

// Which of a merged file's top-level items join the program that merges it —
// a `<name>.spec.kex`'s base `<name>.kex`, a `using`-ed module's file, a
// `/load`-ed REPL file, the prelude: everything but its main code. A
// top-level `let k = 1` parses into a synthetic main-block wrapper, yet it is
// a constant the file's own functions read, so it comes along (kexhq/kex#559);
// an explicit `main` and bare top-level expressions do not.
inline auto isMergedDeclaration(const TopLevelItem& item) -> bool {
    const auto* main = std::get_if<std::unique_ptr<MainBlock>>(&item);
    return !main || ((*main)->synthetic && !(*main)->isExplicitMain);
}

// Where `item` is code that runs at the top level besides an explicit `main`:
// a bare statement (a non-synthetic, implicit main block) or a `using X do
// ... end` whose body runs. A program has one entry point, so such code next
// to a `main`, or in a file another one uses, is an error. Null otherwise.
inline auto topLevelStatementAt(const TopLevelItem& item) -> const SourceLocation* {
    if (const auto* main = std::get_if<std::unique_ptr<MainBlock>>(&item);
        main && *main && !(*main)->synthetic && !(*main)->isExplicitMain) {
        return &(*main)->location;
    }
    if (const auto* block = std::get_if<std::unique_ptr<UsingBlock>>(&item);
        block && *block && !(*block)->body.empty()) {
        return &(*block)->location;
    }
    return nullptr;
}

// A local `let UPPER = ...` constant: an uppercase name bound to the zero-arg
// function the parser wraps the value in (kexhq/kex#603). Lowercase names
// bound the same way are ordinary local functions, and single letters never
// reach here — the parser rejects them as type-parameter names.
inline auto isLocalConstantBind(const PatternPtr& pattern, const ExprPtr& value) -> bool {
    if (!pattern || !value) {
        return false;
    }
    const auto* varPat = std::get_if<VarPattern>(&pattern->kind);
    if (!varPat || varPat->name.empty() || !kex::startsUppercase(varPat->name)) {
        return false;
    }
    const auto* lambda = std::get_if<Lambda>(&value->kind);
    return lambda && lambda->namedFunction && lambda->params.empty();
}

// A local function with no parameters (`let total -> Integer = ...` inside a
// body), not a local constant: named bare, it is called, as a top-level one is
// (kexhq/kex#1192).
inline auto isLocalNullaryFunction(const PatternPtr& pattern, const ExprPtr& value) -> bool {
    if (!pattern || !value || !std::holds_alternative<VarPattern>(pattern->kind)) {
        return false;
    }
    const auto* lambda = std::get_if<Lambda>(&value->kind);
    return lambda && lambda->namedFunction && lambda->params.empty() &&
           !isLocalConstantBind(pattern, value);
}

inline auto shorthandCall(const ShorthandLambda& shorthand) -> const DotCall& {
    return std::get<DotCall>(std::get<Lambda>(shorthand.lambda->kind).body.front()->kind);
}

} // namespace kex::ast
