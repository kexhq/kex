// The type of an expression, by kind (TypeChecker::inferExpr): operators.
#include "typechecker.hxx"
#include "typechecker_internal.hxx"
#include <algorithm>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::BinaryOp& node) -> TypePtr {
    auto leftType = node.left ? inferExpr(*node.left) : Type::unknown();
    auto rightType = node.right ? inferExpr(*node.right) : Type::unknown();
    // A plain number compares with a `Numeric` type's value as one of that type, on either side
    // (kexhq/kex#1412).
    if (comparesValues(node.op)) {
        if (auto lifted = liftedOperator(expr, node.op, leftType, rightType)) {
            return lifted;
        }
    }
    if (node.op == TokenType::EqEq || node.op == TokenType::NotEq) {
        checkNeverEqual(resolve(leftType), resolve(rightType), expr.location);
    }
    // The left operand is what a make-block function answers before its body is checked
    // (m_pendingResults). The built-in rules would type `price * 2` as the Integer on the right. So
    // the operator is applied once the body has answered, exactly as it would have been: the type's
    // own signature checks the right operand (`x + anotherType` used to pass), the built-in rules a
    // number, and a type with neither is an error. Until then the expression is itself a pending
    // result, which its outcome answers, so an annotation or a further operator on it is checked
    // too.
    if (const auto* pending = std::get_if<TypeVar>(&resolve(leftType)->kind);
        pending && m_pendingResultVars.count(pending->id) &&
        (node.op == TokenType::Plus || node.op == TokenType::Minus || node.op == TokenType::Star ||
         node.op == TokenType::Slash || node.op == TokenType::Percent ||
         node.op == TokenType::Caret)) {
        const std::string symbol(tokenTypeName(node.op));
        const auto op = node.op;
        const auto right = rightType;
        const auto location = expr.location;
        const auto result = freshTypeVar();
        const int resultId = std::get<TypeVar>(result->kind).id;
        m_pendingResultVars.insert(resultId);
        m_pendingChecks[pending->id].push_back([this, symbol, op, right, location,
                                                resultId](const TypePtr& answered) {
            const auto left = resolve(answered);
            TypePtr outcome = Type::unknown();
            if (traitDeclaresOperator(left, symbol)) {
                // A trait default: no signature of its own to apply, but declared.
            } else if (declaresOperatorFor(left, symbol)) {
                outcome = checkCall(
                    symbol, {left, right}, location,
                    /*isDotCall=*/true);
            } else if (
                !lacksBuiltinOperator(left, symbol) &&
                !lacksBuiltinOperator(resolve(right), symbol)) {
                outcome = inferBinaryOp(op, left, right, location);
            } else {
                error(
                    lacksBuiltinOperator(left, symbol) ? diag::Code::OperatorNotDefinedDeclareInMake
                                                       : diag::Code::OperatorNotDefined,
                    location,
                    {{"operator", symbol},
                     {"left", typeToString(left)},
                     {"right", typeToString(resolve(right))}});
            }
            answerPending(resultId, outcome);
        });
        return result;
    }
    const auto operatorName = [&]() -> std::string {
        switch (node.op) {
            case TokenType::Plus: return "+";
            case TokenType::Minus: return "-";
            case TokenType::Star: return "*";
            case TokenType::Slash: return "/";
            case TokenType::Percent: return "%";
            case TokenType::Caret: return "^";
            case TokenType::EqEq: return "==";
            case TokenType::NotEq: return "!=";
            case TokenType::LessThan: return "<";
            case TokenType::GreaterThan: return ">";
            case TokenType::LessEq: return "<=";
            case TokenType::GreaterEq: return ">=";
            case TokenType::AmpAmp: return "&&";
            case TokenType::PipePipe: return "||";
            default: return "";
        }
    }();
    if (!operatorName.empty()) {
        auto& visible = m_operatorImports[&expr];
        visible[operatorName] = importedCandidates(operatorName, leftType);
        if (node.op == TokenType::NotEq) {
            visible["=="] = importedCandidates("==", leftType);
        }
        if (node.op == TokenType::Plus || node.op == TokenType::Star) {
            m_swappedOperatorImports[&expr] = importedCandidates(operatorName, rightType);
        }
    }
    // Operators share make-function signatures with UFCS. Prefer a matching receiver/RHS overload,
    // but leave ordinary operators on the builtin inference path when no local signature applies.
    if (!operatorName.empty()) {
        // Numeric primitives always use the built-in operator. A trait-shaped unit overload such as
        // Watt * Hour must not capture Float * Float merely because both types also occur in
        // generic receiver tables loaded from the prelude. Resolved first: a parameter `limit > 3`
        // has already bound to Integer is still its type variable here, which satisfies nothing, so
        // `limit - 1` went on to the overloads and picked `Duration`'s (kexhq/kex#563).
        if (m_traits.satisfies(resolve(leftType), "Number") &&
            m_traits.satisfies(resolve(rightType), "Number")) {
            return inferBinaryOp(node.op, leftType, rightType, expr.location, node.right.get());
        }
        auto receiver = resolve(leftType);
        // A trait-bounded variable is still a variable. `n - 1` constrains `n` to `N: Number`
        // before `n * f(...)` is checked, and treating that as a concrete receiver let it match any
        // operator overload whose parameter a constrained type satisfies: `let fact(n) = n * fact(n
        // - 1)` picked up `make Period`'s `*(Integer) -> Period` and inferred `fact : Integer ->
        // Period`.
        const bool concreteReceiver = !std::holds_alternative<TypeVar>(receiver->kind) &&
                                      !std::holds_alternative<UnknownType>(receiver->kind) &&
                                      !std::holds_alternative<ConstrainedType>(receiver->kind);
        // An operator defined in a make block is visible either as a local declaration or — for the
        // prelude's own `Date + Duration` and friends — only through the imported interface.
        // Consulting just the local table sent every prelude operator down the builtin
        // numeric/string path below, which rejects any pair of differing types outright.
        bool ownsOperator = false;
        if (concreteReceiver) {
            auto declaredFor = [&](const std::string& name) {
                std::vector<Signature> signatures;
                for (auto& overload :
                     operatorOverloadsFor(leftType, name, importedCandidates(name, leftType))) {
                    signatures.push_back(std::move(overload.signature));
                }
                return signatures;
            };
            auto applies = [&](const Signature& signature) {
                return argMatchesParam(rightType, signature.params[1]);
            };
            auto owned = declaredFor(operatorName);
            ownsOperator = !owned.empty();
            // The operands as written: a literal selects a clause written with it (`m ^ 2` takes
            // `let ^(2)`). Only for a literal: the operands otherwise leave the report on the whole
            // expression, where it has been.
            const bool literalOperand =
                node.right && (std::holds_alternative<ast::IntLiteral>(node.right->kind) ||
                               std::holds_alternative<ast::AtomLiteral>(node.right->kind));
            const std::vector<const ast::Expr*> operands{node.left.get(), node.right.get()};
            if (std::any_of(owned.begin(), owned.end(), applies)) {
                return checkCall(
                    operatorName, {leftType, rightType}, expr.location,
                    /*isDotCall=*/true, nullptr, nullptr, literalOperand ? &operands : nullptr);
            }
            // `+` and `*` commute: with no overload of the left type taking the right operand, `2 *
            // z` is `z * 2`, through the right type's own overload for the left operand. A language
            // rule for every type, so no type can make the two differ (kexhq/kex#894).
            if (const auto swapped = swappedOperatorOverload(
                    operatorName, leftType, rightType,
                    importedCandidates(operatorName, rightType))) {
                return checkCall(
                    operatorName, {rightType, leftType}, expr.location,
                    /*isDotCall=*/true);
            }
            // A plain number meeting a `Numeric` type is lifted into it: `2 - z` is
            // `z.fromNumber(2) - z` (kexhq/kex#894).
            if (auto lifted = liftedOperator(expr, node.op, leftType, rightType)) {
                return lifted;
            }
            // `!=` with no overload of its own negates an overloaded `==`, which is only possible
            // when that `==` answers a Bool (kexhq/kex#486).
            auto contractName = operatorName;
            if (operatorName == "!=" && owned.empty()) {
                owned = declaredFor("==");
                contractName = "==";
                if (std::any_of(owned.begin(), owned.end(), applies)) {
                    auto equal = resolve(checkCall(
                        "==", {leftType, rightType}, expr.location,
                        /*isDotCall=*/true));
                    const bool undecided = isUndetermined(equal);
                    if (!undecided && !typesEqual(equal, Type::boolean())) {
                        error(
                            diag::Code::InequalityNotDerivable, expr.location,
                            {{"type", typeToString(resolve(leftType))},
                             {"result", typeToString(equal)}});
                    }
                    return Type::boolean();
                }
            }
            // The receiver's type overloads this operator, but for a different argument: a call the
            // overload's parameter refuses — `email == 5` against `==(value: String)`. Except that
            // two values of the same type still compare structurally: `let ==(value: String) ->
            // Cond` must not stop two Cols comparing. Only equality has a built-in answer for any
            // type to fall back on; a record has no built-in order.
            if (!owned.empty()) {
                const bool equality = operatorName == "==" || operatorName == "!=";
                const bool sameType =
                    argMatchesParam(rightType, leftType) && argMatchesParam(leftType, rightType);
                if (!(equality && sameType)) {
                    return checkCall(
                        contractName, {leftType, rightType}, expr.location,
                        /*isDotCall=*/true);
                }
            }
        }
        // A record or ADT has no built-in arithmetic or order, and neither has a value known only
        // by a trait. Without an operator of its own, `a - b` used to pass as the left operand's
        // type and fail only at run time: "Cannot subtract" on the walker, a bare `function_clause`
        // on BEAM. The same for `a < b`, and for `2 * a`, where the number on the left declares
        // nothing for the record. A trait default (`let +(other: This)` in the trait) is declared
        // for every implementor, but has no signature of its own for `owned` to find. One the
        // receiver's trait requires answers what the trait says: `first + second` under `+ :> This
        // -> Integer` is an Integer, not the trait (kexhq/kex#796).
        if (const auto answered =
                traitOperatorResult(receiver, operatorName, rightType, expr.location)) {
            return answered;
        }
        const bool arithmeticOrOrder =
            node.op == TokenType::Plus || node.op == TokenType::Minus ||
            node.op == TokenType::Star || node.op == TokenType::Slash ||
            node.op == TokenType::Percent || node.op == TokenType::Caret ||
            node.op == TokenType::LessThan || node.op == TokenType::GreaterThan ||
            node.op == TokenType::LessEq || node.op == TokenType::GreaterEq;
        const auto right = resolve(rightType);
        // A bound reached through a type variable was inferred, not declared: an unannotated `n`
        // passed to `IO.inspect` is bound to `Inspectable`, but `n * 2` beside it still says what
        // `n` is. Only an annotated `a: Showable` is known only by its trait.
        const bool inferredBound = std::holds_alternative<TypeVar>(leftType->kind) &&
                                   std::holds_alternative<ConstrainedType>(receiver->kind);
        const bool knownReceiver = !std::holds_alternative<TypeVar>(receiver->kind) &&
                                   !std::holds_alternative<UnknownType>(receiver->kind) &&
                                   !inferredBound;
        // A built-in `+` on both sides already says when they do not match ("requires matching
        // types"); the others do not check it, so `2 * point` needs saying here, and so does `1 +
        // point`, reported as the other operators report it (kexhq/kex#894).
        const bool builtinPlusReports = node.op == TokenType::Plus &&
                                        !lacksBuiltinOperator(receiver, operatorName) &&
                                        !lacksBuiltinOperator(right, operatorName);
        if (arithmeticOrOrder && knownReceiver && !ownsOperator && !builtinPlusReports &&
            !traitDeclaresOperator(receiver, operatorName) &&
            (lacksBuiltinOperator(receiver, operatorName) ||
             lacksBuiltinOperator(right, operatorName))) {
            const auto* bound = std::get_if<ConstrainedType>(&receiver->kind);
            const auto owner = bound ? bound->traitName : typeToString(receiver);
            const bool traitOwner = (bound || isTrait(owner)) && !primitiveNumberTrait(owner);
            // Only a named type has a make block to declare it in, and only the left one is worth
            // naming: in `3 + value` with a `Result` on the right, the fix is the `Result`, not a
            // `make Integer`.
            const bool nominal = lacksBuiltinOperator(receiver, operatorName) &&
                                 (bound || std::holds_alternative<NamedType>(receiver->kind));
            error(
                !nominal     ? diag::Code::OperatorNotDefined
                : traitOwner ? diag::Code::OperatorNotDefinedDeclareInTrait
                             : diag::Code::OperatorNotDefinedDeclareInMake,
                expr.location,
                {{"operator", operatorName}, {"left", owner}, {"right", typeToString(right)}});
            return Type::unknown();
        }
    }
    return inferBinaryOp(node.op, leftType, rightType, expr.location, node.right.get());
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::UnaryOp& node) -> TypePtr {
    auto operandType = node.operand ? inferExpr(*node.operand) : Type::unknown();
    auto resolved = resolve(operandType);
    if (node.op == TokenType::Bang) {
        if (auto* tv = std::get_if<TypeVar>(&resolved->kind)) {
            unifyVar(tv->id, Type::boolean());
        } else if (
            !std::holds_alternative<UnknownType>(resolved->kind) &&
            !typesEqual(resolved, Type::boolean())) {
            error(
                diag::Code::LogicalNotRequiresBool, expr.location,
                {{"type", typeToString(resolved)}});
        }
        return Type::boolean();
    }
    if (node.op == TokenType::Minus) {
        // A type's own unary `-`: one taking only the receiver (`let -()`, `- : This -> This`), as
        // `-(other)` is the binary one (kexhq/kex#798).
        if (auto own = unaryOperatorResult(expr, resolved)) {
            return own;
        }
        // Unary negation requires a numeric operand.
        if (auto* tv = std::get_if<TypeVar>(&resolved->kind)) {
            unifyVar(tv->id, Type::constrained("N", "Number"));
        } else if (
            lacksBuiltinOperator(resolved, "-") ||
            (std::holds_alternative<PrimitiveType>(resolved->kind) && !isNumericType(resolved))) {
            // Negation is numbers only, on both backends: a record or ADT reached "Cannot negate"
            // on the walker and `badarith` on BEAM, with nothing said while checking, and so did a
            // String, Bool or Atom (`-"5"`, kexhq/kex#769).
            error(
                diag::Code::NegateRequiresNumber, expr.location,
                {{"type", typeToString(resolved)}});

            return Type::unknown();
        }
        // Negation is arithmetic, and arithmetic on a sized integer answers an Integer
        // (kexhq/kex#847): `-Int8.MIN` is 128, and `-b` of a Byte is no Byte.
        if (std::holds_alternative<SizedIntType>(resolved->kind)) {
            return Type::integer();
        }
        return resolved;
    }
    return Type::unknown();
}

} // namespace kex::semantic
