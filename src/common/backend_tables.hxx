#pragma once
// The BEAM backend's intrinsic table (#856), read from the runtime it runs
// on: the exports of every `kex_intrinsic_*` module, and which of them
// export a probe (`kex_probe/1`).

#include "../semantic/backend_table.hxx"

#include <string>

namespace kex {

// The table read from the `kex_intrinsic_*.beam` files in `runtimeDir`;
// empty-handed (null) when that holds none. Cached per directory.
auto beamBackendTable(const std::string& runtimeDir) -> const semantic::BackendTable*;

// The same, from the runtime the compiler finds (prebuiltRuntimeBeamDir).
auto beamBackendTable() -> const semantic::BackendTable*;

} // namespace kex
