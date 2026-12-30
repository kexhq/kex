#include "../ast/function_groups.hxx"
#include "../common/name_case.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include "collect_metadata.hxx"
#include "../common/type_def_utils.hxx"
#include "../semantic/resolve_core.hxx"
#include <fstream>
#include <functional>
#include <set>
#include <unordered_set>

namespace kex::beam {

namespace {

// A bare type name in a module's signatures, by its qualified identity.
auto qualifyType(
    const KexiTypePtr& type, const std::function<std::string(const std::string&)>& qualify)
    -> void {
    if (!type) {
        return;
    }
    if (type->kind == KexiType::Named && type->name.find('.') == std::string::npos) {
        type->name = qualify(type->name);
    }
    for (const auto& arg : type->typeArgs) {
        qualifyType(arg, qualify);
    }
    qualifyType(type->result, qualify);
}

// How far an interface was filled, so what one module added can be told
// from the rest of a flattened one.
struct InterfaceMarks {
    std::size_t exports = 0, constants = 0, types = 0, receiverFunctions = 0, records = 0;
};

auto marksOf(const KexiTypeInterface& iface, const KexiStructuralMetadata& meta) -> InterfaceMarks {
    return {
        iface.exports.size(), iface.constants.size(), iface.types.size(),
        iface.receiverFunctions.size(), meta.records.size()};
}

// Qualifies every signature added since `from`.
auto qualifyFrom(
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const InterfaceMarks& from,
    const std::function<std::string(const std::string&)>& qualify) -> void {
    for (auto i = from.exports; i < iface.exports.size(); ++i) {
        for (auto& param : iface.exports[i].paramTypes) {
            qualifyType(param, qualify);
        }
        qualifyType(iface.exports[i].returnType, qualify);
    }
    for (auto i = from.constants; i < iface.constants.size(); ++i) {
        qualifyType(iface.constants[i].type, qualify);
    }
    for (auto i = from.types; i < iface.types.size(); ++i) {
        qualifyType(iface.types[i].backingType, qualify);
    }
    for (auto i = from.receiverFunctions; i < iface.receiverFunctions.size(); ++i) {
        auto& receiverFunction = iface.receiverFunctions[i];
        qualifyType(receiverFunction.receiverType, qualify);
        for (auto& param : receiverFunction.paramTypes) {
            qualifyType(param, qualify);
        }
        qualifyType(receiverFunction.returnType, qualify);
    }
    for (auto i = from.records; i < meta.records.size(); ++i) {
        for (auto& field : meta.records[i].fields) {
            qualifyType(field.type, qualify);
        }
    }
}

// What a bare type name in module `modulePath`'s signatures means: its own
// type, then one of a module it uses (`Match` in `Regex` is `Regex.Match`).
// `knownTypes` are the qualified types declared outside `program`; the
// types of `program`'s own modules, nested ones by their full path, join
// them. Every part of the module counts: one can come in several.
auto moduleTypeQualifier(
    const kex::ast::Program& program,
    const std::string& modulePath,
    std::set<std::string> knownTypes) -> std::function<std::string(const std::string&)> {
    std::vector<const kex::ast::UsingBlock*> usings;
    const auto visit = [&](const auto& self, const kex::ast::ModuleDef& module,
                           const std::string& parent) -> void {
        const auto path = kex::ast::nestedModulePath(parent, module.name);
        for (const auto& item : module.body) {
            if (const auto* record = std::get_if<std::unique_ptr<kex::ast::RecordDef>>(&item)) {
                if (*record) {
                    knownTypes.insert(path + "." + (*record)->name);
                }
            }
            if (const auto* type = std::get_if<std::unique_ptr<kex::ast::TypeDef>>(&item)) {
                if (*type) {
                    knownTypes.insert(path + "." + (*type)->name);
                }
            }
            if (const auto* use = std::get_if<std::unique_ptr<kex::ast::UsingBlock>>(&item)) {
                if (*use && !(*use)->alias && path == modulePath) {
                    usings.push_back(use->get());
                }
            }
            if (const auto* nested = std::get_if<std::unique_ptr<kex::ast::ModuleDef>>(&item)) {
                if (*nested) {
                    self(self, **nested, path);
                }
            }
        }
    };
    for (const auto& item : program.items) {
        if (const auto* module = std::get_if<std::unique_ptr<kex::ast::ModuleDef>>(&item)) {
            if (*module) {
                visit(visit, **module, "");
            }
        }
    }
    return [modulePath, usings = std::move(usings),
            knownTypes = std::move(knownTypes)](const std::string& name) -> std::string {
        // The module's own type, or one of a module around it: a `make`
        // block's module is named after its type (`Net.Socket.TCP.Endpoint`),
        // and the `Endpoint` it names is the one of `Net.Socket.TCP`.
        if (auto own = kex::semantic::resolve_core::resolveInScopes(
                modulePath, name,
                [&](const std::string& candidate) { return knownTypes.contains(candidate); })) {
            return *own;
        }
        for (const auto* use : usings) {
            if (!kex::semantic::resolve_core::usingSelectsName(
                    name, use->onlyNames, use->exceptNames)) {
                continue;
            }
            if (auto used = use->module.dotted() + "." + name; knownTypes.contains(used)) {
                return used;
            }
        }
        return name;
    };
}

// The traits the unit being collected declares, and the `using`s of each of
// its scopes — what a make block's `implement: Shape` needs to be exported
// as the identity it means (`Geo.Shape`), which an importer cannot work out
// without the scope it was written in. Set for one collectMetadata call.
struct TraitExportScope {
    std::set<std::string> identities;
    std::unordered_map<std::string, std::set<std::string>> usings;
    // The declarations, by identity: what a claim with arguments
    // (`Enumerable<Char>`) reads the defaults from.
    std::unordered_map<std::string, const kex::ast::TraitDef*> defs;
};
thread_local const TraitExportScope* tTraitExportScope = nullptr;

// The trait this unit declares under `identity`, or null.
auto exportedTraitDef(const std::string& identity) -> const kex::ast::TraitDef* {
    if (!tTraitExportScope) {
        return nullptr;
    }
    const auto found = tTraitExportScope->defs.find(identity);
    return found == tTraitExportScope->defs.end() ? nullptr : found->second;
}

// The single-letter generic names `type` writes (`K` in `{K: [T]}`), as the
// interface reader takes them (kexi_registry's semanticType).
auto collectLetters(const KexiTypePtr& type, std::set<std::string>& letters) -> void {
    if (!type) {
        return;
    }
    if (type->kind == KexiType::Named && type->typeArgs.empty() && type->variant.empty() &&
        type->name.size() == 1 && type->name[0] >= 'A' && type->name[0] <= 'Z') {
        letters.insert(type->name);
    }
    for (const auto& arg : type->typeArgs) {
        collectLetters(arg, letters);
    }
    collectLetters(type->result, letters);
}

// `type` with each bare name in `filled` replaced: a trait's parameters as one
// implementor's claim fills them (`T?` is `Char?` under `Enumerable<Char>`).
auto substituteNamed(
    const KexiTypePtr& type, const std::unordered_map<std::string, KexiTypePtr>& filled)
    -> KexiTypePtr {
    if (!type) {
        return type;
    }
    if (type->kind == KexiType::Named && type->typeArgs.empty()) {
        if (const auto found = filled.find(type->name); found != filled.end()) {
            return found->second;
        }
    }
    auto copy = std::make_shared<KexiType>(*type);
    for (auto& arg : copy->typeArgs) {
        arg = substituteNamed(arg, filled);
    }
    copy->result = substituteNamed(copy->result, filled);
    return copy;
}

// A trait this unit declares, by its identity; anything else (a stdlib
// trait, a capability) exactly as written.
auto exportedTraitName(const std::string& written, const std::string& modulePath) -> std::string {
    if (!tTraitExportScope) {
        return written;
    }
    const auto visible = kex::usingsVisibleIn(tTraitExportScope->usings, modulePath);
    const std::vector<std::string> imported(visible.begin(), visible.end());
    const auto& identities = tTraitExportScope->identities;
    return kex::resolveTraitName(
        written, modulePath, imported,
        [&](const std::string& name) { return identities.count(name) > 0; },
        [&](const auto& visit) {
            for (const auto& name : identities) {
                visit(name);
            }
        });
}

auto convertTypeExprImpl(const kex::ast::TypeExpr& te) -> KexiTypePtr {
    return std::visit(
        [](const auto& node) -> KexiTypePtr {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, kex::ast::TypeName>) {
                std::string name = node.dotted();
                if (name == kex::names::kAnyType) {
                    return kexiAny(); // as the checker reads it: UnknownType::written
                }
                // Primitive exactly when the reader's table knows the name, so
                // what is written here is what kexi_registry reads back.
                if (kex::semantic::signatureBuiltinType(name)) {
                    return kexiPrimitive(name);
                }
                return kexiNamed(name);
            } else if constexpr (std::is_same_v<T, kex::ast::GenericType>) {
                std::string name = node.name.dotted();
                std::vector<KexiTypePtr> args;
                for (const auto& a : node.args) {
                    args.push_back(convertTypeExprImpl(*a));
                }
                return kexiNamed(name, std::move(args));
            } else if constexpr (std::is_same_v<T, kex::ast::FunctionType>) {
                // Unroll right-nested arrows `A -> B -> C` into multi-arg
                // `Func<[A, B], C>`, matching the typechecker's
                // annotationToSignature convention. Kex source writes
                // multi-arg function types curried (right-associative), but
                // every value-level signature in KexI is uncurried.
                std::vector<KexiTypePtr> params;
                if (node.param) {
                    params.push_back(convertTypeExprImpl(*node.param));
                }
                const ast::TypeExpr* cur = node.result.get();
                while (cur) {
                    if (auto* ft = std::get_if<ast::FunctionType>(&cur->kind)) {
                        if (ft->param) {
                            params.push_back(convertTypeExprImpl(*ft->param));
                        }
                        cur = ft->result.get();
                    } else {
                        break;
                    }
                }
                return kexiFunc(std::move(params), cur ? convertTypeExprImpl(*cur) : kexiUnknown());
            } else if constexpr (std::is_same_v<T, kex::ast::TupleType>) {
                std::vector<KexiTypePtr> elems;
                for (const auto& e : node.elements) {
                    elems.push_back(convertTypeExprImpl(*e));
                }
                return kexiTuple(std::move(elems));
            } else if constexpr (std::is_same_v<T, kex::ast::ListType>) {
                return kexiList(convertTypeExprImpl(*node.element));
            } else if constexpr (std::is_same_v<T, kex::ast::MapType>) {
                return kexiMap(convertTypeExprImpl(*node.key), convertTypeExprImpl(*node.value));
            } else if constexpr (std::is_same_v<T, kex::ast::UnionType>) {
                // Flatten union into a list
                std::vector<KexiTypePtr> members;
                members.push_back(convertTypeExprImpl(*node.left));
                members.push_back(convertTypeExprImpl(*node.right));
                return kexiUnion(std::move(members));
            } else if constexpr (std::is_same_v<T, kex::ast::IntersectionType>) {
                return kexiIntersection(
                    {convertTypeExprImpl(*node.left), convertTypeExprImpl(*node.right)});
            } else if constexpr (std::is_same_v<T, kex::ast::RecordType>) {
                std::vector<std::string> names;
                std::vector<KexiTypePtr> types;
                for (const auto& [name, fieldType] : node.fields) {
                    names.push_back(name);
                    types.push_back(convertTypeExprImpl(*fieldType));
                }
                return kexiRecord(std::move(names), std::move(types));
            } else if constexpr (std::is_same_v<T, kex::ast::OptionalType>) {
                return kexiOptional(convertTypeExprImpl(*node.inner));
            } else if constexpr (std::is_same_v<T, kex::ast::GenericVar>) {
                return kexiNamed(node.name);
            } else if constexpr (std::is_same_v<T, kex::ast::BlockType>) {
                std::vector<KexiTypePtr> args;
                for (const auto& param : node.params) {
                    args.push_back(convertTypeExprImpl(*param));
                }
                args.push_back(convertTypeExprImpl(*node.inner));
                return kexiNamed("Block", std::move(args));
            } else if constexpr (std::is_same_v<T, kex::ast::AtomType>) {
                // ":macos", not "Atom": the literal is what makes a union of atom
                // literals readable when a consumer prints the type back.
                return kexiPrimitive(":" + node.name);
            }
            return kexiUnknown();
        },
        te.kind);
}

auto convertTypeExpr(const kex::ast::TypeExprPtr& te) -> KexiTypePtr {
    if (!te) {
        return kexiUnknown();
    }
    return convertTypeExprImpl(*te);
}

// `generics`: write a generalized generic as its letter. Only for a function
// whose every position comes from the checker; a function mixes in its
// receiver's own letters (`make [X]`), which these would not match.
auto convertSemanticType(const kex::semantic::TypePtr& type, bool generics = false) -> KexiTypePtr {
    if (!type) {
        return kexiUnknown();
    }
    return std::visit(
        [generics](const auto& node) -> KexiTypePtr {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, kex::semantic::PrimitiveType>) {
                switch (node.kind) {
                    // A literal parameter's Integer (`let ^(2)`) as its digits, the
                    // way an atom literal is `:name`.
                    case kex::semantic::PrimitiveType::Integer:
                        return kexiPrimitive(node.literal.empty() ? "Integer" : node.literal);
                    case kex::semantic::PrimitiveType::Char: return kexiPrimitive("Char");
                    case kex::semantic::PrimitiveType::String: return kexiPrimitive("String");
                    case kex::semantic::PrimitiveType::Bool: return kexiPrimitive("Bool");
                    case kex::semantic::PrimitiveType::Atom:
                        return kexiPrimitive(node.literal.empty() ? "Atom" : ":" + node.literal);
                    case kex::semantic::PrimitiveType::Void: return kexiPrimitive("Void");
                }
            } else if constexpr (std::is_same_v<T, kex::semantic::SizedIntType>) {
                // `Byte` keeps the name it was written with (`UInt8` is the same type).
                return kexiPrimitive(
                    node.byte
                        ? std::string(kex::names::kByteType)
                        : std::string(node.isSigned ? "Int" : "UInt") + std::to_string(node.bits));
            } else if constexpr (std::is_same_v<T, kex::semantic::SizedFloatType>) {
                // A 64-bit float is a `Float` unless the program wrote `Float64`,
                // as builtinType reads the two names back.
                return kexiPrimitive(
                    node.bits == 64 && !node.written ? std::string("Float")
                                                     : "Float" + std::to_string(node.bits));
            } else if constexpr (std::is_same_v<T, kex::semantic::NamedType>) {
                std::vector<KexiTypePtr> args;
                for (const auto& arg : node.typeArgs) {
                    args.push_back(convertSemanticType(arg, generics));
                }
                auto named = kexiNamed(node.name, std::move(args));
                named->variant = node.variant;
                return named;
            } else if constexpr (std::is_same_v<T, kex::semantic::FuncType>) {
                if (node.block) {
                    std::vector<KexiTypePtr> args;
                    for (const auto& param : node.params) {
                        args.push_back(convertSemanticType(param, generics));
                    }
                    args.push_back(convertSemanticType(node.result, generics));
                    return kexiNamed("Block", std::move(args));
                }
                std::vector<KexiTypePtr> params;
                for (const auto& param : node.params) {
                    params.push_back(convertSemanticType(param, generics));
                }
                auto func = kexiFunc(std::move(params), convertSemanticType(node.result, generics));
                func->foul = node.foul;
                return func;
            } else if constexpr (std::is_same_v<T, kex::semantic::TupleType>) {
                std::vector<KexiTypePtr> elements;
                for (const auto& element : node.elements) {
                    elements.push_back(convertSemanticType(element, generics));
                }
                return kexiTuple(std::move(elements));
            } else if constexpr (std::is_same_v<T, kex::semantic::ListType>) {
                return kexiList(convertSemanticType(node.element, generics));
            } else if constexpr (std::is_same_v<T, kex::semantic::MapType>) {
                return kexiMap(
                    convertSemanticType(node.key, generics),
                    convertSemanticType(node.value, generics));
            } else if constexpr (std::is_same_v<T, kex::semantic::OptionalType>) {
                return kexiOptional(convertSemanticType(node.inner, generics));
            } else if constexpr (std::is_same_v<T, kex::semantic::UnionType>) {
                std::vector<KexiTypePtr> members;
                for (const auto& member : node.members) {
                    members.push_back(convertSemanticType(member, generics));
                }
                return kexiUnion(std::move(members));
            } else if constexpr (std::is_same_v<T, kex::semantic::IntersectionType>) {
                std::vector<KexiTypePtr> members;
                for (const auto& member : node.members) {
                    members.push_back(convertSemanticType(member, generics));
                }
                return kexiIntersection(std::move(members));
            } else if constexpr (std::is_same_v<T, kex::semantic::RecordType>) {
                std::vector<std::string> names;
                std::vector<KexiTypePtr> types;
                for (const auto& [name, fieldType] : node.fields) {
                    names.push_back(name);
                    types.push_back(convertSemanticType(fieldType, generics));
                }
                return kexiRecord(std::move(names), std::move(types));
            } else if constexpr (std::is_same_v<T, kex::semantic::NeverType>) {
                return kexiNever();
            } else if constexpr (std::is_same_v<T, kex::semantic::ConstrainedType>) {
                return kexiConstrained(node.varName, node.traitName);
            } else if constexpr (std::is_same_v<T, kex::semantic::TypeApp>) {
                std::vector<KexiTypePtr> args;
                for (const auto& arg : node.args) {
                    args.push_back(convertSemanticType(arg, generics));
                }
                return kexiApp(convertSemanticType(node.head, generics), std::move(args));
            } else if constexpr (std::is_same_v<T, kex::semantic::TypeVar>) {
                // A generalized generic (`A` is -1, `B` -2, ...) is the
                // signature's own, numbered per signature: written as its letter,
                // which the reader turns back into a generic (kexi_registry).
                if (generics && isGenericLetter(node) && node.id >= -26) {
                    return kexiNamed(std::string(1, static_cast<char>('A' - node.id - 1)));
                }
            }
            // A written `Any` stays what was written (UnknownType::written).
            if constexpr (std::is_same_v<T, kex::semantic::UnknownType>) {
                if (node.written) {
                    return kexiAny();
                }
            }
            // Unresolved inference variables and Dynamic/Unknown remain unknown
            // at the package boundary; compiler-local IDs must not enter hashes.
            return kexiUnknown();
        },
        type->kind);
}

// A standalone contract's type as the checker resolved it (flattened, the
// shape annotationToSignature gives it), or as written when there is no
// checked program.
auto contractType(const kex::ast::TypeAnnotation& contract, const kex::semantic::Analyzer* analysis)
    -> KexiTypePtr {
    if (analysis) {
        if (const auto* signature = analysis->checker().contractSignatureOf(contract)) {
            if (signature->params.empty()) {
                return convertSemanticType(signature->result, true);
            }
            std::vector<KexiTypePtr> params;
            for (const auto& param : signature->params) {
                params.push_back(convertSemanticType(param, true));
            }
            return kexiFunc(std::move(params), convertSemanticType(signature->result, true));
        }
    }
    return convertTypeExpr(contract.type);
}

auto receiverBeamArity(
    const kex::ast::FunctionDef& fd, bool firstParamIsReceiver = false, size_t clause = 0) -> int {
    if (fd.clauses.empty()) {
        return 1;
    }
    const auto& params = fd.clauses[clause].params;
    if (params.empty()) {
        return 1;
    }
    if (firstParamIsReceiver) {
        return static_cast<int>(params.size());
    }
    return static_cast<int>(kex::ast::makeFunctionArity(fd.clauses[clause]));
}

// A default as written: the bytes its expression spans in its file, "" for
// none or for one no file holds.
auto defaultSourceOf(const std::optional<kex::ast::ExprPtr>& value) -> std::string {
    std::string source;
    if (!value || !*value) {
        return source;
    }
    const auto& location = (*value)->location;
    if (location.startOffset < 0 || location.endOffset <= location.startOffset ||
        location.file.empty()) {
        return source;
    }
    std::ifstream file{std::string(location.file), std::ios::binary};
    file.seekg(location.startOffset);
    source.resize(static_cast<size_t>(location.endOffset - location.startOffset));
    if (!file.read(source.data(), static_cast<std::streamsize>(source.size()))) {
        source.clear();
    }
    return source;
}

// Each of `params` past the first `skip`, its default as written.
auto defaultSourcesOf(const std::vector<kex::ast::Param>& params, size_t skip)
    -> std::vector<std::string> {
    std::vector<std::string> sources;
    bool any = false;
    for (size_t i = skip; i < params.size(); ++i) {
        auto source = defaultSourceOf(params[i].defaultValue);
        any = any || !source.empty();
        sources.push_back(std::move(source));
    }
    if (!any) {
        sources.clear();
    }
    return sources;
}

// How many of `params`, past the first `skip`, end the list with a default.
auto trailingDefaults(const std::vector<kex::ast::Param>& params, size_t skip) -> int {
    int count = 0;
    for (size_t i = params.size(); i > skip && params[i - 1].defaultValue; --i) {
        ++count;
    }
    return count;
}

// Where `fd`'s clause `clause` is declared (KexiDeclaration): a standard
// library file relative to the library's root.
auto declarationAt(const kex::SourceLocation& at) -> KexiDeclaration {
    KexiDeclaration declaration{.file = std::string(at.file), .line = at.line, .column = at.column};
    if (declaration.file.empty()) {
        return declaration;
    }
    if (const auto root = kex::standardLibraryRoot()) {
        std::error_code ec;
        const auto file = std::filesystem::weakly_canonical(declaration.file, ec);
        const auto base = std::filesystem::weakly_canonical(*root, ec);
        if (!ec) {
            const auto relative = file.lexically_relative(base);
            if (!relative.empty() && *relative.begin() != "..") {
                declaration.file = relative.generic_string();
                declaration.inStandardLibrary = true;
            }
        }
    }
    return declaration;
}

auto declarationOf(const kex::ast::FunctionDef& fd, size_t clause) -> KexiDeclaration {
    return declarationAt(
        clause > 0 && clause < fd.clauses.size() && fd.clauses[clause].location.line > 0
            ? fd.clauses[clause].location
        : fd.nameLocation.line > 0 ? fd.nameLocation
                                   : fd.location);
}

// The suffix of the function lowering emits for the overload `clause`
// belongs to, when no value tells it from its siblings (`@2` of `label@2`,
// Lowering::lowerInseparableOverloads); "" when the values choose.
auto inseparableOverloadSuffix(
    const kex::ast::FunctionDef& fd, size_t clause, const kex::semantic::Analyzer* analysis)
    -> std::string {
    if (!analysis || clause >= fd.clauses.size()) {
        return {};
    }
    const auto& decided = analysis->checker().inseparableOverloads();
    const auto found = decided.find(&fd);
    if (found == decided.end()) {
        return {};
    }
    const auto& overloads = found->second;
    for (size_t k = 0; k < overloads.size(); ++k) {
        if (std::ranges::find(overloads[k], &fd.clauses[clause]) != overloads[k].end()) {
            return "@" + std::to_string(k + 1);
        }
    }
    return {};
}

// A function folded from several typed declarations exports one entry per
// signature it declares (`clause` picks which), as separate declarations did.
void collectFromFunctionDef(
    const kex::ast::FunctionDef& fd,
    KexiTypeInterface& iface,
    const kex::semantic::Analyzer* analysis,
    size_t clause = 0) {
    KexiExport exp;
    exp.name = fd.name;
    exp.beamFunction = fd.name;
    if (const auto suffix = inseparableOverloadSuffix(fd, clause, analysis); !suffix.empty()) {
        exp.overloadFunction = fd.name + suffix;
    }
    exp.declaration = declarationOf(fd, clause);
    exp.isFoul = fd.isFoul;
    exp.requiredCapabilities =
        analysis ? analysis->capabilitiesToCall(fd) : std::vector<std::string>{};
    exp.reachedIntrinsics =
        analysis ? analysis->reachedIntrinsicsOf(fd) : std::vector<std::string>{};
    if (analysis) {
        if (const auto* signatures = analysis->functionSignatures(&fd);
            signatures && !signatures->empty()) {
            const auto& signature =
                clause < signatures->size() ? (*signatures)[clause] : signatures->front();
            exp.beamArity = static_cast<int>(signature.params.size());
            // Only the KexI TYPE follows inference here; the arity must not.
            // The emitter (`traitNameOf` in src/ir/lower.cxx) gives a
            // dictionary parameter to explicitly trait-ANNOTATED parameters
            // and to nothing else, so counting inferred constraints too made
            // the interface advertise an arity no emitted function has. The
            // annotated ones are counted in the loop below.
            for (const auto& param : signature.params) {
                exp.paramTypes.push_back(convertSemanticType(param, true));
            }
            exp.returnType = convertSemanticType(signature.result, true);
            exp.isFoul = signature.isFoul || fd.isFoul;
        }
    }
    // A standalone generic annotation may preserve a function's public
    // result relationship (`A -> A`) while an inline parameter annotation
    // carries the trait dictionary ABI. Keep the source-facing KexI type
    // constrained and the backend arity aligned with the lowered function.
    if (analysis && !fd.clauses.empty()) {
        const auto& params = fd.clauses[clause].params;
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (!params[i].type || !*params[i].type) {
                continue;
            }
            const auto* name = std::get_if<kex::ast::TypeName>(&(*params[i].type)->kind);
            if (!name || name->parts.size() != 1 ||
                !analysis->traitNeedsDictionary(name->parts.front())) {
                continue;
            }
            if (i < exp.paramTypes.size()) {
                exp.paramTypes[i] = kexiConstrained(name->parts.front(), name->parts.front());
            }
            ++exp.beamArity;
        }
    }
    if (!exp.returnType && !fd.clauses.empty()) {
        exp.beamArity = static_cast<int>(fd.clauses[clause].params.size());
        for (const auto& p : fd.clauses[clause].params) {
            if (p.type && *p.type) {
                exp.paramTypes.push_back(convertTypeExpr(*p.type));
            } else {
                exp.paramTypes.push_back(kexiUnknown());
            }
        }
        if (fd.clauses[clause].returnAnnotation && *fd.clauses[clause].returnAnnotation) {
            exp.returnType = convertTypeExpr(*fd.clauses[clause].returnAnnotation);
        } else {
            exp.returnType = kexiUnknown();
        }
    }
    if (!fd.clauses.empty()) {
        for (const auto& p : fd.clauses[clause].params) {
            exp.paramNames.push_back(p.name ? *p.name : "");
        }
    }
    // The types a caller passes it (§12 step 7), after its other arguments.
    if (analysis) {
        exp.typeParameters = analysis->typeParametersOf(fd);
        exp.beamArity += static_cast<int>(exp.typeParameters.size());
    }
    if (!fd.clauses.empty()) {
        exp.defaultedParams = trailingDefaults(fd.clauses[clause].params, 0);
        exp.defaultSources = defaultSourcesOf(fd.clauses[clause].params, 0);
    }
    iface.exports.push_back(std::move(exp));
}

// Whether an annotation writes a type letter (`Result<A, String>`): `This`
// and the other names the checker substitutes are not letters.
auto mentionsGeneric(const KexiTypePtr& type) -> bool;

auto writesLetter(const kex::ast::TypeExpr& written) -> bool {
    const auto any = [](const auto& children) {
        return std::any_of(children.begin(), children.end(), [](const auto& child) {
            return child && writesLetter(*child);
        });
    };
    return std::visit(
        [&](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, kex::ast::GenericVar>) {
                return true;
            } else if constexpr (std::is_same_v<T, kex::ast::TypeName>) {
                // `This` is the receiver's type, its letters included.
                return node.parts.size() == 1 &&
                       ((node.parts[0].size() == 1 &&
                         std::isupper(static_cast<unsigned char>(node.parts[0][0]))) ||
                        node.parts[0] == kex::names::kThisType);
            } else if constexpr (std::is_same_v<T, kex::ast::GenericType>) {
                // `F<B>`, `This<B>`: an applied letter is one too.
                return (node.name.parts.size() == 1 &&
                        ((node.name.parts[0].size() == 1 &&
                          std::isupper(static_cast<unsigned char>(node.name.parts[0][0]))) ||
                         node.name.parts[0] == kex::names::kThisType)) ||
                       any(node.args);
            } else if constexpr (std::is_same_v<T, kex::ast::FunctionType>) {
                // `f: X -> Y -> Z`: a block's letters are the signature's.
                return (node.param && writesLetter(*node.param)) ||
                       (node.result && writesLetter(*node.result));
            } else if constexpr (std::is_same_v<T, kex::ast::BlockType>) {
                return (node.inner && writesLetter(*node.inner)) || any(node.params);
            } else if constexpr (
                std::is_same_v<T, kex::ast::UnionType> ||
                std::is_same_v<T, kex::ast::IntersectionType>) {
                return (node.left && writesLetter(*node.left)) ||
                       (node.right && writesLetter(*node.right));
            } else if constexpr (std::is_same_v<T, kex::ast::TupleType>) {
                return any(node.elements);
            } else if constexpr (std::is_same_v<T, kex::ast::ListType>) {
                return node.element && writesLetter(*node.element);
            } else if constexpr (std::is_same_v<T, kex::ast::OptionalType>) {
                return node.inner && writesLetter(*node.inner);
            } else if constexpr (std::is_same_v<T, kex::ast::MapType>) {
                return (node.key && writesLetter(*node.key)) ||
                       (node.value && writesLetter(*node.value));
            } else {
                return false;
            }
        },
        written.kind);
}

auto receiverFunctionFromDef(
    const kex::ast::FunctionDef& fd,
    KexiTypePtr receiverType,
    const kex::semantic::Analyzer* analysis,
    bool firstParamIsReceiver = false,
    size_t clause = 0) -> KexiReceiverFunction {
    KexiReceiverFunction receiverFunction;
    std::string receiverTrait;
    if (analysis && receiverType) {
        if (receiverType->kind == KexiType::Constrained) {
            receiverTrait = receiverType->traitName;
        } else if (
            receiverType->kind == KexiType::Named &&
            analysis->traitNeedsDictionary(receiverType->name)) {
            receiverTrait = receiverType->name;
        }
    }
    const bool receiverIsTrait = !receiverTrait.empty();
    const bool receiverNeedsDictionary =
        receiverIsTrait && !analysis->traitRequires(receiverTrait, fd.name);
    if (receiverIsTrait && receiverType->kind != KexiType::Constrained) {
        receiverType = kexiConstrained(receiverTrait, receiverTrait);
    }
    receiverFunction.name = fd.name;
    receiverFunction.declaration = declarationOf(fd, clause);
    receiverFunction.receiverType = std::move(receiverType);
    receiverFunction.isFoul = fd.isFoul;
    receiverFunction.requiredCapabilities =
        analysis ? analysis->capabilitiesToCall(fd) : std::vector<std::string>{};
    receiverFunction.reachedIntrinsics =
        analysis ? analysis->reachedIntrinsicsOf(fd) : std::vector<std::string>{};
    receiverFunction.beamArity = receiverBeamArity(fd, firstParamIsReceiver, clause);
    if (receiverNeedsDictionary) {
        ++receiverFunction.beamArity;
    }
    // When the first clause uses a receiver pattern (@-pattern) or the
    // first param is the receiver (top-level bare function), skip it
    // since receiverType is stored separately.
    bool hasReceiverParam =
        firstParamIsReceiver ||
        (!fd.clauses.empty() && kex::ast::takesReceiverPattern(fd.clauses[clause]));
    size_t skipParams = hasReceiverParam ? 1 : 0;

    if (analysis) {
        if (const auto* signatures = analysis->functionSignatures(&fd);
            signatures && !signatures->empty()) {
            const auto& signature =
                clause < signatures->size() ? (*signatures)[clause] : signatures->front();
            // Same rule as collectFromFunctionDef: the type follows
            // inference, the arity follows the annotations the emitter reads.
            // A position still holding one of the receiver's own letters (`A` of
            // `make Type<A>`) is an inference variable to the checker, which no
            // letter can be written for; the annotation spells it as the
            // receiver does. So does a position holding the function's own
            // letter (`Y` of `let wrap(value: Y) -> [Y]`), which converted
            // alone read back as Unknown.
            // A trait inside a module keeps the checked types: its annotation
            // names its module's types bare (`FilePath` in FS.File), which a
            // reader elsewhere cannot resolve. A top-level trait's names need no
            // module (Enumerable's `find -> T?`).
            const bool moduleTrait =
                receiverIsTrait && receiverTrait.find('.') != std::string::npos;
            const auto open = [moduleTrait](const kex::semantic::TypePtr& type) {
                return kex::semantic::anyType(
                    type, [moduleTrait](const kex::semantic::TypePtr& node) {
                        const auto* var = std::get_if<kex::semantic::TypeVar>(&node->kind);
                        return var && (!moduleTrait || isInferenceVariable(*var));
                    });
            };
            const auto& written =
                fd.clauses.empty() ? nullptr : &fd.clauses[std::min(clause, fd.clauses.size() - 1)];
            // A receiver writing no letters of its own (a record) leaves none to
            // clash with: the checked letters are written as letters, so a
            // stand-in's `bind(address, block)`, typed by its requirement, keeps
            // `(TCPListener -> A) -> Result<A, NetError>`.
            const bool letterFree = !mentionsGeneric(receiverFunction.receiverType);
            for (size_t i = skipParams; i < signature.params.size(); i++) {
                const auto* param =
                    written && i < written->params.size() ? &written->params[i] : nullptr;
                receiverFunction.paramTypes.push_back(
                    open(signature.params[i]) && param && param->type && *param->type &&
                            writesLetter(**param->type)
                        ? convertTypeExpr(*param->type)
                        : convertSemanticType(signature.params[i], letterFree));
            }
            receiverFunction.returnType =
                open(signature.result) && written && written->returnAnnotation &&
                        *written->returnAnnotation && writesLetter(**written->returnAnnotation)
                    ? convertTypeExpr(*written->returnAnnotation)
                    : convertSemanticType(signature.result, letterFree);
            receiverFunction.isFoul = signature.isFoul || fd.isFoul;
        }
    }
    if (analysis && !fd.clauses.empty()) {
        const auto& params = fd.clauses[clause].params;
        for (std::size_t i = skipParams; i < params.size(); ++i) {
            if (!params[i].type || !*params[i].type) {
                continue;
            }
            const auto* name = std::get_if<kex::ast::TypeName>(&(*params[i].type)->kind);
            if (!name || name->parts.size() != 1 ||
                !analysis->traitNeedsDictionary(name->parts.front())) {
                continue;
            }
            const auto functionIndex = i - skipParams;
            if (functionIndex < receiverFunction.paramTypes.size()) {
                receiverFunction.paramTypes[functionIndex] =
                    kexiConstrained(name->parts.front(), name->parts.front());
            }
            ++receiverFunction.beamArity;
        }
    }
    if (!receiverFunction.returnType && !fd.clauses.empty()) {
        auto& params = fd.clauses[clause].params;
        for (size_t i = skipParams; i < params.size(); i++) {
            receiverFunction.paramTypes.push_back(
                params[i].type && *params[i].type ? convertTypeExpr(*params[i].type)
                                                  : kexiUnknown());
        }
        receiverFunction.returnType =
            fd.clauses[clause].returnAnnotation && *fd.clauses[clause].returnAnnotation
                ? convertTypeExpr(*fd.clauses[clause].returnAnnotation)
                : kexiUnknown();
    }
    if (!fd.clauses.empty()) {
        const auto& params = fd.clauses[clause].params;
        for (size_t i = skipParams; i < params.size(); i++) {
            receiverFunction.paramNames.push_back(params[i].name ? *params[i].name : "");
        }
        receiverFunction.defaultedParams = trailingDefaults(params, skipParams);
        receiverFunction.defaultSources = defaultSourcesOf(params, skipParams);
    }
    receiverFunction.beamFunction =
        receiverIsTrait && !firstParamIsReceiver ? fd.name + "/" + receiverTrait : fd.name;
    return receiverFunction;
}

void addReceiverFunction(
    const kex::ast::FunctionDef& fd,
    KexiTypePtr receiverType,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis,
    bool firstParamIsReceiver = false,
    size_t clause = 0) {
    auto receiverFunction = receiverFunctionFromDef(
        fd, std::move(receiverType), analysis, firstParamIsReceiver, clause);
    receiverFunction.moduleFunction = firstParamIsReceiver;
    if (const auto suffix = inseparableOverloadSuffix(fd, clause, analysis);
        firstParamIsReceiver && !suffix.empty()) {
        receiverFunction.overloadFunction = receiverFunction.beamFunction + suffix;
    }
    meta.functionOwnership.push_back({receiverFunction.name, receiverFunction.beamFunction});
    iface.receiverFunctions.push_back(std::move(receiverFunction));
}

// Whether `name` is a type declared by `modulePath` itself, and so imported
// under `modulePath.name`. An ADT answers exactly, by its qualified identity:
// `make Weekday` inside `module Time` extends the file's top-level Weekday,
// which is not `Time.Weekday`. A constructor-less type (an opaque type or an
// alias) is known only by its spelling in the interface.
auto ownedByModule(
    const std::string& name,
    const std::string& modulePath,
    const KexiTypeInterface& iface,
    const KexiStructuralMetadata& meta) -> bool {
    const auto qualified = modulePath + "." + name;
    if (std::any_of(meta.adts.begin(), meta.adts.end(), [&](const auto& adt) {
            return adt.name == qualified;
        })) {
        return true;
    }
    return std::any_of(iface.types.begin(), iface.types.end(), [&](const auto& type) {
        return type.name == name && type.constructors.empty();
    });
}

auto makeTargetName(const KexiTypePtr& type) -> std::string {
    if (!type) {
        return "";
    }
    if (type->kind == KexiType::Primitive || type->kind == KexiType::Named) {
        return type->name;
    }
    if (type->kind == KexiType::List && !type->typeArgs.empty()) {
        return "List";
    }
    if (type->kind == KexiType::Map) {
        return "Map";
    }
    if (type->kind == KexiType::Optional) {
        return "Optional";
    }
    return "";
}

// Whether a type is incomplete anywhere inside it, not just at the top.
// `[?]` is as unknown a contract as `?` is: an inferred `takeWhile` result of
// `[?]` beat the declared `-> [X]` under a top-level-only test, so callers saw
// `[?]`, and `list.takeWhile(...).at(0)` then matched String's `at` and came
// back as `Char?`.
auto mentionsUnknown(const KexiTypePtr& type) -> bool {
    if (!type) {
        return true;
    }
    if (type->kind == KexiType::Unknown) {
        return true;
    }
    for (const auto& arg : type->typeArgs) {
        if (mentionsUnknown(arg)) {
            return true;
        }
    }
    return type->result ? mentionsUnknown(type->result) : false;
}

// Whether a type names a generic (`A`, `T`): a single capital letter, the
// spelling the reader (kexi_registry) turns back into one.
auto mentionsGeneric(const KexiTypePtr& type) -> bool {
    if (!type) {
        return false;
    }
    if (type->kind == KexiType::Named && type->typeArgs.empty() && type->name.size() == 1 &&
        kex::startsUppercase(type->name)) {
        return true;
    }
    for (const auto& arg : type->typeArgs) {
        if (mentionsGeneric(arg)) {
            return true;
        }
    }
    return type->result ? mentionsGeneric(type->result) : false;
}

// Apply an implicit-this `:>` standalone type annotation to a function whose
// syntactic/inferred params or return are still Unknown. `sigType` is the
// raw converted KexiType from the annotation: a Func means a 1+ param
// function (`(X -> Bool) -> [X]` is a 1-param function returning [X]); a
// non-Func means a 0-param function whose return type is the annotation.
// So does a position the checker left generic (`A`, for a parameter written
// without a type) when the annotation is concrete there: `times` takes an
// `Integer -> Void` in one contract and a `Block<Void>` in the next.
// Skips entirely when the sig's arity disagrees with the def's arity — a
// mismatch means the annotation belongs to a different overload.
void patchReceiverFunctionWithSig(
    KexiReceiverFunction& receiverFunction, const KexiTypePtr& sigType) {
    if (!sigType) {
        return;
    }
    const auto takes = [](const KexiTypePtr& left, const KexiTypePtr& contract) {
        return !mentionsUnknown(contract) &&
               (mentionsUnknown(left) || (mentionsGeneric(left) && !mentionsGeneric(contract)));
    };
    if (sigType->kind == KexiType::Func) {
        size_t sigParams = sigType->typeArgs.size();
        if (sigParams != receiverFunction.paramTypes.size()) {
            return;
        }
        if (takes(receiverFunction.returnType, sigType->result)) {
            receiverFunction.returnType = sigType->result;
        }
        for (size_t i = 0; i < sigParams; i++) {
            if (takes(receiverFunction.paramTypes[i], sigType->typeArgs[i])) {
                receiverFunction.paramTypes[i] = sigType->typeArgs[i];
            }
        }
    } else {
        if (!receiverFunction.paramTypes.empty()) {
            return;
        }
        if (takes(receiverFunction.returnType, sigType)) {
            receiverFunction.returnType = sigType;
        }
    }
}

// Same as patchReceiverFunctionWithSig but for module-level / top-level KexiExports.
// Standalone sigs at module scope use the full function type
// (`String -> Result<...>`, params and return together). Skips when the
// sig's arity disagrees with the def's actual arity.
void patchExportWithSig(KexiExport& exp, const KexiTypePtr& sigType, bool authoritative = false) {
    if (!sigType) {
        return;
    }
    if (sigType->kind == KexiType::Func) {
        if (sigType->typeArgs.size() != exp.paramTypes.size()) {
            return;
        }
        if (authoritative || (mentionsGeneric(sigType) && !mentionsUnknown(sigType))) {
            // A complete generic contract is the signature: its letters are
            // its own, and filling only some positions would mix them with
            // the checker's (`A -> Type<T> -> T?`). One without generics
            // keeps the checker's resolved types (an alias like `Reader`
            // would not resolve where the interface is read).
            exp.paramTypes = sigType->typeArgs;
            exp.returnType = sigType->result;
            return;
        }
        // A position the checker left open (unknown, or a generic of its
        // own) takes the contract's, when that one is concrete: `open`'s
        // mode is `Read` in one contract and `Write` in the next.
        const auto open = [](const KexiTypePtr& type) {
            return mentionsUnknown(type) || mentionsGeneric(type);
        };
        if (open(exp.returnType) && !open(sigType->result)) {
            exp.returnType = sigType->result;
        }
        for (size_t i = 0; i < exp.paramTypes.size(); i++) {
            if (open(exp.paramTypes[i]) && !open(sigType->typeArgs[i])) {
                exp.paramTypes[i] = sigType->typeArgs[i];
            }
        }
    } else {
        if (!exp.paramTypes.empty()) {
            return;
        }
        if (mentionsUnknown(exp.returnType) && !mentionsUnknown(sigType)) {
            exp.returnType = sigType;
        }
    }
}

auto hasInlineTraitParam(
    const kex::ast::FunctionDef& fd, const kex::semantic::Analyzer* analysis, size_t clause = 0)
    -> bool {
    if (!analysis || fd.clauses.empty()) {
        return false;
    }
    return std::any_of(
        fd.clauses[clause].params.begin(), fd.clauses[clause].params.end(), [&](const auto& param) {
            if (!param.type || !*param.type) {
                return false;
            }
            const auto* name = std::get_if<kex::ast::TypeName>(&(*param.type)->kind);
            return name && name->parts.size() == 1 &&
                   analysis->traitNeedsDictionary(name->parts.front());
        });
}

void applyInlineTraitConstraints(
    KexiExport& exp,
    const kex::ast::FunctionDef& fd,
    const kex::semantic::Analyzer* analysis,
    size_t clause = 0) {
    if (!analysis || fd.clauses.empty()) {
        return;
    }
    const auto& params = fd.clauses[clause].params;
    for (std::size_t i = 0; i < params.size() && i < exp.paramTypes.size(); ++i) {
        if (!params[i].type || !*params[i].type) {
            continue;
        }
        const auto* trait = std::get_if<kex::ast::TypeName>(&(*params[i].type)->kind);
        if (!trait || trait->parts.size() != 1 ||
            !analysis->traitNeedsDictionary(trait->parts.front())) {
            continue;
        }
        auto variable = exp.paramTypes[i] && exp.paramTypes[i]->kind == KexiType::Named
                            ? exp.paramTypes[i]->name
                            : trait->parts.front();
        exp.paramTypes[i] = kexiConstrained(std::move(variable), trait->parts.front());
    }
}

// One export per standalone signature of the function's arity, each patched
// with its signature (`to : A -> Type<T> -> T?` and the radix form beside
// it). A signature of another arity belongs to a sibling clause: copying the
// export for it left an unpatched duplicate that call sites could pick.
void addPatchedExports(
    KexiTypeInterface& iface,
    const KexiExport& exported,
    const std::vector<KexiTypePtr>& signatures,
    const kex::ast::FunctionDef& fd,
    const kex::semantic::Analyzer* analysis,
    size_t clause) {
    bool added = false;
    for (const auto& sig : signatures) {
        const bool sameArity =
            sig && (sig->kind == KexiType::Func ? sig->typeArgs.size() == exported.paramTypes.size()
                                                : exported.paramTypes.empty());
        if (!sameArity) {
            continue;
        }
        auto overload = exported;
        patchExportWithSig(overload, sig, hasInlineTraitParam(fd, analysis, clause));
        applyInlineTraitConstraints(overload, fd, analysis, clause);
        iface.exports.push_back(std::move(overload));
        added = true;
    }
    if (!added) {
        iface.exports.push_back(exported);
    }
}

// Build a standalone-function KexiReceiverFunction purely from a `:>` annotation, used
// when a make/trait block declares a signature with no implementation
// (`to :> Y -> Y?`, `second :> X?`). The function has no body but its
// signature is part of the public contract.
auto receiverFunctionFromSig(
    const std::string& name, const KexiTypePtr& receiverType, const KexiTypePtr& sigType)
    -> KexiReceiverFunction {
    KexiReceiverFunction receiverFunction;
    receiverFunction.name = name;
    receiverFunction.receiverType = receiverType;
    receiverFunction.beamFunction = name;
    receiverFunction.typeOnly = true;
    receiverFunction.beamArity = 1; // receiver only; bumped if sig adds params
    if (sigType && sigType->kind == KexiType::Func) {
        for (const auto& arg : sigType->typeArgs) {
            receiverFunction.paramTypes.push_back(arg);
        }
        receiverFunction.returnType = sigType->result;
        receiverFunction.beamArity = 1 + static_cast<int>(sigType->typeArgs.size());
    } else {
        receiverFunction.returnType = sigType ? sigType : kexiUnknown();
    }
    return receiverFunction;
}

// Build a standalone KexiExport purely from a top-level `:` annotation,
// used when a function is implemented elsewhere (e.g. as an interpreter
// builtin) but the public contract still lives in Kex source.
auto exportFromSig(const std::string& name, const KexiTypePtr& sigType) -> KexiExport {
    KexiExport exp;
    exp.name = name;
    exp.beamFunction = name;
    if (sigType && sigType->kind == KexiType::Func) {
        for (const auto& arg : sigType->typeArgs) {
            exp.paramTypes.push_back(arg);
        }
        exp.returnType = sigType->result;
        exp.beamArity = static_cast<int>(sigType->typeArgs.size());
    } else {
        exp.returnType = sigType ? sigType : kexiUnknown();
        exp.beamArity = 0;
    }
    return exp;
}

void collectFromMakeDef(
    const kex::ast::MakeDef& md,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis,
    const std::string& modulePath = {},
    const std::set<std::string>* nestedRecords = nullptr) {
    auto receiverType = convertTypeExpr(md.target);
    auto typeName = makeTargetName(receiverType);
    // Every type declared inside a module — record, opaque type or ADT — is
    // imported under its qualified identity, and the ADT's constructors are
    // owned by that same qualified name, so the receiver follows it. A type
    // declared elsewhere (`make Weekday` extending a top-level ADT) keeps
    // the spelling it was declared with.
    bool owned = false;
    if (!modulePath.empty() && receiverType && receiverType->kind == KexiType::Named &&
        receiverType->name.find('.') == std::string::npos) {
        owned = ownedByModule(receiverType->name, modulePath, iface, meta);
        if (owned) {
            receiverType->name = modulePath + "." + receiverType->name;
        }
    } else if (
        !modulePath.empty() && receiverType && receiverType->kind == KexiType::Named &&
        nestedRecords && nestedRecords->contains(receiverType->name)) {
        // A nested module's record named from this module (`make Tcp.Conn`
        // in `Wire`) is received by its identity, `Wire.Tcp.Conn`; exported
        // as written, no call on that record matched it, and one took
        // another type's function of the same name (kexhq/kex#620).
        owned = true;
        receiverType->name = modulePath + "." + receiverType->name;
    }
    // A `make` inside a module for a type declared elsewhere: its functions stay
    // behind a `using` of the module (KexiReceiverFunction::foreignTarget).
    // `make Server<X>` for an `X` the module declares is the module's own: its
    // functions come with `X` (`client.get` on a `Server<Net.HTTP.Client>`).
    const auto ownServer = [&] {
        if (!receiverType || receiverType->kind != KexiType::Named ||
            receiverType->name != kex::names::kServerType || receiverType->typeArgs.size() != 1) {
            return false;
        }
        const auto& state = receiverType->typeArgs.front();
        return state && state->kind == KexiType::Named &&
               (state->name.starts_with(modulePath + ".") ||
                (state->name.find('.') == std::string::npos &&
                 ownedByModule(state->name, modulePath, iface, meta)));
    };
    const bool foreignTarget = !modulePath.empty() && !owned && !ownServer() &&
                               !(receiverType && receiverType->kind == KexiType::Named &&
                                 receiverType->name.starts_with(modulePath + "."));
    const auto firstReceiverFunction = iface.receiverFunctions.size();
    // What the checker claimed the conformances for: each concrete
    // instantiation (`Range<Integer>`), and a bounded block's bounds (#651).
    const auto* conformance = analysis ? analysis->checker().makeConformance(&md) : nullptr;
    const auto holes = kex::ast::makeTypeLambdaHoles(md);
    for (const auto& trait : md.implements) {
        const auto traitName = exportedTraitName(trait, modulePath);
        if (conformance && !conformance->keys.empty() &&
            (conformance->keys.size() > 1 || conformance->keys.front() != typeName)) {
            for (const auto& key : conformance->keys) {
                meta.traitConformances.push_back({key, traitName, conformance->bounds, holes});
            }
            continue;
        }
        if (typeName.empty()) {
            continue;
        }
        meta.traitConformances.push_back(
            {owned ? modulePath + "." + typeName : typeName, traitName,
             conformance ? conformance->bounds : decltype(KexiTraitConformance::bounds){}, holes});
        // A make block for a type declared elsewhere may still be naming one
        // of this module's records by a spelling the lookup above missed;
        // the qualified conformance covers it (kexhq/kex#143: `make Files,
        // implement: FS.File` inside `module Mock`).
        if (!owned && !modulePath.empty()) {
            meta.traitConformances.push_back({modulePath + "." + typeName, traitName, {}, holes});
        }
    }
    // Collect standalone type annotations (`:>` sigs) to patch missing
    // types and to surface pure signatures with no implementation.
    // As written: a receiver function's contract relates its type letters to
    // the `make` target's (`map :> (A -> B) -> [B]` on `make [A]`), which the
    // checker resolves per contract.
    std::unordered_map<std::string, std::vector<KexiTypePtr>> standaloneSigs;
    // Where each of them is written, entry for entry.
    std::unordered_map<std::string, std::vector<KexiDeclaration>> standaloneAt;
    for (const auto& item : md.body) {
        if (auto* ann = std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item);
            ann && *ann && (*ann)->type) {
            standaloneSigs[(*ann)->name].push_back(convertTypeExpr((*ann)->type));
            standaloneAt[(*ann)->name].push_back(declarationAt((*ann)->location));
        }
    }

    auto addWithSigPatch = [&](const kex::ast::FunctionDef& fd, size_t clause) {
        addReceiverFunction(fd, receiverType, iface, meta, analysis, false, clause);
        iface.receiverFunctions.back().isSlot = md.isServing && fd.isSlot;
        iface.receiverFunctions.back().asyncSlot = md.isServing && fd.isAsync;
        auto it = standaloneSigs.find(fd.name);
        if (it == standaloneSigs.end()) {
            return;
        }
        auto receiverFunction = std::move(iface.receiverFunctions.back());
        iface.receiverFunctions.pop_back();
        size_t defParams = receiverFunction.paramTypes.size();
        // A contract is the clause's whose own annotations agree with it:
        // `get :> Integer -> X?` is `get(i: Integer)`'s, never
        // `get(range: Range<Integer>)`'s. Pairing every contract with every
        // clause of its arity made `[A] -> Range<Integer> -> A?` too.
        const auto agrees = [&](const KexiTypePtr& sig) {
            for (size_t i = 0; i < defParams && i < sig->typeArgs.size(); i++) {
                const auto& written = receiverFunction.paramTypes[i];
                const auto& wanted = sig->typeArgs[i];
                if (!written || !wanted || mentionsUnknown(written) || mentionsGeneric(written) ||
                    mentionsGeneric(wanted)) {
                    continue;
                }
                if (written->kind != wanted->kind || written->name != wanted->name) {
                    return false;
                }
            }
            return true;
        };
        bool added = false;
        for (const auto& sig : it->second) {
            if (!sig) {
                continue;
            }
            size_t sigParams = (sig->kind == KexiType::Func) ? sig->typeArgs.size() : 0;
            if (sigParams == defParams && (sigParams == 0 || agrees(sig))) {
                auto overload = receiverFunction;
                patchReceiverFunctionWithSig(overload, sig);
                iface.receiverFunctions.push_back(std::move(overload));
                added = true;
            }
        }
        if (!added) {
            iface.receiverFunctions.push_back(std::move(receiverFunction));
        }
    };

    std::unordered_set<std::string> seenImpls;
    for (const auto& item : md.body) {
        if (auto* fd = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&item); fd && *fd) {
            seenImpls.insert((*fd)->name);
            for (const auto* declared : kex::ast::signatureClauses(**fd)) {
                addWithSigPatch(**fd, static_cast<size_t>(declared - (*fd)->clauses.data()));
            }
        } else if (auto* visibility =
                       std::get_if<std::unique_ptr<kex::ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            // A private slot is exported too, marked: its server is started
            // (`Supervisor.register(X)`) and reached from other units, which
            // need every slot it answers; the checker keeps senders out.
            const bool isPublic = (*visibility)->isPublic;
            for (const auto& visible : (*visibility)->items) {
                if (auto* fd = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&visible);
                    fd && *fd && (isPublic || (md.isServing && (*fd)->isSlot))) {
                    seenImpls.insert((*fd)->name);
                    for (const auto* declared : kex::ast::signatureClauses(**fd)) {
                        const auto before = iface.receiverFunctions.size();
                        addWithSigPatch(
                            **fd, static_cast<size_t>(declared - (*fd)->clauses.data()));
                        for (auto i = before; i < iface.receiverFunctions.size(); ++i) {
                            iface.receiverFunctions[i].privateSlot = !isPublic;
                        }
                    }
                }
            }
        }
    }
    // Add pure signatures (no `let` body) as type-only functions so
    // the type checker sees them through the imported interface.
    // No functionOwnership entry — these have no BEAM implementation
    // in this module; the IR lowerer handles them via intrinsic
    // dispatch (e.g. `to` → `kex_io:to_string_optional`).
    for (const auto& [name, sigs] : standaloneSigs) {
        if (!seenImpls.count(name)) {
            for (size_t i = 0; i < sigs.size(); ++i) {
                iface.receiverFunctions.push_back(
                    receiverFunctionFromSig(name, receiverType, sigs[i]));
                iface.receiverFunctions.back().declaration = standaloneAt.at(name)[i];
            }
        }
    }
    // What a claim with arguments (`implement: Enumerable<Char>`) makes of the
    // trait's defaults: each one whose result is written, as this type has
    // it (`find -> T?` is `Char?` on String). Type-only: the body is the
    // trait's, which lowering splices in as before.
    for (std::size_t claim = 0; claim < md.implements.size() && claim < md.implementArgs.size();
         ++claim) {
        const auto& args = md.implementArgs[claim];
        const auto* trait = exportedTraitDef(exportedTraitName(md.implements[claim], modulePath));
        if (args.empty() || !trait) {
            continue;
        }
        std::unordered_map<std::string, KexiTypePtr> filled;
        for (std::size_t i = 0; i < args.size() && i < trait->typeParams.size(); ++i) {
            if (args[i]) {
                filled[trait->typeParams[i]] = convertTypeExpr(args[i]);
            }
        }
        // The implementer's letters, which the filled parameters and the
        // receiver write: a default's own letter of the same name is another
        // type. Read as one, `groupBy(f: T -> K)` on `make Map<K, V>` grouped
        // by the map's key type, and `scores.groupBy { |k, v| v < 2 }` was
        // refused for not answering a String.
        std::set<std::string> targetLetters;
        collectLetters(receiverType, targetLetters);
        for (const auto& [_, type] : filled) {
            collectLetters(type, targetLetters);
        }
        const auto ownLetters = [&](const KexiTypePtr& type, const std::set<std::string>& taken) {
            std::set<std::string> written;
            collectLetters(type, written);
            std::unordered_map<std::string, KexiTypePtr> renamed;
            auto used = taken;
            for (const auto& [parameter, _] : filled) {
                used.insert(parameter);
            }
            used.insert(written.begin(), written.end());
            for (const auto& letter : written) {
                if (filled.contains(letter) || !targetLetters.contains(letter)) {
                    continue;
                }
                for (char fresh = 'A'; fresh <= 'Z'; ++fresh) {
                    if (const std::string name(1, fresh); !used.contains(name)) {
                        renamed[letter] = kexiNamed(name);
                        used.insert(name);
                        break;
                    }
                }
            }
            return renamed;
        };
        for (const auto& item : trait->body) {
            const auto* fd = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&item);
            if (!fd || !*fd || seenImpls.count((*fd)->name) || standaloneSigs.count((*fd)->name)) {
                continue;
            }
            for (const auto* clause : kex::ast::signatureClauses(**fd)) {
                if (!clause->returnAnnotation || !*clause->returnAnnotation) {
                    continue;
                }
                auto written = std::make_shared<KexiType>();
                written->kind = KexiType::Func;
                for (const auto& param : clause->params) {
                    written->typeArgs.push_back(
                        param.type && *param.type ? convertTypeExpr(*param.type) : kexiUnknown());
                }
                written->result = convertTypeExpr(*clause->returnAnnotation);
                auto sig = substituteNamed(
                    substituteNamed(written, ownLetters(written, targetLetters)), filled);
                iface.receiverFunctions.push_back(
                    receiverFunctionFromSig((*fd)->name, receiverType, sig));
                iface.receiverFunctions.back().declaration =
                    declarationOf(**fd, static_cast<size_t>(clause - (*fd)->clauses.data()));
            }
        }
    }
    for (auto i = firstReceiverFunction; i < iface.receiverFunctions.size(); ++i) {
        iface.receiverFunctions[i].foreignTarget = foreignTarget;
        if (conformance) {
            iface.receiverFunctions[i].receiverBounds = conformance->bounds;
        }
    }
}

void collectFromTraitDef(
    const kex::ast::TraitDef& trait,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis,
    const std::string& modulePath = {}) {
    // Exported by its identity, `Geo.Shape` inside `module Geo`.
    const auto identity = kex::traitIdentity(modulePath, trait.name);
    KexiTraitDef traitMetadata;
    traitMetadata.name = identity;
    traitMetadata.paramKinds = trait.typeParamArities;
    // What it builds on, as the checker resolved each `require:` name.
    if (analysis) {
        traitMetadata.requiredTraits = analysis->checker().requiredTraitsOf(identity);
    }
    for (const auto& item : trait.body) {
        if (auto* ann = std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item);
            ann && *ann) {
            traitMetadata.requirements.push_back({(*ann)->name, (*ann)->isFoul});
        }
    }
    for (const auto& item : trait.body) {
        if (auto* fd = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&item);
            fd && *fd &&
            std::find(
                traitMetadata.defaultBodies.begin(), traitMetadata.defaultBodies.end(),
                (*fd)->name) == traitMetadata.defaultBodies.end()) {
            traitMetadata.defaultBodies.push_back((*fd)->name);
        }
    }
    meta.traitDefs.push_back(std::move(traitMetadata));

    // Named `_`, which no signature can write: a default written with the
    // trait's own `T` (Enumerable's `find -> T?`) keeps it, where a receiver
    // named `T` took it over.
    auto receiverType = kexiConstrained(kex::names::kWildcard, identity);
    std::unordered_map<std::string, std::vector<KexiTypePtr>> standaloneSigs;
    // Where each of them is written, entry for entry.
    std::unordered_map<std::string, std::vector<KexiDeclaration>> standaloneAt;
    for (const auto& item : trait.body) {
        if (auto* ann = std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item);
            ann && *ann && (*ann)->type) {
            standaloneSigs[(*ann)->name].push_back(convertTypeExpr((*ann)->type));
            standaloneAt[(*ann)->name].push_back(declarationAt((*ann)->location));
        }
    }

    std::unordered_set<std::string> seenImpls;
    for (const auto& item : trait.body) {
        if (auto* fd = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&item); fd && *fd) {
            seenImpls.insert((*fd)->name);
            for (const auto* declared : kex::ast::signatureClauses(**fd)) {
                const auto clause = static_cast<size_t>(declared - (*fd)->clauses.data());
                // Trait defaults are spliced into every concrete implementor by
                // lowering; callers enter through the ordinary runtime dispatcher,
                // not a nonexistent `function/Trait` function.
                addReceiverFunction(**fd, receiverType, iface, meta, analysis, false, clause);
                iface.receiverFunctions.back().beamFunction = (*fd)->name;
                iface.receiverFunctions.back().beamArity =
                    1 + static_cast<int>(declared->params.size());
                meta.functionOwnership.back().beamFunction = (*fd)->name;
                auto it = standaloneSigs.find((*fd)->name);
                if (it != standaloneSigs.end()) {
                    auto receiverFunction = std::move(iface.receiverFunctions.back());
                    iface.receiverFunctions.pop_back();
                    for (const auto& sig : it->second) {
                        auto overload = receiverFunction;
                        patchReceiverFunctionWithSig(overload, sig);
                        iface.receiverFunctions.push_back(std::move(overload));
                    }
                }
            }
        }
    }
    // Add pure signatures (functions declared but not defaulted in this
    // trait) as type-only functions — no functionOwnership entry.
    for (const auto& [name, sigs] : standaloneSigs) {
        if (!seenImpls.count(name)) {
            for (size_t i = 0; i < sigs.size(); ++i) {
                iface.receiverFunctions.push_back(
                    receiverFunctionFromSig(name, receiverType, sigs[i]));
                iface.receiverFunctions.back().declaration = standaloneAt.at(name)[i];
            }
        }
    }
}

// A declaration's type as the checker resolved it, its parameter slots
// (`A` for -1, `B` for -2, ... as convertSemanticType writes them) renamed to
// the declaration's own parameter names, so a reader numbering by those
// names gets each slot back (`record Pair<K, V>`: `V` stays the second).
auto withParameterNames(const KexiTypePtr& type, const std::vector<std::string>& names)
    -> KexiTypePtr {
    if (!type) {
        return type;
    }
    auto renamed = std::make_shared<KexiType>(*type);
    if (renamed->kind == KexiType::Named && renamed->typeArgs.empty() &&
        renamed->name.size() == 1) {
        const auto slot = static_cast<std::size_t>(renamed->name[0] - 'A');
        if (slot < names.size()) {
            renamed->name = names[slot];
        }
    }
    for (auto& arg : renamed->typeArgs) {
        arg = withParameterNames(arg, names);
    }
    renamed->result = withParameterNames(renamed->result, names);
    return renamed;
}

void collectFromTypeDef(
    const kex::ast::TypeDef& td,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const std::string& owner = std::string{},
    const kex::semantic::Analyzer* analysis = nullptr) {
    KexiTypeExport te;
    te.name = td.name;
    te.module = owner;
    te.genericParams = td.typeParams;
    te.isDistinct = td.isDistinct;
    // A computed alias (`type Handler = Type.of(handlerType)`) has no body
    // written: the check resolves it, and collectMetadata carries that.
    if (td.variants && td.variants->size() == 1 && td.variants->front() &&
        std::holds_alternative<kex::ast::TypeQuery>(td.variants->front()->kind)) {
        iface.types.push_back(std::move(te));
        return;
    }
    // Transparent aliases carry their body too: without it an importing
    // module saw `FS.FilePath` as an opaque nominal name and a `{String:
    // String}` literal failed to match a `Map<FS.FilePath, String>` field.
    // So do structural ones (`type Plug = WebRequest -> WebRequest`).
    if (td.variants && !td.variants->empty() &&
        (td.isDistinct || kex::isTransparentTypeAlias(td))) {
        te.backingType = convertTypeExpr(td.variants->front());
    } else if (const auto* target = kex::aliasTarget(td)) {
        te.backingType = convertTypeExprImpl(*target);
    }
    // A union of atom literals (`type FileKind = :file | :directory`) is an
    // alias too, and without its body an importer saw an opaque `FileKind`
    // that no `:file` could satisfy.
    if (!te.backingType && td.variants && !td.variants->empty() && !td.isDistinct &&
        td.typeParams.empty() &&
        std::all_of(td.variants->begin(), td.variants->end(), [](const auto& v) {
            return v && std::holds_alternative<kex::ast::AtomType>(v->kind);
        })) {
        std::vector<KexiTypePtr> members;
        for (const auto& v : *td.variants) {
            members.push_back(convertTypeExpr(v));
        }
        te.backingType = kexiUnion(std::move(members));
    }
    // Generic structural aliases (`type List<X> = [X]`) and unions of types:
    // like TypeChecker::registerTypeAliases' final rule, anything that is
    // not an ADT carries its body, so importers expand it. Without this the
    // compile path never learns `List`/`Map` (the reader side records them
    // now) while the Run path (sources parsed) always did, so a static
    // `List.first(x)` failed with "Unknown module `List`" on BEAM only
    // (risk #1). Parameters stay in te.genericParams; the reader binds them
    // in declared order.
    if (!te.backingType && td.variants && !td.variants->empty() && !td.isDistinct) {
        const auto ctors = kex::typeConstructors(td);
        if (!ctors || ctors->empty()) {
            if (td.variants->size() == 1) {
                te.backingType = convertTypeExpr(td.variants->front());
            } else {
                std::vector<KexiTypePtr> members;
                for (const auto& v : *td.variants) {
                    if (v) {
                        members.push_back(convertTypeExpr(v));
                    }
                }
                if (!members.empty()) {
                    te.backingType = kexiUnion(std::move(members));
                }
            }
        }
    }
    // A transparent alias (`type FilePath = String`) has no constructors —
    // recording `String` as one made every bare `String` widen to `FilePath`.
    // Nor has a union naming a qualified type (`type Reply = String |
    // Web.Page`), which the check reads as an alias as well: recorded with
    // `String` and `Page` for constructors, it reached an importer as an ADT,
    // not the alias its body above describes, and `Web.Reply` in that
    // importer's own signatures matched no imported signature's union.
    if (td.variants && !td.isDistinct && !kex::isTransparentTypeAlias(td) &&
        kex::typeConstructors(td)) {
        // An ADT declared inside a module is known by its qualified name, as
        // a record is: `Kex.Backend`, never a bare `Backend` that a same-named
        // constructor elsewhere (NetErrorKind's) could be mistaken for.
        KexiADT adt;
        adt.name = owner.empty() ? td.name : owner + "." + td.name;
        adt.module = owner;
        adt.typeParams = td.typeParams;
        for (const auto& v : *td.variants) {
            if (!v) {
                continue;
            }
            if (auto* tn = std::get_if<kex::ast::TypeName>(&v->kind)) {
                if (!tn->parts.empty()) {
                    KexiConstructor ctor;
                    ctor.name = tn->parts.back();
                    ctor.tagAtom = ctor.name;
                    ctor.arity = 0;
                    adt.constructors.push_back(std::move(ctor));
                    te.constructors.push_back(tn->parts.back());
                }
            } else if (auto* gt = std::get_if<kex::ast::GenericType>(&v->kind)) {
                if (!gt->name.parts.empty()) {
                    KexiConstructor ctor;
                    ctor.name = gt->name.parts.back();
                    ctor.tagAtom = ctor.name;
                    ctor.arity = static_cast<int>(gt->args.size());
                    const auto resolved =
                        analysis ? analysis->checker().constructorPayloads(adt.name, ctor.name)
                                 : std::vector<kex::semantic::TypePtr>{};
                    for (const auto& arg : gt->args) {
                        int slot = -1;
                        const auto* named =
                            arg ? std::get_if<kex::ast::TypeName>(&arg->kind) : nullptr;
                        std::string variable;
                        if (named && named->parts.size() == 1) {
                            variable = named->parts.front();
                        } else if (
                            const auto* generic =
                                arg ? std::get_if<kex::ast::GenericVar>(&arg->kind) : nullptr) {
                            variable = generic->name;
                        }
                        if (!variable.empty()) {
                            if (auto parameter =
                                    std::find(td.typeParams.begin(), td.typeParams.end(), variable);
                                parameter != td.typeParams.end()) {
                                slot = static_cast<int>(parameter - td.typeParams.begin());
                            }
                        }
                        ctor.typeParamSlots.push_back(slot);
                        // As the checker resolved it, as a record's field is:
                        // `Action` of a module this one uses means nothing to
                        // an importer by that name.
                        const auto at = ctor.payloadTypes.size();
                        ctor.payloadTypes.push_back(
                            at < resolved.size() && resolved[at]
                                ? withParameterNames(
                                      convertSemanticType(resolved[at], true), td.typeParams)
                                : convertTypeExpr(arg));
                    }
                    adt.constructors.push_back(std::move(ctor));
                    te.constructors.push_back(gt->name.parts.back());
                }
            }
        }
        if (!adt.constructors.empty()) {
            meta.adts.push_back(std::move(adt));
        }
    }
    iface.types.push_back(std::move(te));
}

// `owner` is the module path the record is declared in, or empty for a
// file's top level. It decides the tuple tag: lowering qualifies a record
// declared inside a `module` block and leaves a top-level one bare, and the
// metadata has to agree or nothing can match the runtime value.
void collectFromRecordDef(
    const kex::ast::RecordDef& rd,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const std::string& owner = std::string{},
    const kex::semantic::Analyzer* analysis = nullptr) {
    KexiTypeExport te;
    te.name = rd.name;
    te.module = owner;
    te.genericParams = rd.typeParams;
    iface.types.push_back(std::move(te));

    KexiRecord rec;
    rec.name = rd.name;
    rec.identity = owner.empty() ? rd.name : owner + "." + rd.name;
    // On BEAM a record's tuples are tagged with its identity.
    rec.tagAtom = rec.identity;
    for (const auto& f : rd.fields) {
        KexiRecordField rf;
        rf.name = f.name;
        // As the checker resolved it, else as written (no checked program).
        const auto checked = analysis ? analysis->checker().recordFieldType(rec.identity, f.name)
                                      : kex::semantic::TypePtr{};
        rf.type = checked ? withParameterNames(convertSemanticType(checked, true), rd.typeParams)
                          : convertTypeExpr(f.type);
        rf.defaultSource = defaultSourceOf(f.defaultValue);
        rec.fields.push_back(std::move(rf));
    }
    meta.records.push_back(std::move(rec));
}

// Collect from a ModuleDef body (ModuleItem variants). Standalone `:`
// type annotations inside the body patch the matching FunctionDef's
// Unknown param/return types; pure signatures with no implementation are
// emitted as standalone exports.
void collectFromModuleBody(
    const std::vector<kex::ast::ModuleItem>& body,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis,
    const std::string& modulePath = std::string{}) {
    std::unordered_map<std::string, std::vector<KexiTypePtr>> standaloneSigs;
    // Where each of them is written, entry for entry.
    std::unordered_map<std::string, std::vector<KexiDeclaration>> standaloneAt;
    for (const auto& item : body) {
        if (auto* ann = std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item);
            ann && *ann && (*ann)->type) {
            standaloneSigs[(*ann)->name].push_back(contractType(**ann, analysis));
            standaloneAt[(*ann)->name].push_back(declarationAt((*ann)->location));
        }
    }
    // What the module's own types answer as receivers. A free function of
    // the same name is emitted as `name$free` (lowerProgram), so the module
    // has `Date.tomorrow()` and `date.tomorrow` side by side; exported as
    // plain `name`, a call from another unit reached the receiver instead.
    std::set<std::string> ownTypes;
    kex::collectDeclaredTypeNames(body, ownTypes);
    std::unordered_set<std::string> ownReceiverNames;
    for (const auto& item : body) {
        const auto* make = std::get_if<std::unique_ptr<kex::ast::MakeDef>>(&item);
        if (!make || !*make) {
            continue;
        }
        const auto targets = kex::makeTargetNames((*make)->target);
        if (std::ranges::none_of(targets, [&](const auto& t) { return ownTypes.count(t) > 0; })) {
            continue;
        }
        for (const auto& member : (*make)->body) {
            if (const auto* fn = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&member);
                fn && *fn) {
                ownReceiverNames.insert((*fn)->name);
            } else if (const auto* vb =
                           std::get_if<std::unique_ptr<kex::ast::VisibilityBlock>>(&member);
                       vb && *vb) {
                for (const auto& inner : (*vb)->items) {
                    if (const auto* vf =
                            std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&inner);
                        vf && *vf) {
                        ownReceiverNames.insert((*vf)->name);
                    }
                }
            }
        }
    }

    std::unordered_set<std::string> seenImpls;
    auto addFunction = [&](const kex::ast::FunctionDef& fd, size_t clause) {
        const auto firstExport = iface.exports.size();
        seenImpls.insert(fd.name);
        collectFromFunctionDef(fd, iface, analysis, clause);
        meta.publicExports.push_back(fd.name);
        auto it = standaloneSigs.find(fd.name);
        if (it != standaloneSigs.end()) {
            auto exported = std::move(iface.exports.back());
            iface.exports.pop_back();
            addPatchedExports(iface, exported, it->second, fd, analysis, clause);
        }
        if (!modulePath.empty() && ownReceiverNames.count(fd.name)) {
            for (auto i = firstExport; i < iface.exports.size(); ++i) {
                iface.exports[i].beamFunction = fd.name + "$free";
                iface.exports[i].overloadFunction.clear();
            }
        }
        // A nested companion module's typed operations participate in UFCS
        // when its parent is imported. Keep plain namespace modules
        // qualified-only so they cannot pollute global receiver selection.
        if (modulePath.find('.') != std::string::npos && !fd.clauses.empty() &&
            !fd.clauses[clause].params.empty()) {
            const auto& first = fd.clauses[clause].params.front();
            auto receiver =
                first.type && *first.type ? convertTypeExpr(*first.type) : kexiUnknown();
            if (receiver && receiver->kind == KexiType::Named &&
                receiver->name.find('.') == std::string::npos) {
                if (ownedByModule(receiver->name, modulePath, iface, meta)) {
                    receiver->name = modulePath + "." + receiver->name;
                }
            }
            addReceiverFunction(fd, std::move(receiver), iface, meta, analysis, true, clause);
            // Emitted as `name$free` beside a function of the name: no overload of it here.
            if (ownReceiverNames.count(fd.name)) {
                iface.receiverFunctions.back().overloadFunction.clear();
            }
            if (it != standaloneSigs.end()) {
                auto receiverFunction = std::move(iface.receiverFunctions.back());
                iface.receiverFunctions.pop_back();
                bool added = false;
                for (const auto& sig : it->second) {
                    if (!sig || sig->kind != KexiType::Func ||
                        sig->typeArgs.size() != fd.clauses[clause].params.size()) {
                        continue;
                    }
                    // The signature names the receiver too (`get : String
                    // -> Plug -> Entry`): it types the receiver, which was
                    // left unknown — matching every receiver — when the
                    // definition wrote no type of its own, and the rest
                    // types the parameters after it.
                    auto overload = receiverFunction;
                    if (mentionsUnknown(overload.receiverType) && !sig->typeArgs.empty() &&
                        !mentionsUnknown(sig->typeArgs.front())) {
                        overload.receiverType = std::make_shared<KexiType>(*sig->typeArgs.front());
                        auto& receiver = overload.receiverType;
                        if (receiver->kind == KexiType::Named &&
                            receiver->name.find('.') == std::string::npos &&
                            ownedByModule(receiver->name, modulePath, iface, meta)) {
                            receiver->name = modulePath + "." + receiver->name;
                        }
                    }
                    auto rest = std::make_shared<KexiType>(*sig);
                    if (!rest->typeArgs.empty()) {
                        rest->typeArgs.erase(rest->typeArgs.begin());
                    }
                    patchReceiverFunctionWithSig(overload, rest);
                    iface.receiverFunctions.push_back(std::move(overload));
                    added = true;
                }
                if (!added) {
                    iface.receiverFunctions.push_back(std::move(receiverFunction));
                }
            }
        }
    };

    std::set<std::string> nestedRecords;
    kex::collectNestedRecordPaths(body, nestedRecords, modulePath);
    for (const auto& item : body) {
        std::visit(
            [&](const auto& ptr) {
                if (!ptr) {
                    return;
                }
                using T = std::decay_t<decltype(*ptr)>;
                if constexpr (std::is_same_v<T, kex::ast::FunctionDef>) {
                    for (const auto* declared : kex::ast::signatureClauses(*ptr)) {
                        addFunction(*ptr, static_cast<size_t>(declared - ptr->clauses.data()));
                    }
                } else if constexpr (std::is_same_v<T, kex::ast::MakeDef>) {
                    collectFromMakeDef(*ptr, iface, meta, analysis, modulePath, &nestedRecords);
                } else if constexpr (std::is_same_v<T, kex::ast::TraitDef>) {
                    collectFromTraitDef(*ptr, iface, meta, analysis, modulePath);
                } else if constexpr (std::is_same_v<T, kex::ast::TypeDef>) {
                    collectFromTypeDef(*ptr, iface, meta, modulePath, analysis);
                } else if constexpr (std::is_same_v<T, kex::ast::RecordDef>) {
                    collectFromRecordDef(*ptr, iface, meta, modulePath, analysis);
                }
            },
            item);
    }
    for (const auto& [name, sigs] : standaloneSigs) {
        if (!seenImpls.count(name)) {
            for (size_t i = 0; i < sigs.size(); ++i) {
                iface.exports.push_back(exportFromSig(name, sigs[i]));
                iface.exports.back().declaration = standaloneAt.at(name)[i];
                meta.publicExports.push_back(name);
            }
        }
    }
}

void collectFromTopLevel(
    const kex::ast::Program& program,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis) {
    std::unordered_map<std::string, std::vector<KexiTypePtr>> standaloneSigs;
    // Where each of them is written, entry for entry.
    std::unordered_map<std::string, std::vector<KexiDeclaration>> standaloneAt;
    for (const auto& item : program.items) {
        if (auto* ann = std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item);
            ann && *ann && (*ann)->type) {
            standaloneSigs[(*ann)->name].push_back(contractType(**ann, analysis));
            standaloneAt[(*ann)->name].push_back(declarationAt((*ann)->location));
        }
    }

    std::unordered_set<std::string> seenImpls;
    auto addFunction = [&](const kex::ast::FunctionDef& fd, size_t clause) {
        seenImpls.insert(fd.name);
        collectFromFunctionDef(fd, iface, analysis, clause);
        meta.publicExports.push_back(fd.name);
        auto it = standaloneSigs.find(fd.name);
        if (it != standaloneSigs.end()) {
            auto exported = std::move(iface.exports.back());
            iface.exports.pop_back();
            addPatchedExports(iface, exported, it->second, fd, analysis, clause);
        }
        // A top-level prelude function is also reachable through UFCS, with its
        // first parameter as the receiver. One parameter is enough — that is
        // the no-argument postfix form (`x.inspect`), which was previously
        // excluded by requiring two and so failed with "Undefined function" on
        // BEAM while working in the interpreter.
        if (!fd.clauses.empty() && fd.clauses[clause].params.size() >= 1) {
            KexiTypePtr receiver = kexiUnknown();
            const auto& first = fd.clauses[clause].params[0];
            if (first.type && *first.type) {
                receiver = convertTypeExpr(*first.type);
                if (analysis) {
                    if (const auto* name = std::get_if<kex::ast::TypeName>(&(*first.type)->kind);
                        name && name->parts.size() == 1 &&
                        analysis->traitNeedsDictionary(name->parts.front())) {
                        receiver = kexiConstrained(name->parts.front(), name->parts.front());
                    }
                }
            }
            addReceiverFunction(fd, std::move(receiver), iface, meta, analysis, true, clause);
            // Its UFCS form follows the same complete generic contract its
            // export does (`1.to(Float, radix: 2)` is a `Float?`). The
            // receiver stays as declared: a generic one made another unit's
            // `to/2` ambiguous with it at run time (spec/stdlib/ast.spec).
            auto& receiverFunction = iface.receiverFunctions.back();
            // A first parameter written as a pattern (`referenceText(NamedType(n,
            // args))`) names no type: a declaration of the clause's arity does,
            // its first type the receiver.
            if (!(first.type && *first.type) && it != standaloneSigs.end()) {
                const auto arity = fd.clauses[clause].params.size();
                for (const auto& sig : it->second) {
                    if (sig && sig->kind == KexiType::Func && sig->typeArgs.size() == arity &&
                        !mentionsUnknown(sig)) {
                        receiverFunction.receiverType = sig->typeArgs.front();
                        receiverFunction.paramTypes.assign(
                            sig->typeArgs.begin() + 1, sig->typeArgs.end());
                        receiverFunction.returnType = sig->result;
                        break;
                    }
                }
            }
            if (it != standaloneSigs.end()) {
                for (const auto& sig : it->second) {
                    if (sig && sig->kind == KexiType::Func &&
                        sig->typeArgs.size() == receiverFunction.paramTypes.size() + 1 &&
                        mentionsGeneric(sig) && !mentionsUnknown(sig)) {
                        receiverFunction.paramTypes.assign(
                            sig->typeArgs.begin() + 1, sig->typeArgs.end());
                        receiverFunction.returnType = sig->result;
                        break;
                    }
                }
            }
        }
    };

    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& ptr) {
                using T = std::decay_t<decltype(*ptr)>;
                if constexpr (std::is_same_v<T, kex::ast::FunctionDef>) {
                    for (const auto* declared : kex::ast::signatureClauses(*ptr)) {
                        addFunction(*ptr, static_cast<size_t>(declared - ptr->clauses.data()));
                    }
                } else if constexpr (std::is_same_v<T, kex::ast::MakeDef>) {
                    collectFromMakeDef(*ptr, iface, meta, analysis);
                } else if constexpr (std::is_same_v<T, kex::ast::TraitDef>) {
                    collectFromTraitDef(*ptr, iface, meta, analysis);
                } else if constexpr (std::is_same_v<T, kex::ast::TypeDef>) {
                    collectFromTypeDef(*ptr, iface, meta, {}, analysis);
                } else if constexpr (std::is_same_v<T, kex::ast::RecordDef>) {
                    collectFromRecordDef(*ptr, iface, meta, {}, analysis);
                }
            },
            item);
    }
    // Top-level pure signatures describe functions implemented elsewhere
    // (interpreter builtins like `assert`, `describe`, `it`, `die`).
    // Surface them so type checking against the public contract works
    // without the stdlib signature table. Multiple overloads for the same
    // name (e.g. `assert : Bool -> Bool` / `assert : Bool -> String -> Bool`)
    // each produce a separate export.
    for (const auto& [name, sigs] : standaloneSigs) {
        if (!seenImpls.count(name)) {
            for (size_t i = 0; i < sigs.size(); ++i) {
                iface.exports.push_back(exportFromSig(name, sigs[i]));
                iface.exports.back().declaration = standaloneAt.at(name)[i];
                meta.publicExports.push_back(name);
            }
        }
    }
}

void collectFlattenedModuleBody(
    const kex::ast::Program& program,
    const std::vector<kex::ast::ModuleItem>& body,
    const std::string& modulePath,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis) {
    std::string emittedPrefix;
    for (char c : modulePath) {
        emittedPrefix += c == '.' ? "__" : std::string(1, c);
    }

    std::unordered_map<std::string, std::vector<KexiTypePtr>> standaloneSigs;
    // Where each of them is written, entry for entry.
    std::unordered_map<std::string, std::vector<KexiDeclaration>> standaloneAt;
    for (const auto& item : body) {
        if (auto* ann = std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item);
            ann && *ann && (*ann)->type) {
            standaloneSigs[(*ann)->name].push_back(contractType(**ann, analysis));
            standaloneAt[(*ann)->name].push_back(declarationAt((*ann)->location));
        }
    }

    std::unordered_set<std::string> seenImpls;
    std::set<std::string> nestedRecords;
    kex::collectNestedRecordPaths(body, nestedRecords, modulePath);
    for (const auto& item : body) {
        std::visit(
            [&](const auto& ptr) {
                if (!ptr) {
                    return;
                }
                using T = std::decay_t<decltype(*ptr)>;
                if constexpr (std::is_same_v<T, kex::ast::FunctionDef>) {
                    seenImpls.insert(ptr->name);
                    for (const auto* declared : kex::ast::signatureClauses(*ptr)) {
                        const auto clause = static_cast<size_t>(declared - ptr->clauses.data());
                        collectFromFunctionDef(*ptr, iface, analysis, clause);
                        auto& exp = iface.exports.back();
                        exp.name = modulePath + "." + ptr->name;
                        exp.beamFunction = emittedPrefix + "__" + ptr->name;
                        if (const auto suffix = inseparableOverloadSuffix(*ptr, clause, analysis);
                            !suffix.empty()) {
                            exp.overloadFunction = exp.beamFunction + suffix;
                        }
                        meta.publicExports.push_back(exp.name);
                        auto it = standaloneSigs.find(ptr->name);
                        if (it != standaloneSigs.end()) {
                            for (const auto& sig : it->second) {
                                patchExportWithSig(
                                    exp, sig, hasInlineTraitParam(*ptr, analysis, clause));
                            }
                        }
                        applyInlineTraitConstraints(exp, *ptr, analysis, clause);
                    }
                } else if constexpr (std::is_same_v<T, kex::ast::MakeDef>) {
                    collectFromMakeDef(*ptr, iface, meta, analysis, modulePath, &nestedRecords);
                } else if constexpr (std::is_same_v<T, kex::ast::TraitDef>) {
                    collectFromTraitDef(*ptr, iface, meta, analysis, modulePath);
                } else if constexpr (std::is_same_v<T, kex::ast::TypeDef>) {
                    collectFromTypeDef(*ptr, iface, meta, modulePath, analysis);
                } else if constexpr (std::is_same_v<T, kex::ast::RecordDef>) {
                    collectFromRecordDef(*ptr, iface, meta, modulePath, analysis);
                } else if constexpr (std::is_same_v<T, kex::ast::ModuleDef>) {
                    // A nested module's signatures name its own types by its own
                    // path: `TCP.Endpoint.parse` answers `Net.Socket.TCP.Endpoint`,
                    // which a bare `Endpoint` (UDP declares one too) could not say.
                    const auto marks = marksOf(iface, meta);
                    collectFlattenedModuleBody(
                        program, ptr->body, ptr->name, iface, meta, analysis);
                    qualifyFrom(iface, meta, marks, moduleTypeQualifier(program, ptr->name, {}));
                }
            },
            item);
    }
    // Pure signatures at module scope (e.g. Math constant decls).
    for (const auto& [name, sigs] : standaloneSigs) {
        if (!seenImpls.count(name)) {
            for (size_t i = 0; i < sigs.size(); ++i) {
                auto exp = exportFromSig(name, sigs[i]);
                exp.declaration = standaloneAt.at(name)[i];
                exp.name = modulePath + "." + name;
                exp.beamFunction = emittedPrefix + "__" + name;
                iface.exports.push_back(std::move(exp));
                meta.publicExports.push_back(modulePath + "." + name);
            }
        }
    }
}

void collectFlattenedProgram(
    const kex::ast::Program& program,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis,
    const std::set<std::string>& optInModules) {
    collectFromTopLevel(program, iface, meta, analysis);
    // Each module's signatures name its types as it reads them, flattened
    // or not: `Regex.matches` returns `Regex.Match?`, never a bare `Match?`.
    for (const auto& item : program.items) {
        if (auto* module = std::get_if<std::unique_ptr<kex::ast::ModuleDef>>(&item);
            module && *module) {
            const auto marks = marksOf(iface, meta);
            const auto firstReceiverFunction = iface.receiverFunctions.size();
            collectFlattenedModuleBody(
                program, (*module)->body, (*module)->name, iface, meta, analysis);
            qualifyFrom(iface, meta, marks, moduleTypeQualifier(program, (*module)->name, {}));
            // An opt-in module's functions are its own, not the prelude's.
            if (optInModules.contains((*module)->name)) {
                for (auto i = firstReceiverFunction; i < iface.receiverFunctions.size(); ++i) {
                    iface.receiverFunctions[i].declaringModule = (*module)->name;
                }
            }
        }
    }
}

auto findAndCollectModuleBody(
    const std::vector<kex::ast::ModuleItem>& body,
    const std::string& moduleName,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis) -> bool {
    // Every part: a module can be declared more than once (`capability
    // Metro.Storage` beside `module Metro.Storage`, or `module Float` in two
    // files), and stopping at the first left the rest out of its interface.
    bool found = false;
    for (const auto& item : body) {
        if (auto* module = std::get_if<std::unique_ptr<kex::ast::ModuleDef>>(&item);
            module && *module) {
            if ((*module)->name == moduleName) {
                collectFromModuleBody((*module)->body, iface, meta, analysis, moduleName);
                found = true;
            } else if (findAndCollectModuleBody(
                           (*module)->body, moduleName, iface, meta, analysis)) {
                found = true;
            }
        }
    }
    return found;
}

// Find a top-level or nested ModuleDef by its qualified source name.
auto findAndCollectModule(
    const kex::ast::Program& program,
    const std::string& moduleName,
    KexiTypeInterface& iface,
    KexiStructuralMetadata& meta,
    const kex::semantic::Analyzer* analysis) -> bool {
    bool found = false;
    for (const auto& item : program.items) {
        if (auto* module = std::get_if<std::unique_ptr<kex::ast::ModuleDef>>(&item);
            module && *module) {
            if ((*module)->name == moduleName) {
                collectFromModuleBody((*module)->body, iface, meta, analysis, moduleName);
                found = true;
            } else if (findAndCollectModuleBody(
                           (*module)->body, moduleName, iface, meta, analysis)) {
                found = true;
            }
        }
    }
    return found;
}

} // namespace

auto emittedImplementationOf(
    const KexiReceiverFunction& receiverFunction,
    const std::function<bool(const std::string& function, int arity)>& emitted) -> std::string {
    if (receiverFunction.moduleFunction || receiverFunction.typeOnly) {
        return {};
    }
    // The head the emitter names it by: the `make` target as written.
    const auto receiver = makeTargetName(receiverFunction.receiverType);
    if (receiver.empty()) {
        return {};
    }
    const auto shortReceiver = receiver.substr(receiver.rfind('.') + 1);
    for (const auto& owner : {receiver, shortReceiver}) {
        if (emitted(receiverFunction.name + "/" + owner, receiverFunction.beamArity)) {
            return receiverFunction.name + "/" + owner;
        }
    }
    return {};
}

auto recordImplementations(
    KexiChunk& chunk, const std::function<bool(const std::string& function, int arity)>& routed)
    -> void {
    // Every `make` target of the module, as the emitter names its copies.
    std::set<std::string> owners;
    for (const auto& receiverFunction : chunk.typeInterface.receiverFunctions) {
        if (receiverFunction.moduleFunction || receiverFunction.typeOnly) {
            continue;
        }
        if (const auto receiver = makeTargetName(receiverFunction.receiverType);
            !receiver.empty()) {
            owners.insert(receiver);
            owners.insert(receiver.substr(receiver.rfind('.') + 1));
        }
    }
    for (auto& receiverFunction : chunk.typeInterface.receiverFunctions) {
        receiverFunction.implementation = emittedImplementationOf(receiverFunction, routed);
        // A trait's default (collectFromTraitDef's receiver `_`): the copies
        // its implementors got, where the dispatcher sends their values.
        receiverFunction.defaultImplementations.clear();
        const auto* receiver = receiverFunction.receiverType.get();
        if (receiverFunction.typeOnly || !receiver || receiver->kind != KexiType::Constrained ||
            receiver->name != kex::names::kWildcard) {
            continue;
        }
        for (const auto& owner : owners) {
            const auto copy = receiverFunction.name + "/" + owner;
            if (routed(copy, receiverFunction.beamArity)) {
                receiverFunction.defaultImplementations.push_back(copy);
            }
        }
    }
}

auto coreExports(const std::string& coreSource)
    -> std::function<bool(const std::string& function, int arity)> {
    // The whole module: a function it names as `'f'/N` is one it defines, or
    // erlc would refuse the module. (Its export list alone cannot be cut out
    // reliably: an operator such as `'[]'` holds a bracket.)
    return [&coreSource](const std::string& function, int arity) {
        return coreSource.find("'" + function + "'/" + std::to_string(arity)) != std::string::npos;
    };
}

auto collectMetadata(const kex::ast::Program& program, const CollectOptions& opts) -> KexiChunk {
    KexiChunk chunk;
    chunk.version = KEXI_SCHEMA_VERSION;
    chunk.metadata.unitId =
        !opts.unitId.empty()
            ? opts.unitId
            : (opts.role == KexiModuleRole::Companion ? opts.entryBackPointer : opts.moduleAtom);
    chunk.metadata.sourceModule = opts.moduleName;
    chunk.metadata.moduleAtom = opts.moduleAtom;
    chunk.metadata.role = opts.role;
    chunk.metadata.entryBackPointer = opts.entryBackPointer;

    TraitExportScope traitScope;
    kex::forEachTraitDef(
        program.items, [&](const ast::TraitDef& trait, const std::string& modulePath) {
            traitScope.identities.insert(kex::traitIdentity(modulePath, trait.name));
            traitScope.defs[kex::traitIdentity(modulePath, trait.name)] = &trait;
        });
    kex::collectScopeUsings(program.items, traitScope.usings);
    tTraitExportScope = &traitScope;
    struct ResetScope {
        ~ResetScope() {
            tTraitExportScope = nullptr;
        }
    } resetScope;

    // Whether this module was declared `capability`. A consumer reads its
    // stdlib interfaces from this chunk rather than from source, so the flag
    // has to travel with it or a stdlib capability cannot be replaced by any
    // importer (kexhq/kex#143).
    if (!opts.moduleName.empty()) {
        std::function<bool(const ast::ModuleDef&, const std::string&)> visit =
            [&](const ast::ModuleDef& mod, const std::string& parent) -> bool {
            const auto path = ast::nestedModulePath(parent, mod.name);
            if (path == opts.moduleName) {
                chunk.metadata.isCapability = mod.isCapability;
                return true;
            }
            for (const auto& item : mod.body) {
                if (const auto* nested = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                    if (*nested && visit(**nested, path)) {
                        return true;
                    }
                }
            }
            return false;
        };
        for (const auto& item : program.items) {
            if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod && visit(**mod, "")) {
                    break;
                }
            }
        }
        // Every part declared `capability` names its members.
        std::function<void(const ast::ModuleDef&, const std::string&)> members =
            [&](const ast::ModuleDef& mod, const std::string& parent) {
                const auto path = ast::nestedModulePath(parent, mod.name);
                if (path == opts.moduleName && mod.isCapability) {
                    for (const auto& item : mod.body) {
                        if (const auto* function =
                                std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
                            function && *function &&
                            std::find(
                                chunk.metadata.capabilityMembers.begin(),
                                chunk.metadata.capabilityMembers.end(),
                                (*function)->name) == chunk.metadata.capabilityMembers.end()) {
                            chunk.metadata.capabilityMembers.push_back((*function)->name);
                        }
                    }
                }
                for (const auto& item : mod.body) {
                    if (const auto* nested = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                        if (*nested) {
                            members(**nested, path);
                        }
                    }
                }
            };
        if (opts.unitCompiledApart) {
            for (const auto& item : program.items) {
                if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                    if (*mod) {
                        members(**mod, "");
                    }
                }
            }
        }
    }

    if (!opts.noCheck) {
        if (opts.flattenModules) {
            collectFlattenedProgram(
                program, chunk.typeInterface, chunk.metadata, opts.analysis, opts.optInModules);
        } else if (!opts.collectTopLevel && !opts.moduleName.empty()) {
            findAndCollectModule(
                program, opts.moduleName, chunk.typeInterface, chunk.metadata, opts.analysis);
            // A `make` block written outside the module for one of its types
            // (`make Type.Field` after `module Type`) is the module's too.
            if (opts.unitCompiledApart) {
                for (const auto& item : program.items) {
                    if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&item);
                        make && *make &&
                        makeTargetName(convertTypeExpr((*make)->target))
                                .rfind(opts.moduleName + ".", 0) == 0) {
                        collectFromMakeDef(
                            **make, chunk.typeInterface, chunk.metadata, opts.analysis);
                    }
                }
            }
        } else {
            collectFromTopLevel(program, chunk.typeInterface, chunk.metadata, opts.analysis);
        }
    } else {
        // --no-check: structural metadata only, type interface stays empty.
        for (const auto& item : program.items) {
            std::visit(
                [&](const auto& ptr) {
                    using T = std::decay_t<decltype(*ptr)>;
                    if constexpr (std::is_same_v<T, kex::ast::TypeDef>) {
                        KexiStructuralMetadata dummy;
                        KexiTypeInterface dummyIface;
                        collectFromTypeDef(*ptr, dummyIface, chunk.metadata);
                    } else if constexpr (std::is_same_v<T, kex::ast::RecordDef>) {
                        KexiStructuralMetadata dummy;
                        KexiTypeInterface dummyIface;
                        collectFromRecordDef(*ptr, dummyIface, chunk.metadata);
                    }
                },
                item);
        }
    }

    // An alias whose body is computed (`type Handler = Type.of(handlerType)`)
    // has no body written to carry: the check resolved it, and its importers
    // read it as that. Without it they saw an opaque `Handler` no handler
    // matched, or a stale copy spelled with bare names.
    if (opts.analysis) {
        for (auto& type : chunk.typeInterface.types) {
            if (type.backingType || type.isDistinct || !type.constructors.empty()) {
                continue;
            }
            const auto identity = type.module.empty() ? type.name : type.module + "." + type.name;
            if (const auto alias = opts.analysis->checker().declaredTypeAlias(identity)) {
                type.backingType = convertSemanticType(alias, true);
            }
        }
    }
    chunk.interfaceHash = computeInterfaceHash(chunk);
    return chunk;
}

auto qualifyTypeNames(
    KexiChunk& chunk, const std::function<std::string(const std::string&)>& qualify) -> void {
    qualifyFrom(chunk.typeInterface, chunk.metadata, {}, qualify);
}

auto qualifyModuleTypeNames(
    KexiChunk& chunk,
    const ast::Program& program,
    const std::string& modulePath,
    std::set<std::string> knownTypes) -> void {
    qualifyTypeNames(chunk, moduleTypeQualifier(program, modulePath, std::move(knownTypes)));
}

} // namespace kex::beam
