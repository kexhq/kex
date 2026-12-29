#include "resolve_core.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <string_view>
#include <variant>

namespace kex::semantic::resolve_core {

auto resolveModulePathIn(
    const std::string& currentModule,
    const std::string& requested,
    const std::function<bool(const std::string&)>& exists) -> std::string {
    if (exists(requested)) {
        return requested;
    }
    for (auto context = currentModule; !context.empty();) {
        const auto relative = context + "." + requested;
        if (exists(relative)) {
            return relative;
        }
        const auto dot = context.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        context.resize(dot);
    }
    return requested;
}

auto mergeImportOrigin(
    std::vector<ImportScope>& scopes, const std::string& name, ImportOrigin origin)
    -> MergeOutcome {
    if (scopes.empty()) {
        scopes.emplace_back();
    }
    ImportOrigin* previous = nullptr;
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        if (auto found = it->find(name); found != it->end()) {
            previous = &found->second;
            break;
        }
    }
    if (previous && previous->module != origin.module) {
        // Only two BARE names can collide. Either side being a receiver
        // function settles it: the bare name belongs to whichever import
        // actually claims it, and a second receiver function changes
        // nothing (kexhq/kex#272).
        if (origin.receiverFunction) {
            // Leave the standing origin alone — a bare-name owner keeps
            // the name, and another function has nothing to claim.
        } else if (previous->receiverFunction) {
            *previous = {origin.module, origin.explicitImport, false};
        } else if (origin.explicitImport && !previous->explicitImport) {
            *previous = {origin.module, true, false};
        } else if (!origin.explicitImport && previous->explicitImport) {
            // The standing explicit import keeps the name; this one
            // binds nothing locally.
            return {.proceed = false};
        } else {
            return {
                .proceed = false,
                .ambiguity = "ambiguous name `" + name + "`, imported from both `" +
                             previous->module + "` and `" + origin.module + "`",
                .ambiguousWith = previous->module};
        }
    } else if (!previous) {
        scopes.back()[name] = std::move(origin);
    }
    return {};
}

auto usingImportsNames(
    const std::optional<std::string>& alias, const std::vector<std::string>& only) -> bool {
    return !alias || !only.empty();
}

auto usingSelectsName(
    const std::string& name,
    const std::vector<std::string>& only,
    const std::vector<std::string>& except) -> bool {
    if (!only.empty() && std::find(only.begin(), only.end(), name) == only.end()) {
        return false;
    }
    return std::find(except.begin(), except.end(), name) == except.end();
}

namespace {

auto lastSegment(const std::string& dotted) -> std::string_view {
    const auto dot = dotted.rfind('.');
    if (dot == std::string::npos) {
        return std::string_view(dotted);
    }
    return std::string_view(dotted).substr(dot + 1);
}

// Whether a nominal head names a declared record/ADT/distinct type. Bare
// heads match by last segment (a bare head provably emitted bare, so the
// spelling is self-proving); qualified heads
// match records exactly only (a qualified alias/opaque/ADT head may
// have emitted bare — `ownedByModule` qualifies what `makeTargetNames`
// leaves alone — while records qualify on both sides).
auto nominalHeadDeclared(const std::string& head, const ImportedInterfaces& ifaces) -> bool {
    const bool qualified = head.find('.') != std::string::npos;
    if (qualified) {
        return ifaces.recordFields.count(head) > 0;
    }
    const auto seg = lastSegment(head);
    for (const auto& [key, _] : ifaces.recordFields) {
        if (lastSegment(key) == seg) {
            return true;
        }
    }
    for (const auto& adt : ifaces.adts) {
        if (lastSegment(adt.name) == seg) {
            return true;
        }
    }
    for (const auto& [key, _] : ifaces.distinctTypes) {
        if (lastSegment(key) == seg) {
            return true;
        }
    }
    // An opaque type (`type Range<A>`): a declared name that is no alias.
    // Its values are whatever its own functions make; the recorded route
    // (implementationHead) says the dispatcher sends them to its own.
    for (const auto& name : ifaces.typeNames) {
        if (lastSegment(name) == seg && !ifaces.typeAliases.count(name) &&
            !ifaces.typeAliases.count(std::string(seg))) {
            return true;
        }
    }
    return false;
}

} // namespace

auto writtenTargetHead(const TypePtr& type) -> std::optional<TargetHead> {
    if (!type) {
        return std::nullopt;
    }
    return std::visit(
        [](const auto& node) -> std::optional<TargetHead> {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, PrimitiveType>) {
                switch (node.kind) {
                    case PrimitiveType::Integer: return TargetHead{"Integer"};
                    case PrimitiveType::Char: return TargetHead{"Char"};
                    case PrimitiveType::String: return TargetHead{"String"};
                    case PrimitiveType::Bool: return TargetHead{"Bool"};
                    case PrimitiveType::Atom:
                        if (!node.literal.empty()) {
                            return std::nullopt;
                        }
                        return TargetHead{"Atom"};
                    case PrimitiveType::Void: return std::nullopt;
                }
                return std::nullopt;
            } else if constexpr (std::is_same_v<T, SizedIntType>) {
                return std::nullopt;
            } else if constexpr (std::is_same_v<T, SizedFloatType>) {
                // Every float is a `Float`, whatever width it was written
                // with: `make Float` functions are `name/Float`.
                return TargetHead{kex::names::kFloatType};
            } else if constexpr (std::is_same_v<T, NamedType>) {
                if (node.name.empty() || node.name == kex::names::kBlockType) {
                    return std::nullopt;
                }
                // `make Optional<X>` functions are `name/Optional`; Optional is
                // built in, so no declaration need be found for it.
                if (node.name == kex::names::kOptionalType) {
                    return TargetHead{kex::names::kOptionalType};
                }
                return TargetHead{node.name, true};
            } else if constexpr (std::is_same_v<T, ConstrainedType>) {
                // The numeric traits a `make` block can be written on:
                // `make Number` functions are `name/Number`, `make Float`
                // ones `name/Float`.
                if (node.traitName == kex::names::kNumberTrait ||
                    node.traitName == kex::names::kFloatType) {
                    return TargetHead{node.traitName};
                }
                return std::nullopt;
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                return TargetHead{kex::names::kOptionalType};
            } else if constexpr (std::is_same_v<T, ListType>) {
                return TargetHead{"List"};
            } else if constexpr (std::is_same_v<T, MapType>) {
                return TargetHead{"Map"};
            } else {
                return std::nullopt;
            }
        },
        type->kind);
}

auto receiverCoversHead(
    const TypePtr& receiver, const std::string& head, const ImportedInterfaces& ifaces) -> bool {
    if (!receiver || head.empty()) {
        return false;
    }
    return std::visit(
        [&](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, PrimitiveType>) {
                switch (node.kind) {
                    case PrimitiveType::Integer:
                        return head == kex::names::kIntegerType || head == kex::names::kNumberTrait;
                    case PrimitiveType::Char: return head == kex::names::kCharType;
                    case PrimitiveType::String: return head == kex::names::kStringType;
                    case PrimitiveType::Bool: return head == kex::names::kBoolType;
                    case PrimitiveType::Atom: return head == kex::names::kAtomType;
                    case PrimitiveType::Void: return false;
                }
                return false;
            } else if constexpr (std::is_same_v<T, SizedIntType>) {
                return head == kex::names::kIntegerType || head == kex::names::kNumberTrait;
            } else if constexpr (std::is_same_v<T, SizedFloatType>) {
                return head == kex::names::kFloatType || head == kex::names::kNumberTrait;
            } else if constexpr (std::is_same_v<T, NamedType>) {
                return node.name == head || lastSegment(node.name) == lastSegment(head);
            } else if constexpr (std::is_same_v<T, ListType>) {
                return head == kex::names::kListType;
            } else if constexpr (std::is_same_v<T, MapType>) {
                return head == kex::names::kMapType;
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                return head == kex::names::kOptionalType;
            } else if constexpr (std::is_same_v<T, RecordType>) {
                return nominalHeadDeclared(head, ifaces);
            } else {
                return false;
            }
        },
        receiver->kind);
}

// A trait's default as the winner (Comparable's `max`), which names no
// receiver type of its own: the one of its per-type copies the receiver is
// of, when the dispatcher sends that type's values there
// (ImportedFunction::defaultHeads). Comparable's `max` on an Integer is
// `max/Number`, Number having no narrower copy.
auto defaultCopyHead(
    const ImportedFunction& winner, const TypePtr& receiver, const ImportedInterfaces& ifaces)
    -> std::optional<std::string> {
    std::optional<std::string> found;
    for (const auto& head : winner.defaultHeads) {
        if (!receiverCoversHead(receiver, head, ifaces)) {
            continue;
        }
        if (found) {
            return std::nullopt; // two copies could take it: the dispatcher decides
        }
        found = head;
    }
    return found;
}

auto staticReceiverHead(
    const ImportedFunction& winner,
    const TypePtr& receiverType,
    const ImportedInterfaces& ifaces,
    AliasExpander expandAlias) -> std::optional<std::string> {
    // (0): a pure make-block winner with a receiver. Module
    // functions (`isReceiverFunction == false`) keep the bare name —
    // their `name/T` belongs to a same-headed make block, if one
    // exists at all — and remote slots lower to a server call, not
    // to this function. Foul winners keep the dispatcher: `callE`
    // appends the capability context by consulting a registry keyed
    // on the BARE name, so a mangled foul call would go out one
    // argument short of its definition.
    if (!winner.isReceiverFunction || winner.remoteSlot || winner.signature.isFoul ||
        winner.signature.params.empty()) {
        return std::nullopt;
    }
    // The call receiver, aliases expanded; gradual receivers stay
    // dynamic (0b).
    const TypePtr expanded = expandAlias ? expandAlias(receiverType) : receiverType;
    // Clause (0b): a gradual (partially unknown) receiver may carry a value of
    // another type — static dispatch would lie where the dispatcher adapts.
    // A missing type is as unknown as `?`.
    if (mentionsUnknown(expanded, NullType::Unknown)) {
        return std::nullopt;
    }
    // (1): a provable emitted head for the winner's written receiver.
    const auto winnerHead = writtenTargetHead(winner.signature.params[0]);
    if (!winnerHead) {
        return defaultCopyHead(winner, expanded, ifaces);
    }
    // (1b): a nominal head names a declared record/ADT/distinct type
    // (aliases and opaques keep the dispatcher).
    if (winnerHead->nominal && !nominalHeadDeclared(winnerHead->spelling, ifaces)) {
        return std::nullopt;
    }

    const auto& head = winnerHead->spelling;
    // The call's receiver is of the winner's head: every value it can hold
    // is one of that type.
    if (!receiverCoversHead(expanded, head, ifaces)) {
        return std::nullopt;
    }
    // A value of that type reaches `name/Head` through the dispatcher, as its
    // module recorded when it emitted it (KexiReceiverFunction::implementation: the
    // routes lowering laid out, nothing merged in ahead). That one fact
    // replaces the routing clauses (5), (12), (13b), (DS) and the `''` and
    // module-function vetoes, which re-derived it from the overloads.
    if (winner.implementationHead != head) {
        return std::nullopt;
    }
    return head;
}

} // namespace kex::semantic::resolve_core
