#pragma once
#include "../common/well_known.hxx"
#include "../semantic/types.hxx"
// Kex in-memory lowering IR.
//
// A small, normalized core calculus that sits between the (name-resolved, typed) AST
// and the Core Erlang emitter. The point is to move ALL the desugaring —
// UFCS resolution, operator lowering, loops→tail-recursion, mutable-variable
// SSA, early-return lowering — OUT of the string emitter and into explicit
// IR→IR passes, so the final IR→Core-Erlang step is mechanical.
//
// Invariants the lowering pass establishes (an ANF-ish normal form):
//  - Call/Intrinsic arguments are ATOMIC (Lit or Var) — every compound
//    subexpression is Let-bound to a fresh name first. This is what makes
//    SSA construction and the emitter trivial.
//  - Every mutable `var` reassignment is a fresh Let binding (SSA); control-
//    flow joins carry the merged bindings explicitly (no hidden threading).
//  - `return` is either in tail position (the value) or an explicit Return
//    node that a later pass lowers to the target's early-exit mechanism.
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace kex::ir {

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

// ---- Literals -------------------------------------------------------------
// `EmptyMap` is the literal `#{}` (Core Erlang's `~{}~`): the empty
// capability context, built with no call (kexhq/kex#665). Kinds are
// serialized by number, so a new one goes at the end.
enum class LitKind { Int, Float, String, Char, Bool, None, Atom, EmptyMap };
struct Lit {
    LitKind kind;
    std::string text; // canonical source text of the value (e.g. "42", "hi")
    bool boolValue = false;
};

// ---- Atomic reference -----------------------------------------------------
struct Var {
    std::string name; // an SSA name in the emitted sense; unique within scope
};

// ---- Primitive operations (operators) ------------------------------------
enum class Op {
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Pow,
    Neg,
    Eq,
    Neq,
    Lt,
    Gt,
    Lte,
    Gte,
    And,
    Or,
    Not,
    // Strings joined into one: each argument a String. An interpolated literal.
    Join,
    // `/` on two Integers, which truncates toward zero. Unless the divisor is a
    // nonzero literal, a zero divisor fails with the walker's message at
    // Intrinsic::overflowSite.
    Quot,
    // Equal as numbers, whatever their types: `1` and `1.0`. Eq and Neq ask for
    // the same value of the same type.
    SameNumber,
    OtherNumber,
    // `&&` and `||` on two Bools that are both there already, where And and Or
    // work the right one out only when the left does not decide. A guard is made
    // of these.
    Both,
    Either,
    // Type tests: what a value is, a Bool for any value whatever, true and false
    // each an Atom too. IsTuple holds for a record and for a variant with
    // fields as well.
    IsInteger,
    IsFloat,
    IsNumber,
    IsString,
    IsBool,
    IsAtom,
    IsList,
    IsMap,
    IsTuple,
    IsProcess,
    IsReference,
    IsFunction,
    // Whether the first operand is a function of as many arguments as the
    // second, an Integer literal, says.
    TakesArguments,
    // Whether the first operand is the record or variant with the tag the second
    // names, an Atom literal, and the size the third gives, an Integer literal
    // that counts the fields and the tag.
    IsTagged,
    // How many elements a tuple has; a record's or variant's tag is one.
    TupleSize,
};

// How many operands an op takes; none for Join, which takes any number.
inline auto operandCount(Op op) -> std::optional<std::size_t> {
    switch (op) {
        case Op::Neg:
        case Op::Not:
        case Op::IsInteger:
        case Op::IsFloat:
        case Op::IsNumber:
        case Op::IsString:
        case Op::IsBool:
        case Op::IsAtom:
        case Op::IsList:
        case Op::IsMap:
        case Op::IsTuple:
        case Op::IsProcess:
        case Op::IsReference:
        case Op::IsFunction:
        case Op::TupleSize: return 1;
        case Op::IsTagged: return 3;
        case Op::Join: return std::nullopt;
        default: return 2;
    }
}

// The ops that compute a number.
inline auto isArithmetic(Op op) -> bool {
    return op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::Div || op == Op::Mod ||
           op == Op::Pow || op == Op::Neg || op == Op::Quot;
}

// The comparisons among the ops: Eq, Neq, Lt, Gt, Lte, Gte.
inline auto isComparison(Op op) -> bool {
    return op == Op::Eq || op == Op::Neq || op == Op::Lt || op == Op::Gt || op == Op::Lte ||
           op == Op::Gte;
}

// The ops that ask what their first operand is: they take any value and
// never fail.
inline auto isTypeTest(Op op) -> bool {
    switch (op) {
        case Op::IsInteger:
        case Op::IsFloat:
        case Op::IsNumber:
        case Op::IsString:
        case Op::IsBool:
        case Op::IsAtom:
        case Op::IsList:
        case Op::IsMap:
        case Op::IsTuple:
        case Op::IsProcess:
        case Op::IsReference:
        case Op::IsFunction:
        case Op::TakesArguments:
        case Op::IsTagged: return true;
        default: return false;
    }
}

// Whether an op's result is always a Bool.
inline auto returnsBool(Op op) -> bool {
    return isComparison(op) || op == Op::SameNumber || op == Op::OtherNumber || op == Op::And ||
           op == Op::Or || op == Op::Both || op == Op::Either || op == Op::Not || isTypeTest(op);
}

// The name of a declared type, kept once however many values are of it: a Type
// is on nearly every node and name. Never given back, as there are few.
class TypeName {
public:
    TypeName() = default;
    TypeName(const std::string& text) {
        if (text.empty()) {
            return;
        }
        static std::mutex mutex;
        static std::unordered_set<std::string> names;
        const std::lock_guard lock(mutex);
        m_text = &*names.insert(text).first;
    }
    auto empty() const -> bool {
        return !m_text;
    }
    auto text() const -> std::string {
        return m_text ? *m_text : std::string{};
    }
    auto operator==(const TypeName&) const -> bool = default;

private:
    const std::string* m_text = nullptr;
};

// What a value is, as far as a backend may keep it in a form of its own: a
// Float as a machine's double, a record as an object of its class. Any is a
// value whose type is not known here, kept so that it says what it is itself.
// On BEAM every value does, and its emitter reads none of this.
struct Type {
    enum class Kind {
        Any,
        Integer,
        Float,
        Bool,
        String,
        Char,
        Atom,
        List,
        Map,
        // Of the type `name` declares, by its identity; what its own type
        // parameters are is not said.
        Record,
        Variant,
    };
    Kind kind = Kind::Any;
    TypeName name;

    auto known() const -> bool {
        return kind != Kind::Any;
    }
    auto operator==(const Type&) const -> bool = default;
};

// What the checker proved a value is, as far as the type tests tell
// values apart.
enum class ValueKind { Unknown, Integer, Float, Binary, Atom, Boolean, List, Map };

// What the checker proved the value a name is bound to is: its kind, else the
// record it is, its fields unknown (`recordSize` counts the tag). Nothing,
// for a value of any other type.
struct Proven {
    ValueKind kind = ValueKind::Unknown;
    std::string record;
    int recordSize = 0;
    // The same for a backend's use, and more often known: no pass decides
    // anything by it, so a type it alone has changes no code on BEAM.
    Type type = {};
};

// What the type test `test` gives for a value of `kind`: none where that
// depends on the value (IsBool of an Atom), or is not known.
inline auto typeTestResult(Op test, ValueKind kind) -> std::optional<bool> {
    if (kind == ValueKind::Unknown || !isTypeTest(test)) {
        return std::nullopt;
    }
    switch (test) {
        case Op::IsInteger: return kind == ValueKind::Integer;
        case Op::IsFloat: return kind == ValueKind::Float;
        case Op::IsNumber: return kind == ValueKind::Integer || kind == ValueKind::Float;
        case Op::IsString: return kind == ValueKind::Binary;
        case Op::IsAtom: return kind == ValueKind::Atom || kind == ValueKind::Boolean;
        case Op::IsBool:
            return kind == ValueKind::Atom ? std::nullopt
                                           : std::optional(kind == ValueKind::Boolean);
        case Op::IsList: return kind == ValueKind::List;
        case Op::IsMap: return kind == ValueKind::Map;
        default: return false; // a tuple, function, process or reference
    }
}

// The comparison that holds exactly where `op` does not. All values are
// ordered, so `not (A < B)` is `A >= B`. `op` is a comparison.
inline auto negated(Op op) -> Op {
    switch (op) {
        case Op::Eq: return Op::Neq;
        case Op::Neq: return Op::Eq;
        case Op::Lt: return Op::Gte;
        case Op::Gte: return Op::Lt;
        case Op::Gt: return Op::Lte;
        default: return Op::Gt; // Op::Lte
    }
}

// The comparison with its operands swapped: `A < B` is `B > A`. `op` is a
// comparison.
inline auto mirrored(Op op) -> Op {
    switch (op) {
        case Op::Lt: return Op::Gt;
        case Op::Gt: return Op::Lt;
        case Op::Lte: return Op::Gte;
        case Op::Gte: return Op::Lte;
        default: return op; // Eq, Neq
    }
}

// What the checker proved every operand of an op is. Unknown: nothing, or
// numbers of different types.
enum class Operands { Unknown, Integer, Float };

struct Intrinsic {
    Op op;
    std::vector<ExprPtr> args; // atomic
    // `+`, `-`, `*` on operands the checker proved numbers, not both Integers,
    // and `/` on two Floats: a Float result can overflow (or the divisor be
    // zero), which BEAM answers with a bare `badarith`. Set, the op is caught
    // there and fails with the walker's message at this site
    // (`file:line:col: `, kex_intrinsic_number:arith_failed). Empty for an op
    // that cannot fail that way.
    std::string overflowSite;
    // On BEAM an op on two Floats is emitted behind an `is_float` test on them,
    // so erlc computes it in float registers even where its own inference
    // cannot know (an exported function's arguments); anything else takes the
    // checked runtime operation.
    Operands operands = Operands::Unknown;
    // Arithmetic without the checks of Kex's operator: written in the runtime's
    // own code or as a program's `BEAM.erlang` call, or already tested. With
    // operands it does not take, it fails with the backend's own fault and no
    // message of Kex's.
    bool raw = false;
    // As Call::faultSite, for a raw op.
    std::string faultSite;
};

// ---- Calls ----------------------------------------------------------------
// A resolved call. `module` empty => a local function in this module
// (`apply 'name'/arity`). Non-empty => cross-module (`call 'module':'name'`),
// used for runtime/stdlib targets like kex_io:print_line.
struct Call {
    std::string module; // "" for local
    std::string name;
    int arity = 0;
    std::vector<ExprPtr> args; // atomic
    bool tail = false;         // eligible for TailCall (musttail-style)
    // `file:line:col` of the call the program wrote that this one is, when it
    // leads into library code: a fault from there that names no place is
    // given this one (kex_intrinsic_fun:locate). "" for none.
    std::string faultSite;
    // What the checker proved the first argument is: a receiver typed
    // `Server<X>`, or `n` of `"${n}"`, an Integer. The `simplify` pass
    // answers the receiver tests and type tests of an inlined copy with it.
    Proven receiver;
    // The callee's checked twin (FunDef::arithChecks), set by the
    // `hoist-arith-checks` pass: the call runs in one try, and a `badarith`
    // from it runs the twin with the same arguments, which fails with the
    // walker's message. Empty for a plain call.
    std::string checkedTwin;
};

// Apply a first-class function value (a Var holding a fun) to args.
struct CallIndirect {
    ExprPtr callee;            // atomic (Var)
    std::vector<ExprPtr> args; // atomic
    bool tail = false;
    // As Call::faultSite.
    std::string faultSite;
};

// ---- Binding / sequencing -------------------------------------------------
// let <name> = value in body   (body is the value of the whole Let)
struct Let {
    std::string name;
    ExprPtr value;
    ExprPtr body;
    // What the checker proved `value` is, where the value itself does not
    // show it (a block's parameter, once the block is written in place).
    Proven proven;
};

// A sequence of effectful expressions; the value is the last one. Lowering
// prefers Let (with fresh throwaway names) but Seq is kept for clarity where
// intermediate results are genuinely unused.
struct Seq {
    std::vector<ExprPtr> exprs;
};

// ---- Pattern matching -----------------------------------------------------
struct Pattern;
using PatternPtr = std::unique_ptr<Pattern>;

enum class PatKind { Lit, Var, Wild, Construct, Tuple, List };
struct Pattern {
    PatKind kind;
    // Lit
    LitKind litKind{};
    std::string litText;
    bool litBool = false;
    // Var
    std::string name;
    // Construct: tag + args ; Tuple/List: args
    std::string tag;
    std::vector<PatternPtr> args;
    // List: the `| rest` tail pattern, if any (else a proper list).
    PatternPtr rest;
    // Any kind: a variable bound to the whole matched value as well
    // (`This = {'B', N}` for a receiver matched as `@B(n)`). Empty for none.
    std::string alias;
    // List: takes a String (a UTF-8 binary) apart into its characters, as
    // the checker decided (hir::Program::destructuresString). The elements
    // bind Chars, the tail the rest of the String.
    bool ofString = false;
    // List: takes the storage of a Binary apart into its bytes, where the
    // `fuse-bytes` pass made a walk of their list one of the Binary. Never
    // serialized: only BEAM's emitter sees one.
    bool ofBytes = false;
    // What the checker proved the value matched is. Beside its `type`, only on
    // a Var.
    Proven proven;
};

struct MatchClause {
    std::vector<PatternPtr> patterns; // one per subject value (usually 1)
    std::optional<ExprPtr> guard;
    ExprPtr body;
};
// What the `guards` pass (passes/guards.cxx) makes of a match's `when` guards.
// BEAM guards cannot hold arbitrary calls, so a guard written in source
// becomes ordinary code.
enum class GuardExpansion {
    Native, // as lowered: lowering's own matches, `receive`
    Source, // a `match`: guards fail on anything but `true`; no clause
            // matching is the walker's "no matching clause" error
    Rescue, // rescue arms: only a literal `false` skips one, and an error
            // no arm takes is thrown again
};
struct Match {
    std::vector<ExprPtr> subjects; // usually 1; >1 for multi-value dispatch
    std::vector<MatchClause> clauses;
    GuardExpansion guards = GuardExpansion::Native;
    // Source: where the no-clause failure says it was (`file:line:col: `).
    std::string unmatchedAt;
};

// ---- Data -----------------------------------------------------------------
// Tagged tuple: {'Tag', args...}. Records and ADT variants share this.
struct Construct {
    std::string tag;
    std::vector<ExprPtr> args; // atomic
};
// Untagged tuple: {a, b, ...}.
struct MakeTuple {
    std::vector<ExprPtr> elements; // atomic
};
// List: [a, b | rest].  rest empty => proper list [a, b].
struct MakeList {
    std::vector<ExprPtr> elements; // atomic
    std::optional<ExprPtr> rest;   // atomic
};
// Read field at a fixed 1-based tuple position (resolved from the record type),
// or an element of a tuple.
struct FieldGet {
    ExprPtr record;        // atomic
    int position;          // from 1: a record's or variant's tag, a tuple's first element
    std::string fieldName; // for debugging/dump only
    Type type = {};        // the field's, where the record's declaration says it
};

// A value of the type `from` as one of the type `to`: widened where `to` is
// Any, narrowed where `from` is, which holds where a type test, a pattern or
// the checker has shown it. Only the backends beside BEAM have it, and only
// once every pass has run (src/backend/conversions.hxx): what a pass matches
// on is never behind one. For BEAM it is the value itself.
struct Convert {
    ExprPtr value;
    Type from;
    Type to;
};

// ---- Functions ------------------------------------------------------------
struct Lambda {
    std::vector<std::string> params;
    ExprPtr body;
    // A named local function rather than a block: its own return scope.
    bool ownReturnScope = false;
    // A block with no effect a fused loop could reorder (hir::Program::
    // pureBlock): the list passes may run it in another order.
    bool pure = false;
    // What the checker proved each parameter is, in order; empty when it
    // proved nothing.
    std::vector<Proven> proven;
};

// ---- Control --------------------------------------------------------------
// Early return. A later pass lowers this to throw/try-catch on BEAM.
struct Return {
    ExprPtr value;
};

// Throw a .try error for rescue to catch (distinct from Return).
struct TryThrow {
    ExprPtr error;
};

// trying do body rescue clauses end — catch TryThrow errors.
struct TryCatch {
    ExprPtr body;
    std::vector<MatchClause> clauses;
    // Catches only a `.try` failure (`throw {kex_try_error, E}`), the
    // function boundary `.try` returns through. Every other failure (`die`, a
    // runtime fault) passes on, as on the walker. A `rescue` catches all.
    bool tryOnly = false;
};

// A native selective `receive`. Plain receives match raw terms. Sender-binding
// receives match the conventional Erlang pair {SenderPid, Payload}.
struct ReceiveClause {
    PatternPtr pattern; // matched against the payload
    ExprPtr body;
    // A guard the VM can run: comparisons with names bound outside.
    std::optional<ExprPtr> guard = {};
};
struct Receive {
    std::vector<ReceiveClause> clauses;
    std::optional<std::string> senderVar;
    std::optional<ExprPtr> timeout; // `after <timeout> -> afterBody`
    std::optional<ExprPtr> afterBody;
};

// A local tail-recursive function (loops lower to this). `name(params) =
// funBody` is in scope for both funBody (recursion) and contBody (the entry
// call + continuation). Emits Core Erlang `letrec 'name'/N = fun(...) ->
// funBody in contBody`.
struct LetRec {
    std::string name;
    std::vector<std::string> params;
    ExprPtr funBody;
    ExprPtr contBody;
};

// ---- Expr variant ---------------------------------------------------------
struct Expr {
    std::variant<
        Lit,
        Var,
        Intrinsic,
        Call,
        CallIndirect,
        Let,
        Seq,
        Match,
        Construct,
        MakeTuple,
        MakeList,
        FieldGet,
        Convert,
        Lambda,
        Return,
        TryThrow,
        TryCatch,
        LetRec,
        Receive>
        node;
};

// The runtime call a value no pattern took ends in (`let (a, b) = x`, a
// match's fallback clause): it raises, and never answers a value.
inline constexpr const char* kMismatchModule = "kex_intrinsic_fun";
inline constexpr const char* kMismatchFunction = "patternMismatch";
inline auto isMismatch(const Expr& e) -> bool {
    const auto* call = std::get_if<Call>(&e.node);
    return call && call->module == kMismatchModule && call->name == kMismatchFunction;
}

// ---- Top level ------------------------------------------------------------
struct FunClause {
    std::vector<PatternPtr> params;
    std::optional<ExprPtr> guard;
    ExprPtr body;
    // What must hold beside `guard` for the clause to be chosen, and the VM's
    // own guards cannot ask (a parameter compared with a constant): the
    // `clause-tests` pass moves the choice into the function's body.
    std::optional<ExprPtr> test = {};
    // On a receiver dispatcher's clause: the per-type implementations
    // (`count/List`) a value of that type reaches through it, as the
    // dispatcher put its arms in order. They hold while nothing is merged
    // in ahead of this clause (emitCore checks).
    std::vector<std::string> routes;
    // What the body returns, as the checker typed it. What the clause takes is
    // on its patterns (Pattern::proven).
    Type result = {};
};
// How a function's Float ops that may overflow (Intrinsic::overflowSite)
// answer a `badarith`. PerRun: each run of them in a try of its own. Bare:
// none, the BIF alone; every call from elsewhere is in one try that runs the
// Checked twin again on a `badarith` (passes/hoist_arith_checks.hxx).
// Checked: every op the runtime operation, which fails with the walker's
// message.
enum class ArithChecks { PerRun, Bare, Checked };

struct FunDef {
    std::string name;
    int arity = 0;
    std::vector<FunClause> clauses;
    bool exported = true;
    // Traits of the hidden dictionary parameters this function takes, in the
    // order they were appended after the explicit ones. A call site that knows
    // the argument's concrete type builds those dictionaries itself; one that
    // does not (an un-inferred cross-file return, a `~Module.fn` capture)
    // cannot, and would emit a call at the SOURCE arity. Lowering therefore
    // also emits a wrapper at that arity which fills the dictionaries with the
    // provider's generic dispatcher — see makeDictionaryWrapper.
    std::vector<std::string> dictionaryTraits;
    // Whether a trailing capability-context parameter follows the trait
    // dictionaries. The dictionary wrapper has to know: it derives its own
    // parameter count from `arity` minus the dictionaries, and would
    // otherwise swallow the context slot and pass the dictionary in its
    // place (kexhq/kex#181).
    bool hasCapabilityContext = false;
    // True for a plain top-level (or module-scoped) free function — never a
    // `make` block function, dispatcher, or other receiver-shaped definition.
    // The final duplicate-function merge pass (same name + arity) needs this:
    // merging/concatenating clauses is only ever correct when every
    // definition being combined is a receiver function (the SAME conceptual
    // function reappearing across make blocks or traits for different types).
    // A free function sharing a bare name + arity with anything else is
    // always an accidental collision, never a legitimate overload, and must
    // be reported rather than silently merged or dropped (kexhq/kex#250).
    bool isFreeFunction = false;
    // The `module X do ... end` path this definition was lowered from, when
    // known (empty for a top-level, non-module-nested definition). Lets
    // `lowerModules`'s bare-name redistribution notice when it is about to
    // misfile a definition into some OTHER module's bucket: two DIFFERENT
    // modules can each independently register the bare name "close"/"closed?"
    // for a type they own, and only ONE registration can win the shared
    // `definitions` map — without this, the LOSING module's own definition
    // still got redirected to the WINNER's bucket by bare name alone, landing
    // two unrelated definitions in one Core Erlang module and crashing
    // `erlc` (kexhq/kex#360). A mismatch here means "route to MY OWN module
    // under my own bare name instead," not "these are the same function."
    std::string declaringModule;
    // True for the shared, cross-owner dispatcher `makeDispatcher` (or its
    // native-ADT-merge equivalent) builds for a function name multiple
    // unrelated types answer. It has no `declaringModule` of its own — it is
    // the runtime fallback for a call whose receiver's exact type isn't
    // known statically, not any one owner's implementation — so it usually
    // rides along peacefully in whichever bucket its bare name resolves to.
    // The one case that needs this flag: that bucket ALSO turns out to hold
    // an unrelated free function under the same bare name (kexhq/kex#360,
    // e.g. `Net.Socket.TCP`'s own `close`). `mergeDuplicateFunctions` uses it
    // to know which side of that collision to eject to the entry module
    // instead of throwing — see its own doc comment.
    bool isCollisionDispatcher = false;
    // Set on the reader `makeAccessors` emits for a record field. It is
    // routed by its bare name like a dispatcher, and so can land beside a
    // module's own free function of that name: a record with a `caption`
    // field anywhere in the program, and a `caption(kind)` in some module
    // (kexhq/kex#448). `mergeDuplicateFunctions` ejects it the same way.
    bool isFieldAccessor = false;
    // A field accessor serving only records declared in other units that this
    // one has no `make` functions for (set in unit builds alone). Their own
    // units keep the accessor; this copy is dropped unless this unit calls it
    // (lowerModules). Not serialized: it lives only while a unit is lowered.
    bool externalOnlyAccessor = false;
    // A copy specialize-blocks made with a pure block in place, of a callee that
    // calls nothing but itself and Erlang's BIFs: no effect a fused loop
    // could reorder (passes/fuse). A block that reassigns variables of its
    // statement counts: that state is the statement's alone. Never
    // serialized: copies are made per module.
    bool pureCopy = false;
    // Set by the `hoist-arith-checks` pass; never serialized.
    ArithChecks arithChecks = ArithChecks::PerRun;
};

// How the values of a record or of one constructor are written out. A backend
// that takes the whole program gives its runtime these; BEAM's asks each
// module's `__kex_registry` instead.
struct ValueShape {
    // What such a value carries, and how many fields.
    std::string tag;
    int arity = 0;
    // The type it is of and what it is written with, as they are shown:
    // `Light` and `On`, whatever module declares them. Of a type that says nothing
    // of its values (`type Process<A>`), which only the runtime makes, `shown` is
    // empty.
    std::string type;
    std::string shown;
    // The type's name with its module's, as the names of its functions have it.
    std::string owner;
    // A record's, in order; a constructor's have no names.
    std::optional<std::vector<std::string>> fields;
    // A function of the type's own, and the modules it may be in.
    struct Function {
        std::string name;
        std::vector<std::string> modules;
    };
    // By the name they are written with.
    std::map<std::string, Function> functions;
    // The declared types of its fields, a constructor's too.
    std::vector<semantic::StructuredType> types;
    // Which of a record's have a default. `defaultsModule` has the function that
    // gives it (names::kRecordDefaultFunction).
    std::vector<bool> defaulted;
    std::string defaultsModule;
};

// A type as the `Type { name, args }` record it stands for.
auto typeLiteral(const semantic::StructuredType& type) -> ExprPtr;

struct Module {
    std::string name; // erlang module name, e.g. "kex_simple_fact"
    std::vector<FunDef> functions;
    // Of the types this module declares.
    std::vector<ValueShape> shapes;
    int mainArity = 0; // 0 = none / main/0, 1 = main/1
    bool hasMain = false;
    // ADT type → variant tag names (e.g. Optional → {"Just","none"}),
    // populated during lowering and needed by subsequent user-program
    // lowerings so they can validate Construct tags against prelude types.
    std::unordered_map<std::string, std::vector<std::string>> typeVariantTags;
    // `serving` slots by the BEAM module that implements them, then by state
    // type name. Each module publishes its own entry as the
    // `kex_serving_slots` attribute, which the serving runtime reads from
    // the CURRENT loaded version — a slot added by a hot reload is callable
    // on a server that was started before it existed.
    std::map<std::string, std::map<std::string, std::vector<std::string>>> servingSlots;
    // Serving types, by implementing module, whose block declares an
    // `upgrade` function (the `kex_serving_upgrade` attribute).
    std::map<std::string, std::set<std::string>> servingUpgrades;
    // Serving types, by implementing module, and the `starting` and `stopping`
    // hooks their block declares (the `kex_serving_hooks` attribute).
    std::map<std::string, std::map<std::string, std::set<std::string>>> servingHooks;
};

// Small constructor helpers (keep lowering code readable).
inline auto lit(LitKind k, std::string text) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = Lit{k, std::move(text), false};
    return e;
}
// `()`, what a statement without a value answers.
inline constexpr const char* litUnitName = "Kex.Unit";
inline auto litUnit() -> ExprPtr {
    return lit(LitKind::Atom, litUnitName);
}
inline auto litBool(bool b) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = Lit{LitKind::Bool, b ? "true" : "false", b};
    return e;
}
// The field of `record` at `position` (FieldGet).
inline auto fieldGet(ExprPtr record, int position) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = FieldGet{std::move(record), position, {}};
    return e;
}

inline auto var(std::string name) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = Var{std::move(name)};
    return e;
}
// A pattern matching one atom.
inline auto atomPattern(std::string atom) -> PatternPtr {
    auto p = std::make_unique<Pattern>();
    p->kind = PatKind::Lit;
    p->litKind = LitKind::Atom;
    p->litText = std::move(atom);
    return p;
}
// A pattern matching a constructor's values, whatever its `fields` hold.
inline auto constructorPattern(std::string tag, int fields) -> PatternPtr {
    auto p = std::make_unique<Pattern>();
    p->kind = PatKind::Construct;
    p->tag = std::move(tag);
    for (int i = 0; i < fields; i++) {
        auto wild = std::make_unique<Pattern>();
        wild->kind = PatKind::Wild;
        p->args.push_back(std::move(wild));
    }
    return p;
}
// What a caller passes for an argument it leaves out (names::kDefaultArgument).
inline auto defaultArgument() -> ExprPtr {
    return lit(LitKind::Atom, kex::names::kDefaultArgument);
}

} // namespace kex::ir
