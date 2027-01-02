// Dot call lowering functions of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "runtime_modules.hxx"
#include "primitives.hxx"
#include "erlang_operations.hxx"
#include <cstdlib>
#include <cstdio>
#include "../common/named_arguments.hxx"
#include "../common/mangle.hxx"
#include <algorithm>
#include "../common/well_known.hxx"
#include "../common/backend_tables.hxx"

namespace kex::ir {

// `X.module` (#857): what the checker knows of the module, handed to the
// runtime, which judges each function's intrinsics against its own table
// (`kex_intrinsic_module:describe/2`, #856). Built where it is written: a
// module nobody describes costs nothing.
static auto lowerModuleInfo(const semantic::ModuleInfo& info) -> ExprPtr {
    const auto listOf = [](std::vector<ExprPtr> items) {
        auto list = std::make_unique<Expr>();
        list->node = MakeList{std::move(items), std::nullopt};
        return list;
    };
    std::vector<ExprPtr> functions;
    for (const auto& function : info.functions) {
        std::vector<ExprPtr> reached;
        for (const auto& intrinsic : function.intrinsics) {
            reached.push_back(lit(LitKind::String, intrinsic));
        }
        std::vector<ExprPtr> parts;
        parts.push_back(lit(LitKind::String, function.name));
        parts.push_back(lit(LitKind::Int, std::to_string(function.arity)));
        parts.push_back(lit(LitKind::String, function.signature));
        parts.push_back(listOf(std::move(reached)));
        auto tuple = std::make_unique<Expr>();
        tuple->node = MakeTuple{std::move(parts)};
        functions.push_back(std::move(tuple));
    }
    std::vector<ExprPtr> args;
    args.push_back(lit(LitKind::String, info.name));
    args.push_back(listOf(std::move(functions)));
    auto call = std::make_unique<Expr>();
    call->node = Call{runtime::kModules, "describe", 2, std::move(args), false};
    return call;
}

// A literal `X.module.supports?(:f)` or `X.module.supported?`, folded for
// the BEAM (#856): what this backend implements is known now, so it is
// `false` where a function reaches an intrinsic the runtime lacks, `true`
// where it reaches none with a probe, and otherwise just those probes,
// asked when it runs. Null when the call is no such form, or the runtime's
// table cannot be read here: then the runtime tables answer.
static auto
foldModuleAvailability(const semantic::ModuleInfo& info, const std::optional<std::string>& only)
    -> ExprPtr {
    const auto* table = beamBackendTable();
    if (!table) {
        return nullptr;
    }
    // What the module needs whatever is called (BEAM interop), then each
    // function.
    auto verdict = semantic::judgeReached(*table, info.reached);
    for (const auto& function : info.functions) {
        if (!only || function.name == *only) {
            verdict = semantic::combine(
                std::move(verdict), semantic::judgeReached(*table, function.intrinsics));
        }
    }
    switch (verdict.availability) {
        case semantic::Availability::Supported: return lit(LitKind::Atom, "true");
        case semantic::Availability::Unsupported: return lit(LitKind::Atom, "false");
        case semantic::Availability::Probed: break;
    }
    std::vector<ExprPtr> probes;
    for (const auto& [category, function] : verdict.probes) {
        std::string module = "kex_intrinsic_";
        for (const char c : category) {
            module += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        std::vector<ExprPtr> parts;
        parts.push_back(lit(LitKind::Atom, module));
        parts.push_back(lit(LitKind::Atom, function));
        auto tuple = std::make_unique<Expr>();
        tuple->node = MakeTuple{std::move(parts)};
        probes.push_back(std::move(tuple));
    }
    auto list = std::make_unique<Expr>();
    list->node = MakeList{std::move(probes), std::nullopt};
    std::vector<ExprPtr> args;
    args.push_back(std::move(list));
    auto call = std::make_unique<Expr>();
    call->node = Call{runtime::kModules, "usable", 1, std::move(args), false};
    return call;
}

auto Lowering::foldModuleCall(const ast::DotCall& n) -> ExprPtr {
    if (!forBeam) {
        return nullptr; // the table is BEAM's
    }
    const auto* literal = n.receiver ? std::get_if<ast::DotCall>(&n.receiver->kind) : nullptr;
    if (!literal || literal->name != names::kModuleMember) {
        return nullptr;
    }
    const auto* info = hir->moduleInfoOf(*literal);
    if (!info) {
        return nullptr;
    }
    if (const auto* name = hir->supportsNameOf(n)) {
        return foldModuleAvailability(*info, *name);
    }
    if (n.name == "supported?" && n.args.empty() && !n.block) {
        return foldModuleAvailability(*info, std::nullopt);
    }
    return nullptr;
}

auto Lowering::lowerDotCallImpl(const ast::DotCall& n) -> ExprPtr {
    auto lowered = lowerDotCallBody(n);
    if (lowered) {
        noteProvenReceiver(n, *lowered);
    }
    return lowered;
}

auto Lowering::noteProvenReceiver(const ast::DotCall& n, Expr& lowered) -> void {
    const auto* resolved = n.receiver ? hir->resolvedTargetOf(n) : nullptr;
    if (!resolved || !resolved->passesReceiver) {
        return;
    }
    const auto type = hir->typeOf(*n.receiver);
    if (!type) {
        return;
    }
    Expr* at = &lowered;
    while (auto* let = std::get_if<Let>(&at->node)) {
        at = let->body.get();
    }
    auto* call = std::get_if<Call>(&at->node);
    if (!call || call->args.empty()) {
        return;
    }
    call->receiver = provenOf(type);
}

auto Lowering::provenOf(const semantic::TypePtr& type) const -> Proven {
    Proven proven;
    if (!type || !trustsTypes) {
        return proven;
    }
    proven.type = typeOfValue(type);
    proven.kind = valueKindOf(*type);
    const auto* named = std::get_if<semantic::NamedType>(&type->kind);
    if (proven.kind != ValueKind::Unknown || !named) {
        return proven;
    }
    // A record only where this module knows one layout of it.
    const auto record = records.find(named->name);
    if (record == records.end() || conflictingRecordLayouts.count(named->name)) {
        return proven;
    }
    proven.record = named->name;
    proven.recordSize = static_cast<int>(record->second.fields.size()) + 1;
    return proven;
}

auto Lowering::typeNamed(const std::string& identity) const -> Type {
    using Kind = Type::Kind;
    static const std::unordered_map<std::string, Kind> builtin = {
        {names::kIntegerType, Kind::Integer}, {names::kFloatType, Kind::Float},
        {names::kBoolType, Kind::Bool},       {names::kStringType, Kind::String},
        {names::kCharType, Kind::Char},       {names::kAtomType, Kind::Atom},
        {names::kListType, Kind::List},       {names::kMapType, Kind::Map}};
    if (!typesHold) {
        return {};
    }
    if (const auto found = builtin.find(identity); found != builtin.end()) {
        return {found->second, {}};
    }
    // A value of one is a value of what it stands for.
    if (untaggedTypes.contains(identity)) {
        return {};
    }
    if (records.contains(identity)) {
        return conflictingRecordLayouts.contains(identity) ? Type{} : Type{Kind::Record, identity};
    }
    const Type variant{Kind::Variant, identity};
    if (identity == names::kOptionalType) {
        return variant;
    }
    if (const auto own = sumTypes.find(identity); own != sumTypes.end()) {
        const auto isType = [&](const std::string& member) {
            return builtin.contains(member) || records.contains(member) ||
                   sumTypes.contains(member) || untaggedTypes.contains(member) ||
                   externalTypeVariants.contains(member);
        };
        return std::ranges::any_of(own->second, isType) ? Type{} : variant;
    }
    // Another unit's interface does not say which of the two a bare name is.
    if (const auto other = externalTypeVariants.find(identity);
        other != externalTypeVariants.end() &&
        std::ranges::all_of(other->second, [](const auto& tag) { return !tag.second; })) {
        return variant;
    }
    return {};
}

auto Lowering::typeOfValue(const semantic::TypePtr& type) const -> Type {
    using Kind = Type::Kind;
    if (!type || !typesHold) {
        return {};
    }
    if (const auto* primitive = std::get_if<semantic::PrimitiveType>(&type->kind)) {
        switch (primitive->kind) {
            case semantic::PrimitiveType::Integer: return {Kind::Integer, {}};
            case semantic::PrimitiveType::Char: return {Kind::Char, {}};
            case semantic::PrimitiveType::String: return {Kind::String, {}};
            case semantic::PrimitiveType::Bool: return {Kind::Bool, {}};
            case semantic::PrimitiveType::Atom: return {Kind::Atom, {}};
            case semantic::PrimitiveType::Void: return {};
        }
    }
    if (std::holds_alternative<semantic::SizedIntType>(type->kind)) {
        return {Kind::Integer, {}};
    }
    if (std::holds_alternative<semantic::SizedFloatType>(type->kind)) {
        return {Kind::Float, {}};
    }
    if (std::holds_alternative<semantic::ListType>(type->kind)) {
        return {Kind::List, {}};
    }
    if (std::holds_alternative<semantic::MapType>(type->kind)) {
        return {Kind::Map, {}};
    }
    if (std::holds_alternative<semantic::OptionalType>(type->kind)) {
        return {Kind::Variant, names::kOptionalType};
    }
    // `Float` as it is written: some Float, whatever its width.
    if (const auto* bound = std::get_if<semantic::ConstrainedType>(&type->kind)) {
        return bound->traitName == names::kFloatType ? Type{Kind::Float, {}} : Type{};
    }
    // The program's own type of a name the prelude has too: which of the two
    // the tables below hold is not said.
    if (const auto* named = std::get_if<semantic::NamedType>(&type->kind);
        named && !named->shadowsPrelude) {
        return typeNamed(named->name);
    }
    return {};
}

auto Lowering::typeOfField(const std::string& record, const std::string& field) const -> Type {
    const auto layout = recordLayouts.find(record);
    if (layout == recordLayouts.end() || conflictingRecordLayouts.contains(record)) {
        return {};
    }
    const auto found = std::ranges::find(layout->second, field, &FieldLayout::name);
    return found == layout->second.end() ? Type{} : typeNamed(found->type.name);
}

// `f(x, ...)`, where the checker proved what `x` is: noted on the call as a
// receiver's is (noteProvenReceiver). Only for a variable the lowered call
// passes first: a call may pass something before what was written (a
// capability context).
auto Lowering::noteProvenArgument(const ast::FunctionCall& n, Expr& lowered) -> void {
    const auto* first = n.args.empty() ? nullptr : n.args.front().get();
    const auto* id = first ? std::get_if<ast::Identifier>(&first->kind) : nullptr;
    if (!id || !subst.count(id->name)) {
        return;
    }
    Expr* at = &lowered;
    while (auto* let = std::get_if<Let>(&at->node)) {
        at = let->body.get();
    }
    auto* call = std::get_if<Call>(&at->node);
    const auto* passed =
        call && !call->args.empty() ? std::get_if<Var>(&call->args[0]->node) : nullptr;
    if (!passed || passed->name != currentName(id->name)) {
        return;
    }
    call->receiver = provenOf(hir->typeOf(*first));
}

// How a value of `type` is held, for the types a type test tells apart. A
// Char is a tagged tuple, and stays unknown.
auto Lowering::valueKindOf(const semantic::Type& type) -> ValueKind {
    if (const auto* primitive = std::get_if<semantic::PrimitiveType>(&type.kind)) {
        switch (primitive->kind) {
            case semantic::PrimitiveType::Integer: return ValueKind::Integer;
            case semantic::PrimitiveType::String: return ValueKind::Binary;
            case semantic::PrimitiveType::Bool: return ValueKind::Boolean;
            case semantic::PrimitiveType::Atom: return ValueKind::Atom;
            default: return ValueKind::Unknown;
        }
    }
    if (std::holds_alternative<semantic::SizedIntType>(type.kind)) {
        return ValueKind::Integer;
    }
    if (std::holds_alternative<semantic::SizedFloatType>(type.kind)) {
        return ValueKind::Float;
    }
    if (std::holds_alternative<semantic::ListType>(type.kind)) {
        return ValueKind::List;
    }
    if (std::holds_alternative<semantic::MapType>(type.kind)) {
        return ValueKind::Map;
    }
    return ValueKind::Unknown;
}

auto Lowering::lowerDotCallBody(const ast::DotCall& n) -> ExprPtr {
    // `X.module` and `info.supports?(:f)` (#857, #856): the compiler's own.
    // The receiver of `X.module` is a module path, no value.
    if (n.name == names::kModuleMember) {
        if (const auto* info = hir->moduleInfoOf(n)) {
            return lowerModuleInfo(*info);
        }
        return runtimeError("`.module` is answered by the checker, which --no-check skips");
    }
    if (auto folded = foldModuleCall(n)) {
        return folded;
    }
    if (n.name == names::kSupportsCall && n.receiver) {
        if (const auto* name = hir->supportsNameOf(n)) {
            std::vector<Binding> binds;
            std::vector<ExprPtr> args;
            args.push_back(atomize(n.receiver, binds));
            args.push_back(lit(LitKind::String, *name));
            return wrapLets(binds, callE(runtime::kModules, "supports", 2, std::move(args)));
        }
    }
    // A bare mutating `!` call used where its rebind can't be applied is
    // a runtime error (matching the walker's behaviour). Statement-position
    // `!` calls are lowered by the caller as value + rebind.
    if (n.mutating && !m_lowerMutatingAsValue) {
        const auto loc = faultPrefix();
        return callE(
            primitives::kModule, primitives::kFail, 1,
            one(
                lit(LitKind::String,
                    loc + "runtime error: '!' requires a variable binding as the receiver")));
    }
    // The receiver type's own implementation, where the run-time dispatch
    // cannot find it (ownImplementationOf): a distinct type's value is erased.
    if (const auto own = ownImplementationOf(n);
        own.reason == OwnImplementation::Reason::DistinctType) {
        std::vector<ExprPtr> args;
        args.push_back(lower(n.receiver));
        for (const auto& arg : n.args) {
            args.push_back(lower(arg));
        }
        // A foul one takes the capability context, as its definition does.
        if (makeFunctionIsFoul(
                ownerNameOf(hir->targetOf(n).owner), n.name, static_cast<int>(args.size()))) {
            args.push_back(currentContext());
        }
        const auto arity = static_cast<int>(args.size());
        auto call = std::make_unique<Expr>();
        call->node = Call{std::string{}, own.symbol, arity, std::move(args), false};
        return call;
    }
    // The calls the checker decided by what they name, each to its handler.
    switch (const auto& target = hir->targetOf(n); target.kind) {
        case hir::TargetKind::Foreign: return lowerRuntimeCall(n, target.owner);
        case hir::TargetKind::Builtin:
            return names::isIntrinsicPath(target.owner) ? lowerRuntimeCall(n, target.owner)
                   : n.name == "register"               ? lowerSupervisorRegister(n, target.owner)
                                                        : lowerProcessSpawn(n, target.owner);
        case hir::TargetKind::Conversion: return lowerConversion(n, target.owner);
        case hir::TargetKind::TypeTest: return lowerTypeTest(n, target.owner);
        case hir::TargetKind::Intrinsic:
            if (const auto* answer = hir->typeOfAnswer(n)) {
                return lowerTypeOf(n, *answer);
            }
            break;
        case hir::TargetKind::TraitFunction:
            if (auto call = implementorTraitCall(n)) {
                return call;
            }
            if (auto call = lowerTraitDictionaryCall(n)) {
                return call;
            }
            break;
        case hir::TargetKind::FieldRead:
            if (auto field = thisFieldRead(n)) {
                return field;
            }
            if (auto field = staticFieldRead(n)) {
                return field;
            }
            if (auto call = staticFieldCall(n)) {
                return call;
            }
            break;
        default: break;
    }
    // The module a call written on a module path names, as the checker
    // decided it (`Util` of `Util.double(21)`).
    std::vector<std::string> path;
    // A type variable the function was passed (`A.identity`, §12 step 7) is a
    // value, the type's atom, and no module.
    const auto* letter = std::get_if<ast::UpperIdentifier>(&n.receiver->kind);
    const bool throughTypeVariable = letter && typeParameterVars.contains(letter->name);
    const auto calledModule = !throughTypeVariable && modulePath(*n.receiver, path)
                                  ? checkedCallModule(n)
                                  : std::string{};
    if (const auto* resolved = hir->resolvedTargetOf(n)) {
        // One of this unit's own functions on a `This` in a trait default
        // (`this.max(low)` in Comparable's `clamp`): as a trait function's.
        if (resolved->backendModule.empty()) {
            if (auto call = implementorTraitCall(n)) {
                return call;
            }
        }
        if (!resolved->localDispatchTypes.empty() &&
            resolved->localDispatchTypes.front().starts_with("Server<") &&
            (resolved->servingSlot ||
             !serverFunctionCall(n, resolved->localDispatchTypes.front()))) {
            return lowerServerSlotCall(n, *resolved);
        }
        if (!resolved->localDispatchTypes.empty() &&
            resolved->localDispatchTypes.front().starts_with("Delayed<")) {
            return lowerDelayedSlotCall(n);
        }
        // Semantic analysis has already applied lexical `using` policy
        // and argument-type specificity. Once it names an imported
        // target, source-import priority must not override that choice.
        // A type's own function, inherited trait defaults included, is the
        // checker's decision too (ownerOfCall): it records no target then.
        // A call into a capability must reach the substitution dispatch,
        // which lives on the module-qualified path below. If the resolver
        // claims it first the call goes straight to the real
        // implementation and `with` silently does nothing — the fail-open
        // this feature exists to prevent (kexhq/kex#143).
        const auto capabilityTarget =
            isCapabilityModule(calledModule) && capabilityInterfaceHas(calledModule, n.name)
                ? calledModule
                : std::string{};
        return lowerResolvedCall(n, *resolved, capabilityTarget);
    }
    if (!calledModule.empty()) {
        if (auto call = lowerModuleFunctionCall(n, calledModule, path)) {
            return call;
        }
    }
    if (const auto* type = std::get_if<ast::UpperIdentifier>(&n.receiver->kind)) {
        if (auto call = lowerTypeNamespaceCall(n, *type)) {
            return call;
        }
    }
    return lowerValueReceiverCall(n);
}

// A dot call on a value receiver that no earlier case claimed: the
// receiver atomized once, then the case the checker decided.
auto Lowering::lowerValueReceiverCall(const ast::DotCall& n) -> ExprPtr {
    // UFCS function on a value receiver. Atomize the receiver once so
    // functions that use it several times (min/get/count/…) don't
    // re-evaluate it; `ret` wraps the result in that binding.
    std::vector<Binding> rb;
    auto rv_ = atomize_ir(lower(n.receiver), rb);
    // Extract the atomic name so we can produce fresh Var refs on demand
    // without relying on cloning the original unique_ptr (avoids a
    // GCC-specific null-after-move issue on Linux CI).
    auto rvName = std::get_if<Var>(&rv_->node) ? std::get_if<Var>(&rv_->node)->name : std::string{};
    auto rvLit = std::get_if<Lit>(&rv_->node) ? std::optional<Lit>{*std::get_if<Lit>(&rv_->node)}
                                              : std::nullopt;
    auto rv = [&]() -> ExprPtr {
        if (!rvName.empty()) {
            return var(rvName);
        }
        if (rvLit) {
            auto e = std::make_unique<Expr>();
            e->node = *rvLit;
            return e;
        }
        return var("_rv_bug");
    };
    auto& m = n.name;
    auto ret = [&](ExprPtr e) { return wrapLets(rb, std::move(e)); };

    // The receiver type's own implementation (ownImplementationOf): a
    // module's free function over the module's own type (kexhq/kex#230).
    if (const auto own = ownImplementationOf(n);
        own.reason == OwnImplementation::Reason::ModuleFunction) {
        std::vector<ExprPtr> args;
        args.push_back(rv());
        for (const auto& a : n.args) {
            args.push_back(atomize_ir(lower(a), rb));
        }
        return ret(localCallExpr(own.symbol, std::move(args)));
    }

    // A function of a module of this unit the checker selected for the call
    // (`10.double` under `using Utils`): `double(10)`, the receiver first.
    if (const auto* selected = hir->selectedSignatureOf(n);
        selected && !selected->declaringModule.empty() && n.namedArgs.empty()) {
        if (const auto emitted = moduleFunctions.find(selected->declaringModule + "." + n.name);
            emitted != moduleFunctions.end()) {
            std::vector<ExprPtr> args;
            args.push_back(rv());
            for (const auto& value : n.args) {
                args.push_back(atomize_ir(lower(value), rb));
            }
            if (n.block) {
                args.push_back(atomize_ir(lower(*n.block), rb));
            } else {
                passOmittedArguments(args, selected);
            }
            return ret(localCallExpr(emitted->second, std::move(args)));
        }
    }

    // A local function only claims the call when it is defined at THIS
    // arity; otherwise the external/prelude receiver function handles it.
    // `this.map.get(k, default)` inside a `make Box do get(key) ... end`
    // block used to compile to a local get/3 that was never defined.
    // A call that labels arguments or leaves defaulted ones out is written
    // shorter than the function it binds, whose arity is the one that counts.
    const MakeFunction* declared = makeFunctionFor(n);
    const auto* freeFunction = [&]() -> const semantic::Signature* {
        const auto* selected =
            declared || !n.namedArgs.empty() ? nullptr : hir->selectedSignatureOf(n);
        if (!selected || !selected->clause || !selected->declaringModule.empty()) {
            return nullptr;
        }
        const auto written = n.args.size() + 1;
        const bool leavesOut = n.block ? blockTakesNext(*selected, written)
                                       : selected->clause->params.size() > written;
        return leavesOut ? selected : nullptr;
    }();
    const int ufcsArity = declared ? static_cast<int>(declared->def->clauses[0].params.size()) + 1
                          : freeFunction ? static_cast<int>(freeFunction->clause->params.size())
                                         : static_cast<int>(n.args.size() + n.namedArgs.size()) +
                                               1 + (n.block ? 1 : 0);
    const bool localArityExists =
        localFunctionArities.empty() ||
        localFunctionArities.count(m + "/" + std::to_string(ufcsArity)) > 0;

    // The checker decided a call only a `make` of a module not in scope
    // here answers (`Hidden`): the same "Undefined function" the walker
    // raises, naming the missing `using` when labelled arguments chose it.
    if (hir->targetOf(n).kind == hir::TargetKind::Hidden) {
        const auto& hidden = hir->targetOf(n);
        const auto hint = hidden.owner.empty() || n.namedArgs.empty()
                              ? std::string{}
                              : " — `" + hidden.owner + "` defines a matching `" + n.name +
                                    "`; add `using " + hidden.owner + "`";
        return ret(undefinedFunction(n.name, rv(), hint));
    }

    // A call the checker left to the value with no target of its own: the
    // one module answering it at this arity, else the prelude's dispatcher,
    // which looks the function up on the value as the walker does. Several
    // modules' providers are the checker's choice (its alternatives), never
    // made here.
    //
    // Only for a program the checker did not decide in full: one built with
    // `--no-check`, or whose check failed and is lowered all the same. In a
    // checked program every call is decided, and lowering makes no choice of
    // its own (kexhq/kex#667); one reaching here is a checker bug, reported
    // as one rather than answered by a search by name.
    if (externalModules && (!localFunctions.count(m) || !localArityExists) && hir &&
        hir->targetOf(n).kind == hir::TargetKind::Undecided && hir->decidesEveryCall() &&
        externalModules->receiverFunctions.count(m)) {
        throw LowerError(
            diag::Code::UndecidedCallInCheckedProgram,
            {{"name", m},
             {"arity",
              std::to_string(
                  static_cast<int>(n.args.size() + n.namedArgs.size()) + 1 + (n.block ? 1 : 0))}});
    }
    if (externalModules && (!localFunctions.count(m) || !localArityExists)) {
        if (const auto found = externalModules->receiverFunctions.find(m);
            found != externalModules->receiverFunctions.end()) {
            const int arity =
                static_cast<int>(n.args.size() + n.namedArgs.size()) + 1 + (n.block ? 1 : 0);
            std::map<std::string, std::vector<const ExternalModules::ReceiverFunction*>> byModule;
            // A unit's `make` for a type declared outside its module, out of
            // scope here, was decided `Hidden` by the checker.
            for (const auto& candidate : found->second) {
                if (candidate.beamArity == arity) {
                    byModule[candidate.moduleAtom].push_back(&candidate);
                }
            }
            const auto chosen =
                byModule.size() == 1 ? byModule.begin() : byModule.find(names::kPreludeModule);
            if (chosen != byModule.end()) {
                if (!n.namedArgs.empty()) {
                    throw LowerError(diag::Code::NamedArgumentsUndecided, {{"function", m}});
                }
                std::vector<ExprPtr> args;
                args.push_back(rv());
                for (const auto& a : n.args) {
                    args.push_back(atomize_ir(lower(a), rb));
                }
                if (n.block) {
                    args.push_back(atomize_ir(lower(*n.block), rb));
                }
                const auto& providers = chosen->second;
                const auto function = providers.size() == 1 ? providers.front()->beamFunction : m;
                // KEX_SEARCH_AUDIT=1: each call this name-based search still
                // decides, so the checker can be taught to decide it
                // instead (kexhq/kex#667).
                static const bool audit = std::getenv("KEX_SEARCH_AUDIT") != nullptr;
                if (audit) {
                    std::fprintf(
                        stderr, "search: %s/%d -> %s:%s (%zu module%s, decided %d %s)\n", m.c_str(),
                        arity, chosen->first.c_str(), function.c_str(), byModule.size(),
                        byModule.size() == 1 ? "" : "s", static_cast<int>(hir->targetOf(n).kind),
                        hir->targetOf(n).owner.c_str());
                }
                return ret(callE(chosen->first, function, arity, std::move(args)));
            }
            if (!byModule.empty()) {
                return ret(runtimeError(
                    "ambiguous receiver function: " + m + "/" + std::to_string(arity)));
            }
        }
    }
    // Generic UFCS fallback: a field access or a make-block function are
    // BOTH emitted as local functions taking the receiver first, so
    // `x.foo(a, b)` → `apply 'foo'/3(x, a, b)`. This is exactly how the
    // string emitter resolves record field access and make-block functions
    // without needing types. Gated on localFunctions so an UNPORTED builtin
    // (e.g. `.get`/`.map`) errors loudly instead of silently becoming a
    // call to a function that doesn't exist. A trailing block (`x.some { ...
    // }`) is passed as the final argument — the block-typed parameter — to
    // match the interpreter, which appends the evaluated block to the args.
    // Only take the local path when a local definition exists at THIS
    // arity. `this.map.get(k, default)` inside a `make Box do get(key) ...`
    // block otherwise compiled to a local get/3 that was never defined,
    // because the name alone matched. Falling through lets the prelude's
    // receiver function (Map.get here) handle it, which is what the
    // interpreter already does.
    if (localFunctions.count(n.name) && localArityExists) {
        std::vector<Binding> binds;
        std::vector<ExprPtr> args;
        args.push_back(rv());
        if (const auto* placed = declared) {
            for (auto& slot : placeFunctionArguments(n, *placed, binds)) {
                args.push_back(std::move(slot));
            }
        } else {
            for (const auto& a : n.args) {
                args.push_back(atomize(a, binds));
            }
            // Make-block functions lower receiver-first. Named arguments
            // follow positional ones in the common `function(Type, name:
            // value)` form.
            for (const auto& [_, value] : n.namedArgs) {
                args.push_back(atomize(value, binds));
            }
            if (n.block) {
                args.push_back(atomize(*n.block, binds));
            }
            passOmittedArguments(args, freeFunction);
        }
        auto ex = std::make_unique<Expr>();
        // The make function the checker selected says whether it takes the
        // capability context. By name and arity alone a pure `Headers.remove(name)`
        // elsewhere in the program answered for a foul
        // `Repository.remove(id)`, which then went out one argument
        // short and reached the wrong arity's dispatcher: "Undefined
        // function: remove" once Net.HTTP was linked (kexhq/kex#451).
        if (const auto* owned = declared ? declared : selectedMakeFunction(n)) {
            if (threadsCapabilities() && owned->def->isFoul) {
                args.push_back(currentContext());
            }
            const int callArity = static_cast<int>(args.size());
            ex->node = Call{"", n.name, callArity, std::move(args), false};
        } else if (auto overload = selectedOverloadSymbol(n); !overload.empty()) {
            // `["ab"].total` is `total(["ab"])`: among overloads no value
            // can tell apart, the one the checker selected (kexhq/kex#1409).
            if (callNeedsContext(n.name, static_cast<int>(args.size()))) {
                args.push_back(currentContext());
            }
            ex->node = Call{"", overload, static_cast<int>(args.size()), std::move(args), false};
        } else {
            ex->node = localCall(n.name, std::move(args));
        }
        return ret(wrapLets(binds, std::move(ex)));
    }
    // External loaded module functions (UFCS): tree.size → 'Kex.BinaryTree':'Tree.size'(tree)
    return ret(undefinedFunctionOrField(n, rv()));
}

// `Type.of(x)` the checker answered (`Intrinsic`): the recorded shape as a
// literal record, ahead of every dispatch path, like the walker's.
auto Lowering::lowerTypeOf(const ast::DotCall& n, const semantic::StaticTypeAnswer& answer)
    -> ExprPtr {
    std::vector<Binding> binds;
    // A value argument still runs (it may have effects); one that
    // NAMES a function does not — `Date.parse` alone is a call
    // missing its argument, which would not even compile.
    if (answer.evaluateArgument) {
        for (const auto& arg : n.args) {
            if (arg) {
                binds.push_back({fresh("TypeArg"), lower(arg)});
            }
        }
    }
    // A type token from another unit contains no call to that
    // unit. Load its companion before `Type.constructors` (or
    // record-field reflection) reads the layouts it registers.
    if (externalModules) {
        auto owner = answer.type.name;
        // `Type.of(Kinds.Red)` can record only the bare ADT name
        // (`Kind`); the written constructor still names its unit.
        if (!n.args.empty() && n.args.front()) {
            if (const auto* named = std::get_if<ast::DotCall>(&n.args.front()->kind)) {
                std::vector<std::string> path;
                if (named->receiver && modulePath(*named->receiver, path)) {
                    std::string source = kex::join(path, ".");
                    if (auto module = externalModules->nameToAtom.find(source);
                        module != externalModules->nameToAtom.end()) {
                        binds.push_back(
                            {fresh("TypeLoaded"), callE(
                                                      "code", "ensure_loaded", 1,
                                                      one(lit(LitKind::Atom, module->second)))});
                    }
                }
            }
        }
        for (;;) {
            const auto dot = owner.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            owner.resize(dot);
            if (auto module = externalModules->nameToAtom.find(owner);
                module != externalModules->nameToAtom.end()) {
                binds.push_back(
                    {fresh("TypeLoaded"),
                     callE("code", "ensure_loaded", 1, one(lit(LitKind::Atom, module->second)))});
                break;
            }
        }
    }
    return wrapLets(binds, typeLiteral(answer.type));
}

// In a trait's default copied into `make T` (inheritedDefaults), a function
// of T called on a value of type `This` (`this.compare(other)` in
// Comparable's `max`) is called on a T: T's own implementation, which the
// dispatcher would reach at run time, called directly. The checker typed the
// default once, for every implementor; the copy knows which one it is for,
// and only then can a pass put it in place. Null for any other call.
auto Lowering::implementorTraitCall(const ast::DotCall& n) -> ExprPtr {
    if (currentMakeType.empty() || n.block || !n.namedArgs.empty()) {
        return nullptr;
    }
    if (!semantic::isThisPlaceholder(hir->typeOf(*n.receiver))) {
        return nullptr;
    }
    // T's own, in this unit: an extension compiled apart only answers for a
    // type without one. Emitted as `function/T` where types share the name.
    const auto arity = n.args.size() + 1;
    const auto& owner = currentMakeType;
    if (!ownsFunction(owner, n.name) || !takesPlainParameters(n.name, owner)) {
        return nullptr;
    }
    const auto symbol = collidingImplementationName(n.name, owner, arity);
    if (!symbol) {
        return nullptr;
    }
    // A Number is an Integer or a Float first: where either has its own
    // implementation, the dispatcher sends its values there.
    if (owner == names::kNumberTrait) {
        for (const auto& narrower : {names::kIntegerType, names::kFloatType}) {
            if (ownsFunction(narrower, n.name)) {
                return nullptr;
            }
        }
    }
    std::vector<Binding> binds;
    std::vector<ExprPtr> args;
    args.push_back(atomize_ir(lower(n.receiver), binds));
    for (const auto& arg : n.args) {
        args.push_back(atomize_ir(lower(arg), binds));
    }
    // A foul one takes the capability context, which `localCallExpr` adds by
    // the function's name, not by the name its implementation is emitted under.
    if (makeFunctionIsFoul(owner, n.name, static_cast<int>(arity))) {
        args.push_back(currentContext());
    }
    return wrapLets(binds, localCallExpr(*symbol, std::move(args)));
}

// A function of the trait a lexical parameter is typed by (`TraitFunction`):
// called through the hidden dictionary its caller supplied, whose tuple
// slots follow the trait declaration's required-function order. Null when
// the receiver has no dictionary holding the function.
auto Lowering::lowerTraitDictionaryCall(const ast::DotCall& n) -> ExprPtr {
    std::string receiverName;
    if (const auto* receiver = std::get_if<ast::Identifier>(&n.receiver->kind)) {
        receiverName = receiver->name;
    } else if (std::holds_alternative<ast::ThisExpr>(n.receiver->kind)) {
        receiverName = "this";
    }
    const auto dictionaries = traitDictionaries.find(receiverName);
    if (dictionaries == traitDictionaries.end()) {
        return nullptr;
    }
    for (const auto& [trait, dictionary] : dictionaries->second) {
        const auto functions = traitFunctions.find(trait);
        if (functions == traitFunctions.end()) {
            continue;
        }
        const auto function = std::find_if(
            functions->second.begin(), functions->second.end(),
            [&](const auto& candidate) { return candidate.name == n.name; });
        if (function == functions->second.end()) {
            continue;
        }
        std::vector<Binding> binds;
        std::vector<ExprPtr> args;
        args.push_back(atomize(n.receiver, binds));
        for (const auto& arg : n.args) {
            args.push_back(atomize(arg, binds));
        }
        if (n.block) {
            args.push_back(atomize(*n.block, binds));
        }
        const auto slot = static_cast<int>(std::distance(functions->second.begin(), function)) + 1;
        auto callee = atomize_ir(fieldGet(var(dictionary), slot), binds);
        auto indirect = std::make_unique<Expr>();
        indirect->node = CallIndirect{std::move(callee), std::move(args), false};
        return wrapLets(binds, std::move(indirect));
    }
    return nullptr;
}

// A field of the record a `make` block is lowering, read through `this`
// (`FieldRead`): its slot in this unit's layout. Null for any other read.
auto Lowering::thisFieldRead(const ast::DotCall& n) -> ExprPtr {
    const bool thisReceiver = std::holds_alternative<ast::ThisExpr>(n.receiver->kind) ||
                              (std::holds_alternative<ast::Identifier>(n.receiver->kind) &&
                               std::get<ast::Identifier>(n.receiver->kind).name == "this");
    if (!thisReceiver || !n.args.empty() || !n.namedArgs.empty() || n.block) {
        return nullptr;
    }
    const auto candidates = fieldAccessors.find(n.name);
    if (candidates == fieldAccessors.end()) {
        return nullptr;
    }
    // `this` of a `make Type<Point>` is a `Type` record.
    const auto test = typeTestOf(currentMakeType);
    const auto& record = test.typeValue.empty() ? currentMakeType : test.identity;
    const auto selected = std::find_if(
        candidates->second.begin(), candidates->second.end(),
        [&](const auto& candidate) { return candidate.record == record; });
    if (selected == candidates->second.end()) {
        return nullptr;
    }
    auto read = fieldGet(lower(n.receiver), selected->position);
    std::get<FieldGet>(read->node).type = typeOfField(selected->record, n.name);
    return read;
}

// A function of the module the checker named for a call written on a module
// path (`Util.double(21)`, `Util.Math.double(21)`): this unit's, or one
// compiled apart. Null when neither emits it.
auto Lowering::lowerModuleFunctionCall(
    const ast::DotCall& n, const std::string& module, const std::vector<std::string>& path)
    -> ExprPtr {
    // A constructor written with its module (`Shapes.Circle(1)`) builds its value
    // here, as the bare one does. A call to the module's function for it would
    // keep a constant of such values from being a literal: what a `compiled`
    // block leaves in a module is written this way.
    if (hir->targetOf(n).kind == hir::TargetKind::Constructor && n.namedArgs.empty() && !n.block) {
        std::vector<Binding> binds;
        std::vector<ExprPtr> args;
        for (const auto& a : n.args) {
            args.push_back(atomize(a, binds));
        }
        auto value = std::make_unique<Expr>();
        value->node = Construct{constructorTag(n, n.name), std::move(args)};
        return wrapLets(binds, std::move(value));
    }
    const auto qualKey = module + "." + n.name;
    auto it = moduleFunctions.find(qualKey);
    // A call into a capability asks the context first and
    // falls back to the capability's own body, which is what
    // runs when nothing replaced it (kexhq/kex#181).
    const bool importedCapability =
        externalModules && externalModules->capabilityModules.count(module) > 0;
    if (it != moduleFunctions.end() && threadsCapabilities() &&
        (capabilityModules.count(module) || importedCapability) &&
        capabilityInterfaceHas(module, n.name) && n.namedArgs.empty()) {
        std::vector<Binding> binds;
        std::vector<std::string> argVars;
        for (const auto& a : n.args) {
            auto name = fresh("CapArg");
            binds.push_back({name, atomize(a, binds)});
            argVars.push_back(name);
        }
        // A trailing block is a source argument like any
        // other; leaving it out called the replacement
        // short one argument, which is why block-form
        // capability calls used to skip substitution
        // entirely and silently reach the real
        // implementation.
        if (n.block) {
            auto name = fresh("CapArg");
            binds.push_back({name, atomize(*n.block, binds)});
            argVars.push_back(name);
        }
        auto argsFrom = [&](const std::string& lead) {
            std::vector<ExprPtr> out;
            if (!lead.empty()) {
                out.push_back(var(lead));
            }
            for (const auto& v : argVars) {
                out.push_back(var(v));
            }
            return out;
        };
        // No context in scope: nothing can have replaced the capability, so
        // the lookup is skipped (see capabilityDispatchLowered).
        if (currentContextVar.empty()) {
            auto direct = std::make_unique<Expr>();
            direct->node = localCall(it->second, argsFrom(""));
            return wrapLets(binds, std::move(direct));
        }
        std::vector<ExprPtr> getArgs;
        getArgs.push_back(lit(LitKind::String, module));
        getArgs.push_back(currentContext());
        getArgs.push_back(lit(LitKind::Atom, "undefined"));
        auto impl = fresh("Impl");
        Match m;
        m.subjects.push_back(
            callE(primitives::kMapModule, primitives::kGetOr, 3, std::move(getArgs)));
        MatchClause missing;
        auto undef = atomPattern("undefined");
        missing.patterns.push_back(std::move(undef));
        auto direct = std::make_unique<Expr>();
        direct->node = localCall(it->second, argsFrom(""));
        missing.body = std::move(direct);
        m.clauses.push_back(std::move(missing));
        MatchClause replaced;
        auto bound = std::make_unique<Pattern>();
        bound->kind = PatKind::Var;
        bound->name = impl;
        replaced.patterns.push_back(std::move(bound));
        // Runtime dispatch: the implementation replacing the
        // capability is typically defined in a different unit
        // from this call site, so there is no local symbol to
        // name (kexhq/kex#181).
        std::vector<ExprPtr> passed;
        for (const auto& v : argVars) {
            passed.push_back(var(v));
        }
        // A capability's members are foul by construction, so
        // the implementation takes the context too — the
        // runtime dispatch has to hand it over just as a
        // direct call would.
        passed.push_back(currentContext());
        auto passedList = std::make_unique<Expr>();
        passedList->node = MakeList{std::move(passed), std::nullopt};
        std::vector<ExprPtr> dispatchArgs;
        dispatchArgs.push_back(var(impl));
        dispatchArgs.push_back(lit(LitKind::String, n.name));
        dispatchArgs.push_back(std::move(passedList));
        auto dispatched = callE(runtime::kValues, "dispatch_function", 3, std::move(dispatchArgs));
        replaced.body = std::move(dispatched);
        m.clauses.push_back(std::move(replaced));
        auto chosen = std::make_unique<Expr>();
        chosen->node = std::move(m);
        return wrapLets(binds, std::move(chosen));
    }
    if (it != moduleFunctions.end()) {
        std::vector<Binding> binds;
        if (!n.namedArgs.empty()) {
            auto pit = fnParamNames.find(qualKey);
            if (pit == fnParamNames.end()) {
                throw LowerError(diag::Code::NamedArgsUnknownModuleParams, {{"function", qualKey}});
            }
            // The clause the checker chose for these labels.
            const auto* signature = hir->selectedSignatureOf(n);
            const auto* selected = signature ? signature->clause : nullptr;
            const auto pnames = clauseNames(selected, pit->second);
            std::vector<std::string> labels;
            for (const auto& [label, _] : n.namedArgs) {
                labels.push_back(label);
            }
            const auto placed = placeArguments(pnames, labels, n.args.size() + bool(n.block));
            std::vector<ExprPtr> slots(pnames.size());
            for (size_t i = 0; i < n.namedArgs.size(); ++i) {
                if (placed.labelSlots[i] != PlacedArguments::npos) {
                    slots[placed.labelSlots[i]] = atomize(n.namedArgs[i].second, binds);
                }
            }
            std::vector<ExprPtr> positional;
            for (const auto& a : n.args) {
                positional.push_back(atomize(a, binds));
            }
            if (n.block) {
                positional.push_back(atomize(*n.block, binds));
            }
            for (size_t k = 0; k < positional.size(); ++k) {
                if (placed.positionalSlots[k] != PlacedArguments::npos) {
                    slots[placed.positionalSlots[k]] = std::move(positional[k]);
                }
            }
            fillDefaultSlots(qualKey, slots, selected);
            return wrapLets(binds, localCallExpr(it->second, std::move(slots)));
        }
        std::vector<ExprPtr> args;
        for (const auto& a : n.args) {
            args.push_back(atomize(a, binds));
        }
        if (n.block) {
            args.push_back(atomize(*n.block, binds));
        }
        if (!n.block && passOmittedArguments(args, hir->selectedSignatureOf(n))) {
            // By name, the defaults are those of the first overload that has any.
        } else if (auto defaults = fnDefaults.find(qualKey);
                   defaults != fnDefaults.end() && args.size() < defaults->second.size() &&
                   !(n.block && blockFitsExactOverload(qualKey, args.size()))) {
            args.resize(defaults->second.size());
            fillDefaultSlots(qualKey, args);
        }
        // `Module.name` may be a zero-param VALUE binding
        // rather than a real function — `let render =
        // Template.html(...)` in `module M do ... end`,
        // reached here as `M.render(x)` from OUTSIDE it (the
        // identical call from WITHIN the same module is
        // `lowerFunctionCall`'s own `zeroArgThunk` check —
        // see its comment for the full story). Its only
        // emitted arity is 0 (the thunk that hands back the
        // closure), so calling it directly at this call's own
        // arity emitted a call to an arity that was never
        // defined and erlc rejected the module outright:
        // `undefined function 'M.render'/1`, a dangling
        // reference to something that only ever existed as
        // `render/0`. Evaluate the thunk first, then apply
        // the supplied args to what it returns.
        const auto clauses = fnNamedClauses.find(qualKey);
        const bool hasMatchingOverload =
            clauses != fnNamedClauses.end() && std::any_of(
                                                   clauses->second.begin(), clauses->second.end(),
                                                   [&](const ast::FunctionClause* clause) {
                                                       return clause->params.size() == args.size();
                                                   });
        if (!args.empty() && emittedModuleZeroArg.count(it->second) && !hasMatchingOverload) {
            auto thunk = std::make_unique<Expr>();
            thunk->node = localCall(it->second, {});
            auto indirect = std::make_unique<Expr>();
            indirect->node = CallIndirect{std::move(thunk), std::move(args), false};
            return wrapLets(binds, std::move(indirect));
        }
        // An overload no value can tell from its siblings: the one the checker
        // selected (kexhq/kex#1409).
        if (auto overload = selectedOverloadSymbol(n); !overload.empty()) {
            if (callNeedsContext(it->second, static_cast<int>(args.size()))) {
                args.push_back(currentContext());
            }
            auto call = std::make_unique<Expr>();
            call->node = Call{"", overload, static_cast<int>(args.size()), std::move(args), false};
            return wrapLets(binds, std::move(call));
        }
        return wrapLets(binds, localCallExpr(it->second, std::move(args)));
    }
    // External loaded modules: BinaryTree.fromList → 'Kex.BinaryTree':fromList
    // Skip when the receiver names a local type that owns this
    // function — local types shadow prelude modules with the same name.
    if (!externalModules || (path.size() == 1 && typeOwnsStaticFunction(path[0], n.name))) {
        return nullptr;
    }
    auto eit = externalModules->exportToBeamFn.find(qualKey);
    if (eit != externalModules->exportToBeamFn.end()) {
        auto ait = externalModules->nameToAtom.find(module);
        if (ait != externalModules->nameToAtom.end()) {
            std::vector<Binding> binds;
            if (!n.namedArgs.empty()) {
                throw LowerError(diag::Code::NamedArgumentsUnplaced, {{"function", qualKey}});
            }
            std::vector<ExprPtr> args;
            for (const auto& a : n.args) {
                args.push_back(atomize(a, binds));
            }
            if (n.block) {
                args.push_back(atomize(*n.block, binds));
            }
            int ar = static_cast<int>(args.size());
            // A zero-argument binding can hold a callable
            // value, such as a Template. Apply the value
            // returned by `page/0`; there is no `page/1`
            // in the other unit to call directly.
            if (auto declared = externalModules->exportArity.find(qualKey);
                ar > 0 && declared != externalModules->exportArity.end() && declared->second == 0) {
                auto callee = externalCallExpr(qualKey, ait->second, eit->second, 0, {});
                auto indirect = std::make_unique<Expr>();
                indirect->node = CallIndirect{std::move(callee), std::move(args), false};
                return wrapLets(binds, std::move(indirect));
            }
            if (auto overload = overloadCallExpr(
                    hir ? hir->selectedSignatureOf(n) : nullptr, ait->second, args)) {
                return wrapLets(binds, std::move(overload));
            }
            return wrapLets(
                binds, externalCallExpr(qualKey, ait->second, eit->second, ar, std::move(args)));
        }
    }
    return nullptr;
}

// A call on a capitalised name no module path claimed (`Organization.slugged`,
// `Point.origin`, `Kex.FS.NotFound`): a type's static function, a module ADT's
// tag, or "Undefined function". Null when the name is a value after all (a
// nullary constructor or an upper-case binding), which the value-receiver
// path calls.
auto Lowering::lowerTypeNamespaceCall(const ast::DotCall& n, const ast::UpperIdentifier& type)
    -> ExprPtr {
    // A type variable this function was passed (`A.identity`, §12 step 7) is a
    // value: the call dispatches on it like any other.
    if (typeParameterVars.contains(type.name)) {
        return nullptr;
    }
    // A primitive type named as the receiver (`String.identity`): the
    // prelude's function for the name, given the type's atom, as a type
    // passed to a bounded function is (§12 step 7).
    if (primTypeTests().count(type.name) && externalModules) {
        const int arity = static_cast<int>(n.args.size()) + 1;
        if (const auto providers = externalModules->receiverFunctions.find(n.name);
            providers != externalModules->receiverFunctions.end() && n.namedArgs.empty() &&
            !n.block) {
            for (const auto& provider : providers->second) {
                if (provider.moduleAtom != names::kPreludeModule || provider.beamArity != arity ||
                    provider.isFoul) {
                    continue;
                }
                std::vector<Binding> binds;
                std::vector<ExprPtr> args;
                args.push_back(lit(LitKind::Atom, type.name));
                for (const auto& a : n.args) {
                    args.push_back(atomize(a, binds));
                }
                return wrapLets(
                    binds,
                    callE(provider.moduleAtom, provider.beamFunction, arity, std::move(args)));
            }
        }
    }
    std::vector<Binding> binds;
    // The arguments run before whatever this call turns out to be.
    for (const auto& a : n.args) {
        (void)atomize(a, binds);
    }
    // A nullary CONSTRUCTOR is a value, not a namespace: `Monday.name`
    // is the same call as `let m = Monday` then `m.name`, which has
    // always worked. Fall through to the value-receiver path below
    // rather than reporting the namespace as undefined.
    const bool nullaryConstructorReceiver =
        hir->targetOf(*n.receiver).kind == hir::TargetKind::Constructor ||
        nullaryVariantTags.count(type.name) ||
        // Prelude/imported constructors are not in the local tag set;
        // the external variant table (seeded for display) knows them.
        (variantOwner.count(type.name) && variantArity.count(type.name) &&
         variantArity.at(type.name) == 0);
    // ...and so is an upper-case TOP-LEVEL BINDING. `let NUMS = [1,2,3]`
    // then `NUMS.map { }` is the same call as `let n = NUMS` then
    // `n.map { }` — which worked, while the direct form did not, purely
    // because an UpperIdentifier receiver was assumed to name a module.
    // Every module and variant lookup above has already missed by the
    // time we get here, so a name that is a known local value can only
    // be the value.
    // A MODULE's own constant is the same thing one scope in:
    // `"${EARLIEST_YEAR}"` inside `module Draft` is a `showValue`
    // call on the binding, and reading the receiver as a module name
    // reported `Undefined function: EARLIEST_YEAR.showValue`
    // (rodolfo docs/kex-issues.md #14, kexhq/kex#282).
    const bool topLevelBindingReceiver =
        zeroArgFns.count(type.name) || topLevelConstants.count(type.name) ||
        !constantSymbolOf(*n.receiver).empty() ||
        // An IMPORTED zero-arg member is the same thing from another
        // module: `using Limits` + `"${LIMIT}"` is a showValue on the
        // constant's value, not a module member lookup
        // (kexhq/kex#282).
        [&]() {
            const auto constant = moduleFunctions.find(hir->referencedConstantOf(*n.receiver));
            return constant != moduleFunctions.end() &&
                   emittedModuleZeroArg.count(constant->second);
        }() ||
        // ...or one from a module compiled apart.
        externalConstant(*n.receiver, type.name) != nullptr;
    if (!nullaryConstructorReceiver && !topLevelBindingReceiver) {
        return wrapLets(binds, runtimeError("undefined function: " + type.name + "." + n.name));
    }
    return nullptr;
}

// A function the checker decided by its path: an Erlang one through `BEAM.`
// (`BEAM.lists.reverse(xs)` → `call 'lists':'reverse'(xs)`,
// `BEAM.Elixir.Phoenix.Router.match(c)` → `call 'Elixir.Phoenix.Router':'match'(c)`)
// or a runtime primitive (`Kex.Intrinsic.List.reverse(x)` →
// `call 'kex_intrinsic_list':'reverse'(x)`, the runtime module owning it and
// the prelude its typed semantics). A trailing block is the last argument.
auto Lowering::lowerRuntimeCall(const ast::DotCall& n, const std::string& path) -> ExprPtr {
    const auto scope = kex::mangle::scopeOf(path);
    std::string module;
    if (names::isIntrinsicPath(path)) {
        // `Kex.Intrinsic.List` is the category `list`.
        std::string category;
        for (const char c : scope.substr(names::kIntrinsicRoot.size() + 1)) {
            category +=
                c == '.' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        module = runtime::intrinsicModule(category);
    } else {
        // After the root, the module's real name, whatever language
        // compiled it: `BEAM.beam_lib` is `beam_lib`.
        module = scope.substr(scope.find('.') + 1);
    }
    // What this lowering compiles for is the BEAM: `Kex.Intrinsic.Kex.backend()`
    // is that constant here, so a branch on it folds (`List.map` picks its
    // compiled body by it, and the specialize-blocks pass must see only that).
    if (forBeam && module == runtime::kKex && n.name == "backend" && n.args.empty() && !n.block) {
        return lit(LitKind::Atom, kex::mangle::constructorTag("Kex.Backend", "Beam"));
    }
    // An intrinsic the runtime does not define fails as a Kex error that
    // says so, rather than as an `undef` (#856).
    if (names::isIntrinsicPath(path)) {
        if (const auto* table = beamBackendTable()) {
            const auto category = scope.substr(scope.rfind('.') + 1);
            const auto arity =
                std::to_string(n.args.size() + n.namedArgs.size() + (n.block ? 1 : 0));
            const auto verdict =
                semantic::judgeIntrinsic(*table, category + "." + n.name + "/" + arity);
            if (verdict.availability == semantic::Availability::Unsupported) {
                return runtimeError(
                    category + "." + n.name + " is not supported on " +
                    std::string(names::kBeamSpokenName) + "; see kex --features");
            }
        }
    }
    std::vector<Binding> binds;
    std::vector<ExprPtr> args;
    const bool foreign = !names::isIntrinsicPath(path);
    for (const auto& a : n.args) {
        auto arg = atomize(a, binds);
        // Erlang takes a `Binary` as the binary it holds, a `Char` as its
        // code point: what an Erlang function means by one.
        if (foreign && a && semantic::foreignWrapperTag(hir->typeOf(*a))) {
            arg = atomize_ir(fieldGet(std::move(arg), 2), binds);
        }
        // And a map with the keys as they are written.
        if (foreign && a && semantic::storesKeysByValue(hir->typeOf(*a))) {
            arg = atomize_ir(callE(runtime::kMap, "toErlang", 1, one(std::move(arg))), binds);
        }
        args.push_back(std::move(arg));
    }
    if (n.block) {
        args.push_back(atomize(*n.block, binds));
    }
    const auto arity = static_cast<int>(args.size());
    if (foreign && isNeutral(module, n.name, args)) {
        return wrapLets(binds, erlangCall(module, n.name, std::move(args)));
    }
    return wrapLets(binds, callE(module, n.name, arity, std::move(args)));
}

// Whether a call goes to an Erlang function or a runtime primitive, which
// answer what Erlang does.
auto Lowering::isRuntimeCall(const hir::Target& target) -> bool {
    return target.kind == hir::TargetKind::Foreign ||
           (target.kind == hir::TargetKind::Builtin && names::isIntrinsicPath(target.owner));
}

auto Lowering::wrapRuntimeResult(const ast::Expr& site, ExprPtr call) -> ExprPtr {
    // The result of a function declared Void (settleVoidResult): what Erlang
    // answers, `ok` or `true`, is not one. A Kex function's is `()` already,
    // and its call stays a tail call.
    if (semantic::isVoidType(hir->typeOf(site))) {
        return makeLet(fresh("Unused"), std::move(call), litUnit());
    }
    // Only Erlang's own functions answer a bare binary or code point, or a map
    // of their own making.
    const bool foreign = hir->targetOf(site).kind == hir::TargetKind::Foreign;
    if (foreign && semantic::storesKeysByValue(hir->typeOf(site))) {
        return callE(runtime::kMap, "fromErlang", 1, one(std::move(call)));
    }
    const auto tag = foreign ? semantic::foreignWrapperTag(hir->typeOf(site)) : std::nullopt;
    if (!tag) {
        return call;
    }
    std::vector<Binding> binds;
    auto raw = atomize_ir(std::move(call), binds);
    auto wrapped = std::make_unique<Expr>();
    wrapped->node = Construct{*tag, one(std::move(raw))};
    return wrapLets(binds, std::move(wrapped));
}

// `.as(T)`, as the checker decided it (`Conversion`, `target` its type):
// distinct/backing conversions erase to the receiver; `.as(String)` is the
// universal total display path.
auto Lowering::lowerConversion(const ast::DotCall& n, const std::string& target) -> ExprPtr {
    if (target == "String") {
        return callE(runtime::kKex, "show", 1, one(lower(n.receiver)));
    }
    // `"hello".as(Atom)`: the checker admits only a plain literal, so the
    // atom is a constant in the emitted code.
    if (target == "Atom") {
        if (const auto* literal = std::get_if<ast::StringLiteral>(&n.receiver->kind);
            literal && literal->values.empty()) {
            // Plain text sits in `parts` (split, with nothing interpolated
            // between) or, for a literal marked non-interpolating, in `value`.
            std::string text = literal->value;
            if (!literal->parts.empty()) {
                text.clear();
                for (const auto& part : literal->parts) {
                    text += part;
                }
            }
            return lit(LitKind::Atom, text);
        }
    }
    // `(1, 2).as(List)`: the checker admits only a tuple literal, so its
    // elements become the list's.
    if (target == kex::names::kListType) {
        return callE(primitives::kModule, primitives::kElements, 1, one(lower(n.receiver)));
    }
    return lower(n.receiver);
}

auto Lowering::lowerTypeTest(const ast::DotCall& n, const std::string& tested) -> ExprPtr {
    const auto value = fresh("Tested");
    ExprPtr test;
    std::size_t start = 0;
    while (start < tested.size()) {
        auto end = tested.find(',', start);
        if (end == std::string::npos) {
            end = tested.size();
        }
        auto guard = typeGuard(tested.substr(start, end - start), var(value));
        test = test ? intrin(Op::Either, two(std::move(test), std::move(guard))) : std::move(guard);
        start = end + 1;
    }
    return makeLet(value, lower(n.receiver), test ? std::move(test) : litBool(false));
}

// `Process.spawn(state)`, the checker naming the state's type: the server
// remembers the module that owns its serving slots' dispatchers, which the
// prelude's wrapper cannot discover at run time.
auto Lowering::lowerProcessSpawn(const ast::DotCall& n, const std::string& stateType) -> ExprPtr {
    std::vector<Binding> binds;
    auto state = atomize(n.args[0], binds);
    return wrapLets(binds, spawnServingCall(std::move(state), stateType, currentContext()));
}

// `Supervisor.register(X)`, `as: name` or `key: k`: a child spec whose start
// builds X from its field defaults and spawns it as `Process.spawn` would,
// which only the call site can (lowerProcessSpawn). The supervisor registers
// it under the type and the variant (kex_intrinsic_supervisor:register/3).
auto Lowering::lowerSupervisorRegister(const ast::DotCall& n, const std::string& stateType)
    -> ExprPtr {
    std::vector<Binding> binds;
    auto kind = atomize(n.args[0], binds);
    ExprPtr variant = lit(LitKind::Atom, "default");
    for (const auto& [label, value] : n.namedArgs) {
        if (value && (label == "as" || label == "key")) {
            auto tagged = std::make_unique<Expr>();
            tagged->node = MakeTuple{two(lit(LitKind::Atom, label), atomize(value, binds))};
            variant = std::move(tagged);
        }
    }
    // The capability bindings where it is registered, not the supervisor's.
    auto context = atomize_ir(currentContext(), binds);
    // Built at each start, so a default that is worked out is so again.
    std::vector<Binding> stateBinds;
    std::vector<ExprPtr> fields;
    if (const auto record = records.find(stateType); record != records.end()) {
        for (size_t i = 0; i < record->second.fields.size(); i++) {
            fields.push_back(omittedField(stateType, record->second, i, stateBinds));
        }
    }
    auto state = std::make_unique<Expr>();
    state->node = Construct{stateType, std::move(fields)};
    Lambda spawner;
    auto spawned =
        spawnServingCall(atomize_ir(std::move(state), stateBinds), stateType, std::move(context));
    spawner.body = wrapLets(stateBinds, std::move(spawned));
    auto fun = std::make_unique<Expr>();
    fun->node = std::move(spawner);
    std::vector<ExprPtr> args;
    args.push_back(std::move(kind));
    args.push_back(std::move(variant));
    args.push_back(std::move(fun));
    return wrapLets(binds, callE(runtime::kSupervisor, "register", 3, std::move(args)));
}

// `kex_intrinsic_process:spawnServing(State, Module, Slots, Ctx)` for a state
// of `stateType`.
auto Lowering::spawnServingCall(ExprPtr state, const std::string& stateType, ExprPtr context)
    -> ExprPtr {
    std::vector<ExprPtr> slotAtoms;
    // The module holding the slot dispatchers. A serving block at the top
    // level compiles into the entry module; one inside `module Store`
    // compiles into `Kex.Store`, and naming the entry module there sent
    // every call to a module that defines no slots (rodolfo
    // docs/kex-issues.md #2).
    std::string servingModule = outputModule;
    // The slot registry is keyed by the make target AS WRITTEN, which inside
    // a module is the bare name, while the checker types the spawned state
    // by its identity: looked up as is, `Store.Counter` found nothing and the
    // server started with an EMPTY slot list, answering
    // `{unknown_serving_slot, get}` to its first call.
    const auto key = ownerNameOf(stateType);
    if (auto slots = servingSlotsByType.find(key); slots != servingSlotsByType.end()) {
        for (const auto& slot : slots->second) {
            slotAtoms.push_back(lit(LitKind::Atom, slot));
        }
    }
    if (auto declaring = localTypeModules.find(key); declaring != localTypeModules.end()) {
        servingModule = mangleModulePath(names::moduleAtom(declaring->second));
    }
    if (slotAtoms.empty() && externalModules) {
        const auto external = externalModules->servingSlots.find(key);
        if (external != externalModules->servingSlots.end()) {
            servingModule = external->second.first;
            for (const auto& slot : external->second.second) {
                slotAtoms.push_back(lit(LitKind::Atom, slot));
            }
        }
    }
    auto allowedSlots = std::make_unique<Expr>();
    allowedSlots->node = MakeList{std::move(slotAtoms), std::nullopt};
    // The spawner's capability bindings go with the server, as they do with
    // any process started inside a `with` block.
    std::vector<ExprPtr> args;
    args.push_back(std::move(state));
    args.push_back(lit(LitKind::Atom, servingModule));
    args.push_back(std::move(allowedSlots));
    args.push_back(std::move(context));
    return callE(runtime::kProcess, "spawnServing", 4, std::move(args));
}

// Whether a call on a `Server<T>` reaches a function of `make Server<T>`
// rather than one of `T`'s slots: a server whose slots this unit declares,
// called by a name none of them has. A function a module writes for its own
// servers (`client.get(url)` on `Server<Net.HTTP.Client>`) is an ordinary
// call in the caller's process, never a message.
auto Lowering::serverFunctionCall(const ast::DotCall& n, const std::string& serverType) const
    -> bool {
    if (!serverType.starts_with("Server<") || !serverType.ends_with(">")) {
        return false;
    }
    const auto state = serverType.substr(7, serverType.size() - 8);
    auto slots = servingSlotsByType.find(ownerNameOf(state));
    if (slots == servingSlotsByType.end()) {
        slots = servingSlotsByType.find(state);
    }
    return slots != servingSlotsByType.end() &&
           std::find(slots->second.begin(), slots->second.end(), n.name) == slots->second.end();
}

// A `serving` slot called on its running server (`Server<T>`): a cast, or a
// call waiting for the reply (`within:` its timeout).
auto Lowering::lowerServerSlotCall(
    const ast::DotCall& n, const semantic::ResolvedCallTarget& target) -> ExprPtr {
    std::vector<Binding> binds;
    auto server = atomize(n.receiver, binds);
    std::vector<ExprPtr> protocolArgs;
    for (const auto& arg : n.args) {
        protocolArgs.push_back(atomize(arg, binds));
    }
    if (n.block) {
        protocolArgs.push_back(atomize(*n.block, binds));
    }
    auto argsList = std::make_unique<Expr>();
    argsList->node = MakeList{std::move(protocolArgs), std::nullopt};

    if (target.isServingCast) {
        std::vector<ExprPtr> castArgs;
        castArgs.push_back(std::move(server));
        castArgs.push_back(lit(LitKind::Atom, n.name));
        castArgs.push_back(std::move(argsList));
        return wrapLets(binds, callE(runtime::kProcess, "server_cast", 3, std::move(castArgs)));
    }

    ExprPtr timeout = lit(LitKind::Atom, "default");
    for (const auto& [name, value] : n.namedArgs) {
        if (name == "within") {
            timeout = atomize(value, binds);
        }
    }
    std::vector<ExprPtr> callArgs;
    callArgs.push_back(std::move(server));
    callArgs.push_back(lit(LitKind::Atom, n.name));
    callArgs.push_back(std::move(argsList));
    callArgs.push_back(std::move(timeout));
    auto call = callE(runtime::kProcess, "server_call", 4, std::move(callArgs));
    // A slot that can refuse answers its sender in one level.
    if (target.servingRefusable) {
        call = callE(runtime::kProcess, "flatten_slot", 1, one(std::move(call)));
    }
    return wrapLets(binds, std::move(call));
}

// A call the checker resolved to one target: its module and function, the
// receiver passed or not, arguments placed, trait dictionaries appended.
auto Lowering::lowerResolvedCall(
    const ast::DotCall& n,
    const semantic::ResolvedCallTarget& target,
    const std::string& capabilityTarget) -> ExprPtr {
    if (!target.alternatives.empty()) {
        return providerChoice(n, target);
    }
    std::vector<Binding> binds;
    std::vector<ExprPtr> args;
    if (target.passesReceiver) {
        args.push_back(atomize(n.receiver, binds));
    }
    // A make function of this unit: its declaration says where each
    // label goes and what an omitted parameter defaults to.
    const MakeFunction* declared =
        target.backendModule.empty() && target.passesReceiver ? makeFunctionFor(n) : nullptr;
    if (declared) {
        for (auto& slot : placeFunctionArguments(n, *declared, binds)) {
            args.push_back(std::move(slot));
        }
    } else if (!n.namedArgs.empty()) {
        const auto& pnames = target.paramNames;
        auto expected = static_cast<size_t>(
            target.backendArity - (target.passesReceiver ? 1 : 0) -
            target.traitDictionaries.size());
        // A foul target's arity can count the capability context
        // too, which is no parameter of its own.
        const bool contextCounted =
            threadsCapabilities() && target.isFoul && pnames.size() + 1 == expected;
        if (pnames.size() != expected && !contextCounted) {
            throw LowerError(
                diag::Code::NamedArgsUnknownImportedParams, {{"function", target.backendFunction}});
        }
        std::vector<std::string> labels;
        for (const auto& [label, _] : n.namedArgs) {
            labels.push_back(label);
        }
        const auto placed = placeArguments(pnames, labels, n.args.size() + bool(n.block));
        std::vector<ExprPtr> slots(pnames.size());
        for (size_t i = 0; i < n.namedArgs.size(); ++i) {
            if (placed.labelSlots[i] == PlacedArguments::npos) {
                throw LowerError(
                    diag::Code::UnknownNamedArg,
                    {{"label", n.namedArgs[i].first}, {"function", target.backendFunction}});
            }
            slots[placed.labelSlots[i]] = atomize(n.namedArgs[i].second, binds);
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
        if (!target.defaultSources.empty()) {
            fillOmittedArguments(target.defaultSources, slots);
        }
        for (auto& slot : slots) {
            args.push_back(std::move(slot));
        }
    } else if (const auto expected = target.paramNames.size();
               !target.defaultSources.empty() && n.args.size() + (n.block ? 1 : 0) < expected) {
        // Fewer arguments than parameters: the rest are the
        // callee's defaults, which only its interface knows.
        std::vector<ExprPtr> slots(expected);
        size_t next = 0;
        for (const auto& arg : n.args) {
            slots[next++] = atomize(arg, binds);
        }
        if (n.block) {
            slots[next++] = atomize(*n.block, binds);
        }
        fillOmittedArguments(target.defaultSources, slots);
        for (auto& slot : slots) {
            args.push_back(std::move(slot));
        }
    } else {
        for (const auto& arg : n.args) {
            args.push_back(atomize(arg, binds));
        }
        if (n.block) {
            args.push_back(atomize(*n.block, binds));
        }
    }
    // Only for an implementation whose parameters are plain names: a
    // clause that matches on an argument (`to(String)`, a type
    // selector) is reached through the dispatcher, which normalises
    // that argument and falls back to the prelude conversion — called
    // directly it met values it has no clause for (function_clause).
    //
    // A make function of this unit whose owner the checker decided:
    // call that owner's own implementation (`count/List`). The
    // shared dispatcher answers to the bare NAME, and lowerModules
    // files a name with whichever module declares it — `count` with
    // `module Mock` — so `parts.count` in the stdlib went to
    // Kex.Mock's gated dispatcher. The decided owner is addressed
    // directly, and the call skips the run-time dispatch too.
    if (target.backendModule.empty() && target.passesReceiver && target.traitDictionaries.empty() &&
        target.backendArity == static_cast<int>(args.size())) {
        // Built-in structural owners only (List, Map, the primitives):
        // their prelude implementation is the whole function. A record
        // type's dispatcher also forwards to `make` extensions from
        // units compiled apart (Units extends Measure), and a trait's
        // default answers only when the concrete type has none —
        // both decided at run time, so both keep the dispatcher.
        if (const auto owner = receiverOwner(n);
            !owner.empty() && ownsFunction(owner, n.name) &&
            (owner == kex::names::kListType || owner == kex::names::kMapType ||
             primTypeTests().count(owner)) &&
            takesPlainParameters(n.name, owner)) {
            if (auto implementation = collidingImplementationName(n.name, owner, args.size())) {
                if (threadsCapabilities() && target.isFoul) {
                    args.push_back(currentContext());
                }
                auto call = std::make_unique<Expr>();
                call->node = Call{
                    "", *implementation, static_cast<int>(args.size()), std::move(args), false};
                return wrapLets(binds, std::move(call));
            }
        }
    }
    // Everything appended from here on is a trait dictionary,
    // not a source argument — the two branches of a capability
    // dispatch need them separated (see the terminal call below).
    const size_t sourceArgCount = args.size();
    for (const auto& [argument, trait] : target.traitDictionaries) {
        const ast::Expr* source = nullptr;
        if (target.passesReceiver) {
            if (argument == 0) {
                source = n.receiver.get();
            } else if (argument - 1 < n.args.size()) {
                source = n.args[argument - 1].get();
            }
        } else if (argument < n.args.size()) {
            source = n.args[argument].get();
        }
        // Same as above: an omitted defaulted trait parameter
        // takes its dictionary from the default expression.
        if (!source) {
            const size_t index =
                target.passesReceiver ? (argument > 0 ? argument - 1 : 0) : argument;
            if (auto defaults = fnDefaults.find(n.name); defaults != fnDefaults.end() &&
                                                         index < defaults->second.size() &&
                                                         defaults->second[index]) {
                source = defaults->second[index]->get();
            }
        }
        if (!source) {
            throw LowerError(diag::Code::MissingDictionarySource, {{"trait", trait}});
        }
        args.push_back(atomize_ir(makeTraitDictionary(trait, *source), binds));
    }
    auto backendFunction = target.backendFunction;
    // An imported overload no value tells from its siblings: the one the
    // checker selected (kexhq/kex#1495).
    if (const auto* selected = hir ? hir->selectedSignatureOf(n) : nullptr;
        selected && !selected->overloadFunction.empty()) {
        backendFunction = selected->overloadFunction;
    }
    // A trait-default→dispatcher demotion used to rewrite
    // `backendFunction` here (`showValue/Showable` → `showValue`)
    // so unpinned-receiver calls reached the dispatcher's
    // variant arms. An audit removed it: with the
    // rewrite disabled, spec-beam, the 400-case fuzzer, and four
    // targeted probes (literal/bound/typed/unpinned Optional
    // interpolation, custom Showable instance) all agree, and
    // the cited `Just(50)` shape no longer reproduces —
    // resolution now reaches the dispatcher on its own.
    if (!target.localDispatchTypes.empty()) {
        // The receiver as its implementations are named: by the type alone,
        // `Maybe` of `Maybe<A>`. Spelled with its arguments, neither
        // `pick/Maybe<A>,A` nor `pick/Maybe<A>` named a function, and the
        // call fell to a bare `pick` that a single-owner module never emits.
        auto dispatchTypes = target.localDispatchTypes;
        if (const auto angle = dispatchTypes.front().find('<'); angle != std::string::npos) {
            dispatchTypes.front().erase(angle);
        }
        auto exact = mangleReceiverSignature(backendFunction, dispatchTypes);
        auto byReceiver = mangleReceiverImplementation(backendFunction, dispatchTypes.front());
        if (knownFns.count(exact)) {
            backendFunction = std::move(exact);
        } else if (knownFns.count(byReceiver)) {
            backendFunction = std::move(byReceiver);
        } else if (const auto* function = selectedMakeFunction(n)) {
            // An argument-overloaded function the checker selected one
            // declaration of: that declaration's own function, by the
            // name its definition is emitted under (`listen/Srv.Server,
            // Integer,Options` from outside `module Srv`). Any other
            // function keeps the dispatcher, which reaches extensions.
            const auto arity = ast::makeFunctionArity(*function->def);
            if (argumentOverloadedFunctions.count(
                    localOverloadKey(function->def->name, function->owner, arity))) {
                if (auto symbol = makeFunctionSymbol(*function->def, function->owner, arity);
                    knownFns.count(symbol)) {
                    backendFunction = std::move(symbol);
                }
            }
        }
    }
    // A proven `name/Head` for an imported make-block function —
    // unless the receiver takes a trait dictionary (clause
    // (10)), which names trait dispatch the mangled spelling
    // cannot serve. (Set only for imported receiver calls, so
    // index 0 is the receiver and `localDispatchTypes` — the
    // same-unit path above — is empty.)
    if (!target.staticReceiverHead.empty()) {
        bool receiverHasDictionary = false;
        for (const auto& [argument, _] : target.traitDictionaries) {
            if (argument == 0) {
                receiverHasDictionary = true;
            }
        }
        if (!receiverHasDictionary) {
            backendFunction = mangleReceiverImplementation(n.name, target.staticReceiverHead);
            // Applied-spelling audit for `make test-devirt`:
            // `module name/Head beamArity`, one line per call
            // site, appended (O_APPEND keeps parallel spec
            // runs from interleaving).
            if (const char* audit = std::getenv("KEX_DEVIRT_AUDIT")) {
                if (FILE* out = std::fopen(audit, "a")) {
                    std::fprintf(
                        out, "%s %s %d\n", target.backendModule.c_str(), backendFunction.c_str(),
                        target.backendArity);
                    std::fclose(out);
                }
            }
        }
    }
    // Same as externalCallExpr: the imported-foul append belongs
    // with dropping the gate, not before it (kexhq/kex#181).
    if (!capabilityTarget.empty()) {
        // The two branches take DIFFERENT arguments. The real
        // implementation is an ordinary function and wants its
        // trait dictionaries; a stand-in is a `make` block function,
        // which is unannotated and takes none. Splitting them here
        // is what lets a capability have a trait-constrained
        // parameter at all — `IO.printLine(msg: Showable)` is the
        // first, and without this its dictionary went missing and
        // every value rendered structurally instead of through the
        // user's `showValue` (kexhq/kex#143).
        std::vector<ExprPtr> dictionaries;
        for (size_t i = sourceArgCount; i < args.size(); ++i) {
            dictionaries.push_back(std::move(args[i]));
        }
        args.resize(sourceArgCount);
        auto module = target.backendModule;
        auto function = backendFunction;
        const int arity = target.backendArity;
        return capabilityDispatchLowered(
            capabilityTarget, n.name, std::move(args), binds,
            [&](std::vector<ExprPtr> direct) {
                for (auto& dictionary : dictionaries) {
                    direct.push_back(std::move(dictionary));
                }
                return callE(module, function, arity, std::move(direct));
            },
            hir->selectedParameterSpellingOf(n));
    }
    // A resolved target with no backend module is a call into THIS
    // unit, and callE only appends the capability context for
    // EXTERNAL foul targets — so a foul make-block function
    // resolved this way went out one argument short of its own
    // definition. `Net.HTTP`'s `make Client do foul statistics`
    // is defined as statistics/2 (receiver + context) and was
    // called as `apply 'statistics'/1`, which erlc rejects.
    // Routing it through localCall puts it back on the one code
    // path that decides about the context (kexhq/kex#181).
    if (target.backendModule.empty() && target.backendArity == static_cast<int>(args.size())) {
        // The resolver knows WHICH implementation won, so its
        // foulness settles the context where the name-and-arity
        // lookup in callNeedsContext cannot: `get` is PURE at
        // arity 2 for Net.HTTP's Headers and FOUL at arity 2 for
        // its Client, and one answer has to serve both.
        if (threadsCapabilities() && target.isFoul) {
            args.push_back(currentContext());
            auto call = std::make_unique<Expr>();
            call->node =
                Call{"", backendFunction, static_cast<int>(args.size()), std::move(args), false};
            return wrapLets(binds, std::move(call));
        }
        if (callNeedsContext(backendFunction, static_cast<int>(args.size()))) {
            return wrapLets(binds, localCallExpr(backendFunction, std::move(args)));
        }
    }
    // Source-derived interfaces know a foul target's hidden
    // capability arity even when the prebuilt external-module
    // registry does not contain that opt-in module. Honor the
    // resolved target directly; otherwise callE cannot discover
    // the context parameter and emits an arity-short call.
    if (threadsCapabilities() && target.isFoul &&
        target.backendArity == static_cast<int>(args.size()) + 1) {
        args.push_back(currentContext());
        auto call = std::make_unique<Expr>();
        call->node = Call{
            target.backendModule, backendFunction, target.backendArity, std::move(args), false};
        return wrapLets(binds, std::move(call));
    }
    // A name one type answers foul and others pure at the same written arity
    // (`feed.take(1)` beside `list.take(1)`): by name and arity alone callE
    // reads it as pure, but the resolver selected the foul one, which takes
    // the capability context and is reached through the dispatcher one arity
    // up (kexhq/kex#851).
    if (threadsCapabilities() && target.isFoul && !target.backendModule.empty() &&
        target.backendArity == static_cast<int>(args.size()) &&
        !isFoulBackendTarget(target.backendModule, backendFunction, target.backendArity)) {
        args.push_back(currentContext());
        auto call = std::make_unique<Expr>();
        call->node = Call{
            target.backendModule, backendFunction, target.backendArity + 1, std::move(args), false};
        return wrapLets(binds, std::move(call));
    }
    return wrapLets(
        binds, callE(target.backendModule, backendFunction, target.backendArity, std::move(args)));
}

// What a field has that a construction leaves out: its default, or `None`.
auto Lowering::omittedField(
    const std::string& recordName,
    const RecordInfo& info,
    size_t field,
    std::vector<Binding>& binds) -> ExprPtr {
    ExprPtr value;
    if (field < info.defaultedApart.size() && info.defaultedApart[field]) {
        value = callE(
            info.defaultsModule, names::kRecordDefaultFunction, 2,
            two(lit(LitKind::Atom, recordName), lit(LitKind::Atom, info.fields[field])));
    } else if (info.defaults[field]) {
        value = lowerFieldDefault(info, *info.defaults[field]);
        if (isAtomic(*value)) {
            return value;
        }
    } else {
        return lit(LitKind::None, "none");
    }
    auto name = fresh("field");
    binds.push_back({name, std::move(value)});
    return var(name);
}

// record TypeName { f: v, ... } → {'TypeName', <fields in declared order,
// defaults filled for omitted ones>}. Field ORDER and defaults come from
// the record definition (the accessors read fixed positions).
auto Lowering::lowerRecordConstruction(const ast::Expr& e, const ast::RecordConstruction& n)
    -> ExprPtr {
    std::vector<Binding> binds;
    std::vector<ExprPtr> args;
    const bool fromReceiver = n.typeName == "New";
    // The record the checker typed the construction as.
    const auto recordName = recordTypeOf(e);
    if (recordName.empty()) {
        throw LowerError(diag::Code::RecordConstructionUntyped, {{"name", n.typeName}});
    }
    struct LoweredEntry {
        const ast::RecordEntry* source;
        AtomicRef value;
    };
    std::vector<LoweredEntry> entries;
    entries.reserve(n.fields.size());
    // A `Mock.*` stand-in is test-only like the mock functions are
    // (issue #144): building one is where a program starts to lie about
    // the world, so that is where the grant is checked. Same wording as
    // the interpreter, via the shared kex_test gate.
    if (n.typeName != "This" && !fromReceiver && recordName.rfind("Mock.", 0) == 0) {
        std::vector<ExprPtr> gateArgs;
        gateArgs.push_back(lit(LitKind::String, recordName));
        binds.push_back(
            {fresh("gate"),
             callE(runtime::kTests, "require_mocks_allowed", 1, std::move(gateArgs))});
    }
    for (const auto& field : n.fields) {
        auto value = atomize(field.value, binds);
        entries.push_back({&field, snap(value)});
    }
    auto it = records.find(recordName);
    if (it == records.end()) {
        // Unknown record — fall back to fields as written.
        for (auto& entry : entries) {
            if (!entry.source->spread) {
                args.push_back(entry.value.get());
            }
        }
    } else {
        const auto& info = it->second;
        for (size_t i = 0; i < info.fields.size(); i++) {
            const LoweredEntry* provided = nullptr;
            for (auto rit = entries.rbegin(); rit != entries.rend(); ++rit) {
                if (rit->source->spread || rit->source->name == info.fields[i]) {
                    provided = &*rit;
                    break;
                }
            }
            if (provided && !provided->source->spread) {
                args.push_back(provided->value.get());
            } else if (provided || fromReceiver) {
                auto base = provided ? provided->value.get() : var("this");
                auto read = fieldGet(std::move(base), static_cast<int>(i) + 2);
                auto name = fresh("field");
                binds.push_back({name, std::move(read)});
                args.push_back(var(name));
            } else {
                args.push_back(omittedField(recordName, info, i, binds));
            }
        }
    }
    auto ex = std::make_unique<Expr>();
    ex->node = Construct{recordName, std::move(args)};
    return wrapLets(binds, std::move(ex));
}

auto Lowering::lowerParsedInterpolatedString(
    const std::vector<std::string>& stringParts, const std::vector<ast::ExprPtr>& values)
    -> ExprPtr {
    std::vector<Binding> binds;
    std::vector<ExprPtr> parts;
    for (size_t i = 0; i < stringParts.size(); i++) {
        if (!stringParts[i].empty()) {
            parts.push_back(lit(LitKind::String, stringParts[i]));
        }
        // Each hole is already a `showValue` call (the parser wraps it), so
        // its value is a String, a binary, and goes into the construction
        // whole.
        if (i < values.size() && values[i]) {
            parts.push_back(atomize_ir(lower(values[i]), binds));
        }
    }
    if (parts.empty()) {
        return lit(LitKind::String, "");
    }
    if (parts.size() == 1 && std::holds_alternative<Lit>(parts[0]->node)) {
        return std::move(parts[0]);
    }
    auto joined = std::make_unique<Expr>();
    joined->node = Intrinsic{Op::Join, std::move(parts)};
    return wrapLets(binds, std::move(joined));
}

} // namespace kex::ir

namespace kex::ir {

auto Lowering::recordTypeOf(const ast::Expr& e) const -> std::string {
    auto record = hir->recordOf(e);
    return records.count(record) ? record : std::string{};
}

} // namespace kex::ir

namespace kex::ir {

auto Lowering::slotMessage(const std::string& slot, std::vector<ExprPtr> args) -> ExprPtr {
    std::vector<ExprPtr> parts;
    parts.push_back(lit(LitKind::Atom, slot));
    for (auto& arg : args) {
        parts.push_back(std::move(arg));
    }
    auto tuple = std::make_unique<Expr>();
    tuple->node = MakeTuple{std::move(parts)};
    return tuple;
}

auto Lowering::servingAsyncSlot(const std::string& name) const -> bool {
    if (!currentServing) {
        return false;
    }
    const auto isAsync = [&](const auto& items) {
        for (const auto& item : items) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
                fn && *fn && (*fn)->isSlot && (*fn)->isAsync && (*fn)->name == name) {
                return true;
            }
        }
        return false;
    };
    if (isAsync(currentServing->body)) {
        return true;
    }
    for (const auto& item : currentServing->body) {
        if (const auto* block = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
            block && *block && isAsync((*block)->items)) {
            return true;
        }
    }
    return false;
}

auto Lowering::lowerDelayedSlotCall(const ast::DotCall& n) -> ExprPtr {
    std::vector<Binding> binds;
    auto delayed = atomize(n.receiver, binds);
    std::vector<ExprPtr> args;
    for (const auto& arg : n.args) {
        args.push_back(atomize(arg, binds));
    }
    auto message = slotMessage(n.name, std::move(args));
    // The prelude's `Delayed.deliver`, which schedules through the
    // Process.Timers capability; a program lowered without the prelude's
    // interface sends after the delay directly.
    if (externalModules) {
        if (const auto found = externalModules->receiverFunctions.find("deliver");
            found != externalModules->receiverFunctions.end()) {
            for (const auto& provider : found->second) {
                if (provider.receiverType != kex::names::kDelayedType) {
                    continue;
                }
                std::vector<ExprPtr> callArgs;
                callArgs.push_back(std::move(delayed));
                callArgs.push_back(std::move(message));
                // Its arity counts the capability context when it takes one.
                if (provider.isFoul && static_cast<int>(callArgs.size()) < provider.beamArity) {
                    callArgs.push_back(currentContext());
                }
                return wrapLets(
                    binds, callE(
                               provider.moduleAtom, provider.beamFunction, provider.beamArity,
                               std::move(callArgs)));
            }
        }
    }
    const auto held = fresh("Delayed");
    std::vector<ExprPtr> deliveryArgs;
    deliveryArgs.push_back(fieldGet(var(held), 2));
    deliveryArgs.push_back(std::move(message));
    std::vector<ExprPtr> sendArgs;
    sendArgs.push_back(fieldGet(var(held), 3));
    sendArgs.push_back(callE(runtime::kProcess, "delivery", 2, std::move(deliveryArgs)));
    binds.push_back({held, std::move(delayed)});
    return wrapLets(binds, callE(runtime::kProcess, "sendAfter", 2, std::move(sendArgs)));
}

} // namespace kex::ir
