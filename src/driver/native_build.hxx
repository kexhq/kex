#pragma once

#include "../ir/emit_core.hxx"

#include <string>
#include <vector>

namespace kex::driver {

// Compiles the files the native backend wrote for a program, its own and the
// runtime's, into `executable`, with clang (KEX_CLANG, or the one on PATH) and
// GMP. False when that failed, having said why.
auto buildExecutable(const std::vector<ir::EmitResult>& files, const std::string& executable)
    -> bool;

} // namespace kex::driver
