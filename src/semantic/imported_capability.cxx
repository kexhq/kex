#include "imported_capability.hxx"
#include <algorithm>

namespace kex::semantic {

auto importedCapabilityTrait(const std::string& name, const ImportedModuleInterface& interface)
    -> TraitDef {
    TraitDef td;
    td.name = name;
    // Every foul overload: `take(text: String)` and `take(count:
    // Integer)` are each required, and each implementation is held
    // to its own (kexhq/kex#623).
    // Only the capability's own: a function of a module beside it
    // (`module Vault` next to `capability Vault`) is not in its
    // interface (kexhq/kex#1706).
    const auto& own = interface.capabilityMembers;
    for (const auto& [member, overloads] : interface.exports) {
        if (!own.empty() && std::find(own.begin(), own.end(), member) == own.end()) {
            continue;
        }
        for (const auto& overload : overloads) {
            // Foul members only — see registerCapabilityTraits.
            if (!overload.signature.isFoul) {
                continue;
            }
            Signature sig = overload.signature;
            sig.name = member;
            td.requiredFunctions.push_back(std::move(sig));
        }
    }
    // `exports` is a hash map, so the loop above yields its members in
    // an order that differs between standard-library implementations.
    // A trait's required functions are its DICTIONARY LAYOUT — slot i
    // means one function to whoever builds the dictionary and another to
    // whoever indexes it — so an unsorted list makes the emitted code
    // depend on the host's hash order. It built and passed on macOS
    // and died `badarg` on Linux, on both glibc and musl
    // (kexhq/kex#143).
    std::stable_sort(
        td.requiredFunctions.begin(), td.requiredFunctions.end(),
        [](const Signature& a, const Signature& b) {
            if (a.name != b.name) {
                return a.name < b.name;
            }
            return a.params.size() < b.params.size();
        });
    return td;
}

} // namespace kex::semantic
