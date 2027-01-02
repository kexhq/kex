// Expression lowering functions of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "primitives.hxx"
#include "clone.hxx"
#include "../common/stack_guard.hxx"
#include "../common/well_known.hxx"
#include "../common/name_case.hxx"
#include "../common/named_arguments.hxx"
#include "../common/signature_params.hxx"
#include "../common/utf8.hxx"
#include "../common/mangle.hxx"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_map>

#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#endif
#include <typeinfo>

namespace kex::ir {

namespace {

// The largest integer BEAM keeps unboxed on a 64-bit machine (2^59 - 1):
// one inside it converts to a Float, and the JIT compares it inline.
constexpr std::int64_t kSmallIntegerLimit = (std::int64_t{1} << 59) - 1;

// Whether a map stores `key` as it is written: kex_intrinsic_map's
// is_canonical, of a key made of literals. `values` are what its variables
// are bound to. A whole Float is `==` to an Integer, and a measure to one of
// another unit.
auto isCanonicalKey(const Expr& key, const std::unordered_map<std::string, const Expr*>& values)
    -> bool {
    const auto all = [&](const std::vector<ExprPtr>& parts) {
        return std::ranges::all_of(
            parts, [&](const ExprPtr& part) { return isCanonicalKey(*part, values); });
    };
    if (const auto* literal = std::get_if<Lit>(&key.node)) {
        if (literal->kind != LitKind::Float) {
            return true;
        }
        const double number = std::strtod(literal->text.c_str(), nullptr);
        return std::trunc(number) != number;
    }
    if (const auto* variable = std::get_if<Var>(&key.node)) {
        const auto bound = values.find(variable->name);
        return bound != values.end() && isCanonicalKey(*bound->second, values);
    }
    if (const auto* tuple = std::get_if<MakeTuple>(&key.node)) {
        return all(tuple->elements);
    }
    if (const auto* list = std::get_if<MakeList>(&key.node)) {
        return !list->rest && all(list->elements);
    }
    if (const auto* value = std::get_if<Construct>(&key.node)) {
        return value->tag != names::kMeasureRecord && all(value->args);
    }
    return false;
}

} // namespace

auto astNodeName(const std::type_info& type) -> std::string {
    std::string name = type.name();
#if __has_include(<cxxabi.h>)
    int status = 0;
    if (char* readable = abi::__cxa_demangle(type.name(), nullptr, nullptr, &status)) {
        if (status == 0) {
            name = readable;
        }
        std::free(readable); // NOLINT(cppcoreguidelines-no-malloc)
    }
#endif
    if (const auto colons = name.rfind("::"); colons != std::string::npos) {
        name.erase(0, colons + 2);
    }
    return name;
}

auto Lowering::lower(const ast::ExprPtr& e) -> ExprPtr {
    // Past what the stack holds (src/common/stack_guard.hxx): refused, located
    // by the handler below.
    if (kex::stack::nearEnd()) {
        throw LowerError(diag::Code::NestedTooDeepToCompile);
    }
    try {
        // A plain `T` passed for a defaulted `T?` parameter is its `Just`
        // (kexhq/kex#446), as the walker passes it.
        if (e && hir->passedAsJust(*e)) {
            std::vector<ExprPtr> args;
            args.push_back(lowerNode(e));
            auto wrapped = std::make_unique<Expr>();
            wrapped->node = Construct{"Just", std::move(args)};
            return wrapped;
        }
        return lowerNode(e);
    } catch (LowerError& error) {
        // The innermost expression is where it went wrong: the first one to
        // see the error with no location gives it its own.
        if (error.location.line == 0 && e) {
            error.location = e->location;
        }
        throw;
    }
}

auto Lowering::lowerNode(const ast::ExprPtr& e) -> ExprPtr {
    if (!e) {
        return litBool(false);
    }
    if (auto found = loweredReceivers.find(e.get()); found != loweredReceivers.end()) {
        return var(found->second);
    }
    // A type named as a value (`String`, `App.Models.User`) is its `Type`
    // record, as the checker typed it: what a type-name parameter matches.
    if (auto value = hir->typeValueOf(*e)) {
        return typeLiteral(*value);
    }
    auto prevLoc = currentLoc;
    currentLoc = &e->location;
    auto r = std::visit(
        [&](const auto& n) -> ExprPtr {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, ast::IntLiteral>) {
                // An integer literal a Float takes is a float (decision 2).
                if (hir->literalIsFloat(*e)) {
                    return lit(LitKind::Float, n.value + ".0");
                }
                return lit(LitKind::Int, n.value);
            } else if constexpr (std::is_same_v<T, ast::FloatLiteral>) {
                return lit(LitKind::Float, n.value);
            } else if constexpr (std::is_same_v<T, ast::StringLiteral>) {
                // The parser splits every interpolating literal, so a
                // parts-less one is plain text (including a `compiled`-reified
                // string, which is marked non-interpolating precisely so its
                // `${...}` is NOT re-expanded).
                if (!n.parts.empty()) {
                    return lowerParsedInterpolatedString(n.parts, n.values);
                }
                return lit(LitKind::String, n.value);
            } else if constexpr (std::is_same_v<T, ast::BoolLiteral>) {
                return litBool(n.value);
            } else if constexpr (std::is_same_v<T, ast::CharLiteral>) {
                return lit(LitKind::Char, utf8::encode(n.value));
            } else if constexpr (std::is_same_v<T, ast::AtomLiteral>) {
                return lit(LitKind::Atom, n.name);
            } else if constexpr (std::is_same_v<T, ast::Identifier>) {
                // A bare reference to a top-level `let` constant (not shadowed
                // by a local) is a call to its 0-arity function. A MODULE's own
                // constant counts: `let EARLIEST_YEAR = 1450` inside `module
                // Draft` is `Draft.EARLIEST_YEAR/0`, and a sibling function
                // referring to it unqualified must reach that, not the
                // constructor fallback below (rodolfo docs/kex-issues.md #14,
                // kexhq/kex#282).
                //
                // A function whose parameters all have defaults, named bare, is
                // called with them: the `name()` the checker decided for it
                // (kexhq/kex#1164). So is a local function with no parameters
                // (kexhq/kex#1192), which is why this comes before the locals.
                if (const auto* decided = hir->defaultedCallOf(*e)) {
                    return lowerFunctionCall(*decided, std::get<ast::FunctionCall>(decided->kind));
                }
                if (!subst.count(n.name)) {
                    // The constant the checker resolved the name to comes
                    // first: `step` in `module Grid` is Grid's own, not a
                    // top-level `step` (kexhq/kex#1468).
                    if (auto symbol = constantSymbolOf(*e); !symbol.empty()) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = localCall(symbol, {});
                        return ex;
                    }
                    if (topLevelConstants.count(n.name) || zeroArgFns.count(n.name)) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = prefixCall(n.name, {});
                        return ex;
                    }
                    // A bare reference inside a `make` block to one of its
                    // type's own parameterless functions, as the checker
                    // decided it (TypeChecker::ownFunctionOnThis): `seed` means
                    // `this.seed` exactly as `decorate(x)` means
                    // `this.decorate(x)`. A local binding of the same name wins
                    // (the guard above) (kexhq/kex#292).
                    if (hir->targetOf(*e).onThis && subst.count("this")) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = localCall(n.name, one(var(currentName("this"))));
                        return ex;
                    }
                    // An IMPORTED module constant under its bare name: `using
                    // Limits, only: [LIMIT]` then a bare `LIMIT` is a call to
                    // the constant, not a constructor (kexhq/kex#282). The
                    // currently-lowered function is excluded — a module
                    // pre-imports its OWN members too, so `let Monday = Monday`
                    // would otherwise read its own constant and recurse
                    // forever (spec/module_self_alias.kex).
                    if (const auto constant = moduleFunctions.find(hir->referencedConstantOf(*e));
                        constant != moduleFunctions.end() &&
                        constant->second != currentFunctionSymbol &&
                        emittedModuleZeroArg.count(constant->second)) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = localCall(constant->second, {});
                        return ex;
                    }
                    if (auto constant = externalConstant(*e, n.name)) {
                        return constant;
                    }
                }
                // Uppercase bare name not a known constant → nullary ADT
                // constructor (matching the UpperIdentifier path). Without
                // this, uppercase names in expression context become unbound
                // variables in Core Erlang and erlc rejects them.
                if (!n.name.empty() && kex::startsUppercase(n.name)) {
                    auto ex = std::make_unique<Expr>();
                    ex->node = Construct{n.name, {}};
                    return ex;
                }
                if (auto it = subst.find(n.name); it != subst.end()) {
                    return var(it->second);
                }
                // A bare reference to a known function used as a VALUE, not a
                // call (`check(addPair)`, no `~`) — there is no Core Erlang
                // variable bound for a top-level function, only a callable
                // symbol reachable via `apply`/`fun`. Eta-expand into an
                // actual fun value the same way `~name`'s bare-capture
                // partial-application branch (lowerCurry) already does for
                // the `~` spelling. Without this, `var(n.name)` emitted a
                // reference to a Core Erlang variable that was never bound in
                // this scope and erlc rejected it (kexhq/kex#350).
                if (auto pit = fnParamNames.find(n.name);
                    knownFns.count(n.name) && pit != fnParamNames.end()) {
                    Lambda lam;
                    std::vector<ExprPtr> args;
                    for (size_t i = 0; i < pit->second.size(); i++) {
                        std::string p = fresh("P");
                        lam.params.push_back(p);
                        args.push_back(var(p));
                    }
                    lam.body = std::make_unique<Expr>();
                    lam.body->node = prefixCall(n.name, std::move(args));
                    auto ex = std::make_unique<Expr>();
                    ex->node = std::move(lam);
                    return ex;
                }
                if (knownFns.count(n.name)) {
                    return var(n.name);
                }
                if (auto symbol = constantSymbolOf(*e); !symbol.empty()) {
                    auto ex = std::make_unique<Expr>();
                    ex->node = localCall(symbol, {});
                    return ex;
                }
                // Genuinely unbound: every binding site registers itself in
                // `subst`, so absence means the walker would raise at runtime —
                // emit the same error so `it`-caught failures match exactly.
                return runtimeError("undefined variable: " + n.name);
            } else if constexpr (std::is_same_v<T, ast::ThisExpr>) {
                return var(currentName("this"));
            } else if constexpr (std::is_same_v<T, ast::UpperIdentifier>) {
                // A type variable this function was passed (`A` in `A.identity`).
                if (const auto passed = typeParameterVars.find(n.name);
                    passed != typeParameterVars.end()) {
                    return var(passed->second);
                }
                // An all-caps top-level constant (e.g. DEFAULT_LEVEL, defined
                // via `let NAME = value` → a 0-arity function) is a call, not a
                // nullary ADT constructor. A MODULE's own constant is the same
                // thing one scope in: without this, `"${EARLIEST_YEAR}"` inside
                // `module Draft` became the atom 'EARLIEST_YEAR' and died with
                // `Undefined function: EARLIEST_YEAR.showValue`, while the
                // walker read the binding (rodolfo docs/kex-issues.md #14,
                // kexhq/kex#282).
                // A local binding — a `let UPPER` constant — shadows any
                // same-named constructor or top-level constant, as on the
                // walker (kexhq/kex#603). Without this the reference below
                // decayed into the atom 'Name'.
                if (subst.count(n.name)) {
                    return var(currentName(n.name));
                } else {
                    // The constant the checker resolved the name to comes
                    // first: `STEP` in `module Grid` is Grid's own, not a
                    // top-level `STEP` (kexhq/kex#1468).
                    if (auto symbol = constantSymbolOf(*e); !symbol.empty()) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = localCall(symbol, {});
                        return ex;
                    }
                    if (topLevelConstants.count(n.name) || zeroArgFns.count(n.name)) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = localCall(n.name, {});
                        return ex;
                    }
                    // An IMPORTED module constant under its bare name: `using
                    // Limits, only: [LIMIT]` then a bare `LIMIT` is a call to
                    // the constant, not a nullary ADT constructor — the
                    // qualified spelling `Limits.LIMIT` always worked, and the
                    // checker accepts the bare one, so both backends have to
                    // agree with them (kexhq/kex#282). The currently-lowered
                    // function is excluded: a module pre-imports its own
                    // members, and `let Monday = Monday`'s right-hand side is
                    // the outer variant, never the constant being defined
                    // (spec/module_self_alias.kex).
                    if (const auto constant = moduleFunctions.find(hir->referencedConstantOf(*e));
                        constant != moduleFunctions.end() &&
                        constant->second != currentFunctionSymbol &&
                        emittedModuleZeroArg.count(constant->second)) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = localCall(constant->second, {});
                        return ex;
                    }
                    if (auto constant = externalConstant(*e, n.name)) {
                        return constant;
                    }
                }
                // Bare capitalized name = nullary ADT constructor / None-like
                // tag → the atom 'Name' (e.g. JsonNull, Less).
                auto ex = std::make_unique<Expr>();
                if (const auto tag = constructorTag(*e, n.name); tag != n.name) {
                    ex->node = Construct{tag, {}};
                    return ex;
                }
                // A record named as a value (`first(as: Session)`) is its
                // record's own tag. The bare 'Session' was looked up by short
                // name at run time, which a same-named record elsewhere in
                // the program (Net.HTTP.WebSocket's) made ambiguous:
                // "Not a record type: Atom" (kexhq/kex#539).
                // Never ahead of a constructor this unit declares: `Name` in
                // `module People` is its `Detail.Name`, whatever record
                // `Directory.Name` the bare spelling also resolves to.
                // The record the checker resolved the name to: a type named as a
                // value, or as the receiver of its own `make` function
                // (`Box.named(label)`).
                const auto value = hir->typeValueOf(*e);
                // (Only a type this name spells: a constant `ORIGIN : Point` is not.)
                auto receiverType = hir->recordOf(*e);
                if (!receiverType.ends_with("." + n.name)) {
                    receiverType.clear();
                }
                if (const auto record = value ? value->name : receiverType;
                    record != n.name && records.count(record) && !variantTagSet.count(n.name)) {
                    ex->node = Construct{record, {}};
                    return ex;
                }
                ex->node = Construct{n.name, {}};
                return ex;
            } else if constexpr (std::is_same_v<T, ast::RecordConstruction>) {
                return lowerRecordConstruction(*e, n);
            } else if constexpr (std::is_same_v<T, ast::BinaryOp>) {
                // && / || MUST short-circuit: the right operand is evaluated
                // lazily, so it cannot be ANF-atomized (that would force it).
                // Lower to a boolean Match instead, matching the tree-walker
                // (spec/mutual_recursion.kex relies on `n == 0 || isOdd(n-1)`
                // never recursing once n == 0).
                //
                // A make block may overload them (kexhq/kex#507): an overload
                // builds a value from both sides, so it evaluates the right
                // one. It is taken only for a left value of a type declaring
                // it; any other left value keeps the short-circuit.
                //
                // What the operator is, the checker decided (decideOperators):
                // the left type's own overload, dispatch on a value whose type is
                // known only when it runs, or the built-in operator.
                // A plain number lifted into a `Numeric` type (`2 - z`, kexhq/kex#894):
                // the operands taken left first, then what the checker decided the
                // operator stands for, `__liftRight.fromNumber(__liftLeft) - __liftRight`.
                const auto* lifted = hir->liftedOperatorOf(*e);
                const bool ownOperator =
                    lifted && hir->targetOf(std::get<ast::BinaryOp>((*lifted)->kind)).kind ==
                                  hir::TargetKind::Operator;
                // A comparison of two values of the type is seldom an operator of
                // its own: `<` comes from `compare`, `==` is built in.
                const bool compares = n.op == TokenType::EqEq || n.op == TokenType::NotEq ||
                                      n.op == TokenType::LessThan ||
                                      n.op == TokenType::GreaterThan || n.op == TokenType::LessEq ||
                                      n.op == TokenType::GreaterEq;
                if (!ownOperator && !compares) {
                    lifted = nullptr;
                }
                if (lifted) {
                    std::vector<Binding> binds;
                    const auto left = fresh("Lift");
                    binds.push_back({left, lower(n.left)});
                    const auto right = fresh("Lift");
                    binds.push_back({right, lower(n.right)});
                    auto saved = subst;
                    subst["__liftLeft"] = left;
                    subst["__liftRight"] = right;
                    // Two values of the type: its own operator, as decided.
                    const auto& applied = std::get<ast::BinaryOp>((*lifted)->kind);
                    auto body = ownOperator ? lowerDecidedOperator(applied, hir->targetOf(applied))
                                            : lower(*lifted);
                    subst = std::move(saved);
                    return wrapLets(binds, std::move(body));
                }
                const auto& decision = hir->targetOf(n);
                if (decision.kind == hir::TargetKind::Operator) {
                    return lowerDecidedOperator(n, decision);
                }
                const bool dispatches = decision.kind == hir::TargetKind::Dispatch;
                if (n.op == TokenType::AmpAmp || n.op == TokenType::PipePipe) {
                    const bool isAnd = n.op == TokenType::AmpAmp;
                    const std::string sym = isAnd ? "&&" : "||";
                    if (!dispatches || !overloadedOps.count(sym)) {
                        // The left first: an assignment in it switches the
                        // variable the right reads. As two arguments of one
                        // call, the order was the C++ compiler's, and GCC
                        // lowered the right first.
                        auto left = lower(n.left);
                        auto right = lower(n.right);
                        return isAnd ? matchBool(std::move(left), std::move(right), litBool(false))
                                     : matchBool(std::move(left), litBool(true), std::move(right));
                    }
                    std::vector<Binding> binds;
                    auto l = atomize(n.left, binds);
                    auto lRef = snap(l);
                    auto shortCircuit = isAnd
                                            ? matchBool(lRef.get(), lower(n.right), litBool(false))
                                            : matchBool(lRef.get(), litBool(true), lower(n.right));
                    ExprPtr ownerGuard;
                    if (auto owners = makeFunctionOwners.find(sym);
                        owners != makeFunctionOwners.end()) {
                        for (const auto& owner : owners->second) {
                            auto next = typeGuard(owner, lRef.get());
                            ownerGuard =
                                ownerGuard
                                    ? intrin(
                                          Op::Either, two(std::move(ownerGuard), std::move(next)))
                                    : std::move(next);
                        }
                    }
                    if (!ownerGuard) {
                        return wrapLets(binds, std::move(shortCircuit));
                    }
                    std::string userModule;
                    std::string userFunction = sym;
                    if (!knownFns.count(sym) && externalModules) {
                        if (auto it = externalModules->receiverFunctions.find(sym);
                            it != externalModules->receiverFunctions.end()) {
                            for (const auto& candidate : it->second) {
                                if (candidate.beamArity == 2) {
                                    userModule = candidate.moduleAtom;
                                    userFunction = candidate.beamFunction;
                                    break;
                                }
                            }
                        }
                    }
                    const auto right = fresh("R");
                    auto userCall = std::make_unique<Expr>();
                    userCall->node = Call{
                        std::move(userModule), std::move(userFunction), 2,
                        two(lRef.get(), var(right)), false};
                    return wrapLets(
                        binds, matchBool(
                                   std::move(ownerGuard),
                                   makeLet(right, lower(n.right), std::move(userCall)),
                                   std::move(shortCircuit)));
                }
                // Division by literal zero → compile-time error with location,
                // matching the walker's runtime error format.
                if (n.op == TokenType::Slash && n.right) {
                    if (auto* il = std::get_if<ast::IntLiteral>(&n.right->kind)) {
                        if (il->value == "0") {
                            const auto loc = faultPrefix();
                            return callE(
                                primitives::kModule, primitives::kFail, 1,
                                one(lit(LitKind::String, loc + "runtime error: division by zero")));
                        }
                    }
                }
                std::vector<Binding> binds;
                auto l = atomize(n.left, binds);
                auto r = atomize(n.right, binds);
                // Operator overloading: if this operator is defined by a make
                // block, dispatch on the LHS at runtime — a tuple (record)
                // uses the user's `'op'/2`, anything else the builtin op
                // (spec/operator_overloading.kex).
                std::string sym = opSymbol(n.op);
                // User == / != (outside guards, which only allow BIFs) go
                // through the runtime eq, which promotes numbers and compares
                // quantities (kex_intrinsic_number:eq).
                // What the checker knows the operands are (decideOperators).
                using semantic::BuiltinOperands;
                const auto operands = decision.operands;
                const bool integers = operands == BuiltinOperands::Integer;
                const auto proven = integers                             ? Operands::Integer
                                    : operands == BuiltinOperands::Float ? Operands::Float
                                                                         : Operands::Unknown;
                auto builtinOp = [&](ExprPtr a, ExprPtr b) -> ExprPtr {
                    Op op = opOf(n.op);
                    if (op == Op::Eq || op == Op::Neq) {
                        // Two Integers, Strings or Chars, or two values of a
                        // type holding no number compared by value
                        // (BuiltinOperands::Exact): Kex `==` is exact
                        // identity there (no Int/Float widening), so the raw
                        // BIF answers it and the kex_intrinsic_number:eq/neq
                        // call is skipped on the hot path.
                        if (integers || operands == BuiltinOperands::String ||
                            operands == BuiltinOperands::Char ||
                            operands == BuiltinOperands::Exact) {
                            return intrin(op, two(std::move(a), std::move(b)), proven);
                        }
                        return callE(
                            "kex_intrinsic_number", op == Op::Eq ? "eq" : "neq", 2,
                            two(std::move(a), std::move(b)));
                    }
                    // `<`/`>`/`<=`/`>=` are Erlang's TOTAL term order on BEAM
                    // but a typed comparison in the walker, which raises
                    // "Cannot compare String and Int" where BEAM quietly
                    // answered `false` — and the checker accepts `"x" < 1`,
                    // so the divergence reaches checked programs.
                    //
                    // Route through the runtime check only when the operands
                    // are not known to be the same comparable kind; a numeric
                    // or string comparison (the hot path) keeps the raw BIF.
                    // `-` and `*` are raw Erlang ops, which answer
                    // `badarith` for a float overflow and for a non-number
                    // operand alike — where the walker says "Float
                    // multiplication: result overflowed (Infinity)" or
                    // "Cannot multiply Int and String". Provably-integer
                    // operands keep the BIF (integer arithmetic cannot
                    // overflow on BEAM); anything else takes the checked
                    // runtime path, which reports what the walker reports.
                    //
                    // Operands proven numbers but not both Integers (a Float,
                    // a sized integer, a mix): `+`, `-` and `*` are the BIF
                    // too, caught where it stands for a Float overflow
                    // (Intrinsic::overflowSite), with no call on the way.
                    // `^` keeps its call: integer `^` stays exact. `/` on
                    // other Numbers keeps it too, since a sized integer is a
                    // Number that is not an Integer. Between two Floats, or a
                    // Float and an Integer, `/` is float division, so it is
                    // the BIF as well; two Floats are marked
                    // (Operands::Float) to be tested as such.
                    const bool floats = operands == BuiltinOperands::Float;
                    const bool mixed = operands == BuiltinOperands::FloatAndInteger;
                    // A Float over an Integer divisor that is not 0 cannot
                    // fail: the quotient is no larger than the Float. Tested
                    // so, it is the bare BIF, with no try: one around a small
                    // function's body (`entry` in spectral-norm, called 40
                    // million times) gave it a stack frame on every call.
                    // Either operand may be the Integer, so the test is on
                    // the divisor's value. It is a guard, and its bounds are
                    // small integers, which the JIT compares inline: as a
                    // test in the body, or against the bound where an
                    // Integer stops converting to a Float (2^1024), it cost
                    // more than the try. A divisor the test refuses (the
                    // Float, 0, a larger Integer) divides as before.
                    if (mixed && op == Op::Div) {
                        const auto test = [&](Op compared, ExprPtr right) {
                            return intrin(compared, two(clone(b, "divisor"), std::move(right)));
                        };
                        const auto both = [&](ExprPtr x, ExprPtr y) {
                            return intrin(Op::Both, two(std::move(x), std::move(y)));
                        };
                        const auto anything = [] {
                            auto any = std::make_unique<Pattern>();
                            any->kind = PatKind::Wild;
                            return any;
                        };
                        MatchClause safe;
                        safe.patterns.push_back(anything());
                        safe.guard = both(
                            both(
                                intrin(Op::IsInteger, one(clone(b, "divisor"))),
                                test(Op::Neq, litInt(0))),
                            both(
                                test(Op::Lt, litInt(kSmallIntegerLimit)),
                                test(Op::Gt, litInt(-kSmallIntegerLimit))));
                        Intrinsic quotient{op, two(clone(a, "dividend"), clone(b, "divisor"))};
                        quotient.raw = true;
                        safe.body = std::make_unique<Expr>();
                        safe.body->node = std::move(quotient);
                        MatchClause other;
                        other.patterns.push_back(anything());
                        other.body = std::make_unique<Expr>();
                        other.body->node =
                            Intrinsic{op, two(std::move(a), clone(b, "divisor")), faultPrefix()};
                        Match divided;
                        divided.subjects.push_back(std::move(b));
                        divided.clauses.push_back(std::move(safe));
                        divided.clauses.push_back(std::move(other));
                        auto ex = std::make_unique<Expr>();
                        ex->node = std::move(divided);
                        return ex;
                    }
                    if ((floats || mixed || operands == BuiltinOperands::Number) &&
                        (op == Op::Add || op == Op::Sub || op == Op::Mul ||
                         ((floats || mixed) && op == Op::Div))) {
                        auto ex = std::make_unique<Expr>();
                        ex->node =
                            Intrinsic{op, two(std::move(a), std::move(b)), faultPrefix(), proven};
                        return ex;
                    }
                    // Integer `/` is `div` (Op::Quot), keeping the location
                    // for a zero divisor, which says where as the walker does
                    // (#704).
                    if (integers && op == Op::Div) {
                        auto ex = std::make_unique<Expr>();
                        ex->node = Intrinsic{
                            Op::Quot, two(std::move(a), std::move(b)), faultPrefix(), proven};
                        return ex;
                    }
                    const bool arithmetic =
                        op == Op::Sub || op == Op::Mul || op == Op::Div || op == Op::Pow;
                    // Integer `/` is a call either way, so it takes the
                    // location too: a zero divisor says where, as it does on
                    // the walker and for a Float (#704).
                    if (arithmetic && (!integers || op == Op::Div)) {
                        const auto loc = faultPrefix();
                        std::vector<ExprPtr> args;
                        args.push_back(std::move(a));
                        args.push_back(std::move(b));
                        args.push_back(lit(LitKind::String, loc));
                        return callE(
                            "kex_intrinsic_number",
                            op == Op::Sub   ? "sub"
                            : op == Op::Mul ? "mul"
                            : op == Op::Div ? "divide"
                                            : "pow",
                            3, std::move(args));
                    }
                    if (isOrderingOp(op)) {
                        if (operands == BuiltinOperands::Checked) {
                            const auto loc = faultPrefix();
                            std::vector<ExprPtr> args;
                            args.push_back(std::move(a));
                            args.push_back(std::move(b));
                            args.push_back(lit(LitKind::String, loc));
                            return callE(
                                "kex_intrinsic_number", orderingFunction(op), 3, std::move(args));
                        }
                    }
                    // `+` is polymorphic (numeric add / string concat) at
                    // runtime; only addition of proven numbers takes the BIF
                    // (above).
                    if (op == Op::Add && !integers) {
                        return callE(
                            "kex_intrinsic_number", "add", 2, two(std::move(a), std::move(b)));
                    }
                    // `%` by zero is the walker's "modulo by zero" at this
                    // location, not a bare `badarith` (#704). A literal
                    // divisor other than 0 needs no test.
                    if (op == Op::Mod) {
                        const auto* divisor = std::get_if<Lit>(&b->node);
                        if (!divisor || divisor->kind != LitKind::Int || divisor->text == "0") {
                            auto zero = intrin(Op::SameNumber, two(clone(b, "modulo"), litInt(0)));
                            auto rem = intrin(op, two(std::move(a), std::move(b)), proven);
                            return matchBool(
                                std::move(zero), runtimeError("modulo by zero"), std::move(rem));
                        }
                    }
                    return intrin(op, two(std::move(a), std::move(b)), proven);
                };
                // Not an overload, and not dispatched: the built-in operator.
                if (!dispatches) {
                    return wrapLets(binds, builtinOp(std::move(l), std::move(r)));
                }
                // Dispatched: the left value's type is known only when it runs,
                // so what follows tests it, as a dot call's Dispatch does.
                //
                // The test that `left OP right` reaches a local overload of
                // `opSym`: the receiver is a type that declares one AND the
                // argument is what that overload's parameter takes. Null when
                // no local make block declares it.
                auto overloadGuard = [&](const std::string& opSym, const auto& lRef,
                                         const auto& rRef) {
                    ExprPtr guard;
                    const auto functions = makeFunctions.find(opSym);
                    if (functions == makeFunctions.end()) {
                        return guard;
                    }
                    for (const auto& function : functions->second) {
                        if (!function.def || function.owner.empty()) {
                            continue;
                        }
                        for (const auto& clause : function.def->clauses) {
                            auto test = typeGuard(function.owner, lRef.get());
                            if (!clause.params.empty()) {
                                if (const auto* declared =
                                        dispatchParamType(clause.params.back())) {
                                    if (auto argument = declaredTypeTest(*declared, rRef)) {
                                        test = intrin(
                                            Op::Both, two(std::move(test), std::move(argument)));
                                    }
                                }
                            }
                            guard = guard
                                        ? intrin(Op::Either, two(std::move(guard), std::move(test)))
                                        : std::move(test);
                        }
                    }
                    return guard;
                };
                // `!=` where no `!=` overload applies is the negation of an
                // overloaded `==` wherever that one does, so `a != b` and
                // `!(a == b)` always agree; the checker allows it only where
                // that `==` answers a Bool (kexhq/kex#486). `otherwise` is
                // what is left: the built-in comparison.
                // `==` of a type of a unit compiled apart (`Data.Queue`'s,
                // which compares the elements, not how they are split), for a
                // left value of that type; `otherwise` for every other. With
                // `negate`, its `!=`.
                auto externalEquality = [&](const auto& lRef, const auto& rRef, ExprPtr otherwise,
                                            bool negate) -> ExprPtr {
                    if (!externalModules) {
                        return otherwise;
                    }
                    const auto providers = externalModules->receiverFunctions.find("==");
                    if (providers == externalModules->receiverFunctions.end()) {
                        return otherwise;
                    }
                    for (const auto& provider : providers->second) {
                        if (provider.beamArity != 2 || provider.receiverType.empty() ||
                            !provider.compiledApart) {
                            continue;
                        }
                        auto equal = callE(
                            provider.moduleAtom, provider.beamFunction, 2,
                            two(lRef.get(), rRef.get()));
                        if (negate) {
                            equal = intrin(Op::Not, one(std::move(equal)));
                        }
                        otherwise = matchBool(
                            typeGuard(provider.receiverType, lRef.get()), std::move(equal),
                            std::move(otherwise));
                    }
                    return otherwise;
                };
                auto derivedInequality = [&](const auto& lRef, const auto& rRef,
                                             ExprPtr otherwise) -> ExprPtr {
                    if (!knownFns.count("==")) {
                        return externalEquality(lRef, rRef, std::move(otherwise), true);
                    }
                    auto guard = overloadGuard("==", lRef, rRef);
                    if (!guard) {
                        return otherwise;
                    }
                    auto equal = std::make_unique<Expr>();
                    equal->node = Call{std::string{}, "==", 2, two(lRef.get(), rRef.get()), false};
                    return matchBool(
                        std::move(guard), intrin(Op::Not, one(std::move(equal))),
                        std::move(otherwise));
                };
                if (sym == "!=" && !overloadedOps.count("!=") && overloadedOps.count("==")) {
                    auto lRef = snap(l);
                    auto rRef = snap(r);
                    return wrapLets(
                        binds, derivedInequality(lRef, rRef, builtinOp(lRef.get(), rRef.get())));
                }
                if (!sym.empty() && overloadedOps.count(sym)) {
                    auto lRef = snap(l);
                    auto rRef = snap(r);
                    auto builtin = builtinOp(lRef.get(), rRef.get());
                    std::vector<ExprPtr> ua;
                    ua.push_back(lRef.get());
                    ua.push_back(rRef.get());
                    std::string userModule;
                    std::string userFunction = sym;
                    // A locally-defined operator stays a local apply. When the
                    // overload comes from an imported receiver interface
                    // (notably the prelude), route it to that provider module.
                    if (!knownFns.count(sym) && externalModules) {
                        if (auto it = externalModules->receiverFunctions.find(sym);
                            it != externalModules->receiverFunctions.end()) {
                            for (const auto& candidate : it->second) {
                                if (candidate.beamArity == 2) {
                                    userModule = candidate.moduleAtom;
                                    userFunction = candidate.beamFunction;
                                    break;
                                }
                            }
                        }
                    }
                    auto userCall = std::make_unique<Expr>();
                    userCall->node = Call{
                        std::move(userModule), std::move(userFunction), 2, std::move(ua), false};
                    // Numeric receivers can overload an operator for a
                    // nonnumeric RHS (for example, Integer > Measure).
                    // Keep numeric/numeric pairs on the builtin path.
                    ExprPtr numericOwnerGuard;
                    auto addNumericOwner = [&](const std::string& owner) {
                        if (owner != "Integer" && owner != "Float" && owner != "Number") {
                            return;
                        }
                        auto guard = typeGuard(owner, lRef.get());
                        numericOwnerGuard = numericOwnerGuard
                                                ? intrin(
                                                      Op::Either, two(std::move(numericOwnerGuard),
                                                                      std::move(guard)))
                                                : std::move(guard);
                    };
                    if (auto owners = makeFunctionOwners.find(sym);
                        owners != makeFunctionOwners.end()) {
                        for (const auto& owner : owners->second) {
                            addNumericOwner(owner);
                        }
                    }
                    if (externalModules) {
                        if (auto candidates = externalModules->receiverFunctions.find(sym);
                            candidates != externalModules->receiverFunctions.end()) {
                            for (const auto& candidate : candidates->second) {
                                if (candidate.beamArity == 2) {
                                    addNumericOwner(candidate.receiverType);
                                }
                            }
                        }
                    }
                    if (numericOwnerGuard) {
                        numericOwnerGuard = intrin(
                            Op::Both,
                            two(std::move(numericOwnerGuard),
                                intrin(Op::Not, one(intrin(Op::IsNumber, one(rRef.get()))))));
                    }
                    ExprPtr numericUserCall;
                    if (numericOwnerGuard) {
                        const auto& call = std::get<Call>(userCall->node);
                        numericUserCall = std::make_unique<Expr>();
                        numericUserCall->node =
                            Call{call.module, call.name, 2, two(lRef.get(), rRef.get()), false};
                    }
                    // `==`/`!=` have a sensible structural fallback for any
                    // tuple THIS operator's local override does not own —
                    // `kex_intrinsic_number:eq` already answers correctly for
                    // an unrelated record, ADT payload, or opt-in type
                    // (`Just(1) == Just(1)`). Blindly routing every tuple to
                    // the user's override once ANY local type overloads `==`
                    // (`make Queue do let ==(other: Queue<A>)`) left every
                    // OTHER tuple with no owner to fall back to — the
                    // dispatcher only knows Queue, so `Optional<Integer>`'s `==`
                    // died `Undefined function: == for Optional<Integer>` for a
                    // comparison the language answers fine on its own
                    // (kexhq/kex#235). Other operators keep the old path: they
                    // have no such structural default, so the wider tuple
                    // guard plus the callee's own external-provider fallback
                    // is still the right way to reach an unrelated owner.
                    const Op opKind = opOf(n.op);
                    if (opKind == Op::Eq || opKind == Op::Neq) {
                        // An overload is reached only for an argument its
                        // parameter takes: `let ==(value: String) -> Cond`
                        // must leave two Cols to structural equality
                        // (kexhq/kex#486).
                        ExprPtr ownerGuard = overloadGuard(sym, lRef, rRef);
                        // No local make block declares it: the owners an
                        // imported interface names, by receiver alone.
                        if (auto owners = makeFunctionOwners.find(sym);
                            !ownerGuard && owners != makeFunctionOwners.end()) {
                            for (const auto& owner : owners->second) {
                                auto next = typeGuard(owner, lRef.get());
                                ownerGuard = ownerGuard ? intrin(
                                                              Op::Either, two(std::move(ownerGuard),
                                                                              std::move(next)))
                                                        : std::move(next);
                            }
                        }
                        if (opKind == Op::Neq) {
                            builtin = derivedInequality(lRef, rRef, std::move(builtin));
                        } else if (!ownerGuard) {
                            builtin = externalEquality(lRef, rRef, std::move(builtin), false);
                        }
                        auto dispatch = ownerGuard ? matchBool(
                                                         std::move(ownerGuard), std::move(userCall),
                                                         std::move(builtin))
                                                   : std::move(builtin);
                        return wrapLets(binds, std::move(dispatch));
                    }
                    // A Char is `{'Char', N}` — a TUPLE, so the test above
                    // sent every `Char` operand to the user operator, whose
                    // dispatcher only knows the types that actually define one
                    // (Measure, Duration) and answers anything else with
                    // "Undefined function: + for Char". `x.upperCase + rest`
                    // (spec/my_capitalize.kex) died there while the walker
                    // concatenated, and `kex_intrinsic_number:add/2` had
                    // handled every Char/String pairing all along — nothing
                    // ever reached it. Chars take the builtin, like the
                    // primitives they stand in for.
                    auto charTag = callE(
                        "kex_intrinsic_number", "eq", 2,
                        two(fieldGet(lRef.get(), 1), lit(LitKind::Atom, "Char")));
                    auto dispatch = matchBool(
                        intrin(Op::IsTuple, one(lRef.get())),
                        matchBool(
                            std::move(charTag), builtinOp(lRef.get(), rRef.get()),
                            std::move(userCall)),
                        std::move(builtin));
                    if (numericOwnerGuard) {
                        dispatch = matchBool(
                            std::move(numericOwnerGuard), std::move(numericUserCall),
                            std::move(dispatch));
                    }
                    return wrapLets(binds, std::move(dispatch));
                }
                return wrapLets(binds, builtinOp(std::move(l), std::move(r)));
            } else if constexpr (std::is_same_v<T, ast::UnaryOp>) {
                // A type's own unary `-` (`let -()`), as the checker decided it.
                if (const auto& decision = hir->targetOf(n);
                    decision.kind == hir::TargetKind::Operator ||
                    decision.kind == hir::TargetKind::Dispatch) {
                    std::vector<Binding> binds;
                    auto operand = atomize(n.operand, binds);
                    auto call = std::make_unique<Expr>();
                    call->node =
                        decision.kind == hir::TargetKind::Operator && !decision.module.empty()
                            ? Call{decision.module, decision.function, 1, one(std::move(operand)), false}
                            : Call{
                                  std::string{}, std::string(tokenTypeName(n.op)), 1,
                                  one(std::move(operand)), false};
                    return locateLibraryCall(wrapLets(binds, std::move(call)), &e->location);
                }
                std::vector<Binding> binds;
                auto a = atomize(n.operand, binds);
                Op op = (n.op == TokenType::Minus) ? Op::Neg
                        : (n.op == TokenType::Bang)
                            ? Op::Not
                            : throw LowerError(diag::Code::UnsupportedUnaryOperator);
                const auto kind = provenOf(hir->typeOf(*n.operand)).kind;
                // `-3` where a Float is wanted is the negation of `3.0`.
                const auto operand = hir->literalIsFloat(*n.operand) ? Operands::Float
                                     : kind == ValueKind::Integer    ? Operands::Integer
                                     : kind == ValueKind::Float      ? Operands::Float
                                                                     : Operands::Unknown;
                return wrapLets(binds, intrin(op, one(std::move(a)), operand));
            } else if constexpr (std::is_same_v<T, ast::RangeExpr>) {
                // a..b → a materialized ascending list. kex_intrinsic_range
                // wraps lists:seq and handles Char endpoints ({'Char', N}
                // bounds produce a [Char], not an [Int]).
                std::vector<Binding> binds;
                auto s = atomize(n.start, binds);
                auto en = atomize(n.end, binds);
                auto ex = std::make_unique<Expr>();
                std::vector<ExprPtr> args;
                args.push_back(std::move(s));
                args.push_back(std::move(en));
                ex->node = Call{"kex_intrinsic_range", "make", 2, std::move(args), false};
                return wrapLets(binds, std::move(ex));
            } else if constexpr (std::is_same_v<T, ast::TupleExpr>) {
                if (n.elements.empty()) {
                    return litUnit();
                }
                std::vector<Binding> binds;
                std::vector<ExprPtr> els;
                for (const auto& el : n.elements) {
                    els.push_back(atomize(el, binds));
                }
                auto ex = std::make_unique<Expr>();
                ex->node = MakeTuple{std::move(els)};
                return wrapLets(binds, std::move(ex));
            } else if constexpr (std::is_same_v<T, ast::ListExpr>) {
                std::vector<Binding> binds;
                bool hasSpreads = false;
                for (const auto& el : n.elements) {
                    if (el && std::holds_alternative<ast::SpreadExpr>(el->kind)) {
                        hasSpreads = true;
                        break;
                    }
                }

                if (!hasSpreads) {
                    std::vector<ExprPtr> els;
                    for (const auto& el : n.elements) {
                        els.push_back(atomize(el, binds));
                    }
                    std::optional<ExprPtr> rest;
                    if (n.rest) {
                        rest = atomize(*n.rest, binds);
                    }
                    auto ex = std::make_unique<Expr>();
                    ex->node = MakeList{std::move(els), std::move(rest)};
                    return wrapLets(binds, std::move(ex));
                }
                // [a, ...b, c, ...d] → lists:append([a], lists:append(b, [c | d]))
                // Build segments: each run of non-spread elements forms a literal
                // list, each spread is its own list. Concatenate with lists:append.
                std::vector<ExprPtr> segments;
                std::vector<ExprPtr> currentRun;
                auto flushRun = [&]() {
                    if (currentRun.empty()) {
                        return;
                    }
                    auto lst = std::make_unique<Expr>();
                    lst->node = MakeList{std::move(currentRun), std::nullopt};
                    segments.push_back(std::move(lst));
                    currentRun.clear();
                };
                for (const auto& el : n.elements) {
                    if (el && std::holds_alternative<ast::SpreadExpr>(el->kind)) {
                        flushRun();
                        segments.push_back(lower(std::get<ast::SpreadExpr>(el->kind).inner));
                    } else {
                        currentRun.push_back(atomize(el, binds));
                    }
                }
                flushRun();
                // Fold right with lists:append
                ExprPtr result = std::move(segments.back());
                segments.pop_back();
                while (!segments.empty()) {
                    auto left = std::move(segments.back());
                    segments.pop_back();
                    std::vector<ExprPtr> args;
                    args.push_back(std::move(left));
                    args.push_back(std::move(result));
                    result =
                        callE(primitives::kListModule, primitives::kAppend, 2, std::move(args));
                }
                return wrapLets(binds, std::move(result));
            } else if constexpr (std::is_same_v<T, ast::IfExpr>) {
                return lowerIf(n);
            } else if constexpr (std::is_same_v<T, ast::MatchExpr>) {
                return lowerMatch(n);
            } else if constexpr (std::is_same_v<T, ast::TrailingIf>) {
                // `expr if cond` has no value, whichever way the condition goes.
                auto condition = lower(n.condition);
                return matchBool(
                    std::move(condition), withoutValue(*n.expr, lower(n.expr)), litUnit());
            } else if constexpr (std::is_same_v<T, ast::ThenElseExpr>) {
                return matchBool(lower(n.condition), lower(n.thenExpr), lower(n.elseExpr));
            } else if constexpr (std::is_same_v<T, ast::ShorthandLambda>) {
                return lower(n.lambda);
            } else if constexpr (std::is_same_v<T, ast::MapExpr>) {
                if (n.entries.empty()) {
                    return lit(LitKind::EmptyMap, "");
                }
                std::vector<Binding> binds;
                // Runs of literal pairs become one map; each `...other` is a
                // map in its own right. Folding the segments with `merge`
                // gives later-wins, since it lets its SECOND argument take
                // precedence.
                std::vector<ExprPtr> segments;
                std::vector<ExprPtr> pairs;
                auto flushPairs = [&]() {
                    if (pairs.empty()) {
                        return;
                    }
                    // Keys that are their own stored form need no runtime
                    // call, and erlc makes the map a constant.
                    std::unordered_map<std::string, const Expr*> values;
                    for (const auto& bind : binds) {
                        values.emplace(bind.name, bind.value.get());
                    }
                    const bool exact = std::ranges::all_of(pairs, [&](const ExprPtr& pair) {
                        return isCanonicalKey(*std::get<MakeTuple>(pair->node).elements[0], values);
                    });
                    auto lst = std::make_unique<Expr>();
                    lst->node = MakeList{std::move(pairs), std::nullopt};
                    pairs.clear();
                    segments.push_back(
                        exact
                            ? callE(
                                  primitives::kMapModule, primitives::kFrom, 1, one(std::move(lst)))
                            : callE("kex_intrinsic_map", "fromEntries", 1, one(std::move(lst))));
                };
                for (const auto& ent : n.entries) {
                    if (ent.spread) {
                        flushPairs();
                        segments.push_back(atomize(ent.value, binds));
                        continue;
                    }
                    auto t = std::make_unique<Expr>();
                    t->node = MakeTuple{two(atomize(ent.key, binds), atomize(ent.value, binds))};
                    pairs.push_back(std::move(t));
                }
                flushPairs();
                auto merged = std::move(segments.front());
                for (size_t i = 1; i < segments.size(); i++) {
                    merged = callE(
                        "kex_intrinsic_map", "merge", 2,
                        two(std::move(merged), std::move(segments[i])));
                }
                return wrapLets(binds, std::move(merged));
            } else if constexpr (std::is_same_v<T, ast::Lambda>) {
                // The block a threaded statement passes (lowerThreadedStatement).
                if (const auto t = threadedBlocks.find(&n); t != threadedBlocks.end()) {
                    return var(t->second);
                }
                // Params shadow outer bindings: resolve to themselves inside.
                auto snap = subst;
                Lambda lam;
                lam.pure = hir->pureBlock(n);
                for (const auto& p : n.params) {
                    // `_` is an ordinary variable in Core Erlang, so two of
                    // them in one head (`{ |key, _, _| key }`) were a
                    // duplicate variable and erlc refused the module. Each
                    // one is a fresh name nothing reads.
                    if (names::isWildcard(p.name)) {
                        lam.params.push_back(fresh("Ignored"));
                        continue;
                    }
                    lam.params.push_back(p.name);
                    subst[p.name] = p.name;
                }
                // What the checker proved each parameter is, from the
                // block's own type.
                if (const auto type = hir->typeOf(*e)) {
                    const auto* fn = std::get_if<semantic::FuncType>(&type->kind);
                    if (fn && fn->params.size() == lam.params.size()) {
                        for (const auto& param : fn->params) {
                            lam.proven.push_back(provenOf(param));
                        }
                    }
                }
                if (n.collection) {
                    auto singleton = [&](const ast::ExprPtr& item) {
                        std::vector<Binding> binds;
                        std::vector<ExprPtr> values;
                        values.push_back(atomize(item, binds));
                        auto list = std::make_unique<Expr>();
                        list->node = MakeList{std::move(values), std::nullopt};
                        return wrapLets(binds, std::move(list));
                    };
                    std::vector<ExprPtr> segments;
                    for (const auto& item : n.body) {
                        if (!item) {
                            continue;
                        }
                        if (const auto* spread = std::get_if<ast::SpreadExpr>(&item->kind)) {
                            segments.push_back(lower(spread->inner));
                        } else if (
                            const auto* guarded = std::get_if<ast::TrailingIf>(&item->kind)) {
                            auto empty = std::make_unique<Expr>();
                            empty->node = MakeList{{}, std::nullopt};
                            segments.push_back(matchBool(
                                lower(guarded->condition), singleton(guarded->expr),
                                std::move(empty)));
                        } else {
                            segments.push_back(singleton(item));
                        }
                    }
                    if (segments.empty()) {
                        lam.body = std::make_unique<Expr>();
                        lam.body->node = MakeList{{}, std::nullopt};
                    } else {
                        auto result = std::move(segments.back());
                        segments.pop_back();
                        while (!segments.empty()) {
                            auto left = std::move(segments.back());
                            segments.pop_back();
                            result = callE(
                                primitives::kListModule, primitives::kAppend, 2,
                                two(std::move(left), std::move(result)));
                        }
                        lam.body = std::move(result);
                    }
                } else {
                    lam.body = lowerBody(n.body);
                }
                // Same rule a named function gets: an unrescued `.try` failure
                // makes THIS body's result `Error(e)` rather than unwinding
                // past it. A lambda is a function, so `["no"].map { |v|
                // f(v).try }` yields `[Error(...)]` instead of crashing the
                // process — which is what the walker has always done, and what
                // `each` relies on to drop the error with the block's result.
                if (n.rescue) {
                    lam.body = wrapWithTryCatch(
                        std::move(lam.body), *n.rescue,
                        /*blockValue=*/!n.namedFunction);
                } else if (irHasEscapingTryThrow(lam.body)) {
                    lam.body = wrapPropagateTryError(std::move(lam.body));
                }
                lam.ownReturnScope = n.namedFunction;
                subst = snap;
                auto ex = std::make_unique<Expr>();
                ex->node = std::move(lam);
                return ex;
            } else if constexpr (std::is_same_v<T, ast::ReturnExpr>) {
                // `return X if cond` (ReturnExpr wrapping a TrailingIf) gates
                // the return itself, not just its value: when cond is false it
                // is a statement that evaluates to None and control carries
                // on. The body walkers special-case it where a rest-of-body
                // exists; everywhere else — notably as the LAST statement of
                // an if/match branch — it reaches here, and lowering it as
                // `return (cond ? X : None)` returned None from the whole
                // function whenever the guard was not taken (kexhq/kex#408).
                if (n.value) {
                    if (const auto* ti = std::get_if<ast::TrailingIf>(&n.value->kind)) {
                        auto c = lower(ti->condition);
                        auto retX = std::make_unique<Expr>();
                        retX->node = Return{
                            slotReturn(ti->expr ? lower(ti->expr) : lit(LitKind::None, "none"))};
                        return matchBool(std::move(c), std::move(retX), lit(LitKind::None, "none"));
                    }
                }
                auto ex = std::make_unique<Expr>();
                ex->node = Return{slotReturn(lower(n.value))};
                return ex;
            } else if constexpr (std::is_same_v<T, ast::CurryExpr>) {
                // `~slot(args)` naming an `async slot` of this `serving` block:
                // its message, the request the slot takes.
                if (!n.isOperator && n.module.empty() && n.argGroups.size() <= 1 &&
                    servingAsyncSlot(n.name)) {
                    std::vector<ExprPtr> args;
                    if (!n.argGroups.empty()) {
                        for (const auto& arg : n.argGroups.front()) {
                            args.push_back(lower(arg));
                        }
                    }
                    return slotMessage(n.name, std::move(args));
                }
                return locateCapture(lowerCurry(*e, n), &e->location);
            } else if constexpr (std::is_same_v<T, ast::BlockExpr>) {
                // A `do ... end` block as an expression (e.g. a match arm) is
                // just its body sequence, scoped so its bindings don't leak.
                return lowerBodyScoped(n.body);
            } else if constexpr (std::is_same_v<T, ast::SpawnExpr>) {
                // spawn do B end → erlang:spawn(fun() -> B end).
                Lambda lam;
                lam.body = lowerBody(n.body);
                auto fn = std::make_unique<Expr>();
                fn->node = std::move(lam);
                std::vector<Binding> binds;
                auto fnv = atomize_ir(std::move(fn), binds);
                return wrapLets(
                    binds, callE(primitives::kModule, primitives::kSpawn, 1, one(std::move(fnv))));
            } else if constexpr (std::is_same_v<T, ast::ReceiveExpr>) {
                return lowerReceive(n);
            } else if constexpr (std::is_same_v<T, ast::FunctionCall>) {
                return lowerFunctionCall(*e, n);
            } else if constexpr (std::is_same_v<T, ast::TaggedLiteral>) {
                std::vector<ExprPtr> partItems;
                for (const auto& part : n.parts) {
                    partItems.push_back(lit(LitKind::String, part));
                }
                auto parts = std::make_unique<Expr>();
                parts->node = MakeList{std::move(partItems), std::nullopt};

                std::vector<ExprPtr> valueItems;
                for (const auto& value : n.values) {
                    if (value) {
                        valueItems.push_back(lower(value));
                    }
                }
                auto values = std::make_unique<Expr>();
                values->node = MakeList{std::move(valueItems), std::nullopt};

                std::vector<Binding> binds;
                std::vector<ExprPtr> args;
                args.push_back(atomize_ir(std::move(parts), binds));
                args.push_back(atomize_ir(std::move(values), binds));
                auto call = std::make_unique<Expr>();
                // The tag function the checker resolved the name to.
                const auto called = subst.count(n.tag) ? std::string{} : hir->calledFunctionOf(*e);
                const auto ownModuleFunction = moduleFunctions.find(called);
                // Through localCall, which passes a `foul` tag its capability
                // context: written as a bare 2-argument call, it named a
                // function that does not exist (kexhq/kex#830).
                if (knownFns.count(n.tag)) {
                    call->node = localCall(n.tag, std::move(args));
                } else if (ownModuleFunction != moduleFunctions.end()) {
                    call->node = localCall(ownModuleFunction->second, std::move(args));
                } else if (
                    !called.empty() && externalModules &&
                    externalModules->compiledApartModules.contains(
                        called.substr(0, called.rfind('.')))) {
                    // A tag imported from a unit compiled apart, as
                    // lowerFunctionCall calls one (`using Regex`, regex`\d`).
                    const auto& key = called;
                    call->node = Call{
                        externalModules->nameToAtom.at(key.substr(0, key.rfind('.'))),
                        externalModules->exportToBeamFn.at(key), 2, std::move(args), false};
                } else if (subst.count(n.tag)) {
                    call->node = CallIndirect{var(currentName(n.tag)), std::move(args), false};
                } else {
                    return wrapLets(binds, runtimeError("undefined function: " + n.tag));
                }
                return wrapLets(binds, std::move(call));
            } else if constexpr (std::is_same_v<T, ast::DotCall>) {
                // `T.combine(a, b)` through `T is Monoid` is `a.combine(b)`: the
                // checker decided `__letterSelf.combine(__letterArg1)` (kexhq/kex#907).
                // The arguments are evaluated in order, then that call is lowered
                // with its names standing for them.
                if (auto call = lowerLetterReceiverCall(*e, n)) {
                    return call;
                }
                if (isRuntimeCall(hir->targetOf(n))) {
                    return wrapRuntimeResult(*e, lowerDotCall(n));
                }
                // A function `make Type<X>` declares, through X's name
                // (`Point.origin`): called on the type value X, not the namespace.
                if (n.receiver && hir->calledTypeValue(*n.receiver)) {
                    // The one the checker chose, whichever module holds it.
                    if (const auto* target = hir->resolvedTargetOf(n)) {
                        return lowerResolvedCall(n, *target, {});
                    }
                    return lowerValueReceiverCall(n);
                }
                return lowerDotCall(n);
            } else if constexpr (std::is_same_v<T, ast::UsingExpr>) {
                // A bare `using M, as: Alias` statement (no `do`) reaches
                // here with an EMPTY `n.body` — the parser only fills it for
                // the explicit block form. Lowering it standalone applied
                // the bindings and immediately restored them around nothing,
                // so a value constructed through the alias on the very next
                // statement was tagged with the alias's own name instead of
                // the module it names (kexhq/kex#alias). That statement form
                // is caught and handled by `lowerBodyFrom` before a body's
                // generic per-statement fallthrough ever reaches `lower()`,
                // so by the time a `UsingExpr` arrives here its body is
                // always the real, explicit scope to lower under the
                // bindings.
                return lowerBody(n.body);
            } else if constexpr (std::is_same_v<T, ast::TryExpr>) {
                // .try desugars to: case operand of Ok(v) -> v; Error(e) -> return Error(e)
                auto subject = lower(n.operand);
                std::vector<Binding> binds;
                auto sAtom = atomize_ir(std::move(subject), binds);
                auto okVar = fresh("_try_ok");
                auto errVar = fresh("_try_err");

                auto mkConstructPat = [](const std::string& tag, std::vector<PatternPtr> args) {
                    auto p = std::make_unique<Pattern>();
                    p->kind = PatKind::Construct;
                    p->tag = tag;
                    p->args = std::move(args);
                    return p;
                };
                auto mkVarPat = [](const std::string& name) {
                    auto p = std::make_unique<Pattern>();
                    p->kind = PatKind::Var;
                    p->name = name;
                    return p;
                };

                // Ok(v) -> v
                MatchClause okClause;
                std::vector<PatternPtr> okArgs;
                okArgs.push_back(mkVarPat(okVar));
                okClause.patterns.push_back(mkConstructPat("Ok", std::move(okArgs)));
                okClause.body = var(okVar);
                // Error(e) -> throw try error
                MatchClause errClause;
                std::vector<PatternPtr> errArgs;
                errArgs.push_back(mkVarPat(errVar));
                errClause.patterns.push_back(mkConstructPat("Error", std::move(errArgs)));
                auto throwExpr = std::make_unique<Expr>();
                throwExpr->node = TryThrow{var(errVar)};
                errClause.body = std::move(throwExpr);
                // Just(v) -> v
                auto justVar = fresh("_try_just");
                MatchClause justClause;
                std::vector<PatternPtr> justArgs;
                justArgs.push_back(mkVarPat(justVar));
                justClause.patterns.push_back(mkConstructPat("Just", std::move(justArgs)));
                justClause.body = var(justVar);
                // None -> throw try error(None): the failure is the value itself,
                // as on the walker, and a function without a rescue answers it.
                MatchClause noneClause;
                noneClause.patterns.push_back(mkConstructPat("None", {}));
                auto noneValue = std::make_unique<Expr>();
                noneValue->node = Construct{"None", {}};
                auto noneThrow = std::make_unique<Expr>();
                noneThrow->node = TryThrow{std::move(noneValue)};
                noneClause.body = std::move(noneThrow);
                // Native Optional-returning APIs may erase Just on success
                // and return the payload directly. Static checking guarantees
                // the operand is Optional/Result; preserve that ABI here.
                auto erasedVar = fresh("_try_erased");
                MatchClause erasedSuccessClause;
                erasedSuccessClause.patterns.push_back(mkVarPat(erasedVar));
                erasedSuccessClause.body = var(erasedVar);

                // The failures first, and every success in one arm, so the
                // match has a single arm that falls through: the tail-returns
                // pass moves the code after a `.try` into it, and the failure
                // returns without a throw (kexhq/kex#1075). A Result, as the
                // checker typed the operand, has one success shape of its
                // own; anything else is told apart inside that arm.
                const auto operandType = hir->typeOf(*n.operand);
                const auto* operandNamed =
                    operandType ? std::get_if<semantic::NamedType>(&operandType->kind) : nullptr;
                const bool result = operandNamed && operandNamed->name == names::kResultType;
                Match m;
                m.subjects.push_back(cloneExpr(*sAtom));
                m.clauses.push_back(std::move(errClause));
                if (result) {
                    m.clauses.push_back(std::move(okClause));
                    // A fallback that raises, as every match has one: a
                    // `case` with no clause left for a value is an implicit
                    // failure, and erlc's own consistency check rejected
                    // one inside a `trying` (`ambiguous_catch_try_state`).
                    MatchClause fallback;
                    const auto unmatched = fresh("Unmatched");
                    fallback.patterns.push_back(mkVarPat(unmatched));
                    fallback.body = callE(
                        kMismatchModule, kMismatchFunction, 2,
                        two(lit(LitKind::String, faultPrefix()), var(unmatched)));
                    m.clauses.push_back(std::move(fallback));
                } else {
                    m.clauses.push_back(std::move(noneClause));
                    Match success;
                    success.subjects.push_back(std::move(sAtom));
                    success.clauses.push_back(std::move(okClause));
                    success.clauses.push_back(std::move(justClause));
                    success.clauses.push_back(std::move(erasedSuccessClause));
                    auto succeeded = fresh("_try_value");
                    auto successMatch = std::make_unique<Expr>();
                    successMatch->node = std::move(success);
                    MatchClause successClause;
                    auto anything = std::make_unique<Pattern>();
                    anything->kind = PatKind::Wild;
                    successClause.patterns.push_back(std::move(anything));
                    successClause.body =
                        makeLet(succeeded, std::move(successMatch), var(succeeded));
                    m.clauses.push_back(std::move(successClause));
                }
                auto ex = std::make_unique<Expr>();
                ex->node = std::move(m);
                return wrapLets(binds, std::move(ex));
            } else if constexpr (std::is_same_v<T, ast::TryingExpr>) {
                TryCatch tc;
                // The body's bindings end with it: a `let` there shadowing an
                // outer name left the inner SSA name in subst, and the code
                // after the `trying` read it unbound (kexhq/kex#999).
                const auto beforeBody = subst;
                tc.body = lowerBody(n.body);
                subst = beforeBody;
                tc.clauses = expandRescueGuards(lowerRescueClauses(n.rescue));
                subst = beforeBody;
                auto ex = std::make_unique<Expr>();
                ex->node = std::move(tc);
                return ex;
            } else if constexpr (std::is_same_v<T, ast::LoopExpr>) {
                // A loop in expression position — how the REPL evaluates a
                // bare `loop do ... end`, since it wraps the input in an
                // inspect call. It is its own last statement, so there is no
                // continuation to splice.
                requireNoOuterMutation(n.body, "loop");
                return lowerLoopCore(
                    n.body, nullptr, true, []() -> ExprPtr { return nullptr; }, &n.counter);
            } else if constexpr (std::is_same_v<T, ast::WhileExpr>) {
                requireNoOuterMutation(n.body, "while");
                return lowerLoopCore(
                    n.body, &n.condition, true, []() -> ExprPtr { return nullptr; });
            } else if constexpr (std::is_same_v<T, ast::WithExpr>) {
                std::string capability = n.capability.dotted();
                // A replacement is a value put into the context, not state:
                // the body is lowered against the extended map, so there is
                // nothing to restore and an escaping error cannot leak it.
                std::vector<Binding> binds;
                auto replacement = atomize(n.value, binds);
                std::vector<ExprPtr> putArgs;
                putArgs.push_back(lit(LitKind::String, capability));
                putArgs.push_back(std::move(replacement));
                putArgs.push_back(currentContext());
                auto extended = fresh("Ctx");
                auto saved = currentContextVar;
                currentContextVar = extended;
                auto body = lowerBody(n.body);
                currentContextVar = saved;
                return wrapLets(
                    binds,
                    makeLet(
                        extended,
                        callE(primitives::kMapModule, primitives::kPut, 3, std::move(putArgs)),
                        std::move(body)));
            } else if constexpr (std::is_same_v<T, ast::AssignExpr>) {
                // Hoisted ahead of its statement (hoistNestedAssignments); one
                // that was not is in a position that may run any number of times.
                // What is evaluated after it sees the new value, as on the walker.
                if (auto hoisted = hoistedAssignments.find(&n);
                    hoisted != hoistedAssignments.end()) {
                    subst[n.name] = hoisted->second;
                    return var(hoisted->second);
                }
                throw LowerError(diag::Code::AssignmentInsideExpression);
            } else {
                throw LowerError(
                    diag::Code::UnimplementedExprNode, {{"node", astNodeName(typeid(T))}});
            }
        },
        e->kind);
    if (const auto* call = std::get_if<ast::FunctionCall>(&e->kind); call && r) {
        noteProvenArgument(*call, *r);
    }
    if (std::holds_alternative<ast::FunctionCall>(e->kind) ||
        std::holds_alternative<ast::DotCall>(e->kind) ||
        std::holds_alternative<ast::TaggedLiteral>(e->kind)) {
        r = locateLibraryCall(std::move(r), &e->location);
    }
    currentLoc = prevLoc;
    return r;
}

// Operator name (`~(+)`) → the intrinsic op it curries to. Mirrors the
// string emitter's opBif table (+ and / stay polymorphic via kex_io).
auto Lowering::curryOp(const std::string& name) -> std::optional<Op> {
    static const std::unordered_map<std::string, Op> t = {
        {"+", Op::Add}, {"-", Op::Sub},  {"*", Op::Mul},  {"/", Op::Div}, {"%", Op::Mod},
        {"^", Op::Pow}, {"==", Op::Eq},  {"!=", Op::Neq}, {"<", Op::Lt},  {"<=", Op::Lte},
        {">", Op::Gt},  {">=", Op::Gte}, {"&&", Op::And}, {"||", Op::Or},
    };
    auto it = t.find(name);
    return it == t.end() ? std::nullopt : std::optional<Op>(it->second);
}

// `name` used as a bare function value, with no arity known statically.
// Routing through the UFCS function path means a builtin (`digit?`), a
// module-local function (`stringify`) and a local binding holding a fun
// all resolve with no special-casing here.
auto Lowering::lowerNameAsUfcsFun(const std::string& name, const std::vector<ast::ExprPtr>& args)
    -> ExprPtr {
    // A LOCAL binding holding a fun IS the fun — pass it through, since
    // the UFCS path would instead look for a function `.name`.
    if (args.empty() && subst.count(name)) {
        return var(currentName(name));
    }

    std::string sx = fresh("Sx");
    auto recvAst = std::make_unique<ast::Expr>();
    recvAst->kind = ast::Identifier{sx};
    ast::DotCall mc;
    mc.receiver = std::move(recvAst);
    mc.name = name;
    // Borrow the caller's arg exprs for the synthetic call and restore
    // them after — the AST node is shared and re-lowered (multi-clause
    // functions), so it must be left intact.
    auto& lentArgs = const_cast<std::vector<ast::ExprPtr>&>(args);
    mc.args = std::move(lentArgs);
    auto snap = subst;
    subst[sx] = sx;
    auto body = lowerDotCall(mc);
    subst = snap;
    lentArgs = std::move(mc.args);
    Lambda lam;
    lam.params = {sx};
    lam.body = std::move(body);
    auto ex = std::make_unique<Expr>();
    ex->node = std::move(lam);
    return ex;
}

// `~fn(args...)` / `~(op)` — partial or full application. Flatten every
// paren group into ordered slots (a `_` placeholder is an open slot); if
// all slots are bound and enough are present, apply now, else build a fun
// taking one param per open slot plus trailing params up to the arity.
auto Lowering::lowerCurry(const ast::Expr& e, const ast::CurryExpr& n) -> ExprPtr {
    struct Slot {
        bool open;
        ExprPtr val;
    };
    std::vector<Binding> binds;
    std::vector<Slot> slots;
    for (const auto& g : n.argGroups) {
        for (const auto& a : g) {
            if (std::holds_alternative<ast::CurryPlaceholder>(a->kind)) {
                slots.push_back({true, nullptr});
            } else {
                slots.push_back({false, atomize(a, binds)});
            }
        }
    }
    const bool capturesLocal = n.mayNameLocal() && subst.count(n.name) > 0;

    // The checker decided the call the capture stands for: a function capture
    // (`~digit?` as `__capture.digit?`, kexhq/kex#667; with more parameters
    // `__capture.combine(__capture1)`), or a requirement with no receiver
    // (`~Optional.wrap` as `Optional.wrap(__capture1)`, kexhq/kex#909). Lower
    // that call, the fun's parameters standing for the names it binds,
    // rather than one made up here that nothing decided.
    if (!n.isOperator && n.argGroups.empty() && !capturesLocal) {
        if (const auto* decidedCall = hir->captureCallOf(e)) {
            const auto& decided = std::get<ast::DotCall>(decidedCall->kind);
            auto saved = subst;
            Lambda lam;
            const auto bind = [&](const ast::Expr& written) {
                const auto& name = std::get<ast::Identifier>(written.kind).name;
                const auto param = fresh("Sx");
                subst[name] = param;
                lam.params.push_back(param);
            };
            const auto* receiver = std::get_if<ast::Identifier>(&decided.receiver->kind);
            if (receiver && receiver->name == "__capture") {
                bind(*decided.receiver);
            }
            for (const auto& argument : decided.args) {
                bind(*argument);
            }
            // Through a type letter, `~T.combine` stands for `T.combine(a, b)`,
            // itself decided as `a.combine(b)` (kexhq/kex#902).
            auto body = lowerLetterReceiverCall(*decidedCall, decided);
            if (!body) {
                body = lowerDotCall(decided);
            }
            subst = std::move(saved);
            lam.body = std::move(body);
            auto fun = std::make_unique<Expr>();
            fun->node = std::move(lam);
            return fun;
        }
    }

    // The module whose function the capture names, as the checker decided it
    // (`FunctionReference`): a bare `~name` inside a module is THAT module's
    // member, an imported one its module's, and `~Chat.show` names its module
    // through an alias, an enclosing module or a `using` (captureModule). A
    // local binding captured is lowering's own: the value it holds.
    std::string owningModule;
    // And the arity of the form it chose: `~ENV.get` is `get(key)`, while a
    // table keyed by the name holds only one of its forms (kexhq/kex#1302).
    int chosenArity = -1;
    if (!n.isOperator && !capturesLocal) {
        if (const auto& target = hir->targetOf(e);
            target.kind == hir::TargetKind::FunctionReference) {
            owningModule = kex::mangle::scopeOf(target.owner);
            chosenArity = target.arity;
        }
    }
    const std::string qualKey = owningModule.empty() ? n.name : owningModule + "." + n.name;

    const bool isUnaryOp = n.isOperator && n.name == "!";

    int arity = -1;
    if (n.isOperator) {
        arity = isUnaryOp ? 1 : 2;
    } else if (auto it = fnParamNames.find(qualKey); it != fnParamNames.end()) {
        arity = chosenArity >= 0 ? chosenArity : static_cast<int>(it->second.size());
    } else if (!owningModule.empty() && externalModules) {
        auto pit = externalModules->exportParamNames.find(qualKey);
        if (pit != externalModules->exportParamNames.end()) {
            arity = chosenArity >= 0 ? chosenArity : static_cast<int>(pit->second.size());
        }
    }

    // Can this qualified name be emitted as a direct module call?
    const bool qualifiedKnown =
        !owningModule.empty() &&
        (moduleFunctions.count(qualKey) ||
         (externalModules && externalModules->exportToBeamFn.count(qualKey) &&
          externalModules->nameToAtom.count(owningModule)));

    // `~startsWith?(prefix)`: a function of a receiver, whose arity is not
    // known here, with arguments written. The checker decided the call it
    // stands for, the first argument its receiver
    // (`__capture.startsWith?(__capture1)`): each name stands for its
    // position, a written argument bound to it, and the fun takes a `_` and
    // every position after the written ones. Without this, `(prefix)` counted
    // as a whole call of a local `startsWith?`.
    if (!n.isOperator && !n.argGroups.empty() && arity < 0 && !qualifiedKnown && !capturesLocal) {
        if (const auto* decidedCall = hir->captureCallOf(e)) {
            const auto& decided = std::get<ast::DotCall>(decidedCall->kind);
            auto saved = subst;
            Lambda lam;
            std::size_t position = 0;
            const auto bind = [&](const ast::Expr& name) {
                const auto& bound = std::get<ast::Identifier>(name.kind).name;
                const bool given = position < slots.size() && !slots[position].open;
                const auto param = fresh(given ? "Cb" : "Sx");
                subst[bound] = param;
                if (given) {
                    binds.push_back({param, std::move(slots[position].val)});
                } else {
                    lam.params.push_back(param);
                }
                ++position;
            };
            bind(*decided.receiver);
            for (const auto& argument : decided.args) {
                bind(*argument);
            }
            auto body = lowerDotCall(decided);
            subst = std::move(saved);
            if (lam.params.empty()) {
                return wrapLets(binds, std::move(body));
            }
            lam.body = std::move(body);
            auto fun = std::make_unique<Expr>();
            fun->node = std::move(lam);
            return wrapLets(binds, std::move(fun));
        }
    }

    // A bare reference whose arity isn't known here: an unqualified
    // builtin/module-local/local binding, or a qualified name belonging to
    // a prelude module, which is an intrinsic rather than a BEAM module.
    // Emitting Call{name, 0} would be wrong; defer to the UFCS path, where
    // `String.upperCase(s)` and `s.upperCase` are the same call anyway.
    if (!n.isOperator && slots.empty() && arity < 0 && !qualifiedKnown) {
        return lowerNameAsUfcsFun(n.name, {});
    }

    auto buildCall = [&](std::vector<ExprPtr> args) -> ExprPtr {
        if (isUnaryOp && args.size() >= 1) {
            return intrin(Op::Not, one(std::move(args[0])));
        }
        if (n.isOperator && args.size() >= 2) {
            if (auto op = curryOp(n.name)) {
                return intrin(*op, two(std::move(args[0]), std::move(args[1])));
            }
        }
        int ar = static_cast<int>(args.size());
        if (!owningModule.empty()) {
            // Same two lookups the namespace DotCall path uses: a
            // function of a module in this compilation unit, else an
            // export of a separately compiled one.
            if (auto it = moduleFunctions.find(qualKey); it != moduleFunctions.end()) {
                return localCallExpr(it->second, std::move(args));
            }
            if (externalModules) {
                auto eit = externalModules->exportToBeamFn.find(qualKey);
                auto ait = externalModules->nameToAtom.find(owningModule);
                if (eit != externalModules->exportToBeamFn.end() &&
                    ait != externalModules->nameToAtom.end()) {
                    return externalCallExpr(qualKey, ait->second, eit->second, ar, std::move(args));
                }
            }
            throw LowerError(diag::Code::UnknownCapturedModuleFunction, {{"function", qualKey}});
        }
        auto ex = std::make_unique<Expr>();
        ex->node = prefixCall(n.name, std::move(args));
        return ex;
    };

    int openCount = 0;
    for (const auto& s : slots) {
        if (s.open) {
            openCount++;
        }
    }
    // A bare `~name` with NO argument group written at all (`slots`
    // built from zero groups) must yield the function VALUE, never call
    // it — even when the callee happens to take zero arguments, where
    // `slots.size() >= arity` (0 >= 0) would otherwise look "fully
    // applied" and auto-call it here. That auto-call is only correct for
    // an explicit application (`~greet()`, one written — if empty —
    // argument group), the same distinction the tree-walker's
    // `fullyApplied` already makes (kexhq/kex#312).
    bool full = !n.argGroups.empty() && openCount == 0 &&
                (arity >= 0 ? static_cast<int>(slots.size()) >= arity : !slots.empty());
    if (full) {
        std::vector<ExprPtr> args;
        for (auto& s : slots) {
            args.push_back(std::move(s.val));
        }
        // A fully applied call into a capability goes through the
        // substitution dispatch. This is the path a PRELUDE capability
        // takes — `ENV.get(...)` never reaches the receiver or module
        // paths (kexhq/kex#143).
        if (threadsCapabilities() && !owningModule.empty() && isCapabilityModule(owningModule) &&
            capabilityInterfaceHas(owningModule, n.name)) {
            return capabilityDispatchLowered(
                owningModule, n.name, std::move(args), binds,
                [&](std::vector<ExprPtr> callArgs) { return buildCall(std::move(callArgs)); });
        }
        return wrapLets(binds, buildCall(std::move(args)));
    }

    // Partial: ONE fun over a fresh param per open slot plus one per
    // argument beyond the slots written — `~add(1)` is `{ |b| add(1, b) }`,
    // as the language spec defines it, and `~greet("Hi")` on a 3-arity
    // function takes the other two together. That is the arity an Erlang
    // caller uses: the HTTP server calls a `~handler(x)` route with
    // (request, context) in one go, which the nested one-argument funs
    // this used to build rejected with `badarity` (kexhq/kex#408). Kex
    // code that supplies the rest over several calls still works: an
    // indirect call whose argument count differs from the fun's arity
    // goes through `kex_intrinsic_fun:applyFlexible` (see CallIndirect in
    // emit_core), which returns a partial for the remainder.
    int trailing = (arity >= 0) ? std::max(0, arity - static_cast<int>(slots.size())) : 0;
    Lambda lam;
    std::vector<ExprPtr> finalArgs;
    for (auto& s : slots) {
        if (s.open) {
            std::string p = fresh("P");
            lam.params.push_back(p);
            finalArgs.push_back(var(p));
        } else {
            finalArgs.push_back(std::move(s.val));
        }
    }
    for (int i = 0; i < trailing; i++) {
        std::string p = fresh("T");
        lam.params.push_back(p);
        finalArgs.push_back(var(p));
    }
    lam.body = buildCall(std::move(finalArgs));
    auto ex = std::make_unique<Expr>();
    ex->node = std::move(lam);
    return wrapLets(binds, std::move(ex));
}

// `T.combine(a, b)` through `T is Monoid` is `a.combine(b)`: the checker
// decided `__letterSelf.combine(__letterArg1)` (kexhq/kex#907). The arguments
// are evaluated in order, then that call is lowered with its names standing
// for them. Null when the checker decided no such call for `e`. A plain call
// `f(x, a)` the checker decided as `x.f(a)` is lowered the same way.
auto Lowering::lowerLetterReceiverCall(const ast::Expr& e, const ast::DotCall& n) -> ExprPtr {
    return lowerLetterReceiverCall(e, n.args, n.block);
}

auto Lowering::lowerLetterReceiverCall(
    const ast::Expr& e,
    const std::vector<ast::ExprPtr>& args,
    const std::optional<ast::ExprPtr>& block) -> ExprPtr {
    const auto* decidedCall = hir->letterReceiverCallOf(e);
    if (!decidedCall) {
        return nullptr;
    }
    const auto& decided = std::get<ast::DotCall>(decidedCall->kind);
    std::vector<Binding> binds;
    std::vector<std::string> vars;
    for (const auto& arg : args) {
        vars.push_back(fresh("Letter"));
        binds.push_back({vars.back(), lower(arg)});
    }
    if (block) {
        vars.push_back(fresh("Letter"));
        binds.push_back({vars.back(), lower(*block)});
    }
    auto saved = subst;
    subst[std::get<ast::Identifier>(decided.receiver->kind).name] = vars.front();
    for (std::size_t i = 0; i < decided.args.size(); ++i) {
        subst[std::get<ast::Identifier>(decided.args[i]->kind).name] = vars[i + 1];
    }
    auto call = lowerDotCall(decided);
    subst = std::move(saved);
    return wrapLets(binds, std::move(call));
}

auto Lowering::clauseNames(
    const ast::FunctionClause* clause, const std::vector<std::string>& fallback)
    -> std::vector<std::string> {
    if (!clause) {
        return fallback;
    }
    std::vector<std::string> names;
    for (const auto& param : clause->params) {
        names.push_back(param.name.value_or(""));
    }
    return names;
}

// Whether a qualified call's trailing block is meant for an overload that
// takes exactly the arguments written. `fnDefaults` holds one overload's
// defaults, the last one declared, so padding to it moved
// `Html.p { … }` from `p(children = …)` to `p(attributes, children = …)`
// with the block as `attributes` (kexhq/kex#553). Padding is wrong
// whenever it puts the block in a parameter that is not a function.
auto Lowering::blockFitsExactOverload(const std::string& key, size_t count) const -> bool {
    auto clauses = fnNamedClauses.find(key);
    if (clauses == fnNamedClauses.end() || count == 0) {
        return false;
    }
    auto takesBlock = [](const ast::Param& param) {
        return !param.type || !*param.type ||
               std::holds_alternative<ast::BlockType>((*param.type)->kind) ||
               std::holds_alternative<ast::FunctionType>((*param.type)->kind);
    };
    bool exact = false;
    bool misplaced = false;
    for (const auto* clause : clauses->second) {
        const auto& params = clause->params;
        if (params.size() == count && takesBlock(params.back())) {
            exact = true;
        } else if (params.size() > count && !takesBlock(params[count - 1])) {
            misplaced = true;
        }
    }
    return exact && misplaced;
}

// A callee compiled apart fills its own defaults: each argument left out
// for a parameter that has one is the sentinel (names::kDefaultArgument),
// any other `none`.
auto Lowering::fillOmittedArguments(
    const std::vector<std::string>& defaults, std::vector<ExprPtr>& slots) -> void {
    for (size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i]) {
            slots[i] = i < defaults.size() && !defaults[i].empty() ? defaultArgument()
                                                                   : lit(LitKind::None, "none");
        }
    }
}

auto Lowering::fillDefaultSlots(
    const std::string& name, std::vector<ExprPtr>& slots, const ast::FunctionClause* clause)
    -> void {
    const auto known = fnDefaults.find(name);
    const auto hasDefault = [&](std::size_t index) {
        if (clause) {
            return index < clause->params.size() && clause->params[index].defaultValue.has_value();
        }
        return known != fnDefaults.end() && index < known->second.size() && known->second[index];
    };
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i]) {
            slots[i] = hasDefault(i) ? defaultArgument() : lit(LitKind::None, "none");
        }
    }
}

auto Lowering::blockTakesNext(const semantic::Signature& selected, std::size_t before) -> bool {
    return before + 1 < selected.params.size() &&
           std::holds_alternative<semantic::FuncType>(selected.params[before]->kind);
}

auto Lowering::passOmittedArguments(std::vector<ExprPtr>& args, const semantic::Signature* selected)
    -> bool {
    if (!selected || !selected->clause) {
        return false;
    }
    if (args.size() < selected->clause->params.size()) {
        args.resize(selected->clause->params.size());
        fillDefaultSlots("", args, selected->clause);
    }
    return true;
}

// Several modules of one unit may extend the same type with a function of
// the same name: Units.SI and Units.Data both `make Measure do let
// to(String, in: …)`. A call reaches only one of them, so each forwards
// what it does not take to the next module after this one, in
// module-path order, and the last to the prelude; a call enters at the
// first of them (`makeFunctionFor`, and `lowerModules`' bare-name
// routing). Empty when there is no next one.
auto Lowering::nextExtendingModule(
    const std::string& function, const std::string& typeName, int arity) const -> std::string {
    auto found = makeFunctions.find(function);
    if (found == makeFunctions.end()) {
        return {};
    }
    const auto owner = ownerNameOf(typeName);
    std::string next;
    for (const auto& candidate : found->second) {
        if (candidate.modulePath.empty() || candidate.modulePath <= currentModulePath ||
            candidate.owner != owner || !candidate.def || candidate.def->clauses.empty() ||
            static_cast<int>(candidate.def->clauses[0].params.size()) + 1 != arity) {
            continue;
        }
        if (next.empty() || candidate.modulePath < next) {
            next = candidate.modulePath;
        }
    }
    return next;
}

// The make-block function whose clause the checker selected for a receiver
// call, or nullptr. A trait default is one clause spliced into every type
// that inherits it; of those copies, the call's owner (`MakeFunction`) is the
// one it binds.
auto Lowering::selectedMakeFunction(const ast::DotCall& n) const -> const MakeFunction* {
    const auto* signature = hir->selectedSignatureOf(n);
    if (!signature || !signature->clause) {
        return nullptr;
    }
    const auto found = makeFunctions.find(n.name);
    if (found == makeFunctions.end()) {
        return nullptr;
    }
    const auto& target = hir->targetOf(n);
    const auto owner =
        target.kind == hir::TargetKind::MakeFunction ? ownerNameOf(target.owner) : std::string{};
    const MakeFunction* chosen = nullptr;
    for (const auto& function : found->second) {
        if (std::ranges::none_of(function.def->clauses, [&](const auto& clause) {
                return &clause == signature->clause;
            })) {
            continue;
        }
        if (function.owner == owner) {
            return &function;
        }
        if (!chosen) {
            chosen = &function;
        }
    }
    return chosen;
}

// The make-block function a receiver call binds when it does not spell out
// every parameter in order (labels may name any subset, and defaulted
// parameters may be left out): the one whose clause the checker selected.
// Of several modules' extensions of that type at that arity, the call
// enters by the first in module-path order that takes its labels, which
// forwards to the rest (see `nextExtendingModule`).
auto Lowering::makeFunctionFor(const ast::DotCall& n) const -> const MakeFunction* {
    const auto* chosen = selectedMakeFunction(n);
    const ast::FunctionClause* selectedClause =
        chosen ? hir->selectedSignatureOf(n)->clause : nullptr;
    // A function with its own `:>` declaration is selected by that
    // declaration, which names no clause: the receiver type's own definition
    // of it at the declared arity answers, so `box.tagged("name")` for
    // `tagged :> String -> Atom -> String` fills `dir: Atom = :asc`.
    if (!chosen) {
        const auto* signature = hir->selectedSignatureOf(n);
        const auto found = makeFunctions.find(n.name);
        const auto owner = receiverOwner(n);
        if (!signature || signature->clause || owner.empty() || found == makeFunctions.end()) {
            return nullptr;
        }
        for (const auto& function : found->second) {
            if (function.owner != owner || !function.def) {
                continue;
            }
            for (const auto& clause : function.def->clauses) {
                if (ast::makeFunctionArity(clause) != signature->params.size()) {
                    continue;
                }
                if (chosen && chosen != &function) {
                    return nullptr;
                }
                chosen = &function;
                selectedClause = selectedClause ? selectedClause : &clause;
            }
        }
        if (!chosen) {
            return nullptr;
        }
    }
    const auto& selected = *selectedClause;
    // Every parameter given, in order: nothing to place.
    const auto positional = n.args.size() + (n.block ? 1 : 0);
    if (n.namedArgs.empty() && positional + 1 >= ast::makeFunctionArity(selected)) {
        return nullptr;
    }
    const auto found = makeFunctions.find(n.name);
    std::vector<std::string> labels;
    for (const auto& [label, _] : n.namedArgs) {
        labels.push_back(label);
    }
    const auto owner = chosen->owner;
    const MakeFunction* entry = chosen;
    for (const auto& function : found->second) {
        if (function.modulePath < entry->modulePath && function.owner == owner &&
            function.def->clauses[0].params.size() == selected.params.size() &&
            namedArgumentsFit(function.def->clauses[0], labels, positional)) {
            entry = &function;
        }
    }
    return entry;
}

// The slot of the record field the checker decided `value.field` reads
// (`decidedFieldReads`), as its 1-based tuple position: the name is not looked
// up at all, so a function or another type's make function that shares it
// cannot take the call (kexhq/kex#448, kexhq/kex#476, kexhq/kex#1326). Null
// for anything else, including a call the checker bound to a make function.
auto Lowering::decidedFieldPosition(const ast::DotCall& n) -> std::optional<int> {
    if (!n.receiver || n.mutating || !n.namedArgs.empty()) {
        return std::nullopt;
    }
    if (hir->resolvedTargetOf(n)) {
        return std::nullopt;
    }
    if (std::holds_alternative<ast::UpperIdentifier>(n.receiver->kind)) {
        return std::nullopt;
    }
    // The record read, as the checker decided it. Lowering used to work it
    // out again from the receiver's recorded type; every read that found
    // came from a field read the checker had already decided.
    const auto& target = hir->targetOf(n);
    if (target.kind != hir::TargetKind::FieldRead) {
        return std::nullopt;
    }
    const auto& recordName = target.owner;
    // A name this unit and an interface lay out differently says too little:
    // a local `ParseError` and the prelude's are both `ParseError` to the
    // checker, with the field at different positions. The accessor tells
    // them apart by tuple size. One layout, seen twice, is one record.
    if (conflictingRecordLayouts.count(recordName)) {
        return std::nullopt;
    }
    auto record = records.find(recordName);
    if (record == records.end()) {
        return std::nullopt;
    }
    const auto& fields = record->second.fields;
    const auto found = std::find(fields.begin(), fields.end(), n.name);
    if (found == fields.end()) {
        return std::nullopt;
    }
    return static_cast<int>(found - fields.begin()) + 2;
}

// `value.field` the checker decided is a read of a record's field: read the
// slot. Returns nullptr for anything else.
auto Lowering::staticFieldRead(const ast::DotCall& n) -> ExprPtr {
    if (n.parenthesized || !n.args.empty() || n.block) {
        return nullptr;
    }
    const auto position = decidedFieldPosition(n);
    if (!position) {
        return nullptr;
    }
    const auto& recordName = hir->targetOf(n).owner;
    const auto dot = recordName.rfind('.');
    const auto bare = dot == std::string::npos ? recordName : recordName.substr(dot + 1);
    if (ownsFunction(recordName, n.name) || ownsFunction(bare, n.name)) {
        return nullptr;
    }
    std::vector<Binding> binds;
    auto receiver = atomize(n.receiver, binds);
    auto read = fieldGet(std::move(receiver), *position);
    std::get<FieldGet>(read->node).type = typeOfField(recordName, n.name);
    return wrapLets(binds, std::move(read));
}

// `value.field(args)` the checker decided calls the function a record field
// holds: read the slot and apply what it holds to the arguments. The checker
// already let a function of the record's own `make` block take the name
// before the field, so no function is consulted here. Returns nullptr for
// anything else.
auto Lowering::staticFieldCall(const ast::DotCall& n) -> ExprPtr {
    if (n.args.empty() && !n.block) {
        return nullptr;
    }
    const auto position = decidedFieldPosition(n);
    if (!position) {
        return nullptr;
    }
    std::vector<Binding> binds;
    auto receiver = atomize(n.receiver, binds);
    auto function = atomize_ir(fieldGet(std::move(receiver), *position), binds);
    std::vector<ExprPtr> args;
    for (const auto& argument : n.args) {
        args.push_back(atomize(argument, binds));
    }
    if (n.block) {
        args.push_back(atomize(*n.block, binds));
    }
    auto call = std::make_unique<Expr>();
    call->node = CallIndirect{std::move(function), std::move(args), false};
    return wrapLets(binds, std::move(call));
}

// Whether `Type.name(...)` is a static call on a type of this unit. A
// function some OTHER type's `make` block declares does not make it one: a
// record anywhere gaining `empty` turned every `Headers.empty` — a module
// constant — into a call to a local `empty/1` nobody defined
// (kexhq/kex#476). A name no `make` block claims keeps the old reading.
auto Lowering::typeOwnsStaticFunction(const std::string& type, const std::string& function) const
    -> bool {
    if (!knownTypes.count(type) || !localFunctions.count(function)) {
        return false;
    }
    if (knownFns.count(mangleQualifiedMember(type, function))) {
        return true;
    }
    auto owners = makeFunctionOwners.find(function);
    if (owners == makeFunctionOwners.end()) {
        return true;
    }
    const auto canonical = ownerNameOf(type);
    return std::any_of(owners->second.begin(), owners->second.end(), [&](const std::string& owner) {
        return owner == canonical;
    });
}

// The owner a type's `make` functions are filed under, for a type as the
// checker names it: its identity (`Units.SI.SIPrefix`, `Box` for
// `Box<Integer>`), List's for `[String]`, Map's for `{K: V}`. The checker's
// type used to be compared to owner names as is, so `[String]` matched no
// owner and a resolved `parts.count` fell back to the bare dispatcher name.
auto Lowering::ownerNameOf(const std::string& type) const -> std::string {
    const auto test = typeTestOf(type);
    if (!test.writtenIdentity.empty()) {
        return test.writtenIdentity;
    }
    switch (test.form) {
        case semantic::TypeForm::List: return "List";
        case semantic::TypeForm::Map: return "Map";
        default: return type;
    }
}

// The receiver type the checker settled on for this call, "" when it did
// not: the resolved target's own first, then the receiver's static type.
auto Lowering::receiverOwner(const ast::DotCall& n) const -> std::string {
    if (const auto* resolved = hir->resolvedTargetOf(n);
        resolved && !resolved->localDispatchTypes.empty()) {
        return ownerNameOf(resolved->localDispatchTypes.front());
    }
    // A call the checker left to this unit's own `make` blocks
    // (ownerOfCall's ReceiverType): the type it decided answers it.
    if (const auto& target = hir->targetOf(n); target.kind == hir::TargetKind::MakeFunction) {
        return ownerNameOf(target.owner);
    }
    return "";
}

// A receiver call's explicit arguments in `function`'s parameter order:
// labels by name, positional arguments (then the block) in the slots left,
// and every slot still empty from its declared default.
auto Lowering::placeFunctionArguments(
    const ast::DotCall& n, const MakeFunction& function, std::vector<Binding>& binds)
    -> std::vector<ExprPtr> {
    const auto& clause = function.def->clauses[0];
    const auto pnames = clauseNames(&clause, {});
    std::vector<std::string> labels;
    for (const auto& [label, _] : n.namedArgs) {
        labels.push_back(label);
    }
    const auto placed = placeArguments(pnames, labels, n.args.size() + bool(n.block));
    std::vector<ExprPtr> slots(clause.params.size());
    for (size_t i = 0; i < n.namedArgs.size(); ++i) {
        if (placed.labelSlots[i] != PlacedArguments::npos) {
            slots[placed.labelSlots[i]] = atomize(n.namedArgs[i].second, binds);
        }
    }
    std::vector<ExprPtr> positional;
    for (const auto& arg : n.args) {
        positional.push_back(atomize(arg, binds));
    }
    if (n.block) {
        positional.push_back(atomize(*n.block, binds));
    }
    for (size_t k = 0; k < positional.size(); ++k) {
        if (placed.positionalSlots[k] != PlacedArguments::npos) {
            slots[placed.positionalSlots[k]] = std::move(positional[k]);
        }
    }
    fillDefaultSlots(
        function.modulePath.empty() ? n.name : function.modulePath + "." + n.name, slots, &clause);
    return slots;
}

} // namespace kex::ir

namespace kex::ir {

// The implementation the checker named (decideOperators): an imported one by
// its backend function, else this unit's own make block's (a distinct type's
// under its receiver-mangled name, since its erased value carries no tag a
// dispatcher could test). Negated for a `!=` the checker decided as the
// owner's `==`. Both operands are evaluated: an
// overloaded `&&` or `||` builds a value from both.
auto Lowering::lowerDecidedOperator(const ast::BinaryOp& n, const hir::Target& decision)
    -> ExprPtr {
    // The operator's own place, before its operands are lowered.
    const auto* at = currentLoc;
    const auto& implementation = decision.function;
    std::vector<Binding> binds;
    std::vector<ExprPtr> args;
    args.push_back(atomize(n.left, binds));
    args.push_back(atomize(n.right, binds));
    // `2 * z` as `z * 2` (kexhq/kex#894): the operands were taken left first,
    // and go to the right type's overload swapped.
    if (decision.swapped) {
        std::swap(args[0], args[1]);
    }
    auto call = std::make_unique<Expr>();
    // An imported implementation, as the checker named it; this unit's own
    // under the name it is emitted by: an erased distinct type's per-type
    // implementation where several types share the name.
    const auto local = ownerNameOf(decision.owner);
    // A trait's operator for a type declared and made in another unit
    // (`Kex.VERSION <= v`, Comparable's `<=` for the prelude's Kex.Version):
    // the checker names no import, the trait's default being no function of
    // the type's own, and this unit emits none, so a local call named no
    // function of this module. The type's module has it, and the prelude's
    // dispatcher reaches the prelude's types.
    const bool madeApart = decision.module.empty() && externalRecordNames.count(local) &&
                           !localTypeModules.count(local) &&
                           !definedFnArities.count(implementation + "/2");
    if (!decision.module.empty()) {
        call->node = Call{decision.module, implementation, 2, std::move(args), false};
    } else if (madeApart) {
        const auto owner = externalFunctionOwners.find(local);
        call->node = Call{
            owner != externalFunctionOwners.end() ? owner->second : names::kPreludeModule,
            implementation, 2, std::move(args), false};
    } else {
        const auto owners = makeFunctionOwners.find(implementation);
        const bool erased = owners != makeFunctionOwners.end() &&
                            std::ranges::find(owners->second, local) != owners->second.end() &&
                            distinctTypes.count(local);
        call->node = Call{
            std::string{},
            erased && collidingFunctions.count(implementation)
                ? mangleReceiverImplementation(implementation, local)
                : implementation,
            2, std::move(args), false};
    }
    call = locateLibraryCall(std::move(call), at);
    if (decision.negated) {
        call = intrin(Op::Not, one(std::move(call)));
    }
    return wrapLets(binds, std::move(call));
}

} // namespace kex::ir

namespace kex::ir {

// The receiver type's own implementation of `n.name`, as the checker
// decided it (MakeFunction, ModuleFunction), where the run-time dispatch cannot
// reach it. A distinct type's value is its erased backing value, so a guard
// never recognizes it (`"${x + y}"` on a Tuplex printed the bare pair); a
// module's free function over the module's OWN type shares a bare name
// another module may own (kexhq/kex#230: `conn.close` for a `TCP.Conn` went
// to a Client's `close`). Lowering only names what the checker chose.
auto Lowering::ownImplementationOf(const ast::DotCall& n) const -> OwnImplementation {
    if (!n.receiver || !n.namedArgs.empty() || n.block) {
        return {};
    }
    const auto& target = hir->targetOf(n);
    if (target.kind == hir::TargetKind::ModuleFunction) {
        const auto symbol = moduleFunctions.find(target.owner);
        if (symbol == moduleFunctions.end()) {
            return {};
        }
        return {OwnImplementation::Reason::ModuleFunction, symbol->second};
    }
    if (target.kind != hir::TargetKind::MakeFunction) {
        return {};
    }
    // Only an erased distinct value needs its implementation by name, and
    // only a name several types implement is emitted per type.
    const auto& m = n.name;
    const auto owner = ownerNameOf(target.owner);
    const auto owners = makeFunctionOwners.find(m);
    if (!collidingFunctions.count(m) || owners == makeFunctionOwners.end() ||
        !distinctTypes.count(owner) ||
        std::ranges::find(owners->second, owner) == owners->second.end()) {
        return {};
    }
    return {OwnImplementation::Reason::DistinctType, mangleReceiverImplementation(m, owner)};
}

} // namespace kex::ir
