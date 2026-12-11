#pragma once

#include <map>
#include <string>

namespace kex {

// The build's settings, given as `--define KEY=VALUE` (kexhq/kex#1059):
// what compile-time code reads as `Kex.BUILD_ARGS`. One set per process,
// filled from the command line before anything is expanded, so every
// expansion, a dependency's or a collapse sandbox's included, reads the same.
// Sorted by key: the compile-time cache key and `--collapse-report` list them
// in this order.
inline auto buildArgs() -> std::map<std::string, std::string>& {
    static std::map<std::string, std::string> args;
    return args;
}

} // namespace kex
