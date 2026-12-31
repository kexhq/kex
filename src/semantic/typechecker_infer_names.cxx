// The type of an expression, by kind (TypeChecker::inferExpr): literals and names.
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "typechecker_internal.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::inferKind(const ast::Expr&, const ast::IntLiteral&) -> TypePtr {
    return Type::integer();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::FloatLiteral&) -> TypePtr {
    return Type::float64();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::StringLiteral& node) -> TypePtr {
    for (const auto& value : node.values) {
        if (value) {
            inferExpr(*value);
        }
    }
    return Type::string();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::BoolLiteral&) -> TypePtr {
    return Type::boolean();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::CharLiteral&) -> TypePtr {
    return Type::charT();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::AtomLiteral&) -> TypePtr {
    return Type::atom();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::TaggedLiteral& node) -> TypePtr {
    for (const auto& value : node.values) {
        if (value) {
            inferExpr(*value);
        }
    }
    return checkCall(
        node.tag, {Type::list(Type::string()), Type::list(Type::unknown())}, expr.location, false,
        nullptr, &expr);
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::Identifier& node) -> TypePtr {
    if (reportOtherFilesTopLevel(UndefinedKind::Name, node.name, expr.location)) {
        return Type::unknown();
    }
    if (rescueCannotSee(node.name, expr.location)) {
        return Type::unknown();
    }
    // A local binding is never a zero-parameter function, even an Unknown-typed one: `let root =
    // match JSON.parse(...)` must not take the type of some module's `let root -> String`, nor `let
    // manifest = ...` be the module's foul `manifest`.
    const bool boundLocally =
        std::any_of(m_scopeStack.begin(), m_scopeStack.end(), [&](const auto& scope) {
            return scope.get(node.name) != nullptr;
        });
    if (!boundLocally) {
        if (auto constant = constantDeclaration(node.name); !constant.empty()) {
            m_referencedConstants[&expr] = std::move(constant);
        }
    }
    // `from` was a slot's waiting caller; it is `sender` now, and only a slot that may answer later
    // has one.
    if (!m_currentSlot.empty() && !boundLocally) {
        if (node.name == "from") {
            error(diag::Code::SlotFrom, expr.location);
            return Type::unknown();
        }
        if (node.name == "sender" && !m_currentSlotReplies) {
            error(
                diag::Code::SlotSenderOutsideReply, expr.location,
                {{"why", m_inCastSlot ? ": an `async slot` has none, since nobody "
                                        "waits for its answer"
                                      : ""}});
            return Type::unknown();
        }
    }
    if (m_recordsNames && boundLocally) {
        if (const auto* binding = bindingOf(node.name); binding && binding->line > 0) {
            m_localDefinitions[&expr] = {expr.location.file, binding->line, binding->column};
        }
    }
    // A local function with no parameters, named bare, is called, as a top-level one is; `~name` is
    // the function (kexhq/kex#1192).
    if (const auto* binding = boundLocally ? bindingOf(node.name) : nullptr;
        binding && binding->calledBare) {
        return defaultedBareCall(expr, node.name);
    }
    auto type = lookupVar(node.name);
    // In a trait's default, a requirement named bare is the requirement, called on `this`: not some
    // implementer's zero-parameter function of that name, which BEAM lowered as a variable.
    if (!boundLocally && m_currentTrait && m_currentMakeType &&
        isThisPlaceholder(resolve(m_currentMakeType))) {
        if (auto own = ownFunctionOnThis(expr, node.name, {})) {
            return own;
        }
    }
    if (!boundLocally && (!type || std::holds_alternative<UnknownType>(resolve(type)->kind))) {
        // `let ids -> [String] = [...]` is a zero-parameter function, and naming it auto-calls it —
        // so the name has the declared result type. Left Unknown, `ids.reduce(...)` picked String's
        // `reduce` overload and typed each element as Char (#329). A function out of reach here (a
        // `using ..., only:` left it out, or it is private to its module) is not this name.
        if (bareFunctionReachable(node.name)) {
            // A bare name is a call (kexhq/kex#1164): one that needs arguments cannot be, and the
            // function as a value is `~name`, whatever its parameter count.
            if (auto called = bareNameCall(expr, node.name, bareFunctionArguments(node.name))) {
                return called;
            }
            // Called, so its effects are this code's (kexhq/kex#877).
            if (const auto* called = zeroParameterSignature(node.name)) {
                m_bareCalls[&expr] = *called;
            }
            if (auto result = zeroArgBindingResult(node.name)) {
                return result;
            }
            if (auto result = functionValueType(node.name)) {
                return result;
            }
        }
    }
    // Declared, but only private to a module this code is not in: `using Config` does not bring
    // `Config`'s private `secret` in, and the walker could not find it while BEAM could
    // (kexhq/kex#781). Known only by an unknown type, not by a binding of its own.
    if (!boundLocally && (!type || std::holds_alternative<UnknownType>(resolve(type)->kind)) &&
        !bareFunctionReachable(node.name) && privateElsewhere(node.name)) {
        reportUndefined(UndefinedKind::Name, node.name, expr.location);
        return Type::unknown();
    }
    // A sibling function of the `make` block being checked, named bare: called on `this`, as the
    // call form is (bareDotCall).
    if (!type && !boundLocally) {
        if (auto own = ownFunctionOnThis(expr, node.name, {})) {
            return own;
        }
        // One that needs more than `this` cannot be that call.
        if (auto called = bareNameCall(expr, node.name, ownFunctionArguments(node.name))) {
            return called;
        }
    }
    // A function of a module compiled apart, brought in bare by a `using`: declared, so not
    // undefined, and that function.
    if (!type && !boundLocally && bareNameDeclared(node.name)) {
        // A call there too (kexhq/kex#1164): `~name` is the function.
        if (auto called = bareNameCall(expr, node.name, apartFunctionArguments(node.name))) {
            return called;
        }
        if (auto function = functionValueType(node.name)) {
            return function;
        }
    }
    if (!type) {
        if (node.name == "new") {
            error(
                m_inMakeBlock && m_currentMakeType ? diag::Code::NewRequiresRecordReceiver
                                                   : diag::Code::NewRequiresRecordReceiverOrBinding,
                expr.location);
        } else if (
            node.name != "_" && !bareNameDeclared(node.name) &&
            !m_referencedConstants.contains(&expr)) {
            reportUndefined(UndefinedKind::Name, node.name, expr.location);
        }
        return Type::unknown();
    }
    return type;
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::UpperIdentifier& node) -> TypePtr {
    if (reportOtherFilesTopLevel(UndefinedKind::ConstructorOrType, node.name, expr.location)) {
        return Type::unknown();
    }
    if (auto constant = constantDeclaration(node.name); !constant.empty()) {
        m_referencedConstants[&expr] = std::move(constant);
    }
    if (auto imported = importedTypeOverPrelude(node.name)) {
        return Type::named(kex::names::kTypeRecord, {imported});
    }
    if (auto constructed = nullaryConstructorType(node.name)) {
        // A module's constructor: which module's, so a backend binds it by that rather than by its
        // own reading of the `using`s.
        if (const auto* adt = std::get_if<NamedType>(&constructed->kind);
            adt && kex::mangle::hasScope(adt->name)) {
            m_decidedCalls[&expr] = {CallKind::Constructor, adt->name};
        }
        return constructed;
    }
    auto type = lookupVar(node.name);
    // A built-in type's name reaches lookupVar through the globals that annotations resolve
    // against: as a value it is still a type name.
    const bool builtinName =
        type && type == m_globals.get(node.name) && builtinType(node.name) != nullptr;
    // A binding that says nothing (a module of the same name, `Binary`) does not hide the type the
    // name also is.
    const auto* unknownBinding = type ? std::get_if<UnknownType>(&resolve(type)->kind) : nullptr;
    const bool saysNothing =
        unknownBinding && !unknownBinding->written && namesKnownType(node.name);
    // A module is no value (#857): bound to nothing, `show(Math)` checked as Unknown, then printed
    // "" on the walker and `:Math` on BEAM, and `let bytes = Random` failed at the first use. Its
    // functions are reached through it, as receivers, which never come here.
    if ((!type || (unknownBinding && !unknownBinding->written)) && !namesKnownType(node.name) &&
        !nullaryConstructorType(node.name) && !constantType(node.name) &&
        builtinType(node.name) == nullptr && !bareTypeDeclared(node.name)) {
        const auto modulePath = resolveModulePath(node.name, "");
        const bool isModule =
            m_localModules.contains(modulePath) || m_importedModulePaths.contains(modulePath) ||
            (m_importedInterfaces &&
             (m_importedInterfaces->modules.contains(modulePath) ||
              m_importedInterfaces->modules.contains(names::moduleAtom(modulePath))));
        if (isModule) {
            error(diag::Code::ModuleUsedAsValue, expr.location, {{"name", node.name}});
            return Type::unknown();
        }
    }
    if (type && !builtinName && !saysNothing) {
        return type;
    }
    // A bare TYPE NAME used as a value (`x.to(Integer)`, `let t = String`) is a `Type<X>`: what a
    // `Type<T>` parameter takes.
    if (namesKnownType(node.name)) {
        // Only an opt-in module a `using` loads declares it (`Match` of `Regex.Match`): out of
        // reach here, as in an annotation (kexhq/kex#840). The walker has no such name.
        if (auto unreached = unreachedImportedTypes(node.name); !unreached.empty()) {
            ast::TypeName written;
            written.parts = {node.name};
            reportUnreachedType(written, unreached, expr.location);
            return Type::unknown();
        }
        // A type named as a value is that type's `Type` record (`Type<String>`), except `Void`,
        // which is the unit value.
        if (node.name == kex::names::kVoidType) {
            return Type::named(node.name);
        }
        const auto named = typeNamed(node.name, expr.location);
        return Type::named(kex::names::kTypeRecord, {named ? named : Type::named(node.name)});
    }
    if (auto constant = constantType(node.name)) {
        return constant;
    }
    // A constructor with payloads is no value of its own: named bare (`xs.map(Wrap)`), it was
    // "undefined", or, under the `using` that brings it in, to be brought in with that `using`.
    if (const auto arity = constructorArityInScope(node.name); arity && *arity > 0) {
        if (*arity == 1) {
            error(
                diag::Code::ConstructorUsedAsValueOneValue, expr.location,
                {{"name", node.name}, {"block", "{ |x| " + node.name + "(x) }"}});
        } else {
            error(
                diag::Code::ConstructorUsedAsValue, expr.location,
                {{"name", node.name},
                 {"count", std::to_string(*arity)},
                 {"block", "{ |x| " + node.name + "(x, …) }"}});
        }
        return Type::unknown();
    }
    // A trait names what values have, not a value (`IO.inspect(Monad)`).
    if (const auto trait = resolveTraitReference(node.name, m_currentModulePath, nullptr, false);
        m_traits.get(trait)) {
        error(diag::Code::TraitUsedAsValue, expr.location, {{"name", node.name}});
        return Type::unknown();
    }
    if (!reportConstructorOutOfScope(node.name, expr.location) && !bareNameDeclared(node.name)) {
        reportUndefined(UndefinedKind::ConstructorOrType, node.name, expr.location);
    }
    return Type::unknown();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::ThisExpr&) -> TypePtr {
    // Inside a make block, `this` / `@field` has the record type.
    if (m_currentMakeType) {
        return m_currentMakeType;
    }
    // Anywhere else there is no receiver to bind. A module-level `let` mentioning `this` used to
    // pass here as Unknown and fail only in the backends — erlc rejecting it as an unbound
    // variable, the walker misreporting a sibling member — so the checker says it where it is
    // written (kexhq/kex#293).
    error(diag::Code::ThisWithoutReceiver, expr.location);
    return Type::unknown();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::ErrorNode&) -> TypePtr {
    return Type::unknown();
}

} // namespace kex::semantic
