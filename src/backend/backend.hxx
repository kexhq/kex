#pragma once
// A backend that compiles a whole program at once: JavaScript and native.
//
// BEAM is not one of these yet. It writes a module for each Kex module, so that
// they load and are replaced one by one, where these take the program as one
// set of functions; and part of what the IR says is still Erlang's
// (kexhq/kex#1658), which `gather` translates for these alone.
#include "whole_program.hxx"

#include <set>
#include <string>
#include <utility>
#include <vector>

namespace kex::backend {

// The files a backend writes: a name and its text.
using Files = std::vector<std::pair<std::string, std::string>>;

// What the native runtime starts with in a program that has regular expressions:
// it is compiled and linked with PCRE2 then.
inline constexpr const char* kUsesPcre2 = "#define KEX_USES_PCRE2\n";

class Backend {
public:
    Backend() = default;
    Backend(const Backend&) = delete;
    auto operator=(const Backend&) -> Backend& = delete;
    virtual ~Backend() = default;

    // What messages call it.
    virtual auto name() const -> std::string = 0;
    // The constructor of `Kex.Backend` that `Kex.BACKEND` is in its programs.
    virtual auto constructor() const -> std::string = 0;
    // What its runtime defines, as `range.bounds/1`. A program that needs
    // another is refused.
    virtual auto intrinsics() const -> const std::set<std::string>& = 0;
    // The program's files, named after `stem`, and the runtime's.
    virtual auto emit(const WholeProgram& program, const std::string& stem) const -> Files = 0;
};

enum class Kind { JavaScript, Native };
auto backendFor(Kind kind) -> const Backend&;

} // namespace kex::backend
