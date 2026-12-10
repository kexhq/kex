#pragma once
// The opt-in standard library's interfaces as the checker describes them:
// each module checked as a build checks it, against the prelude, and
// described from that check. They replace the ones read from the source
// (`sourceSemanticInterfaces`), which resolved names on their own.
#include "../semantic/imported_interfaces.hxx"
#include <optional>
#include <string>

namespace kex::driver {

// Every opt-in stdlib module, built as the units of one program over
// `prelude` and described: `prelude` with them over it. Nothing when the
// build could not run.
auto checkedStdlibInterfaces(const semantic::ImportedInterfaces& prelude)
    -> std::optional<semantic::ImportedInterfaces>;

// `--build-stdlib DIR`: check the opt-in standard library against the prelude
// already built into DIR and write its interfaces there, for
// checkedStdlibInterfaces to read instead of checking it again (kexhq/kex#800).
auto buildStdlib(const std::string& dir) -> int;

// Makes `preludeSemanticInterfaces` take them from checkedStdlibInterfaces.
auto registerCheckedStdlibInterfaces() -> void;

} // namespace kex::driver
