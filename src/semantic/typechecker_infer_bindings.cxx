// The type of an expression, by kind (TypeChecker::inferExpr): bindings, assignments and what a scope brings in.
#include "typechecker.hxx"
#include "analyzer.hxx"
#include "typechecker_internal.hxx"
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::LetExpr& node) -> TypePtr {
    if (hasNoValue(node.value.get())) {
        error(diag::Code::IfWithoutElseHasNoValue, node.value->location);
    }
    TypePtr branchExpectation;
    if (node.type && *node.type && node.value &&
        (std::holds_alternative<ast::IfExpr>(node.value->kind) ||
         std::holds_alternative<ast::MatchExpr>(node.value->kind) ||
         std::holds_alternative<ast::ThenElseExpr>(node.value->kind) ||
         std::holds_alternative<ast::ListExpr>(node.value->kind) || holdsFunction(*node.value))) {
        // Muted: declaredBindingType below reports a bad annotation.
        std::vector<Diagnostic> muted;
        auto* const reported = std::exchange(m_diagnostics, &muted);
        std::unordered_map<std::string, TypePtr> generics;
        branchExpectation = resolveTypeExpr(**node.type, generics);
        // `Any` resolves to the unknown type, which every arm fits — the point of writing it. A
        // misspelled annotation does too, and is reported as one below.
        m_diagnostics = reported;
    }
    const auto outerExpectation = std::exchange(m_branchExpectation, branchExpectation);
    auto valueType = node.value ? inferExpr(*node.value) : Type::unknown();
    m_branchExpectation = outerExpectation;
    // A local `let UPPER = ...` binds the body's value, not the zero-arg function the parser wraps
    // it in (kexhq/kex#603): unwrap here so the annotation check and the binding below both see the
    // value's type.
    if (ast::isLocalConstantBind(node.pattern, node.value)) {
        auto resolvedValue = resolve(valueType);
        if (auto* func = std::get_if<FuncType>(&resolvedValue->kind)) {
            if (func->params.empty()) {
                valueType = func->result;
            }
        }
    }
    // `let xs: [Colour] = []` — the annotation is what the binding IS; the initializer only has to
    // be compatible with it. Binding the inferred type instead would defeat the reason for writing
    // one.
    auto declared = declaredBindingType(
        node.type, valueType, expr.location, node.value ? node.value.get() : nullptr);
    if (auto* varPat = std::get_if<ast::VarPattern>(&node.pattern->kind)) {
        // `x : Type.of(y)` on the line above `let x = 34`: a top-level binding is a synthetic-main
        // LetExpr, not a 0-arg function, so its declaration has to be matched here. Scoped to the
        // synthetic main, or a local `let` would pick up a global annotation that merely shares its
        // name.
        if (!declared && m_inSyntheticMain) {
            declared =
                declaredConstantType(varPat->name, valueType, expr.location, node.value.get());
        }
        // The number it binds, when known, for a divisor that is always 0 (kexhq/kex#702). A local
        // `let UPPER` binds its wrapper's body.
        std::optional<ConstantNumber> constant;
        if (node.value) {
            const ast::Expr* bound = node.value.get();
            if (ast::isLocalConstantBind(node.pattern, node.value)) {
                const auto& wrapper = std::get<ast::Lambda>(bound->kind);
                bound = wrapper.body.size() == 1 && !wrapper.rescue ? wrapper.body.front().get()
                                                                    : nullptr;
            }
            if (bound) {
                constant = constantNumber(*bound);
            }
        }
        // At the name as written (`let total`), not the statement's start.
        declareVar(
            varPat->name, declared ? declared : valueType,
            /*isVar=*/false, expr.location, node.pattern->location, constant,
            ast::isLocalNullaryFunction(node.pattern, node.value));
        // For tooling, as a pattern's names are: hover on the name answers for the binding, not for
        // some same-named function.
        m_patternBindings.push_back(
            {varPat->name, node.pattern->location, declared ? declared : valueType});
        // Record `f`'s origin when bound to a bare `~greet` capture (no partial application, no
        // operator, no module prefix) so a later named-argument call through `f` can find `greet`'s
        // real parameter names (kexhq/kex#309). Any other kind of binding for this name clears a
        // stale entry.
        if (const auto* curry =
                node.value ? std::get_if<ast::CurryExpr>(&node.value->kind) : nullptr;
            curry && curry->argGroups.empty() && !curry->isOperator && curry->module.empty()) {
            m_curryOrigin[varPat->name] = curry->name;
        } else {
            m_curryOrigin.erase(varPat->name);
        }
    } else if (node.pattern) {
        const auto outer = std::exchange(m_patternIsParameter, node.parameter);
        bindDestructuredPattern(*node.pattern, valueType);
        m_patternIsParameter = outer;
    }
    return Type::voidType();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::VarExpr& node) -> TypePtr {
    if (hasNoValue(node.value.get())) {
        error(diag::Code::IfWithoutElseHasNoValue, node.value->location);
    }
    auto valueType =
        node.value ? emptyVarType(*node.value, inferExpr(*node.value)) : Type::unknown();
    auto declared = declaredBindingType(
        node.type, valueType, expr.location, node.value ? node.value.get() : nullptr);
    if (auto* varPat = node.pattern ? std::get_if<ast::VarPattern>(&node.pattern->kind) : nullptr) {
        // At the name as written (`var p`): the statement starts at `var`, and definition led there
        // (`make fuzz-lsp`).
        declareVar(
            varPat->name, declared ? declared : valueType,
            /*isVar=*/true, expr.location, node.pattern->location);
        // For tooling, as a pattern's names are: hover on the name answers for the binding, not for
        // some same-named function.
        m_patternBindings.push_back(
            {varPat->name, node.pattern->location, declared ? declared : valueType});
        // Same origin tracking as `let`, so a named-argument call through `var f = ~greet` finds
        // `greet`'s real parameter names (kexhq/kex#309).
        if (const auto* curry =
                node.value ? std::get_if<ast::CurryExpr>(&node.value->kind) : nullptr;
            curry && curry->argGroups.empty() && !curry->isOperator && curry->module.empty()) {
            m_curryOrigin[varPat->name] = curry->name;
        } else {
            m_curryOrigin.erase(varPat->name);
        }
    } else if (node.pattern) {
        const auto outer = std::exchange(m_patternBindsVar, true);
        bindDestructuredPattern(*node.pattern, valueType);
        m_patternBindsVar = outer;
    }
    return Type::voidType();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::AssignExpr& node) -> TypePtr {
    rescueCannotSee(node.name, expr.location);
    auto valueType = node.value ? inferExpr(*node.value) : Type::unknown();
    auto varType = lookupVar(node.name);
    if (varType) {
        m_assignmentTargetTypes[&expr] = varType;
    }
    // `new.age = ...` in a make block writes the value being built.
    else if (node.name == "new" && m_inMakeBlock && m_currentMakeType) {
        m_assignmentTargetTypes[&expr] = m_currentMakeType;
    } else if (node.name != "new" && !m_topLevelValueNames.contains(node.name)) {
        reportUndefined(UndefinedKind::Variable, node.name, expr.location);
    }
    if (const auto* binding = varType ? bindingOf(node.name) : nullptr;
        binding && !binding->isVar) {
        error(diag::Code::AssignToImmutable, expr.location, {{"name", node.name}});
    } else if (binding) {
        checkCapturedAssignment(expr, node.name);
    }
    if (!node.path.empty()) {
        if (node.path.size() != 1) {
            error(diag::Code::NestedFieldAssignment, expr.location);
            return Type::voidType();
        }
        auto resolvedVar = varType ? resolve(varType) : Type::unknown();
        auto* named = std::get_if<NamedType>(&resolvedVar->kind);
        auto record = named ? findRecordFields(*named) : m_recordFields.end();
        if (record == m_recordFields.end()) {
            error(diag::Code::FieldAssignmentNeedsRecord, expr.location);
            return Type::voidType();
        }
        auto field = record->second.find(node.path.front());
        if (field == record->second.end()) {
            error(
                diag::Code::RecordHasNoField, expr.location,
                {{"record", named->name}, {"field", node.path.front()}});
        } else if (
            !containsOpenType(valueType) && !containsOpenType(field->second) &&
            !argMatchesParam(valueType, field->second) &&
            !(node.value && literalCoercesTo(*node.value, field->second))) {
            typeMismatch(expr.location, field->second, valueType);
        }
        // Only a field the record has: past the end there is no type to read, and reading one
        // crashed the checker on a garbled `new.balance = 1` (found by `make fuzz-lsp`).
        if (node.value && field != record->second.end()) {
            settleLiterals(*node.value, field->second);
        }
        // The updated record, as both backends answer it.
        return m_valueAssignments.contains(&expr) ? varType : Type::voidType();
    }
    if (varType && !std::holds_alternative<UnknownType>(varType->kind) &&
        !std::holds_alternative<TypeVar>(varType->kind)) {
        if (node.value) {
            settleLiterals(*node.value, varType);
        }
        if (!argMatchesParam(valueType, varType) &&
            !(node.value && literalCoercesTo(*node.value, varType)) &&
            !std::holds_alternative<UnknownType>(valueType->kind) &&
            !std::holds_alternative<TypeVar>(valueType->kind)) {
            typeMismatch(expr.location, varType, valueType);
        } else {
            // The variable's type is what an open value assigned to it is (HM).
            unify(valueType, varType, /*bindRight=*/false);
            fixEmptyVar(varType, valueType);
        }
    }
    // The value assigned, as both backends answer it: `parent.send(total = total + i)` sends the
    // Integer (kexhq/kex#614).
    if (!m_valueAssignments.contains(&expr)) {
        return Type::voidType();
    }
    return varType && !std::holds_alternative<UnknownType>(varType->kind) ? varType : valueType;
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::UsingExpr& node) -> TypePtr {
    ImportSelection selection;
    selection.module += node.module.dotted();
    selection.onlyNames = node.onlyNames;
    selection.exceptNames = node.exceptNames;
    selection.alias = node.alias;
    selection.location = expr.location;
    if (node.body.empty()) {
        if (!m_importScopeStack.empty()) {
            pushImport(std::move(selection));
        }
        return Type::voidType();
    }
    pushScope();
    pushImport(std::move(selection));
    auto bodyType = inferScopedBody(node.body);
    popScope();
    return bodyType;
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::WithExpr& node) -> TypePtr {
    std::string capability = node.capability.dotted();
    // Only a declared capability may be replaced. Without this, any module is substitutable and the
    // keyword means nothing, and a typo binds nothing while the body still runs against the real
    // implementation — the silent-mock failure the feature exists to remove (kexhq/kex#180).
    auto actual = node.value ? resolve(inferExpr(*node.value)) : Type::unknown();
    if (!m_capabilities.count(capability)) {
        error(diag::Code::NotACapability, expr.location, {{"capability", capability}});
    } else if (
        !std::holds_alternative<UnknownType>(actual->kind) &&
        !std::holds_alternative<TypeVar>(actual->kind) && !satisfiesTrait(actual, capability)) {
        // The replacement has to provide what the capability declares.
        error(
            diag::Code::CapabilityReplacementMismatch, expr.location,
            {{"capability", capability}, {"type", typeToString(actual)}});
    }
    pushScope();
    auto bodyType = inferBody(node.body);
    popScope();
    return bodyType;
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::GeneratedDecl& node) -> TypePtr {
    // `let %name(...)` in compile-time code: what runs now is the name it computes. The template is
    // checked as the declaration it becomes, after expansion.
    if (node.name) {
        inferExpr(*node.name);
    }
    return Type::voidType();
}

} // namespace kex::semantic
