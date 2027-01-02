#pragma once

#include "imported_interfaces.hxx"
#include "traits.hxx"
#include <string>

namespace kex::semantic {

// What an implementation of a capability that another unit declares has to
// define, from that unit's interface.
auto importedCapabilityTrait(const std::string& name, const ImportedModuleInterface& interface)
    -> TraitDef;

} // namespace kex::semantic
