#include "backend_table.hxx"

#include "../common/well_known.hxx"
#include "module_info.hxx"

#include <algorithm>
#include <cctype>

namespace kex::semantic {

namespace {

auto lowered(std::string text) -> std::string {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

} // namespace

auto judgeIntrinsic(const BackendTable& table, std::string_view entry) -> Judgement {
    std::string reached;
    if (!reachedUnder(entry, table.backend, reached)) {
        return {};
    }
    const auto slash = reached.rfind('/');
    const auto name = slash == std::string::npos ? reached : reached.substr(0, slash);
    const int arity = slash == std::string::npos ? -1 : std::stoi(reached.substr(slash + 1));
    Judgement verdict;
    verdict.cause = name;
    if (name == names::kForeignRoot || name.starts_with(names::kForeignRoot + ".")) {
        if (table.interop) {
            return {};
        }
        verdict.availability = Availability::Unsupported;
        verdict.reason = (name == names::kForeignRoot ? std::string("BEAM interop")
                                                      : name + " is BEAM interop") +
                         ", which " + table.spokenName + " cannot call";
        return verdict;
    }
    const auto dot = name.rfind('.');
    if (dot == std::string::npos) {
        return {};
    }
    const auto category = name.substr(0, dot);
    const auto function = name.substr(dot + 1);
    const auto key = table.caseInsensitiveCategories ? lowered(category) + "." + function : name;
    const auto found = table.intrinsics.find(key);
    if (found == table.intrinsics.end() ||
        (arity >= 0 && !found->second.empty() && !found->second.contains(arity))) {
        verdict.availability = Availability::Unsupported;
        verdict.reason = table.spokenName + " has no intrinsic " + name;
        return verdict;
    }
    if (const auto why = table.unavailable.find(key); why != table.unavailable.end()) {
        verdict.availability = Availability::Unsupported;
        verdict.reason = why->second;
        return verdict;
    }
    if (table.probedCategories.contains(
            table.caseInsensitiveCategories ? lowered(category) : category)) {
        verdict.availability = Availability::Probed;
        verdict.probes.emplace_back(category, function);
        return verdict;
    }
    return {};
}

auto combine(Judgement into, const Judgement& other) -> Judgement {
    if (into.availability == Availability::Unsupported) {
        return into;
    }
    if (other.availability == Availability::Unsupported) {
        return other;
    }
    if (other.availability == Availability::Probed) {
        into.availability = Availability::Probed;
        for (const auto& probe : other.probes) {
            if (std::find(into.probes.begin(), into.probes.end(), probe) == into.probes.end()) {
                into.probes.push_back(probe);
            }
        }
    }
    return into;
}

auto judgeReached(const BackendTable& table, const std::vector<std::string>& reached) -> Judgement {
    Judgement verdict;
    for (const auto& entry : reached) {
        verdict = combine(std::move(verdict), judgeIntrinsic(table, entry));
        if (verdict.availability == Availability::Unsupported) {
            break;
        }
    }
    return verdict;
}

} // namespace kex::semantic
