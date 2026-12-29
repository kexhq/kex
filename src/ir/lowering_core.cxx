// core functions of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "../ast/function_groups.hxx"
#include "../common/name_case.hxx"
#include "../common/runtime_dir.hxx"
#include "../common/source_name.hxx"
#include "../common/type_def_utils.hxx"
#include "../common/mangle.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <cstdlib>

namespace kex::ir {

// The trait a type spelling written in the module being lowered names —
// `Geo.Shape` for a `Shape` written inside `module Geo` — as the checker
// resolved it there, or "" when it names none this program has a dictionary
// layout for.
auto Lowering::traitIdentityOf(const std::string& written) const -> std::string {
    auto trait = hir->traitWrittenAs(currentModulePath, written);
    return traitFunctions.count(trait) ? trait : std::string{};
}

// The identities the checker gives the types a module declares, by the names
// they are declared under.
auto ownTypeIdentities(
    const hir::Program& hir, const std::string& module, const std::set<std::string>& declared)
    -> std::unordered_set<std::string> {
    std::unordered_set<std::string> identities;
    for (const auto& name : declared) {
        identities.insert(hir.typeTestOf(module, name).writtenIdentity);
    }
    return identities;
}

auto functionSignatureTypes(
    const hir::Program& hir, const ast::FunctionDef& function, const std::string& receiver)
    -> std::vector<std::string> {
    std::vector<std::string> types{receiver};
    if (function.clauses.empty()) {
        return types;
    }
    // A receiver matched in place (`let or(@None, default: X)`) is the
    // receiver, already first: listed again, it made the signature one longer
    // than the function's arity, and its argument dispatcher skipped every
    // overload, so the merged function took their clauses unguarded.
    const auto& clause = function.clauses.front();
    const std::size_t first = ast::takesReceiverPattern(clause) ? 1 : 0;
    for (std::size_t i = first; i < clause.params.size(); ++i) {
        const auto& param = clause.params[i];
        types.push_back(param.type && *param.type ? hir.annotationSpelling(**param.type) : "Any");
    }
    return types;
}

auto Lowering::typeTestOf(const std::string& written) const -> semantic::TypeTest {
    return hir->typeTestOf(currentModulePath, written);
}

auto Lowering::identityOf(const std::string& scope, const std::string& name) const -> std::string {
    auto identity = hir->typeTestOf(scope, name).writtenIdentity;
    return identity.empty() ? name : identity;
}

auto Lowering::guardTypeOf(const ast::TypeExpr& type) const -> std::string {
    return hir->annotationSpelling(type);
}

auto Lowering::prefixSymbol(const std::string& name) const -> std::string {
    auto found = freeFunctionSymbols.find(name);
    return found == freeFunctionSymbols.end() ? name : found->second;
}

auto Lowering::prefixCall(const std::string& name, std::vector<ExprPtr> args) -> Call {
    auto call = localCall(name, std::move(args));
    call.name = prefixSymbol(name);
    return call;
}

// Threading is per-unit for now: a unit that declares no capability emits
// exactly what it did before. Going unconditional needs imported foulness
// at the call site first — a consumer cannot know that the prelude's
// `Task.start` became start/2 without it — see kexhq/kex#181.
auto Lowering::threadsCapabilities() const -> bool {
    return true;
}

// `Mod.Tag` for an ADT declared inside a module (e.g. `Kex.FS`). A tag is
// just an atom at runtime, so the qualifier has no representation here —
// resolve to the bare tag. `variantOwner` covers tags declared outside
// this module (the prelude's, via externalVariants) as well as its own,
// so an unknown name still falls through to the usual error.
auto Lowering::qualifiedVariantTag(const std::string& name) const -> std::string {
    auto dot = name.rfind('.');
    if (dot == std::string::npos) {
        return "";
    }
    auto tag = name.substr(dot + 1);
    if (tag.empty() || !kex::startsUppercase(tag)) {
        return "";
    }
    return (variantTagSet.count(tag) || variantOwner.count(tag)) ? tag : "";
}

// A semantic::StructuredType as the `Type { name, args }` record it
// stands for — a tagged tuple, the same shape a record literal lowers to.
auto Lowering::structuredTypeLiteral(const semantic::StructuredType& type) -> ExprPtr {
    std::vector<ExprPtr> args;
    for (const auto& arg : type.args) {
        args.push_back(structuredTypeLiteral(arg));
    }
    auto list = std::make_unique<Expr>();
    list->node = MakeList{std::move(args), std::nullopt};
    auto record = std::make_unique<Expr>();
    std::vector<ExprPtr> fields;
    fields.push_back(lit(LitKind::String, type.name));
    fields.push_back(std::move(list));
    fields.push_back(litBool(type.pure));
    record->node = Construct{"Type", std::move(fields)};
    return record;
}

// An erlang:error carrying the walker's exact runtime-error text,
// prefixed with the current source location.
auto Lowering::runtimeError(const std::string& msg) -> ExprPtr {
    const auto loc = faultPrefix();
    // A module that shadows a stdlib one, as the program wrote it.
    return callE(
        "erlang", "error", 1,
        one(lit(LitKind::String, loc + "runtime error: " + names::unmarked(msg))));
}

auto Lowering::lowersProgramSource(const SourceLocation* at) const -> bool {
    return !lowersPrelude && at && at->line > 0 && !isStandardLibrarySource(at->file);
}

auto Lowering::faultPrefix() const -> std::string {
    if (!currentLoc || lowersPrelude || isStandardLibrarySource(currentLoc->file)) {
        return {};
    }
    return std::string(currentLoc->file) + ":" + std::to_string(currentLoc->line) + ":" +
           std::to_string(currentLoc->column) + ": ";
}

// A fault from library code names no place of the program's (`Math.sqrt:
// undefined result (NaN)`): the call the program wrote that led there gives
// it its own, as on the walker (Evaluator::locatedFault). Marked are the calls
// into another BEAM module (the stdlib's, the runtime's, a unit compiled
// apart) and of a function value. A call to a function of the program being
// lowered is a local call and not marked, so recursion through it stays a tail
// call; nor is any call in the stdlib's own source.
auto Lowering::locateLibraryCall(ExprPtr lowered, const SourceLocation* at) -> ExprPtr {
    if (!lowered || !lowersProgramSource(at)) {
        return lowered;
    }
    Expr* last = lowered.get();
    while (true) {
        if (auto* let = std::get_if<Let>(&last->node); let && let->body) {
            last = let->body.get();
        } else if (auto* seq = std::get_if<Seq>(&last->node); seq && !seq->exprs.empty()) {
            last = seq->exprs.back().get();
        } else {
            break;
        }
    }
    auto site =
        std::string(at->file) + ":" + std::to_string(at->line) + ":" + std::to_string(at->column);
    if (auto* call = std::get_if<Call>(&last->node)) {
        if (call->module.empty() || call->module == "erlang" || call->module == "kex_test") {
            return lowered;
        }
        call->faultSite = std::move(site);
    } else if (auto* apply = std::get_if<CallIndirect>(&last->node)) {
        apply->faultSite = std::move(site);
    }
    return lowered;
}

// A capture (`~Math.sqrt`) is the call it stands for, written where the capture
// is: a fault of that call names the capture's place, as `&.sqrt` and a block
// name theirs. Whoever calls the function value then has no place to add, so a
// tail call of one stays a tail call.
auto Lowering::locateCapture(ExprPtr lowered, const SourceLocation* at) -> ExprPtr {
    Expr* last = lowered.get();
    while (auto* let = last ? std::get_if<Let>(&last->node) : nullptr) {
        last = let->body.get();
    }
    if (auto* fun = last ? std::get_if<Lambda>(&last->node) : nullptr) {
        fun->body = locateLibraryCall(std::move(fun->body), at);
        return lowered;
    }
    return locateLibraryCall(std::move(lowered), at);
}

// The same dispatch where the arguments are already lowered — the
// qualified-call path builds its argument slots before it knows the
// target is a capability.
auto Lowering::capabilityDispatchLowered(
    const std::string& capability,
    const std::string& function,
    std::vector<ExprPtr> loweredArgs,
    std::vector<Binding>& binds,
    const std::function<ExprPtr(std::vector<ExprPtr>)>& directCall,
    const std::string& overloadKey) -> ExprPtr {
    std::vector<std::string> argVars;
    for (auto& a : loweredArgs) {
        auto name = fresh("CapArg");
        binds.push_back({name, std::move(a)});
        argVars.push_back(name);
    }
    auto varsOf = [&]() {
        std::vector<ExprPtr> out;
        for (const auto& v : argVars) {
            out.push_back(var(v));
        }
        return out;
    };
    // With no context in scope there is nothing a `with` could have put in
    // it: the lookup would be in the empty map, and always answer
    // `undefined`. So the capability's own implementation is called straight
    // away (kexhq/kex#675). A function given a context, or the body of a
    // `with`, keeps the lookup.
    if (currentContextVar.empty()) {
        return wrapLets(binds, directCall(varsOf()));
    }
    std::vector<ExprPtr> getArgs;
    getArgs.push_back(lit(LitKind::String, capability));
    getArgs.push_back(currentContext());
    getArgs.push_back(lit(LitKind::Atom, "undefined"));
    Match m;
    m.subjects.push_back(callE("maps", "get", 3, std::move(getArgs)));

    MatchClause missing;
    auto undef = atomPattern("undefined");
    missing.patterns.push_back(std::move(undef));
    missing.body = directCall(varsOf());
    m.clauses.push_back(std::move(missing));

    MatchClause replaced;
    auto impl = fresh("Impl");
    auto bound = std::make_unique<Pattern>();
    bound->kind = PatKind::Var;
    bound->name = impl;
    replaced.patterns.push_back(std::move(bound));
    auto passed = varsOf();
    // A capability's members are foul, so the implementation takes the
    // context too — the runtime dispatch hands it over as a direct call
    // would.
    passed.push_back(currentContext());
    auto passedList = std::make_unique<Expr>();
    passedList->node = MakeList{std::move(passed), std::nullopt};
    std::vector<ExprPtr> dispatchArgs;
    dispatchArgs.push_back(var(impl));
    dispatchArgs.push_back(lit(LitKind::String, function));
    dispatchArgs.push_back(std::move(passedList));
    if (!overloadKey.empty()) {
        dispatchArgs.push_back(lit(LitKind::String, overloadKey));
    }
    const int dispatchArity = static_cast<int>(dispatchArgs.size());
    replaced.body = callE("kex_io", "dispatch_function", dispatchArity, std::move(dispatchArgs));
    m.clauses.push_back(std::move(replaced));

    auto chosen = std::make_unique<Expr>();
    chosen->node = std::move(m);
    return wrapLets(binds, std::move(chosen));
}

// Is this name a capability, declared here or imported?
auto Lowering::isCapabilityModule(const std::string& name) const -> bool {
    return capabilityModules.count(name) > 0 ||
           (externalModules && externalModules->capabilityModules.count(name) > 0);
}

// Is `function` part of `capability`'s substitutable INTERFACE? Only its
// `foul` members are — a pure member performs no effect, so there is
// nothing to replace, and routing it through the substitution dispatch
// actively breaks it: that dispatch passes the source arguments only, so
// `IO.inspect(v)` lost the trait dictionary its `Inspectable` parameter
// needs and rendered structurally instead of calling the user's
// `inspectValue` (kexhq/kex#143).
auto Lowering::capabilityInterfaceHas(
    const std::string& capability, const std::string& function) const -> bool {
    // `foulExports` records exactly the foul exports, one entry per
    // overload as `Module.member/arity` — which is the interface.
    if (externalModules && externalModules->capabilityModules.count(capability)) {
        // Its own members, where its interface lists them: a foul helper
        // of the module beside it (`Vault.stored`) is a plain call.
        if (auto members = externalModules->capabilityMembers.find(capability);
            members != externalModules->capabilityMembers.end()) {
            return members->second.count(function) > 0;
        }
        const auto prefix = capability + "." + function + "/";
        return std::any_of(
            externalModules->foulExports.begin(), externalModules->foulExports.end(),
            [&](const std::string& entry) { return entry.rfind(prefix, 0) == 0; });
    }
    // Declared in this unit: its own foul members. A module of the same
    // name may add helpers beside them (`capability Storage` next to
    // `module Storage`), and those are plain calls even while the
    // capability is replaced — routed to the replacement, they were
    // `undef` (the replacement does not define them).
    if (capabilityModules.count(capability)) {
        if (auto members = capabilityMembers.find(capability); members != capabilityMembers.end()) {
            return members->second.count(function) > 0;
        }
        return foulFns.count(function) > 0;
    }
    return true;
}

// The context to hand a callee: whatever this function holds, or an empty
// map where there is none (a pure caller, or top level).
auto Lowering::currentContext() -> ExprPtr {
    if (!currentContextVar.empty()) {
        return var(currentContextVar);
    }
    return lit(LitKind::EmptyMap, "");
}

// Does a call to this name, at this arity, need the context appended?
//
// The arity matters because `foulFns` is keyed by NAME: a bare field read
// lowers to the synthesized `name/1` accessor (makeAccessors), which is
// not foul and takes no context — yet a foul function of the same name at
// ANOTHER arity made the call go out as `patch/2` while only `patch/1`
// existed, and erlc refused the module. `Mock`'s `foul patch(url, body)`
// against a record's `patch` field is exactly that pair (kexhq/kex#191).
// Only the synthesized accessor is exempted (`accessorFields`): where a
// real `name/1` is defined, no accessor is emitted, and if that function
// is foul the call still takes its context.
auto Lowering::callNeedsContext(const std::string& name, int arity) const -> bool {
    if (!threadsCapabilities() || foulFns.count(name) == 0) {
        return false;
    }
    if (arity == 1 && accessorFields.count(name) && !moduleReceiverNames.count(name)) {
        return false;
    }
    const auto key = name + "/" + std::to_string(arity);
    if (topLevelFoulArities.count(key)) {
        return true;
    }
    if (pureFnArities.count(key)) {
        // A local call reaches what this unit defines under the name. When
        // that is only a foul `make` function, the pure entry is a module
        // function's bare name, defined here under its module's symbol: the
        // stdlib, built with an opt-in module's pure `get(url)`, called the
        // prelude's foul `Process.Shared.get` as a `get/1` nothing defines.
        return foulMakeArities.count(key) > 0 && ownPureArities.count(key) == 0;
    }
    return true;
}

// Every local call goes through here so the context is appended in one
// place. Missing a call site shows up as `undef` at runtime rather than a
// compile error, so they must not be patched individually.
// A call into another compiled unit. An imported foul function takes the
// capability context exactly as a local one does, and the consumer only
// learns that from the interface — so every external call goes through
// here (kexhq/kex#181).
//
// A bare name `using` imported from a separately compiled module that is a
// constant there (`using Statuses, only: [STATUSES]`): read as the call it
// is, as the same import from this unit is. Null for anything else.
auto Lowering::externalConstant(const ast::Expr& reference, const std::string& name) -> ExprPtr {
    // The constant the checker resolved the name to, when one of a unit
    // compiled apart.
    const auto qualKey = hir->referencedConstantOf(reference);
    if (!externalModules || subst.count(name) || qualKey.empty() ||
        moduleFunctions.count(qualKey)) {
        return nullptr;
    }
    const auto arity = externalModules->exportArity.find(qualKey);
    const auto function = externalModules->exportToBeamFn.find(qualKey);
    const auto atom = externalModules->nameToAtom.find(qualKey.substr(0, qualKey.rfind('.')));
    if (arity == externalModules->exportArity.end() || arity->second != 0 ||
        function == externalModules->exportToBeamFn.end() ||
        atom == externalModules->nameToAtom.end()) {
        return nullptr;
    }
    return externalCallExpr(qualKey, atom->second, function->second, 0, {});
}

auto Lowering::externalCallExpr(
    const std::string& qualKey,
    const std::string& atom,
    const std::string& beamFunction,
    int arity,
    std::vector<ExprPtr> args) -> ExprPtr {
    // The context is NOT appended here yet. Doing so is only correct once
    // the unit being called also threads — the prelude declares no
    // capability today, so its foul functions are still at their original
    // arity and appending here made every capability program fail with
    // `undef`. This append and dropping the gate have to land together
    // (kexhq/kex#181). `foulExports` carries the information the append
    // will need.
    (void)qualKey;
    return callE(atom, beamFunction, arity, std::move(args));
}

auto Lowering::overloadCallExpr(
    const semantic::Signature* selected, const std::string& atom, std::vector<ExprPtr>& args)
    -> ExprPtr {
    if (!selected || selected->overloadFunction.empty()) {
        return nullptr;
    }
    if (threadsCapabilities() && selected->isFoul) {
        args.push_back(currentContext());
    }
    auto call = std::make_unique<Expr>();
    const auto arity = static_cast<int>(args.size());
    call->node = Call{atom, selected->overloadFunction, arity, std::move(args), false};

    return call;
}

auto Lowering::localCallExpr(const std::string& name, std::vector<ExprPtr> args) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = localCall(name, std::move(args));
    return e;
}

// Does `typeName`'s make block define `function` in this compilation unit?
auto Lowering::ownsFunction(const std::string& typeName, const std::string& function) const
    -> bool {
    auto owners = makeFunctionOwners.find(function);
    if (owners == makeFunctionOwners.end()) {
        return false;
    }
    return std::find(owners->second.begin(), owners->second.end(), typeName) !=
           owners->second.end();
}

auto Lowering::localCall(const std::string& name, std::vector<ExprPtr> args) -> Call {
    if (callNeedsContext(name, static_cast<int>(args.size()))) {
        args.push_back(currentContext());
    }
    const int arity = static_cast<int>(args.size());
    return Call{"", name, arity, std::move(args), false};
}

// "Undefined function: m for T" with the receiver's runtime type, matching
// the walker exactly. The type has to be read at runtime (the reason this
// call is unresolved is that lowering does not know it), so the message is
// built as an iolist the same way the receiver dispatcher builds its own.
// `hint` follows the receiver's type name in the message.
auto Lowering::undefinedFunction(
    const std::string& function, ExprPtr receiver, const std::string& hint) -> ExprPtr {
    const auto loc = faultPrefix();
    std::vector<ExprPtr> parts;
    parts.push_back(
        lit(LitKind::String, loc + "runtime error: undefined function: " + function + " for "));
    parts.push_back(callE("kex_io", "value_type_name", 1, one(std::move(receiver))));
    if (!hint.empty()) {
        parts.push_back(lit(LitKind::String, hint));
    }
    auto list = std::make_unique<Expr>();
    list->node = MakeList{std::move(parts), std::nullopt};
    return callE(
        "erlang", "error", 1, one(callE("erlang", "iolist_to_binary", 1, one(std::move(list)))));
}

// Same message, but a record field holding a function gets to answer
// first: `d.fetch(url)` should call it when nothing else claims the name.
// A call the checker decided as the field's never reaches here
// (staticFieldCall); this is for a receiver whose type it did not know. The
// walker's dispatch fallback does the same (kexhq/kex#176). The field is
// read by name at runtime because lowering does not know the receiver's
// type.
auto Lowering::undefinedFunctionOrField(const ast::DotCall& n, ExprPtr receiver) -> ExprPtr {
    const auto loc = faultPrefix();
    std::vector<Binding> binds;
    std::vector<ExprPtr> callArgs;
    for (const auto& a : n.args) {
        callArgs.push_back(atomize(a, binds));
    }
    for (const auto& [_, value] : n.namedArgs) {
        callArgs.push_back(atomize(value, binds));
    }
    if (n.block) {
        callArgs.push_back(atomize(*n.block, binds));
    }
    return wrapLets(
        binds,
        callByRuntimeType(std::move(receiver), n.name, std::move(callArgs), loc, currentContext()));
}

auto Lowering::callByRuntimeType(
    ExprPtr receiver,
    const std::string& name,
    std::vector<ExprPtr> args,
    const std::string& location,
    ExprPtr context) -> ExprPtr {
    auto argList = std::make_unique<Expr>();
    argList->node = MakeList{std::move(args), std::nullopt};
    std::vector<ExprPtr> passed;
    passed.push_back(std::move(receiver));
    passed.push_back(lit(LitKind::String, name));
    passed.push_back(std::move(argList));
    passed.push_back(lit(LitKind::String, location));
    passed.push_back(std::move(context));
    return callE("kex_io", "call_field_or_fail", 5, std::move(passed));
}

// A named argument no clause of the target declares. Dropping it would run
// the call as if the label had never been written and hand back a
// plausible-looking answer to a question nobody asked, so both backends
// report it — as a RUNTIME error, so a program that never reaches the line
// still compiles. When another module does declare that label, name it:
// that is nearly always a missing `using`. Mirrors the walker's
// Evaluator::callFunction message exactly.
auto Lowering::unknownNamedArgument(const std::string& qualified, const std::string& label)
    -> ExprPtr {
    auto message = "unknown named argument `" + label + ":` for `" + sourceName(qualified) + "`";
    const auto plain = kex::mangle::memberOf(qualified);
    // A module named `Mod.fn` whose `fn` declares this label. Three places
    // hold that, depending on where the module came from: compiled in this
    // same unit (`Units.SI` is, since the program names it), imported as an
    // ordinary export, or registered as a provider's receiver function.
    const auto owningModule = [&](const std::string& qualifiedName,
                                  const auto& params) -> std::string {
        auto dot = qualifiedName.rfind('.');
        if (dot == std::string::npos || qualifiedName.substr(dot + 1) != plain) {
            return {};
        }
        if (std::find(params.begin(), params.end(), label) == params.end()) {
            return {};
        }
        return qualifiedName.substr(0, dot);
    };
    std::string module;
    for (const auto& [qualifiedLocal, params] : fnParamNames) {
        module = owningModule(qualifiedLocal, params);
        if (!module.empty()) {
            break;
        }
    }
    if (externalModules) {
        if (module.empty()) {
            for (const auto& [qualifiedExport, params] : externalModules->exportParamNames) {
                module = owningModule(qualifiedExport, params);
                if (!module.empty()) {
                    break;
                }
            }
        }
        if (module.empty()) {
            if (auto found = externalModules->receiverFunctions.find(plain);
                found != externalModules->receiverFunctions.end()) {
                for (const auto& candidate : found->second) {
                    if (std::find(
                            candidate.paramNames.begin(), candidate.paramNames.end(), label) ==
                        candidate.paramNames.end()) {
                        continue;
                    }
                    for (const auto& [name, atom] : externalModules->nameToAtom) {
                        if (atom == candidate.moduleAtom) {
                            module = name;
                            break;
                        }
                    }
                    if (!module.empty()) {
                        break;
                    }
                }
            }
        }
    }
    if (!module.empty()) {
        message +=
            " — `" + module + "` defines a matching `" + plain + "`; add `using " + module + "`";
    }
    return runtimeError(message);
}

auto Lowering::opSymbol(TokenType t) -> std::string {
    switch (t) {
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
        default: return "";
    }
}

auto Lowering::makeTargetNameList(const hir::Program& hir, const ast::MakeDef& make)
    -> std::vector<std::string> {
    if (const auto* owners = hir.makeTargetsOf(make); owners && !owners->empty()) {
        return *owners;
    }
    return {""};
}

auto Lowering::fresh(const std::string& hint) -> std::string {
    return "_ir_" + hint + std::to_string(counter++);
}

auto Lowering::currentName(const std::string& kexName) -> std::string {
    auto it = subst.find(kexName);
    return it != subst.end() ? it->second : kexName;
}

auto Lowering::snap(const ExprPtr& e) -> AtomicRef {
    if (e) {
        if (auto* v = std::get_if<Var>(&e->node)) {
            return {v->name, std::nullopt};
        }
        if (auto* l = std::get_if<Lit>(&e->node)) {
            return {"", *l};
        }
    }
    return {"_snap_null", std::nullopt};
}

auto Lowering::clone(const ExprPtr& e, const char* site) -> ExprPtr {
    if (!e) {
        throw LowerError(diag::Code::CloneOfNullExpr, {{"site", site}});
    }
    if (auto* v = std::get_if<Var>(&e->node)) {
        return var(v->name);
    }
    if (auto* l = std::get_if<Lit>(&e->node)) {
        auto out = std::make_unique<Expr>();
        out->node = *l;
        return out;
    }
    if (auto* c = std::get_if<Construct>(&e->node)) {
        if (c->args.empty()) {
            auto out = std::make_unique<Expr>();
            out->node = Construct{c->tag, {}};
            return out;
        }
    }
    throw LowerError(
        diag::Code::CloneOfNonAtomicExpr,
        {{"index", std::to_string(e->node.index())}, {"site", site}});
}

// Wrap `body` in the accumulated let-bindings, evaluated left-to-right
// (so binds[0] is the outermost let).
auto Lowering::wrapLets(std::vector<Binding>& binds, ExprPtr body) -> ExprPtr {
    for (auto it = binds.rbegin(); it != binds.rend(); ++it) {
        auto let = std::make_unique<Expr>();
        let->node = Let{std::move(it->name), std::move(it->value), std::move(body)};
        body = std::move(let);
    }
    return body;
}

auto Lowering::isAtomic(const Expr& e) -> bool {
    return std::holds_alternative<Lit>(e.node) || std::holds_alternative<Var>(e.node);
}

// Lower an AST expr and, if the result is compound, bind it to a fresh
// Let (recorded in `binds`) returning an atomic Var. Literals/vars pass
// through untouched. This is the ANF normalization step.
auto Lowering::atomize(const ast::ExprPtr& e, std::vector<Binding>& binds) -> ExprPtr {
    auto ir = lower(e);
    if (isAtomic(*ir)) {
        return ir;
    }
    auto name = fresh();
    binds.push_back({name, std::move(ir)});
    return var(name);
}

auto Lowering::opOf(TokenType t) -> Op {
    switch (t) {
        case TokenType::Plus: return Op::Add;
        case TokenType::Minus: return Op::Sub;
        case TokenType::Star: return Op::Mul;
        case TokenType::Slash: return Op::Div;
        case TokenType::Percent: return Op::Mod;
        case TokenType::Caret: return Op::Pow;
        case TokenType::EqEq: return Op::Eq;
        case TokenType::NotEq: return Op::Neq;
        case TokenType::LessThan: return Op::Lt;
        case TokenType::GreaterThan: return Op::Gt;
        case TokenType::LessEq: return Op::Lte;
        case TokenType::GreaterEq: return Op::Gte;
        case TokenType::AmpAmp: return Op::And;
        case TokenType::PipePipe: return Op::Or;
        default: throw LowerError(diag::Code::UnsupportedBinaryOperator);
    }
}

auto Lowering::isOrderingOp(Op op) -> bool {
    return op == Op::Lt || op == Op::Gt || op == Op::Lte || op == Op::Gte;
}

auto Lowering::orderingFunction(Op op) -> std::string {
    switch (op) {
        case Op::Lt: return "lt";
        case Op::Gt: return "gt";
        case Op::Lte: return "lte";
        default: return "gte";
    }
}

// A field default, lowered in its declaring module rather than in the one
// doing the constructing.
auto Lowering::lowerFieldDefault(const RecordInfo& info, const ast::ExprPtr& e) -> ExprPtr {
    if (info.owner.empty() || info.owner == currentModulePath) {
        return lower(e);
    }
    auto savedPath = currentModulePath;
    currentModulePath = info.owner;
    auto result = lower(e);
    currentModulePath = std::move(savedPath);
    return result;
}

} // namespace kex::ir

namespace kex::ir {

auto Lowering::constantSymbolOf(const ast::Expr& reference) const -> std::string {
    const auto constant = hir->referencedConstantOf(reference);
    const auto emitted = moduleFunctions.find(constant);
    if (emitted == moduleFunctions.end() || !moduleZeroArgFns.count(constant) ||
        emitted->second == currentFunctionSymbol) {
        return {};
    }
    return emitted->second;
}

} // namespace kex::ir
