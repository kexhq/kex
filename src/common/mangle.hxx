#pragma once

// The single source of truth for how a name is qualified with its scope (a
// module path, a type name, a trait, or an intrinsic category). Every backend
// builds and splits these the same way through these helpers, so the separator
// — and, later, the whole convention — changes in one place.
//
// The separator is `.`, Kex's own member syntax: `Net.HTTP.get` is the
// function `get` of `Net.HTTP`, spelled as a program spells it. A name is
// split at its LAST separator, the scope itself being a dotted path.

#include <string>
#include <string_view>
#include <vector>

namespace kex::mangle {

inline constexpr std::string_view kSeparator = ".";

// `scope <sep> name`, or `name` alone when `scope` is empty.
inline auto qualify(const std::string& scope, const std::string& name) -> std::string {
    if (scope.empty()) {
        return name;
    }
    std::string out;
    out.reserve(scope.size() + kSeparator.size() + name.size());
    out += scope;
    out += kSeparator;
    out += name;
    return out;
}

// The owner a `make Type<Point>` block's functions are kept under, `head` being
// the name the type value itself carries (`Type.of(point).name`): each type's
// own, apart from `make Type<Size>`'s and from `make Type<T>`'s, which is
// `Type`. No type is written this way, so it is never taken for a spelling.
inline auto typeValueOwner(const std::string& head) -> std::string {
    return "Type(" + head + ")";
}

// Everything before the LAST separator, or "" when there is none.
inline auto scopeOf(const std::string& name) -> std::string {
    const auto pos = name.rfind(kSeparator);
    return pos == std::string::npos ? std::string{} : name.substr(0, pos);
}

// Everything after the LAST separator, or `name` when there is none.
inline auto memberOf(const std::string& name) -> std::string {
    const auto pos = name.rfind(kSeparator);
    return pos == std::string::npos ? name : name.substr(pos + kSeparator.size());
}

// What a constructor is at run time: `Shades.Light` for the `Light` of the type
// `Shades.Shade`, as a record of a module is `Shades.Lamp`, and `Just` for one of
// a type declared at the top level.
inline auto constructorTag(const std::string& type, const std::string& name) -> std::string {
    return qualify(scopeOf(type), name);
}

// Whether `name` carries a scope.
inline auto hasScope(const std::string& name) -> bool {
    return name.find(kSeparator) != std::string::npos;
}

// The segments of a path kept as one string (`Net.HTTP.Handler`: `Net`,
// `HTTP`, `Handler`), as the parser read them: for an AST field that holds a
// written path whole, so it can be resolved segment by segment.
inline auto segmentsOf(const std::string& path) -> std::vector<std::string> {
    std::vector<std::string> segments;
    std::string::size_type start = 0;
    for (auto end = path.find(kSeparator); end != std::string::npos;
         end = path.find(kSeparator, start)) {
        segments.push_back(path.substr(start, end - start));
        start = end + kSeparator.size();
    }
    segments.push_back(path.substr(start));
    return segments;
}

} // namespace kex::mangle
