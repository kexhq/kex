#pragma once

// Where the prebuilt runtime lives, and the prelude's interfaces read from it.

#include "../semantic/imported_interfaces.hxx"

#include <stdexcept>
#include <string>
#include <string_view>

namespace kex {

// A prebuilt standard library older than its sources: a stale build or
// install, which rebuilding fixes, not a fault of the compiler (kexhq/kex#751).
class StaleStandardLibrary : public std::runtime_error {
public:
    StaleStandardLibrary()
        : std::runtime_error(
              "the prebuilt standard library does not match its sources: rebuild the "
              "toolchain (`cmake --build <build dir>`, or `tey kex install` for an "
              "installed one)") {}
};

// The directory holding the prebuilt runtime BEAMs (`kex_io.beam`, the
// compiled stdlib unit): KEX_RUNTIME_DIR, else beside the executable, else
// the wasm build's baked-in or mounted copy. "" when none is found.
auto prebuiltRuntimeBeamDir() -> std::string;

// The prelude's interfaces, read from that runtime (from the stdlib sources
// when there is none). Cached per process.
auto defaultPreludeInterfaces() -> const semantic::ImportedInterfaces&;

// Whether `file` lies in one of the standard library's source roots. The
// compiled interface labels every stdlib function the prelude's, an opt-in
// module's included, so a stdlib file checked on its own (or merged into a
// spec) meets its own declarations there, under no name that tells them
// apart.
auto isStandardLibrarySource(std::string_view file) -> bool;

} // namespace kex
