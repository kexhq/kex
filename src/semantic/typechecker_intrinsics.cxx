// Compile-time intrinsics (intrinsics.hxx): the registry, and the checker's
// handler for each entry.
#include "typechecker.hxx"
#include "../common/name_case.hxx"
#include "../common/well_known.hxx"
#include "../ast/walk.hxx"
#include "../common/mangle.hxx"
#include "../common/source_name.hxx"
#include "resolve_core.hxx"

#include <algorithm>
#include <functional>
#include <set>
#include <tuple>

namespace kex::semantic {

auto findCompileTimeIntrinsic(std::string_view name, std::size_t arity)
    -> const CompileTimeIntrinsic* {
    static const CompileTimeIntrinsic intrinsics[] = {
        {"Type.returnedBy", 1, &TypeChecker::checkTypeReturnedBy, nullptr},
        {"Type.of", 1, &TypeChecker::checkTypeOf, &TypeChecker::foldTypeOf},
        {"Process.spawn", 1, &TypeChecker::checkProcessSpawn, &TypeChecker::foldProcessSpawn},
        {"Supervisor.register", 1, nullptr, &TypeChecker::foldSupervisorRegister},
        {"as", 1, &TypeChecker::checkAs, nullptr},
        {names::kTypeTestCall, 1, &TypeChecker::checkIs, nullptr},
    };
    for (const auto& intrinsic : intrinsics) {
        if (intrinsic.name == name && intrinsic.arity == arity) {
            return &intrinsic;
        }
    }
    return nullptr;
}

// `Type.returnedBy(f)`: resolved entirely here — a function value carries no
// signature at runtime. The argument must NAME a function; an overloaded
// name has no single answer.
auto TypeChecker::checkTypeReturnedBy(const ast::Expr& expr, const ast::MethodCall& call)
    -> TypePtr {
    const auto& node = call;
    const auto* identifier = std::get_if<ast::Identifier>(&node.args[0]->kind);
    std::string functionName;
    if (identifier) {
        functionName = identifier->name;
    } else if (const auto* qualified = std::get_if<ast::MethodCall>(&node.args[0]->kind);
               qualified && qualified->args.empty() && qualified->receiver) {
        if (auto path = ast::writtenModulePath(*qualified->receiver)) {
            functionName = kex::mangle::qualify(*path, qualified->method);
        }
    }
    std::vector<Signature> candidates;
    if (!functionName.empty()) {
        if (auto user = m_userSignatures.find(functionName); user != m_userSignatures.end()) {
            candidates = user->second;
        }
        if (candidates.empty()) {
            candidates = importedCandidateSignatures(functionName);
        }
    }
    if (candidates.empty()) {
        error(diag::Code::ReturnedByNeedsName, expr.location);
    } else if (candidates.size() > 1) {
        std::string signatures;
        for (const auto& candidate : candidates) {
            signatures += "\n\n" + displaySignature(functionName, candidate);
        }
        error(
            diag::Code::ReturnedByOverloaded, expr.location,
            {{"name", sourceName(functionName)}, {"signatures", signatures}});
    } else if (auto structured = structuredTypeOf(candidates.front().result)) {
        if (std::holds_alternative<ast::MethodCall>(node.args[0]->kind)) {
            m_decidedCalls[node.args[0].get()] = {CallKind::FunctionReference, functionName};
        }
        m_staticTypeOfCalls[&node] = {std::move(*structured), /*evaluateArgument=*/false};
    } else {
        error(
            diag::Code::ReturnedByNotConcrete, expr.location, {{"name", sourceName(functionName)}});
    }
    return Type::named(kex::names::kTypeRecord);
}

// `Type.of(Hello)` where `Hello` NAMES a type answers with that type, and
// `Type.of(f)` naming a function answers with its signature. Neither is a
// runtime value at all — the walker died on "Undefined identifier: Hello"
// while BEAM lowered it to an atom and reported `Atom`. Anything else is an
// ordinary value: null, and `foldTypeOf` records its checked type.
auto TypeChecker::checkTypeOf(const ast::Expr& expr, const ast::MethodCall& call) -> TypePtr {
    (void)expr;
    const auto& node = call;
    if (auto referenced = typeNameReference(*node.args[0])) {
        if (auto structured = structuredTypeOf(referenced)) {
            m_staticTypeOfCalls[&node] = {std::move(*structured), /*evaluateArgument=*/false};
            return Type::named(kex::names::kTypeRecord, {referenced});
        }
    }
    // An imported nullary constructor is also represented by a
    // companion function. `Type.of(Kinds.Red)` asks for the
    // constructor VALUE's ADT, not that function's signature.
    const auto* constructor = std::get_if<ast::MethodCall>(&node.args[0]->kind);
    const bool constructorValue =
        constructor && !constructor->method.empty() && kex::startsUppercase(constructor->method);
    if (auto signature = constructorValue ? nullptr : namedFunctionSignature(*node.args[0])) {
        StructuredType function;
        function.name = "Function";
        function.pure = !signature->isFoul;
        bool complete = true;
        for (const auto& param : signature->params) {
            auto structured = structuredTypeOf(param);
            if (!structured) {
                complete = false;
                break;
            }
            function.args.push_back(std::move(*structured));
        }
        if (complete) {
            if (auto result = structuredTypeOf(signature->result)) {
                function.args.push_back(std::move(*result));
                m_staticTypeOfCalls[&node] = {std::move(function), /*evaluateArgument=*/false};
                return Type::named(kex::names::kTypeRecord);
            }
        }
    }
    return nullptr;
}

// `Type.of(x)`: record what the CHECKER knows about the argument. A checked
// expression knows things the value cannot carry — the unused half of a
// Result, an empty list's element type — and both backends prefer this
// recording over asking the value. A nullary constructor is widened to its
// ADT (`Red` is a `Colour`).
auto TypeChecker::foldTypeOf(
    const ast::Expr& expr, const ast::MethodCall& call, const std::vector<TypePtr>& argTypes)
    -> void {
    (void)expr;
    const auto& node = call;
    // Widen constructor names to their ADT, through containers:
    // `[Red, Blue(2)]` is a `[Colour]`, not a `[Red]`. Type
    // ARGUMENTS are left alone — a phantom typestate parameter is
    // spelled with constructors too, and widening those erases the
    // distinction they exist to make.
    std::function<TypePtr(const TypePtr&)> widen = [&](const TypePtr& type) -> TypePtr {
        auto resolved = resolve(type);
        if (auto* named = std::get_if<NamedType>(&resolved->kind)) {
            if (const auto* owner = constructorOwner(*named); owner && *owner != named->name) {
                return Type::named(*owner);
            }
            return resolved;
        }
        if (auto* list = std::get_if<ListType>(&resolved->kind)) {
            return Type::list(widen(list->element));
        }
        if (auto* optional = std::get_if<OptionalType>(&resolved->kind)) {
            return Type::optional(widen(optional->inner));
        }
        if (auto* map = std::get_if<MapType>(&resolved->kind)) {
            return Type::map(widen(map->key), widen(map->value));
        }
        if (auto* tuple = std::get_if<TupleType>(&resolved->kind)) {
            std::vector<TypePtr> elements;
            for (const auto& element : tuple->elements) {
                elements.push_back(widen(element));
            }
            return Type::tuple(std::move(elements));
        }
        return resolved;
    };
    // A type value describes itself: `Type.of(as)` for `as: Type<User>` is
    // User's type, as it was when a type name was a bare token.
    auto subject = resolve(argTypes[0]);
    if (const auto* named = std::get_if<NamedType>(&subject->kind);
        named && named->name == kex::names::kTypeRecord && named->typeArgs.size() == 1) {
        subject = named->typeArgs.front();
    }
    if (auto structured = structuredTypeOf(widen(subject))) {
        m_staticTypeOfCalls[&node] = {std::move(*structured), true};
    }
}

} // namespace kex::semantic

namespace kex::semantic {

// `Process.spawn(Entries)`: the record's NAME, not a value of it. A bare type
// name is typed as the type it names (that is what lets `x.to(Integer)`
// dispatch), so this checked as a clean `Server<Entries>` and the server then
// started with the atom `Entries` as its state, dying on the first `@field`.
// Spawning takes the initial state, so say how to write one; the call is then
// typed by its signature as any other.
auto TypeChecker::checkProcessSpawn(const ast::Expr& expr, const ast::MethodCall& call) -> TypePtr {
    (void)expr;
    const auto* arg =
        call.args.front() ? std::get_if<ast::UpperIdentifier>(&call.args.front()->kind) : nullptr;
    if (arg && !lookupVar(arg->name) && !m_nullaryConstructors.contains(arg->name) &&
        m_recordFields.count(resolveRecordName(arg->name))) {
        error(
            diag::Code::SpawnPassesType, call.args.front()->location,
            {{"name", arg->name}, {"value", arg->name + " {}"}});
    }
    return nullptr;
}

// `Process.spawn(state)`: the server's slots live with the `serving` block
// of the state's type, so lowering needs that type to start it. Recorded as
// the call's decision, the owner empty while the state's type is not known
// (a server with no slots).
auto TypeChecker::foldProcessSpawn(
    const ast::Expr& expr, const ast::MethodCall& call, const std::vector<TypePtr>& argTypes)
    -> void {
    (void)call;
    if (argTypes.size() != 1) {
        return;
    }
    const auto state = resolve(argTypes.front());
    m_decidedCalls[&expr] = {
        CallKind::Builtin, isUndetermined(state) ? std::string{} : typeToString(state)};
}

// `Supervisor.register(X)`: its child starts a server of X, as `Process.spawn`
// does, so lowering needs X there too. Decided only once X is known; a
// generic one is the stdlib's own function, which says it cannot start one.
auto TypeChecker::foldSupervisorRegister(
    const ast::Expr& expr, const ast::MethodCall& call, const std::vector<TypePtr>& argTypes)
    -> void {
    // The type first; an `as:` or `key:` follows it.
    if (argTypes.empty()) {
        return;
    }
    const auto* kind = std::get_if<NamedType>(&resolve(argTypes.front())->kind);
    if (!kind || kind->name != kex::names::kTypeRecord || kind->typeArgs.size() != 1) {
        return;
    }
    const auto state = resolve(kind->typeArgs.front());
    if (isUndetermined(state) || std::holds_alternative<TypeVar>(state->kind)) {
        return;
    }
    // Each start builds the state from the defaults: a field without one
    // would fail every start, so it is refused here.
    const auto name = typeToString(state);
    auto required = m_requiredRecordFields.find(name);
    if (required == m_requiredRecordFields.end()) {
        required = m_requiredRecordFields.find(resolveRecordName(name));
    }
    if (required != m_requiredRecordFields.end() && !required->second.empty()) {
        std::vector<std::string> missing(required->second.begin(), required->second.end());
        std::sort(missing.begin(), missing.end());
        std::string fields;
        for (std::size_t i = 0; i < missing.size(); ++i) {
            fields += (i ? ", `" : "`") + missing[i] + "`";
        }
        const bool one = missing.size() == 1;
        error(
            diag::Code::RegisterNeedsDefaults, call.args.front()->location,
            {{"type", name},
             {"fields", fields},
             {"have", one ? "has" : "have"},
             {"them", one ? "it" : "them"}});
    }
    m_decidedCalls[&expr] = {CallKind::Builtin, typeToString(state)};
}

} // namespace kex::semantic

namespace kex::semantic {

// `value.as(Target)` is a total, compile-time checked conversion.
// Distinct types erase to their backing representation, so a
// compatible retag changes only the static type. String is the
// universal display target and is lowered to the existing total
// display conversion by both backends.
// A compile-time intrinsic (intrinsics.hxx): an ordinary signature could
// type it, but not refuse an incompatible representation.
auto TypeChecker::checkAs(const ast::Expr& expr, const ast::MethodCall& node) -> TypePtr {
    if (!node.args[0] || !node.namedArgs.empty() || node.block) {
        return nullptr;
    }
    std::unordered_map<std::string, TypePtr> targetGenerics;
    auto target = node.targetType ? resolveTypeExpr(*node.targetType, targetGenerics)
                                  : typeNameReference(*node.args[0]);
    if (!target) {
        error(diag::Code::AsNeedsTypeName, expr.location);
        return Type::unknown();
    }
    m_decidedCalls[&expr] = {CallKind::Conversion, typeToString(target)};
    // `"hello".as(Atom)` is the atom `:hello`, made at compile time —
    // so only from text the compiler can see. Atoms are never freed;
    // run-time text goes through `Atom.from` (makes one) or
    // `.to(Atom)` (finds an existing one), both explicit about it.
    if (typeToString(target) == kex::names::kAtomType) {
        const auto* literal =
            node.receiver ? std::get_if<ast::StringLiteral>(&node.receiver->kind) : nullptr;
        if (!literal || !literal->values.empty()) {
            error(diag::Code::AsAtomNeedsLiteral, expr.location);
        }
        return target;
    }
    auto source = node.receiver ? inferExpr(*node.receiver) : Type::unknown();
    // `(1, 2).as(List)` is the list `[1, 2]`: a tuple literal's elements are
    // all in sight, so they join into one element type as a list literal's
    // do. A tuple known only at run time keeps its per-position typing, and
    // `.items` or `.to(List)` is the conversion that says it gives that up.
    const auto* written =
        node.targetType ? std::get_if<ast::TypeName>(&node.targetType->kind) : nullptr;
    if (written && written->dotted() == kex::names::kListType &&
        std::holds_alternative<ListType>(resolve(target)->kind) &&
        std::holds_alternative<TupleType>(resolve(source)->kind)) {
        if (!node.receiver || !std::holds_alternative<ast::TupleExpr>(node.receiver->kind)) {
            error(diag::Code::AsListNeedsTupleLiteral, expr.location);
            return target;
        }
        TypePtr element = Type::unknown();
        for (const auto& type : std::get<TupleType>(resolve(source)->kind).elements) {
            element = joinElementType(element, type);
        }
        m_decidedCalls[&expr] = {CallKind::Conversion, kex::names::kListType};
        return Type::list(element);
    }
    const auto targetIsString = [](const TypePtr& type) {
        const auto* primitive = std::get_if<PrimitiveType>(&type->kind);
        return primitive && primitive->kind == PrimitiveType::String;
    };
    if (!targetIsString(target) && !representationsCompatible(source, target)) {
        error(
            diag::Code::AsCannotConvert, expr.location,
            {{"source", typeToString(source)}, {"target", typeToString(target)}});
    }
    // A sized integer is reached by `.to`, which answers None outside its
    // range; `.as` would let 200 be an Int8. Only a narrower sized integer
    // widens into it unchecked: an Int8 is an Int16.
    if (const auto* sized = std::get_if<SizedIntType>(&target->kind)) {
        const auto* from = std::get_if<SizedIntType>(&resolve(source)->kind);
        const bool widens = from && (from->isSigned == sized->isSigned
                                         ? from->bits <= sized->bits
                                         : !from->isSigned && from->bits < sized->bits);
        if (!widens) {
            error(diag::Code::AsNarrowsToSized, expr.location, {{"type", typeToString(target)}});
        }
    }
    return target;
}

} // namespace kex::semantic

namespace kex::semantic {

// `value.is?(T)`: whether the value is a `T`, or, for a trait, of a type that
// implements it. A trait is known by the types that claim it (`Discrete` is
// whichever types a `make` says are), so the test is one per implementor,
// decided here; both backends test those as a type pattern (`_ : T`) would.
// It narrows nothing: a `match` with a type pattern does that.
auto TypeChecker::checkIs(const ast::Expr& expr, const ast::MethodCall& node) -> TypePtr {
    if (!node.args[0] || !node.namedArgs.empty() || node.block) {
        return nullptr;
    }
    if (node.receiver) {
        inferExpr(*node.receiver);
    }
    std::string written;
    if (const auto* name = std::get_if<ast::UpperIdentifier>(&node.args[0]->kind)) {
        written = name->name;
    } else if (const auto* path = std::get_if<ast::MethodCall>(&node.args[0]->kind);
               path && path->args.empty() && path->receiver && !path->block) {
        if (const auto scope = ast::writtenModulePath(*path->receiver)) {
            written = kex::mangle::qualify(*scope, path->method);
        }
    }
    if (written.empty()) {
        error(diag::Code::IsNeedsTypeOrTrait, node.args[0]->location);
        return Type::boolean();
    }
    std::vector<std::string> tested;
    const auto traitIdentity = resolveTraitReference(written, m_currentModulePath, nullptr);
    const auto* trait = m_traits.get(traitIdentity);
    if (!trait) {
        trait = m_traits.lookup(written);
    }
    // `Integer` and `Float` are types as well as the traits their sized forms
    // share, and a value is tested against the type. Number has its own test
    // on both backends.
    const bool namesType =
        trait && (trait->name == kex::names::kIntegerType || trait->name == kex::names::kFloatType);
    if (trait && trait->name == kex::names::kNumberTrait) {
        tested = {trait->name};
    } else if (trait && !namesType) {
        // The other built-in traits hold by a type's shape (every value is
        // Showable), which the types claiming them in a `make` do not cover.
        if (TraitRegistry::isStructural(trait->name)) {
            error(diag::Code::IsTraitWithoutImplementors, expr.location, {{"trait", written}});
            return Type::boolean();
        }
        tested = m_traits.implementorsOf(trait->name);
    } else if (namesType || typeNamed(written, node.args[0]->location)) {
        tested = {written};
    } else {
        error(diag::Code::IsNeedsTypeOrTrait, node.args[0]->location);
        return Type::boolean();
    }
    std::string owner;
    for (const auto& type : tested) {
        owner += (owner.empty() ? "" : ",") + type;
    }
    m_decidedCalls[&expr] = {CallKind::TypeTest, owner};
    return Type::boolean();
}

// The module `written` names through a `using` in scope (`TLS` under `using
// Net.Socket`, `S` under `using Net.Socket, as: S`), when exactly one does.
auto TypeChecker::moduleThroughImports(
    const std::string& written, const std::function<bool(const std::string&)>& isModule) const
    -> std::optional<std::string> {
    std::vector<std::string> candidates;
    const auto consider = [&](const ImportSelection& import) {
        if (import.alias) {
            const auto& alias = *import.alias;
            if (written == alias || written.starts_with(alias + ".")) {
                const auto target = import.module + written.substr(alias.size());
                if (isModule(target)) {
                    candidates.push_back(target);
                }
            }
            return;
        }
        const auto root = written.substr(0, written.find('.'));
        const bool included = import.onlyNames.empty() ||
                              std::find(import.onlyNames.begin(), import.onlyNames.end(), root) !=
                                  import.onlyNames.end();
        const bool excluded =
            std::find(import.exceptNames.begin(), import.exceptNames.end(), root) !=
            import.exceptNames.end();
        if (included && !excluded && isModule(import.module + "." + written)) {
            candidates.push_back(import.module + "." + written);
        }
    };
    for (const auto& import : m_declarationImports) {
        consider(import);
    }
    for (const auto& scope : m_importScopeStack) {
        for (const auto& import : scope) {
            consider(import);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    if (candidates.size() == 1) {
        return candidates.front();
    }
    return std::nullopt;
}

// `X.module` (#857): the module `X` names, described. `module` is a keyword,
// so the member is the language's, not a function any module declares, and it
// follows only a module path: a value has no module.
auto TypeChecker::checkModuleInfoCall(const ast::Expr& expr, const ast::MethodCall& call)
    -> TypePtr {
    const auto written = call.receiver ? ast::writtenModulePath(*call.receiver) : std::nullopt;
    // A module that holds only modules (`Net.HTTP.WebSocket`, its functions in
    // `Net.HTTP.WebSocket.WebSocket`) is one too, though no table may list it
    // on its own.
    const auto isModule = [&](const std::string& path) {
        if (m_localModules.contains(path) || m_importedModulePaths.contains(path) ||
            (m_importedInterfaces &&
             (m_importedInterfaces->modules.contains(path) ||
              m_importedInterfaces->modules.contains(names::moduleAtom(path))))) {
            return true;
        }
        const auto prefix = path + ".";
        const auto parentOf = [&](const std::string& module) {
            return module.starts_with(prefix) || module.starts_with(names::moduleAtom(prefix));
        };
        return std::any_of(m_localModules.begin(), m_localModules.end(), parentOf) ||
               std::any_of(m_importedModulePaths.begin(), m_importedModulePaths.end(), parentOf) ||
               (m_importedInterfaces &&
                std::any_of(
                    m_importedInterfaces->modules.begin(), m_importedInterfaces->modules.end(),
                    [&](const auto& entry) { return parentOf(entry.first); }));
    };
    // `BEAM.module`, `BEAM.crypto.module`: the interop root, or an Erlang
    // module through it, which only a backend that calls BEAM code supports.
    // The walker answers `supported?` with `false`, so a program can test it
    // before calling (collectModuleInfos).
    const auto foreign = call.receiver ? ast::writtenForeignPath(*call.receiver) : std::string{};
    std::string resolved;
    if (!foreign.empty()) {
        resolved = foreign;
        m_foreignModuleInfoCalls.insert(&call);
    } else if (written) {
        // A module the build has not loaded yet is loaded for it, as for a
        // call into it.
        m_referencedModules.insert(resolveModulePath(*written, ""));
        if (auto nested = resolve_core::resolveInScopes(m_currentModulePath, *written, isModule)) {
            resolved = *nested;
        } else if (auto imported = moduleThroughImports(*written, isModule)) {
            resolved = *imported;
        } else if (const auto imported = resolveModulePath(*written, ""); isModule(imported)) {
            resolved = imported;
        } else if (isModule(*written)) {
            resolved = *written;
        }
    }
    for (const auto& arg : call.args) {
        if (arg) {
            inferExpr(*arg);
        }
    }
    if (resolved.empty() || !call.args.empty() || !call.namedArgs.empty() || call.block) {
        std::string name = written ? *written : std::string{};
        if (name.empty() && call.receiver) {
            if (const auto* identifier = std::get_if<ast::Identifier>(&call.receiver->kind)) {
                name = identifier->name;
            }
        }
        error(
            diag::Code::ModuleMemberNeedsModule, expr.location,
            {{"name", name.empty() ? std::string("this receiver") : name}});
        return Type::unknown();
    }
    // Each segment of the path names a module, and no value is built for it.
    for (const ast::Expr* segment = call.receiver.get(); segment;) {
        const auto path = ast::writtenModulePath(*segment);
        if (!path) {
            break;
        }
        m_decidedCalls[segment] = {CallKind::ModuleReference, *path};
        const auto* inner = std::get_if<ast::MethodCall>(&segment->kind);
        segment = inner ? inner->receiver.get() : nullptr;
    }
    m_moduleInfoCalls[&call] = resolved;
    m_decidedCalls[&expr] = {CallKind::Intrinsic, names::kModuleMember};
    return Type::named(names::kModuleRecord);
}

// `info.supports?(:f)` (#856): whether the module `info` describes can run its
// function `f` here. The atom names the function; on a literal `X.module` it
// must be one of `X`'s public functions. The
// receiver is a `Kex.Module`: written as `X.module`, or a name bound to one.
// Anything else is no call of this form, and is checked as any other.
auto TypeChecker::checkSupportsCall(const ast::Expr& expr, const ast::MethodCall& call) -> TypePtr {
    if (!call.receiver) {
        return nullptr;
    }
    const auto* literal = std::get_if<ast::MethodCall>(&call.receiver->kind);
    const bool literalModule = literal && literal->method == names::kModuleMember;
    if (!literalModule) {
        const auto* identifier = std::get_if<ast::Identifier>(&call.receiver->kind);
        const auto bound = identifier ? lookupVar(identifier->name) : nullptr;
        const auto* named = bound ? std::get_if<NamedType>(&resolve(bound)->kind) : nullptr;
        if (!named || named->name != names::kModuleRecord) {
            return nullptr;
        }
    }
    inferExpr(*call.receiver);
    const auto moduleFound =
        literalModule ? m_moduleInfoCalls.find(literal) : m_moduleInfoCalls.end();
    const std::string module =
        moduleFound != m_moduleInfoCalls.end() ? moduleFound->second : std::string("the module");
    // The function is named by a literal atom, `:connect`: plain data, as
    // Erlang's function_exported/3 and Ruby's respond_to? take it, so nothing
    // reads as a call. Only a literal can be checked against the module.
    const auto* atom =
        call.args.size() == 1 && call.namedArgs.empty() && !call.block && call.args.front()
            ? std::get_if<ast::AtomLiteral>(&call.args.front()->kind)
            : nullptr;
    if (!atom) {
        for (const auto& arg : call.args) {
            if (arg) {
                inferExpr(*arg);
            }
        }
        error(diag::Code::SupportsNeedsFunctionName, expr.location, {{"module", module}});
        return Type::boolean();
    }
    // An Erlang module's functions are not known here: `BEAM.crypto.module`
    // can name any of them.
    if (moduleFound != m_moduleInfoCalls.end() && !m_foreignModuleInfoCalls.contains(literal)) {
        const auto& path = moduleFound->second;
        bool declared = m_localModules.contains(path) &&
                        m_userSignatures.contains(kex::mangle::qualify(path, atom->name)) &&
                        !m_privateFreeFunctions.contains(path + "\n" + atom->name);
        if (!declared && m_importedInterfaces) {
            auto imported = m_importedInterfaces->modules.find(path);
            if (imported == m_importedInterfaces->modules.end()) {
                imported = m_importedInterfaces->modules.find(names::moduleAtom(path));
            }
            if (imported != m_importedInterfaces->modules.end()) {
                const auto& exports = imported->second.exports.get();
                const auto function = exports.find(atom->name);
                declared = function != exports.end() &&
                           std::any_of(
                               function->second.begin(), function->second.end(),
                               [](const ImportedFunction& f) {
                                   return !f.isConstructor && !f.isReceiverMethod;
                               });
            }
        }
        if (!declared) {
            error(
                diag::Code::SupportsUnknownFunction, call.args.front()->location,
                {{"module", path}, {"name", atom->name}});
            return Type::boolean();
        }
    }
    m_supportsCalls[&call] = atom->name;
    m_decidedCalls[&expr] = {CallKind::Intrinsic, names::kSupportsCall};
    return Type::boolean();
}

} // namespace kex::semantic

namespace kex::semantic {

namespace {

// The T of a `Type<T>`; null for any other type.
auto typeValueSubject(const TypePtr& type) -> TypePtr {
    const auto* named = type ? std::get_if<NamedType>(&type->kind) : nullptr;
    return named && named->name == kex::names::kTypeRecord && named->typeArgs.size() == 1
               ? named->typeArgs.front()
               : nullptr;
}

} // namespace

// Whether `source.to(target)` can answer anything but `None` for some value of
// `source`: by a `to` a `make` declares, or by the built-in conversions, which
// `Kex.Intrinsic.Fun.convertTo` does on both backends. True wherever either type
// is not known.
auto TypeChecker::mayConvert(const TypePtr& source, const TypePtr& target) -> bool {
    const auto from = distinctBacking(expandTypeAliases(resolve(source)));
    const auto to = distinctBacking(expandTypeAliases(resolve(target)));
    const auto unknown = [](const TypePtr& type) {
        return !type || isUndetermined(type) || isThisPlaceholder(type) ||
               std::holds_alternative<ConstrainedType>(type->kind) ||
               std::holds_alternative<TypeApp>(type->kind) ||
               std::holds_alternative<IntersectionType>(type->kind) ||
               std::holds_alternative<RecordType>(type->kind) ||
               std::holds_alternative<NeverType>(type->kind);
    };
    if (unknown(from) || unknown(to)) {
        return true;
    }
    // A distinct type's own `to`, or one for it, before those of its backing.
    if (declaresConversion(source, target) || declaresConversion(from, to)) {
        return true;
    }
    // A value of a trait's type is of whatever type implements it.
    for (const auto& type : {from, to}) {
        const auto* named = std::get_if<NamedType>(&type->kind);
        if (named && (named->name == kex::names::kAnyType || m_traits.get(named->name))) {
            return true;
        }
    }
    if (const auto* members = std::get_if<UnionType>(&from->kind)) {
        return std::any_of(members->members.begin(), members->members.end(), [&](const auto& type) {
            return mayConvert(type, target);
        });
    }
    if (std::holds_alternative<UnionType>(to->kind)) {
        return true;
    }
    // An optional converts what it holds: `Just("10").to(Integer)`.
    if (const auto* optional = std::get_if<OptionalType>(&from->kind)) {
        return mayConvert(optional->inner, target);
    }
    const auto primitive = [](const TypePtr& type, PrimitiveType::Kind kind) {
        const auto* found = std::get_if<PrimitiveType>(&type->kind);
        return found && found->kind == kind;
    };
    const auto named = [](const TypePtr& type, const std::string& name) {
        const auto* found = std::get_if<NamedType>(&type->kind);
        return found && found->name == name;
    };
    if (primitive(to, PrimitiveType::String)) {
        return true;
    }
    const bool text = primitive(from, PrimitiveType::String);
    const bool integer =
        primitive(from, PrimitiveType::Integer) || std::holds_alternative<SizedIntType>(from->kind);
    const bool floating = std::holds_alternative<SizedFloatType>(from->kind);
    if (primitive(to, PrimitiveType::Integer)) {
        return text || integer || floating || primitive(from, PrimitiveType::Char);
    }
    if (std::holds_alternative<SizedIntType>(to->kind)) {
        return integer;
    }
    if (const auto* sized = std::get_if<SizedFloatType>(&to->kind)) {
        return !sized->written && sized->bits == 64 && (text || integer || floating);
    }
    if (primitive(to, PrimitiveType::Bool)) {
        return primitive(from, PrimitiveType::Bool);
    }
    if (primitive(to, PrimitiveType::Atom)) {
        return text || primitive(from, PrimitiveType::Atom);
    }
    if (named(to, kex::names::kBinaryType)) {
        return text || named(from, kex::names::kBinaryType);
    }
    if (std::holds_alternative<ListType>(to->kind)) {
        return std::holds_alternative<ListType>(from->kind) ||
               std::holds_alternative<TupleType>(from->kind) || named(from, kex::names::kRangeType);
    }
    return false;
}

auto TypeChecker::declaresConversion(const TypePtr& source, const TypePtr& target) -> bool {
    auto candidates = importedCandidateSignatures(kex::names::kConversionFunction);
    // Interfaces read from source do not know the target of an unannotated
    // `to(Result)`, and leave some of those functions out: a record or a sum type
    // may declare any conversion then.
    const bool incomplete =
        std::any_of(candidates.begin(), candidates.end(), [](const Signature& candidate) {
            return candidate.params.size() > 1 &&
                   std::holds_alternative<UnknownType>(candidate.params[1]->kind);
        });
    if (incomplete && std::holds_alternative<NamedType>(expandTypeAliases(resolve(source))->kind)) {
        return true;
    }
    if (const auto own = m_methodSignatures.find(kex::names::kConversionFunction);
        own != m_methodSignatures.end()) {
        candidates.insert(candidates.end(), own->second.begin(), own->second.end());
    }
    // By the name a type value carries: `Optional` and `A?` are one type.
    const auto sameHead = [&](const TypePtr& left, const TypePtr& right) {
        const auto name = typeValueName(expandTypeAliases(resolve(left)));
        return !name.empty() &&
               resolveRecordName(name) ==
                   resolveRecordName(typeValueName(expandTypeAliases(resolve(right))));
    };
    return std::any_of(candidates.begin(), candidates.end(), [&](const Signature& candidate) {
        if (candidate.params.size() < 2 || isOpenType(candidate.params.front()) ||
            !sameHead(candidate.params.front(), source)) {
            return false;
        }
        // An unknown target may be this one.
        const auto wanted = typeValueSubject(candidate.params[1]);
        if (!wanted || candidate.params.size() != 2) {
            return !wanted;
        }
        if (isOpenType(wanted)) {
            // An optional's, for every target, converts what it holds.
            return !std::holds_alternative<OptionalType>(resolve(source)->kind);
        }
        return sameHead(wanted, target);
    });
}

auto TypeChecker::noteConversion(
    const ast::Expr* call,
    SourceLocation loc,
    const Signature& matched,
    const std::vector<TypePtr>& argTypes) -> void {
    // Only the prelude's `to` for every target: one a `make` declares for a
    // type it names is that type's conversion, and one of the program's own
    // may answer whatever it says.
    if (matched.clause || !matched.declaringModule.empty() || !matched.makeModule.empty() ||
        matched.params.size() != 2 || argTypes.size() != 2) {
        return;
    }
    // Not where the declared target is unknown: an interface read from source
    // leaves out that of an unannotated `to(Optional)`, and some of a type's
    // own `to`s with it, so that nothing says the conversion is missing.
    const auto declared = typeValueSubject(matched.params.back());
    const auto target = typeValueSubject(resolve(argTypes.back()));
    if (!declared || !std::holds_alternative<TypeVar>(declared->kind) || !target ||
        mayConvert(argTypes.front(), target)) {
        return;
    }
    m_conversionCalls.push_back({call, argTypes.front(), target, loc});
}

auto TypeChecker::reportNeverConverting() -> void {
    std::set<std::tuple<std::string, int, int>> reported;
    for (const auto& [call, source, target, loc] : m_conversionCalls) {
        if ((call && !m_selectedCallSignatures.contains(call)) || mayConvert(source, target) ||
            !reported.emplace(std::string(loc.file), loc.line, loc.column).second) {
            continue;
        }
        const auto from = resolve(source);
        const auto known = expandTypeAliases(from);
        const auto* list = std::get_if<ListType>(&known->kind);
        // `to(List)` names no element.
        const auto* wantedList = std::get_if<ListType>(&target->kind);
        const auto wanted = wantedList && isUndetermined(resolve(wantedList->element))
                                ? kex::names::kListType
                                : typeToString(target);
        const bool elementsDo =
            list && !isUndetermined(resolve(list->element)) && mayConvert(list->element, target);
        error(
            elementsDo ? diag::Code::NeverConvertsElement : diag::Code::NeverConverts, loc,
            {{"source", typeToString(from)}, {"target", wanted}});
    }
}

} // namespace kex::semantic
