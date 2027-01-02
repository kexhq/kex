// The type of an expression, by kind (TypeChecker::inferExpr): a call written with a dot.
#include "../common/name_case.hxx"
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "../ast/walk.hxx"
#include "analyzer.hxx"
#include "typechecker_internal.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <cctype>
#include <functional>
#include <set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

// A module a call or a capture names by its path, for source discovery to load
// (`referencedModules`).
auto TypeChecker::noteReferencedModule(std::string dependencyPath) -> void {
    // A receiver chain can continue past the module into a constant or record field
    // (`Kex.VERSION.number`). If an interface identifies a module prefix, record that prefix
    // rather than asking source discovery to interpret VERSION as another module segment and
    // recompiling the prelude source.
    if (m_importedInterfaces) {
        auto candidate = dependencyPath;
        std::string interfaceModule;
        while (!candidate.empty()) {
            if (m_importedInterfaces->modules.count(candidate)) {
                interfaceModule = candidate;
                break;
            }
            // KexI source-module identities currently retain the backend's leading `Kex.`
            // (logical Kex.Interface is stored as Kex.Kex.Interface). Accept that identity at
            // this boundary so an automatic prelude module is still recognized as already
            // compiled.
            const auto backendPrefixed = names::moduleAtom(candidate);
            if (m_importedInterfaces->modules.count(backendPrefixed)) {
                interfaceModule = backendPrefixed;
                break;
            }
            const auto dot = candidate.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            candidate.resize(dot);
        }
        if (!interfaceModule.empty()) {
            dependencyPath = std::move(interfaceModule);
        }
    }
    // A capitalized segment may be a constant rather than a module:
    // `"${App.Forms.Credentials.SHORTEST}"`, whose `show` has the whole path as its receiver.
    const auto last = dependencyPath.substr(dependencyPath.rfind('.') + 1);
    if (std::none_of(last.begin(), last.end(), [](unsigned char c) { return std::islower(c); })) {
        recordWithOwner(m_referencedModules, dependencyPath);
    } else {
        m_referencedModules.insert(std::move(dependencyPath));
    }
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::DotCall& node) -> TypePtr {
    const auto expectedValue = std::exchange(m_branchExpectation, nullptr);
    // `X.module` and `info.supports?(:f)`: the compiler's own (#857, #856), never a function a
    // module declares.
    if (node.name == names::kModuleMember) {
        return checkModuleInfoCall(expr, node);
    }
    if (node.name == names::kSupportsCall) {
        if (auto checked = checkSupportsCall(expr, node)) {
            return checked;
        }
    }
    // `self.count` in a slot: `self` is the server, and the field is its state's, read as `@count`.
    if (const auto* self = !m_currentSlot.empty() && node.receiver && node.args.empty()
                               ? std::get_if<ast::Identifier>(&node.receiver->kind)
                               : nullptr;
        self && self->name == "self" && m_currentMakeType) {
        if (const auto* state = std::get_if<NamedType>(&resolve(m_currentMakeType)->kind)) {
            const auto record = findRecordFields(*state);
            if (record != m_recordFields.end() && record->second.contains(node.name)) {
                error(diag::Code::SelfStateField, node.receiver->location, {{"name", node.name}});
                return Type::unknown();
            }
        }
    }
    // `A.identity` with `A is Monoid` (§12 step 7): a call through a bounded type variable,
    // answered by the bound trait's requirement at that type. No value carries A, so the type
    // itself is passed to the function and the call dispatches on it.
    if (const auto* letter =
            node.receiver ? std::get_if<ast::UpperIdentifier>(&node.receiver->kind) : nullptr) {
        if (const auto bound = m_bodyTypeVars.find(letter->name); bound != m_bodyTypeVars.end()) {
            if (auto answered = boundTypeCall(bound->second, node)) {
                m_typeVariableReceivers[&expr] = letter->name;
                answerThroughTypeDispatcher(expr, node);
                return answered;
            }
            if (auto answered = letterReceiverCall(expr, node, bound->second)) {
                return answered;
            }
        }
        if (auto answered = namedConstructorCall(letter->name, expr, node)) {
            return answered;
        }
    }
    // `x.push!(v)` rebinds `x`, so `x` has to be a `var`. A receiver that is no name at all (`[3,
    // 1].sort!`, `xs.map(f).sort!`) has nothing to rebind: both backends failed it at run time with
    // "'!' requires a variable binding" (kexhq/kex#770).
    if (const auto* ident = node.mutating && node.receiver
                                ? std::get_if<ast::Identifier>(&node.receiver->kind)
                                : nullptr) {
        if (const auto* binding = bindingOf(ident->name); binding && !binding->isVar) {
            error(diag::Code::BangOnImmutable, expr.location, {{"name", ident->name}});
        }
    } else if (node.mutating && node.receiver) {
        error(diag::Code::BangOnNonVariable, expr.location, {{"name", node.name}});
    }
    // Local module constructors use the same namespace syntax as module constants. Imported
    // constructors are ordinary typed module exports and continue through checkCall below.
    if (node.args.empty() && node.namedArgs.empty() && !node.block && node.receiver) {
        // `Shades.Tint()` calls a constructor that takes values with none: the walker built it
        // without its payload and BEAM had no function of that arity.
        const auto checkEmptyCall = [&](std::size_t arity) {
            if (!node.parenthesized || arity == 0) {
                return;
            }
            if (arity == 1) {
                error(
                    diag::Code::ConstructorArityOne, expr.location,
                    {{"name", node.name}, {"given", "0"}});
            } else {
                error(
                    diag::Code::ConstructorArity, expr.location,
                    {{"name", node.name}, {"count", std::to_string(arity)}, {"given", "0"}});
            }
        };
        std::function<std::optional<std::string>(const ast::Expr&)> localModulePath;
        localModulePath = [&](const ast::Expr& receiver) -> std::optional<std::string> {
            if (const auto* root = std::get_if<ast::UpperIdentifier>(&receiver.kind)) {
                return root->name;
            }
            const auto* segment = std::get_if<ast::DotCall>(&receiver.kind);
            if (!segment || !segment->receiver || !segment->args.empty() ||
                !segment->namedArgs.empty() || segment->block) {
                return std::nullopt;
            }
            auto parent = localModulePath(*segment->receiver);
            return parent ? std::optional<std::string>{*parent + "." + segment->name}
                          : std::nullopt;
        };
        if (auto path = localModulePath(*node.receiver)) {
            if (const auto* constructor = m_constructors.inModule(*path, node.name);
                // The program's own modules: an imported one's constructor is its module's exported
                // function.
                constructor && constructor->declaredHere) {
                {
                    if (!constructor->isPublic && m_currentModulePath != *path) {
                        error(
                            diag::Code::PrivateNameAccess, expr.location,
                            {{"name", node.name}, {"module", *path}});
                    }
                    checkEmptyCall(constructor->arity);
                    m_decidedCalls[&expr] = {CallKind::Constructor, constructor->adt};
                    // A constructor reached through its full module path retains its defining ADT
                    // even when the current file did not import that ADT's bare name. This matters
                    // for reified constants containing nested records. Spelled out, a nullary
                    // constructor is its ADT's variant, the type its bare name has where it is in
                    // scope.
                    if (constructor->arity == 0) {
                        return Type::variantOf(constructor->adt, node.name);
                    }
                    return Type::named(constructor->adt);
                }
            }
            // A module reached through an alias or its last segment (`Roles.Admin` under `using
            // Grants.Roles`, where `Roles` also names a record of that module), this unit's or an
            // imported one, names its constructor the same way.
            const auto resolved = [&]() -> std::string {
                if (auto module = resolveModulePath(*path, node.name); module != *path) {
                    return module;
                }
                // A `using` names a module by its alias, or by its last segments (`Grants.Roles` as
                // `Roles`).
                const auto answers = [&](const ImportSelection& import) {
                    return import.alias ? *import.alias == *path
                                        : import.module.ends_with("." + *path);
                };
                for (auto scope = m_importScopeStack.rbegin(); scope != m_importScopeStack.rend();
                     ++scope) {
                    for (const auto& import : *scope) {
                        if (answers(import)) {
                            return import.module;
                        }
                    }
                }
                for (const auto& import : m_declarationImports) {
                    if (answers(import)) {
                        return import.module;
                    }
                }
                return *path;
            }();
            if (resolved != *path) {
                if (const auto* constructor = m_constructors.inModule(resolved, node.name)) {
                    checkEmptyCall(constructor->arity);
                    m_decidedCalls[&expr] = {CallKind::Constructor, constructor->adt};
                    return constructor->arity == 0 ? Type::variantOf(constructor->adt, node.name)
                                                   : Type::named(constructor->adt);
                }
            }
        }
    }

    // Backend interop and the private intrinsic ABI are untyped until the intrinsic declaration
    // interface supplies their signatures. Never resolve these against same-named public stdlib
    // functions.
    {
        const ast::Expr* r = node.receiver ? &*node.receiver : nullptr;
        // The path's segments, innermost first (`lists` of `BEAM.lists.reverse`).
        std::vector<const ast::Expr*> segments;
        while (r) {
            if (auto* mc = std::get_if<ast::DotCall>(&r->kind)) {
                // A segment with arguments is a call, and the path ends there: `.map` on
                // `Kex.Intrinsic.Type.fieldLayoutsOf(n)` is a call on its result, not a path
                // member.
                if (!mc->args.empty() || !mc->namedArgs.empty() || mc->block ||
                    mc->name == names::kModuleMember) {
                    break;
                }
                segments.push_back(r);
                r = mc->receiver ? &*mc->receiver : nullptr;
            } else {
                break;
            }
        }
        if (r) {
            if (auto* uid = std::get_if<ast::UpperIdentifier>(&r->kind)) {
                // The interop roots before `BEAM.` (kexhq/kex#346). Unchecked, a leftover
                // `Erlang.lists.reverse` passed the checker and died at runtime instead.
                const bool retiredRoot = (uid->name == kex::names::kErlangModule ||
                                          uid->name == kex::names::kElixirModule ||
                                          uid->name == kex::names::kGleamModule) &&
                                         !m_localModules.count(uid->name) &&
                                         !m_importedModulePaths.count(uid->name);
                if (retiredRoot) {
                    error(
                        uid->name == kex::names::kElixirModule ? diag::Code::RetiredElixirInterop
                                                               : diag::Code::RetiredInteropRoot,
                        r->location, {{"root", uid->name}});
                }
                // Decided by its path: an Erlang function, or a runtime primitive; each segment
                // names a module.
                std::string path = uid->name;
                std::vector<std::pair<const ast::Expr*, std::string>> segmentPaths;
                for (auto segment = segments.rbegin(); segment != segments.rend(); ++segment) {
                    path += "." + std::get<ast::DotCall>((*segment)->kind).name;
                    segmentPaths.emplace_back(*segment, path);
                }
                const bool intrinsic = names::isIntrinsicPath(path + "." + node.name);
                if (uid->name == names::kForeignRoot || retiredRoot || intrinsic) {
                    for (const auto& a : node.args) {
                        if (a) {
                            inferExpr(*a);
                        }
                    }
                    for (const auto& [_, a] : node.namedArgs) {
                        if (a) {
                            inferExpr(*a);
                        }
                    }
                    if (node.block) {
                        inferExpr(**node.block);
                    }
                    for (const auto& [segment, segmentPath] : segmentPaths) {
                        m_decidedCalls[segment] = {CallKind::ModuleReference, segmentPath};
                    }
                    m_decidedCalls[&expr] = {
                        intrinsic ? CallKind::Builtin : CallKind::Foreign, path + "." + node.name};
                    return Type::unknown();
                }
            }
        }
    }
    // Namespace call: `Integer.parse(s)` or `Web.Response.text(s)`. A chain made entirely of
    // uppercase segments is a qualified namespace, not a UFCS receiver value, so don't include it
    // as argTypes[0].
    std::string callName = node.name;
    // Only a direct uppercase receiver is unambiguously a namespace. For a qualified chain
    // (`Web.Response.text`) infer `Web.Response` as an Unknown receiver and let checkCall's
    // existing namespace heuristic drop it when the target arity requires that. This also preserves
    // value chains through static constructors/constants, such as
    // `Temperature.Fahrenheit(212).to(String)` and `Temperature.Freezing.to(String)`.
    auto isNamespaceReceiver = [](const ast::Expr& receiver) {
        return std::holds_alternative<ast::UpperIdentifier>(receiver.kind);
    };
    const auto importedModulePath = [](const ast::Expr& receiver) {
        return ast::writtenModulePath(receiver);
    };
    auto importedPath = node.receiver ? importedModulePath(*node.receiver) : std::nullopt;
    // The path exactly as written, before a `using` expands it.
    const auto writtenPath = importedPath;
    // A bare receiver segment (`Set.from(…)`) may name a module only under its qualified identity
    // (`Data.Set`) once a `using` brought it into scope unqualified — expand it before the
    // dependency/namespace checks below, which key everything off `*importedPath` (kexhq/kex#229).
    // Whether the module was found by its name alone (below): no other means reaches the function
    // then, so a missing one is an error.
    bool broughtByName = false;
    if (importedPath) {
        const auto written = *importedPath;
        importedPath = resolveModulePath(written, node.name);
        // Modules of one name are one namespace: under `using Culture`, `Float` is the prelude's
        // and `Culture.Float` alike, and `Float.parse(s, culture: hu)` runs the `parse` whose
        // parameters take its arguments (#869).
        if (auto fitting = sameNameModuleFitting(written, *importedPath, node)) {
            importedPath = *fitting;
        }
        // A name a member selects no module for (`URL.pa`, half typed, under `using URI`) is still
        // the module a `using` brings in under it, when exactly one does (`URI.URL`): completion
        // and navigation ask which module that is. Not when the name is that module itself: under
        // `using Complex`, `Complex.from` is the module's `from`, not a member of `Complex.Complex`
        // (the record's `make` block), and was left undecided, so typed as anything.
        const auto namesImportedModule = [&] {
            const auto exportsFunction = [&](const std::string& module) {
                const auto found = m_importedInterfaces->modules.find(module);
                return found != m_importedInterfaces->modules.end() &&
                       found->second.exports.contains(node.name);
            };
            if (exportsFunction(written) || exportsFunction(names::moduleAtom(written))) {
                return true;
            }
            const auto names = [&](const ImportSelection& import) {
                return !import.alias && import.module == written;
            };
            return std::any_of(m_declarationImports.begin(), m_declarationImports.end(), names) ||
                   std::any_of(
                       m_importScopeStack.begin(), m_importScopeStack.end(),
                       [&](const auto& scope) {
                           return std::any_of(scope.begin(), scope.end(), names);
                       });
        };
        if (*importedPath == written && m_importedInterfaces && !m_localModules.contains(written) &&
            !namesImportedModule()) {
            std::set<std::string> brought;
            const auto consider = [&](const ImportSelection& import) {
                // The module itself by its last segment: `Disk` under `using Pkg.Disk`. A function
                // it has was found above, so this one is missing, and the module's interface says
                // so (kexhq/kex#1556).
                if (const auto itself = m_importedInterfaces->modules.find(import.module);
                    !import.alias && kex::mangle::memberOf(import.module) == written &&
                    itself != m_importedInterfaces->modules.end() && itself->second.compiledApart &&
                    !node.name.empty() && !kex::startsUppercase(node.name)) {
                    brought.insert(import.module);
                }
                const auto root = written.substr(0, written.find('.'));
                if (!import.alias &&
                    ((!import.onlyNames.empty() &&
                      std::find(import.onlyNames.begin(), import.onlyNames.end(), root) ==
                          import.onlyNames.end()) ||
                     std::find(import.exceptNames.begin(), import.exceptNames.end(), root) !=
                         import.exceptNames.end())) {
                    return;
                }
                const auto child = import.alias
                                       ? (*import.alias == written ? import.module : std::string())
                                       : import.module + "." + written;
                if (const auto found = m_importedInterfaces->modules.find(child);
                    !child.empty() && found != m_importedInterfaces->modules.end() &&
                    !found->second.exports.empty()) {
                    brought.insert(child);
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
            if (brought.size() == 1) {
                importedPath = *brought.begin();
                broughtByName = true;
            }
        }
    }
    // And as a `using` expands it, before a re-export renames it.
    const auto expandedPath = importedPath;
    // A module re-exported under another's path (`export Numbers` in `module Toolkit`) is that
    // module: `Toolkit.Numbers.double`.
    if (importedPath) {
        if (const auto reexport = m_moduleReexports.find(*importedPath);
            reexport != m_moduleReexports.end()) {
            importedPath = reexport->second;
        }
    }
    // Each segment of that path, as written, that names a module this unit knows: a local one, an
    // imported one, or one the compiled interfaces describe. Anything else there is a constant or a
    // field (`Credentials.SHORTEST`, `Kex.VERSION.number`).
    const auto namesModule = [&](const std::string& path) {
        return m_localModules.contains(path) || m_moduleReexports.contains(path) ||
               m_importedModulePaths.contains(path) ||
               (m_importedInterfaces &&
                (m_importedInterfaces->modules.contains(path) ||
                 m_importedInterfaces->modules.contains(names::moduleAtom(path))));
    };
    // A record or sum type used as a namespace (`TCP.Endpoint.loopback`).
    const auto namesType = [&](const std::string& path) {
        const auto canonical = resolveRecordName(path);
        return m_recordFields.contains(canonical) || m_adtVariants.contains(path) ||
               (m_importedInterfaces &&
                (m_importedInterfaces->recordFieldNames.contains(path) ||
                 m_importedInterfaces->recordFieldNames.contains(canonical)));
    };
    if (writtenPath) {
        auto path = *writtenPath;
        // The same path as `using` expanded it (`URI.URL` for `URL`), while its tail is still the
        // written one.
        auto expanded = expandedPath && expandedPath->ends_with(writtenPath->substr(
                                            std::min(writtenPath->find('.'), writtenPath->size())))
                            ? *expandedPath
                            : *writtenPath;
        for (const ast::Expr* segment = node.receiver.get(); segment;) {
            const auto* call = std::get_if<ast::DotCall>(&segment->kind);
            if (!call) {
                // The first segment, a bare name (`Geo` in `Geo.area(2)`): the module it names is
                // what the name index attaches the call to.
                if (std::holds_alternative<ast::UpperIdentifier>(segment->kind) &&
                    namesModule(expanded)) {
                    m_decidedCalls[segment] = {CallKind::ModuleReference, expanded};
                }
                break;
            }
            if (namesModule(path)) {
                m_decidedCalls[segment] = {CallKind::ModuleReference, path};
            } else if (namesType(path)) {
                m_decidedCalls[segment] = {CallKind::TypeReference, path};
            }
            const auto dot = path.rfind('.');
            path.resize(dot == std::string::npos ? 0 : dot);
            const auto expandedDot = expanded.rfind('.');
            expanded.resize(expandedDot == std::string::npos ? 0 : expandedDot);
            segment = call->receiver.get();
        }
    }
    // `Shape.Box(3)`: a constructor is written with its module, never with its type (§16,
    // docs/modules.md). Neither backend has a `Shape` to call it through, so both failed it at run
    // time. A type in a module of its own name (`FS.Permission`) is that module, and a nested type
    // (`Type.Constructor`) is no constructor.
    if (writtenPath && !node.name.empty() && kex::startsUppercase(node.name) &&
        !namesType(*writtenPath + "." + node.name) && namesType(*writtenPath) &&
        !namesModule(*writtenPath) && (!importedPath || !namesModule(*importedPath))) {
        if (const auto written = constructorThroughType(*writtenPath, node.name)) {
            error(
                diag::Code::ConstructorThroughType, expr.location,
                {{"name", node.name}, {"type", *writtenPath}, {"written", *written}});
            for (const auto& a : node.args) {
                if (a) {
                    inferExpr(*a);
                }
            }
            for (const auto& [_, a] : node.namedArgs) {
                if (a) {
                    inferExpr(*a);
                }
            }
            if (node.block) {
                inferExpr(**node.block);
            }
            return Type::unknown();
        }
    }
    // A qualified type named as a value (`App.Models.User`, the argument of `select(as: Type<T>)`)
    // is a `Type<X>`, as a bare one is. A one-variant type named like its constructor (`type Null =
    // | Null` in `module JSON`) is that constructor as a value, as `Null` under `using JSON`
    // already was: `JSON.Null` gave the type, and `let v: JSON.Value = JSON.Null` was refused.
    const auto exportsNullaryConstructor = [&](const std::string& module) {
        if (!m_importedInterfaces) {
            return false;
        }
        const auto found = m_importedInterfaces->modules.find(module);
        if (found == m_importedInterfaces->modules.end()) {
            return false;
        }
        const auto exports = found->second.exports.find(node.name);
        return exports != found->second.exports.end() &&
               std::ranges::any_of(exports->second, [](const ImportedFunction& f) {
                   return f.isConstructor && f.signature.params.empty();
               });
    };
    if (writtenPath && node.args.empty() && node.namedArgs.empty() && !node.block &&
        !node.name.empty() && kex::startsUppercase(node.name) &&
        !exportsNullaryConstructor(importedPath ? *importedPath : *writtenPath)) {
        if (const auto full = *writtenPath + "." + node.name; namesType(full)) {
            m_decidedCalls[&expr] = {CallKind::TypeReference, full};
            return Type::named(kex::names::kTypeRecord, {Type::named(resolveRecordName(full))});
        }
    }
    // Keep the syntactic qualified module path even when it is not in the prebuilt interface
    // registry. Source modules are discovered from these references before their interfaces exist
    // (for example, `Tey.Git.execute()` must cause tey/git.kex to load). The module resolver later
    // discards paths that do not map to a source module, so ordinary static/type namespaces remain
    // safe. A constant is a value, whatever file has its name: `OPTIONS.count` loaded options.kex
    // (kexhq/kex#1668).
    if (importedPath && !startsAtConstant(*node.receiver)) {
        noteReferencedModule(*importedPath);
    }
    bool isImportedNamespace = importedPath && m_importedInterfaces &&
                               m_importedInterfaces->modules.count(*importedPath) > 0;
    bool isNamespaceCall =
        node.receiver && (isNamespaceReceiver(*node.receiver) || isImportedNamespace);
    // A LOCAL nested module is qualified the same way: without this
    // `CollisionWeb.Server.build(7000)` checked as the bare name `build` and picked the prelude's
    // `Web.Server.build` — the two are indistinguishable there, both `Integer -> Server`, and the
    // imported one is listed first. Only when signatures really were published under that key, so
    // value chains through a static constructor (`Temperature.Fahrenheit(212)`) stay untouched.
    const bool isLocalNamespace =
        importedPath && m_localModules.contains(*importedPath) &&
        m_userSignatures.count(kex::mangle::qualify(*importedPath, node.name)) > 0;
    // ...and, being a namespace, its receiver is not an argument. A dotted local module
    // (`Tey.Commands`) is not a bare UpperIdentifier, so `isNamespaceReceiver` alone missed it and
    // the receiver was checked as argument 1: every argument after it was compared one parameter to
    // the right. That was invisible while the extra argument simply failed every arity (and an
    // Unknown receiver waved the call through unchecked), until a defaulted parameter made the
    // shifted count fit (kexhq/kex#408). So is a nested module whose constructor is called
    // (`Shop.Pricing.Pro(30)`): it has no signature of its own, and with the module as a value the
    // call was left to run time and its payload unchecked (kexhq/kex#1408).
    const bool isLocalConstructor = [&] {
        if (!importedPath || !m_localModules.contains(*importedPath)) {
            return false;
        }
        return m_constructors.inModule(*importedPath, node.name) != nullptr;
    }();
    isNamespaceCall = isNamespaceCall || isLocalNamespace || isLocalConstructor;
    // A namespace path that names nothing, or a local module without the member called. The resolve
    // pass leaves uppercase receivers to this checker, which only ever checked modules with a
    // compiled interface — so a call into a module that no longer exists (`Web.Server.build`,
    // removed by the network rewrite) checked cleanly and died at run time (kexhq/kex#408).
    if (writtenPath && importedPath) {
        if (auto problem = namespaceCallProblem(*writtenPath, *importedPath, node.name)) {
            error(problem->first, node.receiver->location, problem->second);
            for (const auto& a : node.args) {
                if (a) {
                    inferExpr(*a);
                }
            }
            for (const auto& [_, a] : node.namedArgs) {
                if (a) {
                    inferExpr(*a);
                }
            }
            if (node.block) {
                inferExpr(**node.block);
            }
            return Type::unknown();
        }
    }
    // A module with a compiled interface lists everything it exports,
    // so a name it does not export is a mistake the checker can name —
    // left alone, `Process.whereis` after the rename to `whereIs`
    // checked cleanly and failed only at run time, as an undefined
    // function of the unrelated `Feature.Process`.
    //
    // Only where the call names that module unambiguously: written in
    // full (`Process.whereis`), not reached through a `using` that
    // expanded it (`Router.build` for `Net.HTTP.Router`, whose members
    // are found by other means), and with no module of the program
    // that the same last segment could mean instead.
    const auto unambiguousImport = [&] {
        if (!writtenPath || (*writtenPath != *importedPath && !broughtByName)) {
            return false;
        }
        const auto dot = writtenPath->rfind('.');
        const auto last = dot == std::string::npos ? *writtenPath : writtenPath->substr(dot + 1);
        for (const auto& local : m_localModules) {
            if (local == last || local.ends_with("." + last)) {
                return false;
            }
        }
        return true;
    };
    // A function of the `make` block for the type the imported module is named like (`make Team do
    // let handle?(text)` in `App.Models.Team`, called `Team.handle?(text)` from a unit compiled
    // apart), which the interface files with the receiver functions, not the exports: its receiver
    // type, or null. Only that type's: the module's `make` for another type is that type's, not
    // reached through the module.
    const auto ownMakeReceiver = [&](const std::string& name) -> TypePtr {
        const auto functions = m_importedInterfaces->receiverFunctions.find(name);
        if (functions == m_importedInterfaces->receiverFunctions.end()) {
            return nullptr;
        }
        const auto own = kex::mangle::qualify(*importedPath, kex::mangle::memberOf(*importedPath));
        for (const auto& function : functions->second) {
            if (function.sourceModule != *importedPath || function.signature.params.empty()) {
                continue;
            }
            const auto& receiver = function.signature.params.front();
            const auto* named = std::get_if<NamedType>(&resolve(receiver)->kind);
            if (named && (named->name == own || resolveRecordName(named->name) == own)) {
                return receiver;
            }
        }
        return nullptr;
    };
    // The type the name stands for, where it is what a call is on.
    TypePtr aliasedType;
    // A function `make Type<X>` declares is called through X's name on the type value X, as
    // `t.origin` is on `t = Type.of(point)`: `Point.origin`, `Komplex.of(10, 22)` (`type Komplex =
    // (Number, Number)`), `Integer.zero`, `List.empty` of a `make Type<[A]>`. A name the scope
    // resolves to a module (`Table` under `using Shelf.Table, as: Table`) names that module,
    // whatever type shares its spelling, unless the module is the type's own and has no such
    // function.
    if (isNamespaceCall && !isLocalNamespace &&
        std::holds_alternative<ast::UpperIdentifier>(node.receiver->kind) &&
        !kex::startsUppercase(node.name) && [&] {
            const auto& written = std::get<ast::UpperIdentifier>(node.receiver->kind).name;
            const bool reachesType =
                isImportedNamespace
                    ? moduleNamesType(*importedPath) &&
                          !m_importedInterfaces->modules.at(*importedPath).exports.count(node.name)
                    : !namesModule(written);
            // A name that is a type, not a constant or a constructor spelled like one
            // (`PRESETS.get(key)`).
            return reachesType && namesKnownType(written) && !constantType(written) &&
                   !nullaryConstructorType(written);
        }()) {
        if (const auto named = typeNameReference(*node.receiver)) {
            if (const auto receiver = typeValueReceiver(named, node.name)) {
                isNamespaceCall = false;
                isImportedNamespace = false;
                aliasedType = receiver;
                m_calledTypeValues.insert(node.receiver.get());
            }
        }
    }
    // A `make` function of the type a module is named like, called through that name
    // (`String.length("ab")`, `Integer.abs(-3)`): the first argument is the receiver, as for
    // `List.first(xs)`. Taken as the module's own function, it was typed by nothing and undefined
    // on BEAM (kexhq/kex#896).
    bool typeOwnFunction = false;
    if (isImportedNamespace && !isLocalNamespace && unambiguousImport()) {
        const auto& module = m_importedInterfaces->modules.at(*importedPath);
        // Only a module's OWN interface is complete. A `using` also files a partial copy under the
        // bare name (`Router` for `Net.HTTP.Router`, which lacks the module's constants), and that
        // copy cannot say what the module does not have. `Kex.embed` is expanded before checking
        // (compiled/expand.cxx); one still here failed to expand, and says why itself.
        const bool compileTimeForm =
            *importedPath == names::kRuntimeRoot && node.name == names::kEmbedFunction;
        // A module named like a type (`Map`, beside `type Map<K, V>`) also answers that type's
        // static functions (`Map.get(m, k)`), which its interface does not list: a function of the
        // name whose receiver is that type. A function of the name on any other type is not it:
        // `Culture.named` checked clean on `Type.named`, and was undefined on both backends. The
        // type is the module's by its full name, the module's path or a type declared inside it: a
        // same-named type of another module (`Billing.User` for `Accounts.User`) is not it. Not by
        // the function's module: `Map.get` is declared outside `module Map`.
        const auto typeAnswers = [&](const std::string& name) {
            const auto inner =
                kex::mangle::qualify(*importedPath, kex::mangle::memberOf(*importedPath));
            const auto headOf = [&](const TypePtr& written) -> std::string {
                const auto type = resolve(written);
                if (const auto* named = std::get_if<NamedType>(&type->kind)) {
                    return resolveRecordName(named->name);
                }
                if (std::holds_alternative<MapType>(type->kind)) {
                    return "Map";
                }
                if (std::holds_alternative<ListType>(type->kind)) {
                    return "List";
                }
                return typeToString(type);
            };
            const auto takes = [&](const Signature& signature) {
                if (signature.params.empty()) {
                    return false;
                }
                const auto head = headOf(signature.params.front());
                return head == *importedPath || head == inner;
            };
            if (const auto own = m_receiverSignatures.find(name);
                own != m_receiverSignatures.end() &&
                std::any_of(own->second.begin(), own->second.end(), takes)) {
                return true;
            }
            const auto imported = m_importedInterfaces->receiverFunctions.find(name);
            return imported != m_importedInterfaces->receiverFunctions.end() &&
                   std::any_of(
                       imported->second.begin(), imported->second.end(),
                       [&](const ImportedFunction& function) { return takes(function.signature); });
        };
        typeOwnFunction = module.sourceModule == *importedPath && !compileTimeForm &&
                          moduleNamesType(*importedPath) && !module.exports.count(node.name) &&
                          typeAnswers(node.name) && !ownMakeReceiver(node.name);
        if (module.sourceModule == *importedPath && !compileTimeForm &&
            (!moduleNamesType(*importedPath) ||
             !(typeAnswers(node.name) || ownMakeReceiver(node.name))) &&
            !module.exports.count(node.name)) {
            std::vector<std::string> exported;
            for (const auto& [name, _] : module.exports) {
                exported.push_back(name);
            }
            std::sort(exported.begin(), exported.end());
            if (auto hint = closestName(node.name, exported); !hint.empty()) {
                error(
                    diag::Code::ModuleHasNoFunctionDidYouMean, expr.location,
                    {{"module", *importedPath}, {"name", node.name}, {"hint", hint}});
            } else {
                error(
                    diag::Code::ModuleHasNoFunction, expr.location,
                    {{"module", *importedPath}, {"name", node.name}});
            }
            for (const auto& a : node.args) {
                if (a) {
                    inferExpr(*a);
                }
            }
            for (const auto& [_, a] : node.namedArgs) {
                if (a) {
                    inferExpr(*a);
                }
            }
            if (node.block) {
                inferExpr(**node.block);
            }
            return Type::unknown();
        }
    }
    // A type's `make` function called through the type's name (`Parser.parse(text)`) takes the type
    // as its receiver, as both backends run it: an ordinary dot call, not a namespace one.
    bool throughTypeName = false;
    // `List.identity`: the type itself is the receiver (below).
    bool typeIsReceiver = false;
    // Through a structural alias (`Komplex.of(10, 22)`), the type the first argument must have: it
    // is the value the function is called on.
    TypePtr aliasShape;
    // The same through an alias read as the module (`Team.handle?(text)` under `using
    // App.Models.Team, as: Team`): a module named like its type, the function its `make` block's,
    // not an export. The alias names the module, so its type: never a constructor the same name
    // also reaches (`Command` of another module's `EventKind`).
    if (isNamespaceCall && isImportedNamespace && !isLocalNamespace &&
        std::holds_alternative<ast::UpperIdentifier>(node.receiver->kind) &&
        moduleNamesType(*importedPath) &&
        !m_importedInterfaces->modules.at(*importedPath).exports.count(node.name) &&
        namesType(std::get<ast::UpperIdentifier>(node.receiver->kind).name)) {
        aliasedType = ownMakeReceiver(node.name);
        if (aliasedType) {
            isImportedNamespace = false;
            isNamespaceCall = false;
            throughTypeName = true;
        }
    }
    if (isNamespaceCall && !isImportedNamespace && !isLocalNamespace &&
        std::holds_alternative<ast::UpperIdentifier>(node.receiver->kind)) {
        const auto& written = std::get<ast::UpperIdentifier>(node.receiver->kind).name;
        // A constant or a nullary constructor is a value, whatever its spelling: `LIMIT.abs`,
        // `Monday.name`, `STATUSES.map`.
        if (!namesModule(written) && !namesType(written) &&
            (constantType(written) || nullaryConstructorType(written))) {
            isNamespaceCall = false;
        }
        const auto canonical = resolveRecordName(written);
        // A `make` function of that type, this unit's or an imported unit's (`Boxes.Box`'s `named`,
        // with `using Boxes`).
        const auto ofThisType = [&](const Signature& function) {
            if (function.params.empty()) {
                return false;
            }
            const auto* receiver = std::get_if<NamedType>(&resolve(function.params.front())->kind);
            return receiver && resolveRecordName(receiver->name) == canonical;
        };
        const auto functions = m_receiverSignatures.find(node.name);
        const auto imported = importedCandidates(node.name);
        if (!namesModule(written) && namesType(written) &&
            !m_userSignatures.count(kex::mangle::qualify(written, node.name)) &&
            ((functions != m_receiverSignatures.end() &&
              std::any_of(functions->second.begin(), functions->second.end(), ofThisType)) ||
             std::any_of(imported.begin(), imported.end(), [&](const ImportedFunction* function) {
                 return ofThisType(function->signature);
             }))) {
            isNamespaceCall = false;
            throughTypeName = true;
        }
    }
    // A structural alias is no namespace of its own: `List.first(xs)` (`type List<X> = [X]`) is
    // `xs.first`, as both backends run it. So is a member a same-named module does not have:
    // `Map.get(m, k)` beside `module Map do let from ... end`.
    const bool structuralAlias =
        typeOwnFunction ||
        (isNamespaceCall && std::holds_alternative<ast::UpperIdentifier>(node.receiver->kind) &&
         [&] {
             const auto& written = std::get<ast::UpperIdentifier>(node.receiver->kind).name;
             const auto imported =
                 isImportedNamespace ? &m_importedInterfaces->modules.at(*importedPath) : nullptr;
             return !isLocalNamespace && !(imported && imported->exports.count(node.name)) &&
                    !(!imported && namesModule(written)) &&
                    !m_userSignatures.count(kex::mangle::qualify(written, node.name)) &&
                    (aliasNamed(written) ||
                     (m_importedInterfaces && m_importedInterfaces->typeAliases.count(written)));
         }());
    // Only a function is called on a value of the type. An uppercase member is a constructor or a
    // nested type: `Value.Text(s)` in a module whose `Value` is both a module and an alias of its
    // type (`type Value = Value.Value`) builds a `Value`.
    const bool aliasFunctionCall = structuralAlias && !kex::startsUppercase(node.name);
    // The type's name as written: a module path where a module inside the module is named like its
    // type (`Complex.Complex.fromNumber`, kexhq/kex#1492).
    const auto* bareReceiver = std::get_if<ast::UpperIdentifier>(&node.receiver->kind);
    const std::string writtenType =
        bareReceiver ? bareReceiver->name : writtenPath.value_or(std::string{});
    if (structuralAlias) {
        callName = node.name;
        // A function of the type that takes nothing but its receiver (`Monoid`'s `identity`) is
        // called through the type's name with no value at all: `List.identity`, `Map.identity`. The
        // receiver is then the type, as `Integer.identity`'s is; it was checked as a call of
        // `identity` with no arguments.
        const auto named = typeNamed(writtenType, expr.location);
        const auto shape = named ? expandTypeAliases(resolve(named)) : nullptr;
        aliasShape = shape;
        const auto freshOfShape = [&](const TypePtr& type) -> TypePtr {
            const auto receiver = resolve(type);
            if (std::holds_alternative<ListType>(receiver->kind) &&
                std::holds_alternative<ListType>(shape->kind)) {
                return Type::list(freshTypeVar());
            }
            if (std::holds_alternative<MapType>(receiver->kind) &&
                std::holds_alternative<MapType>(shape->kind)) {
                return Type::map(freshTypeVar(), freshTypeVar());
            }
            // `Integer.identity`: a type of no parameters is its own receiver.
            if (typeOwnFunction && typesEqual(shape, receiver)) {
                return shape;
            }
            return nullptr;
        };
        TypePtr typeReceiver;
        bool takesArguments = false;
        const auto consider = [&](const Signature& signature) {
            if (signature.params.empty() || !freshOfShape(signature.params.front())) {
                return;
            }
            if (signature.params.size() == node.args.size()) {
                takesArguments = true;
            } else if (signature.params.size() == node.args.size() + 1) {
                typeReceiver = freshOfShape(signature.params.front());
            }
        };
        if (shape && node.namedArgs.empty() && !node.block) {
            if (const auto own = m_receiverSignatures.find(node.name);
                own != m_receiverSignatures.end()) {
                std::for_each(own->second.begin(), own->second.end(), consider);
            }
            for (const auto* function : importedCandidates(node.name)) {
                consider(function->signature);
            }
            // The type's own, named through its module, which no `using` brings in:
            // `Complex.Complex.fromNumber(3)` (kexhq/kex#1492).
            if (typeOwnFunction) {
                if (const auto imported = m_importedInterfaces->receiverFunctions.find(node.name);
                    imported != m_importedInterfaces->receiverFunctions.end()) {
                    for (const auto& function : imported->second) {
                        consider(function.signature);
                    }
                }
            }
        }
        if (typeReceiver && !takesArguments) {
            aliasedType = typeReceiver;
            isNamespaceCall = false;
            typeIsReceiver = true;
        }
    } else if (isImportedNamespace || isLocalNamespace) {
        callName = kex::mangle::qualify(*importedPath, node.name);
        // A private function is its module's own, through its path as by its bare name
        // (freeFunctionVisible): the checker refuses it, and no backend keeps a copy of the rule.
        if (m_privateFreeFunctions.contains(*importedPath + "\n" + node.name) &&
            !withinModule(*importedPath)) {
            error(
                diag::Code::PrivateNameAccess, expr.location,
                {{"name", node.name}, {"module", *importedPath}});
            return Type::unknown();
        }
        // A qualified name is a call as a bare one is (kexhq/kex#1164): `Geo.square` with no `()`
        // cannot call a function that takes values, and the function itself is `~Geo.square`. Left
        // to the call, it was an argument count, and its result was then blamed where the function
        // was meant.
        if (writtenPath && !node.parenthesized && !node.mutating && node.args.empty() &&
            node.namedArgs.empty() && !node.block) {
            // One with every parameter defaulted is the call this already is (`Random.token`).
            if (const auto arity =
                    qualifiedFunctionArguments(*importedPath, node.name, isLocalNamespace);
                arity && arity->required > 0) {
                reportBareFunctionValue(expr, *writtenPath + "." + node.name, arity->required);
                return Type::unknown();
            }
        }
    } else if (
        isNamespaceCall && std::holds_alternative<ast::UpperIdentifier>(node.receiver->kind)) {
        callName = kex::mangle::qualify(
            std::get<ast::UpperIdentifier>(node.receiver->kind).name, node.name);
    }
    // Through a type's name the function is called on the first argument (`Pair.swap(p)` is
    // `p.swap`), as through a letter: both backends run the call decided on it. Through the name
    // alone they found no `swap`, nor did the walker any function.
    if (aliasFunctionCall && !typeIsReceiver && aliasShape && !isUnknown(aliasShape)) {
        if (auto answered = aliasNameCall(expr, node, writtenType, aliasShape)) {
            return answered;
        }
    }
    // A compile-time intrinsic (intrinsics.hxx): its entry types the call when the arguments are no
    // ordinary values, and folds it once they are typed. The one place a callee name is consulted.
    const auto* intrinsic = findCompileTimeIntrinsic(callName, node.args.size());
    // A call folded to a compile-time answer is decided by it.
    const auto foldedHere = [&] {
        if (m_staticTypeOfCalls.contains(&node)) {
            m_decidedCalls.try_emplace(&expr, DecidedCall{CallKind::Intrinsic, callName});
        }
    };
    if (intrinsic && intrinsic->check) {
        if (auto checked = (this->*intrinsic->check)(expr, node)) {
            foldedHere();
            return checked;
        }
    }

    std::vector<TypePtr> argTypes;
    if (aliasedType) {
        // The type, as through its own name below: the backends evaluate the receiver as that type,
        // not a same-named constructor.
        m_typeMap[node.receiver.get()] = aliasedType;
        argTypes.push_back(aliasedType);
    } else if (!isNamespaceCall) {
        auto receiver = node.receiver ? inferExpr(*node.receiver) : Type::unknown();
        // Through the type's name the receiver is the type, not its `Type` record:
        // `Response.ok(body)` is a Response function.
        if (const auto* named = std::get_if<NamedType>(&receiver->kind);
            throughTypeName && named && named->name == kex::names::kTypeRecord &&
            named->typeArgs.size() == 1) {
            receiver = named->typeArgs.front();
            // ...and the backends evaluate it as the namespace it is.
            m_typeMap[node.receiver.get()] = receiver;
        }
        argTypes.push_back(std::move(receiver));
    }
    // First pass: infer concrete args; defer lambdas with parameters until the selected receiver
    // signature can provide context.
    std::vector<std::pair<size_t, size_t>> contextualLambdas;
    for (size_t i = 0; i < node.args.size(); i++) {
        if (node.args[i] && holdsFunction(*node.args[i])) {
            argTypes.push_back(Type::unknown()); // placeholder
            contextualLambdas.emplace_back(isNamespaceCall ? i : 1 + i, i);
        } else {
            argTypes.push_back(node.args[i] ? inferExpr(*node.args[i]) : Type::unknown());
        }
    }
    // Through a type's name the function is called on the first argument, so that is a value of the
    // type: `Komplex.of(10, 22)` (`type Komplex = (Number, Number)`) is no call of an `of` on
    // Integer, which it ran as, finding `Complex.of`.
    if (aliasFunctionCall && !typeIsReceiver && aliasShape && !isUnknown(aliasShape)) {
        const auto& written = writtenType;
        const auto shown = typeToString(aliasShape);
        diag::Args args{
            {"call", written + "." + node.name},
            {"name", node.name},
            {"wanted", shown == written ? "of type `" + written + "`"
                                        : "of type `" + written + "` (`" + shown + "`)"}};
        const auto first = argTypes.empty() ? nullptr : resolve(argTypes.front());
        const bool fits = first && (isUndetermined(first) || containsUnsolved(first) ||
                                    argMatchesParam(first, aliasShape));
        if (!fits) {
            if (first) {
                args.push_back({"type", typeToString(first)});
                error(
                    diag::Code::TypeNameCallReceiverMismatch,
                    node.args.front() ? node.args.front()->location : expr.location, args);
            } else {
                error(diag::Code::TypeNameCallNoReceiver, expr.location, args);
            }
            for (const auto& [_, a] : node.namedArgs) {
                if (a) {
                    inferExpr(*a);
                }
            }
            if (node.block) {
                inferExpr(**node.block);
            }
            return Type::unknown();
        }
    }
    const bool serverSlotCall = [&] {
        if (isNamespaceCall || argTypes.empty() || !m_slotFunctionNames.count(node.name)) {
            return false;
        }
        auto receiver = resolve(argTypes.front());
        auto* named = std::get_if<NamedType>(&receiver->kind);
        return named && named->name == kex::names::kServerType && named->typeArgs.size() == 1;
    }();
    // A block passed by label waits for the other arguments, which say what it is given.
    struct LabelledBlock {
        std::size_t at;
        std::string label;
        const ast::Expr* block;
    };
    std::vector<LabelledBlock> labelledBlocks;
    std::vector<std::pair<std::string, TypePtr>> labelled;
    const auto positional = argTypes;
    const auto asWritten =
        writtenArgs(node, positional.size() > node.args.size() ? node.receiver.get() : nullptr);
    for (const auto& [name, arg] : node.namedArgs) {
        const auto* lambda = arg ? std::get_if<ast::Lambda>(&arg->kind) : nullptr;
        if ((lambda && (!lambda->params.empty() || lambda->collection)) ||
            (arg && !writtenFunction(*arg) && holdsFunction(*arg))) {
            labelledBlocks.push_back({argTypes.size(), name, arg.get()});
            labelled.emplace_back(name, Type::unknown());
            argTypes.push_back(Type::unknown()); // placeholder
            continue;
        }
        auto type = arg ? inferExpr(*arg) : Type::unknown();
        labelled.emplace_back(name, type);
        if (serverSlotCall && name == "within") {
            auto resolved = resolve(type);
            // `:infinity` is written as a literal; its type is a plain Atom, so the name is read
            // from what was written (kexhq/kex#794).
            const bool infinity = [&] {
                if (const auto* written =
                        arg ? std::get_if<ast::AtomLiteral>(&arg->kind) : nullptr) {
                    return written->name == "infinity";
                }
                auto* atom = std::get_if<PrimitiveType>(&resolved->kind);
                return atom && atom->kind == PrimitiveType::Atom && atom->literal == "infinity";
            }();
            if (!infinity && !containsOpenType(resolved) && !isTimeoutType(resolved)) {
                error(
                    diag::Code::WithinNotMilliseconds, arg ? arg->location : expr.location,
                    {{"type", typeToString(resolved)}});
            }
            continue;
        }
        argTypes.push_back(std::move(type));
    }
    for (const auto& waiting : labelledBlocks) {
        if (std::holds_alternative<ast::Lambda>(waiting.block->kind)) {
            argTypes[waiting.at] = inferBlock(
                *waiting.block,
                namedArgHints(
                    callName, waiting.label, positional, labelled, asWritten, !isNamespaceCall));
        } else {
            const auto whole = namedArgHints(
                callName, waiting.label, positional, labelled, asWritten, !isNamespaceCall,
                HintFor::Value);
            argTypes[waiting.at] =
                inferHolding(*waiting.block, whole.empty() ? nullptr : whole.front());
        }
    }
    // Second pass: infer lambdas with parameter hints from the signature.
    for (const auto& [argIdx, rawIdx] : contextualLambdas) {
        const auto& arg = *node.args[rawIdx];
        const auto payload =
            isNamespaceCall && importedPath
                ? expectedPayload(node.name, *importedPath, rawIdx, node.args.size(), expectedValue)
                : nullptr;
        if (payload) {
            argTypes[argIdx] = inferHolding(arg, payload);
        } else if (writtenFunction(arg)) {
            argTypes[argIdx] = inferBlock(
                arg, resolveArgHints(
                         callName, argTypes, asWritten, argIdx,
                         /*isDotCall=*/!isNamespaceCall));
        } else {
            const auto whole = resolveArgHints(
                callName, argTypes, asWritten, argIdx,
                /*isDotCall=*/!isNamespaceCall, HintFor::Value);
            argTypes[argIdx] = inferHolding(arg, whole.empty() ? nullptr : whole.front());
        }
    }
    if (node.block) {
        bool collection = false;
        bool undecided = false;
        std::string skippedTo;
        const auto* written = std::get_if<ast::Lambda>(&(**node.block).kind);
        auto hints = resolveBlockHints(
            callName, argTypes, asWritten, /*isDotCall=*/!isNamespaceCall, &collection, &skippedTo,
            written ? std::optional(written->params.size()) : std::nullopt, &undecided);
        if (collection) {
            if (auto* lambda = std::get_if<ast::Lambda>(&(**node.block).kind)) {
                lambda->collection = true;
            }
        }
        auto blockType = inferBlock(**node.block, hints);
        // Whether the block is collected depends on the overload, so what it answers is not known
        // before that is.
        if (undecided && written && written->params.empty()) {
            blockType = Type::unknown();
        }
        argTypes.push_back(std::move(blockType));
        passBlockByLabel(node, skippedTo);
    }
    if (intrinsic && intrinsic->fold) {
        (this->*intrinsic->fold)(expr, node, argTypes);
        foldedHere();
    }

    // `or` is what leaves the optional (or result) world, so its default is the plain unwrapped
    // value. `.or(None)` / `.or(Just(x))` passed anyway — `None` is accepted wherever an optional
    // could go — and produced a value that is neither `X` nor `X?` (kexhq/kex#338; STYLE.md
    // `or-optional-default`).
    if (callName == "or" && argTypes.size() == 2) {
        const auto receiver = resolve(argTypes[0]);
        const auto fallback = resolve(argTypes[1]);
        const auto* receiverNamed = std::get_if<NamedType>(&receiver->kind);
        const bool optionalReceiver = std::holds_alternative<OptionalType>(receiver->kind);
        const bool resultReceiver = receiverNamed && receiverNamed->name == kex::names::kResultType;
        const auto* fallbackNamed = std::get_if<NamedType>(&fallback->kind);
        // A bare `Just(8080)` / `Error("bad")` is typed gradually, so its spelling is the only
        // thing that says it is wrapped.
        const auto wrappingConstructor = [](const std::string& name) {
            return name == kex::names::kJustConstructor || name == kex::names::kOkConstructor ||
                   name == kex::names::kErrorConstructor;
        };
        // `r.or { … }` passes its fallback as the trailing block, so `node.args` is empty
        // (kexhq/kex#558).
        const ast::Expr* argument = !node.args.empty() ? node.args.back().get()
                                                       : (node.block ? node.block->get() : nullptr);
        bool constructedWrapped = false;
        if (argument) {
            if (const auto* call = std::get_if<ast::FunctionCall>(&argument->kind)) {
                constructedWrapped = wrappingConstructor(call->name);
            } else if (const auto* function = std::get_if<ast::DotCall>(&argument->kind);
                       function && !function->receiver) {
                constructedWrapped = wrappingConstructor(function->name);
            }
        }
        const bool wrappedFallback =
            constructedWrapped || std::holds_alternative<OptionalType>(fallback->kind) ||
            (fallbackNamed && (fallbackNamed->name == kex::names::kNoneConstructor ||
                               fallbackNamed->name == kex::names::kResultType));
        // A block or function computes the default (`opt.or { 0 }`, `result.or { |e| 0 }`,
        // `.or(~compute)`), so it must take what `or` passes it: nothing on an optional, the error
        // on a result. Any other was the value as it is, and the answer was the function
        // (kexhq/kex#558, #776): `name.or(&.upperCase)`. A function default is still the value when
        // the value is one.
        const auto fallbackArities = [&]() -> std::vector<std::size_t> {
            if (!argument) {
                return {};
            }
            if (node.args.empty() && node.block) {
                if (const auto* lambda = std::get_if<ast::Lambda>(&argument->kind)) {
                    return {lambda->params.size()};
                }
            }
            if (const auto* func = std::get_if<FuncType>(&fallback->kind)) {
                return {func->params.size()};
            }
            if (isBareCapture(argument)) {
                const auto& name = std::get<ast::CurryExpr>(argument->kind).name;
                auto signatures = importedCandidateSignatures(name);
                if (auto user = m_userSignatures.find(name); user != m_userSignatures.end()) {
                    signatures = user->second;
                }
                std::vector<std::size_t> arities;
                for (const auto& signature : signatures) {
                    arities.push_back(signature.params.size());
                }
                return arities;
            }
            return {};
        }();
        if (optionalReceiver || resultReceiver) {
            const auto unwrapped = resolve(
                optionalReceiver
                    ? std::get<OptionalType>(receiver->kind).inner
                    : (receiverNamed->typeArgs.empty() ? Type::unknown()
                                                       : receiverNamed->typeArgs.front()));
            const bool openUnwrapped = containsOpenType(unwrapped);
            // What a `Result<X?, E>` holds is wrapped itself, so its default is too: `r.or(None)`.
            // Whether this one fits is the call's own check.
            const auto* heldNamed = std::get_if<NamedType>(&unwrapped->kind);
            const bool holdsWrapped = std::holds_alternative<OptionalType>(unwrapped->kind) ||
                                      (heldNamed && heldNamed->name == kex::names::kResultType);
            if (wrappedFallback && !holdsWrapped) {
                const std::string got =
                    constructedWrapped
                        ? "`" +
                              std::string(
                                  std::get_if<ast::FunctionCall>(&argument->kind)
                                      ? std::get<ast::FunctionCall>(argument->kind).name
                                      : std::get<ast::DotCall>(argument->kind).name) +
                              "(…)`"
                    // A bare `None` is typed `T?` now that constructors carry their ADT; its
                    // spelling is what the reader wrote.
                    : argument && std::holds_alternative<ast::UpperIdentifier>(argument->kind) &&
                            std::get<ast::UpperIdentifier>(argument->kind).name == "None"
                        ? std::string("None")
                        : typeToString(fallback);
                error(
                    openUnwrapped ? (optionalReceiver ? diag::Code::OrWrappedFallbackOptionalOpen
                                                      : diag::Code::OrWrappedFallbackResultOpen)
                                  : (optionalReceiver ? diag::Code::OrWrappedFallbackOptional
                                                      : diag::Code::OrWrappedFallbackResult),
                    argument ? argument->location : expr.location,
                    {{"type", typeToString(unwrapped)}, {"got", got}});
            } else if (
                !fallbackArities.empty() && !openUnwrapped && !isUnknown(unwrapped) &&
                !std::holds_alternative<FuncType>(unwrapped->kind)) {
                const std::size_t computes = optionalReceiver ? 0 : 1;
                if (std::find(fallbackArities.begin(), fallbackArities.end(), computes) ==
                    fallbackArities.end()) {
                    error(
                        optionalReceiver ? diag::Code::OrComputeArityOptional
                                         : diag::Code::OrComputeArityResult,
                        argument->location,
                        {{"type", typeToString(unwrapped)},
                         {"count", std::to_string(fallbackArities.front())}});
                }
            }
        }
    }
    // A payload constructor of a module of this program, through its path
    // (`Model.RecordDecl(entry)`): the module's ADT builds it.
    if (isNamespaceCall && importedPath && m_localModules.contains(*importedPath) &&
        !node.name.empty() && kex::startsUppercase(node.name)) {
        if (auto constructed = constructorResultType(node.name, argTypes, *importedPath)) {
            checkConstructorPayloads(
                node.name, argTypes, writtenArgs(node), expr.location, *importedPath);
            decideConstructor(expr, constructed, node.name);
            return constructed;
        }
    }
    auto result = checkCall(
        callName, argTypes, expr.location,
        /*isDotCall=*/true, &node, &expr);
    // An imported module's payload constructor through its path (`Units.SI.Kilo(Units.SI.Watt)`) is
    // called as the module's exported function, and is a value of its ADT: typed as that function's
    // result it was a bare `Kilo` nothing resolves.
    if (isNamespaceCall && importedPath && !argTypes.empty() &&
        !m_localModules.contains(*importedPath) && kex::startsUppercase(node.name)) {
        if (auto constructed = constructorResultType(node.name, argTypes, *importedPath)) {
            result = constructed;
            decideConstructor(expr, constructed, node.name);
        }
    }
    // An imported module's nullary constructor, reached as the module's exported function: its
    // value is that variant of its ADT, the type its bare name has where it is in scope.
    if (isNamespaceCall && importedPath && argTypes.empty()) {
        if (const auto* constructor = m_constructors.inModule(*importedPath, node.name);
            constructor && !constructor->declaredHere && constructor->arity == 0) {
            result = Type::variantOf(constructor->adt, node.name);
            m_decidedCalls[&expr] = {CallKind::Constructor, constructor->adt};
        }
    }
    // Through a structural alias the value is the first argument already: the alias itself is no
    // receiver to pass.
    if (structuralAlias) {
        if (auto resolved = m_resolvedCalls.find(&node); resolved != m_resolvedCalls.end()) {
            resolved->second.passesReceiver = false;
        }
    }
    // ...unless the type is the receiver (`List.identity`): the backends pass the type's atom, as
    // for `Integer.identity`, which no value of the type is.
    if (typeIsReceiver) {
        m_resolvedCalls.erase(&node);
    }
    // Nothing chose a target and the receiver's type is not known (or is a trait's `This`, in its
    // default bodies): the function is looked up on the value when the call runs.
    if (!isNamespaceCall && !argTypes.empty() && !m_decidedCalls.contains(&expr) &&
        !m_selectedCallSignatures.contains(&expr) && !m_resolvedCalls.contains(&node)) {
        const auto receiver = resolve(argTypes.front());
        // On a trait's `This` the type claiming it answers, in the copy of the default lowered for
        // that type: never an import.
        if (isThisPlaceholder(receiver)) {
            m_decidedCalls[&expr] = {CallKind::Dispatch, node.name};
        } else if (isUndetermined(receiver)) {
            decideDispatch(&expr, node.name);
        }
    }
    return result;
}

} // namespace kex::semantic
