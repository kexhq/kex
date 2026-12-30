#include "make_owners.hxx"

#include "../common/type_def_utils.hxx"
#include "../common/well_known.hxx"

#include <algorithm>
#include <utility>
#include <variant>

namespace kex::semantic {

auto makeOwnerNames(
    const ast::TypeExprPtr& written,
    const TypePtr& target,
    const std::function<std::string(const TypePtr&)>& typeValueOwner) -> std::vector<std::string> {
    auto names = kex::makeTargetNames(written);
    std::vector<TypePtr> members;
    const auto flatten = [&](const auto& self, const TypePtr& type) -> void {
        if (const auto* un = type ? std::get_if<UnionType>(&type->kind) : nullptr) {
            for (const auto& member : un->members) {
                self(self, member);
            }
        } else {
            members.push_back(type);
        }
    };
    flatten(flatten, target);
    // The owner's name of `type`; one that has none keeps `spelled`.
    const auto ownerOf = [&](const TypePtr& type, std::string spelled) -> std::string {
        if (!type) {
            return spelled;
        }
        if (const auto* named = std::get_if<NamedType>(&type->kind)) {
            const auto owner = typeValueOwner(type);
            return owner.empty() ? named->name : owner;
        }
        if (std::holds_alternative<PrimitiveType>(type->kind)) {
            return typeToString(type);
        }
        if (std::holds_alternative<ListType>(type->kind)) {
            return kex::names::kListType;
        }
        if (std::holds_alternative<MapType>(type->kind)) {
            return kex::names::kMapType;
        }
        return std::holds_alternative<TupleType>(type->kind) ? std::string{} : spelled;
    };
    if (members.size() == names.size()) {
        for (std::size_t i = 0; i < names.size(); ++i) {
            names[i] = ownerOf(members[i], names[i]);
        }
    } else if (members.size() > names.size() && !names.empty()) {
        // One of the names stands for a union (`type Place = String | Local`).
        const auto written = std::exchange(names, {});
        for (const auto& member : members) {
            const auto owner = ownerOf(member, written.front());
            if (std::ranges::find(names, owner) == names.end()) {
                names.push_back(owner);
            }
        }
    }
    return names;
}

} // namespace kex::semantic
