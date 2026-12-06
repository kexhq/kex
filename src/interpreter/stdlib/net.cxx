#include "../evaluator.hxx"
#include "../../common/utf8.hxx"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string_view>
#include <array>
#include <vector>
#ifndef _WIN32
#include <arpa/inet.h>
#endif

namespace kex::interpreter {
namespace {

// Why `X.module` counts a function reaching these as unsupported on the
// walker (#856): each is defined, and answers an UnsupportedBackend error.
constexpr const char* kDnsMockOnly =
    "DNS is available only through a mock on the tree-walking backend";
constexpr const char* kHttpClientMissing =
    "HTTP client is not available on the tree-walking backend";

struct ParsedURI {
    std::string source, scheme, authority, userinfo, host, port, path, query, fragment;
    bool hasAuthority = false, hasUserinfo = false, hasQuery = false, hasFragment = false;
};

auto uriError(
    const std::string& kind,
    const std::string& message,
    std::optional<int64_t> position = std::nullopt) -> ValuePtr {
    return Value::error(
        Value::record(
            "URI.URIError",
            {
                {"kind", Value::variant(kind, "URIErrorKind")},
                {"message", Value::string(message)},
                {"position", position ? Value::just(Value::integer(*position)) : Value::none()},
            }));
}

auto textOf(const ValuePtr& value) -> const std::string* {
    if (auto* text = std::get_if<StringValue>(&value->data)) {
        return &text->value;
    }
    if (auto* record = std::get_if<RecordValue>(&value->data)) {
        auto found = record->fields.find("source");
        if (found != record->fields.end()) {
            if (auto* text = std::get_if<StringValue>(&found->second->data)) {
                return &text->value;
            }
        }
    }
    return nullptr;
}

auto validEscapes(const std::string& text, size_t* bad = nullptr) -> bool {
    auto hex = [](unsigned char c) { return std::isxdigit(c) != 0; };
    for (size_t i = 0; i < text.size(); ++i) {
        if (static_cast<unsigned char>(text[i]) < 0x20 || text[i] == 0x7f || text[i] == ' ') {
            if (bad) {
                *bad = i;
            }
            return false;
        }
        if (text[i] == '%' && (i + 2 >= text.size() || !hex(text[i + 1]) || !hex(text[i + 2]))) {
            if (bad) {
                *bad = i;
            }
            return false;
        }
    }
    return true;
}

// The URIErrorKind for text that is not a URI at all (as opposed to a bad
// authority, port or escape).
constexpr std::string_view kURIInvalidSyntax = "InvalidSyntax";

// Why parseURI rejected a text: the URIErrorKind, its message, and the byte
// offset where the problem starts.
struct URIFailure {
    std::string kind{kURIInvalidSyntax}, message = "malformed URI reference";
    std::optional<int64_t> position;
};

auto parseURI(const std::string& source, bool asciiOnly, URIFailure* failure = nullptr)
    -> std::optional<ParsedURI> {
    auto reject = [failure](
                      const char* kind, const char* message,
                      size_t position) -> std::optional<ParsedURI> {
        if (failure) {
            *failure = {kind, message, static_cast<int64_t>(position)};
        }
        return std::nullopt;
    };
    auto badScheme = [&](size_t at) { return reject("InvalidSyntax", "invalid URI scheme", at); };
    auto badAuthority = [&](size_t at) {
        return reject("InvalidAuthority", "invalid URI authority", at);
    };
    auto badPort = [&](size_t at) {
        return reject("InvalidPort", "URI port must be a number from 0 to 65535", at);
    };
    if (asciiOnly) {
        for (unsigned char c : source) {
            if (c >= 0x80) {
                return std::nullopt;
            }
        }
    }
    size_t bad = 0;
    if (!validEscapes(source, &bad)) {
        return std::nullopt;
    }
    ParsedURI out;
    out.source = source;
    size_t end = source.size();
    auto hash = source.find('#');
    if (hash != std::string::npos) {
        out.hasFragment = true;
        out.fragment = source.substr(hash + 1);
        end = hash;
    }
    auto question = source.find('?');
    if (question != std::string::npos && question < end) {
        out.hasQuery = true;
        out.query = source.substr(question + 1, end - question - 1);
        end = question;
    }
    auto colon = source.find(':');
    auto slash = source.find('/');
    if (colon != std::string::npos && colon < end &&
        (slash == std::string::npos || colon < slash)) {
        if (colon == 0 || !std::isalpha(static_cast<unsigned char>(source[0]))) {
            return badScheme(0);
        }
        for (size_t i = 1; i < colon; ++i) {
            auto c = static_cast<unsigned char>(source[i]);
            if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') {
                return badScheme(i);
            }
        }
        out.scheme = source.substr(0, colon);
        std::transform(
            out.scheme.begin(), out.scheme.end(), out.scheme.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    } else {
        colon = std::string::npos;
    }
    size_t start = colon == std::string::npos ? 0 : colon + 1;
    if (source.compare(start, 2, "//") == 0) {
        out.hasAuthority = true;
        auto authorityEnd = source.find('/', start + 2);
        if (authorityEnd == std::string::npos || authorityEnd > end) {
            authorityEnd = end;
        }
        // RFC 3986 allows an empty authority and an empty host (`file:///etc`):
        // only a URL needs a host.
        out.authority = source.substr(start + 2, authorityEnd - start - 2);
        auto at = out.authority.rfind('@');
        std::string hostport = out.authority;
        if (at != std::string::npos) {
            out.hasUserinfo = true;
            out.userinfo = out.authority.substr(0, at);
            hostport = out.authority.substr(at + 1);
        }
        // Where the host starts in the source, for the position of an error.
        const size_t hostStart = start + 2 + (at == std::string::npos ? 0 : at + 1);
        if (!hostport.empty() && hostport.front() == '[') {
            auto close = hostport.find(']');
            if (close == std::string::npos) {
                return badAuthority(hostStart);
            }
            out.host = hostport.substr(0, close + 1);
            if (close + 1 < hostport.size()) {
                if (hostport[close + 1] != ':') {
                    return badAuthority(hostStart + close + 1);
                }
                out.port = hostport.substr(close + 2);
            }
        } else {
            auto portColon = hostport.rfind(':');
            if (portColon != std::string::npos) {
                out.host = hostport.substr(0, portColon);
                out.port = hostport.substr(portColon + 1);
            } else {
                out.host = hostport;
            }
            // Only an IP literal in brackets may hold a colon: `http://::1/` is no host.
            if (auto colonAt = out.host.find(':'); colonAt != std::string::npos) {
                return badAuthority(hostStart + colonAt);
            }
        }
        // The port follows the last `:` of the host and port.
        const size_t portStart = start + 2 + out.authority.size() - out.port.size();
        if (!out.port.empty()) {
            if (!std::all_of(out.port.begin(), out.port.end(), [](unsigned char c) {
                    return std::isdigit(c);
                })) {
                return badPort(portStart);
            }
            try {
                if (std::stoul(out.port) > 65535) {
                    return badPort(portStart);
                }
            } catch (...) {
                return badPort(portStart);
            }
        } else if (!hostport.empty() && hostport.back() == ':') {
            return badPort(portStart);
        }
        start = authorityEnd;
    }
    out.path = source.substr(start, end - start);
    if (out.hasAuthority && !out.path.empty() && out.path.front() != '/') {
        return std::nullopt;
    }
    return out;
}

// The text checks URI.parse and URL.parse make before reading the parts: only
// ASCII, no space or control character, and every `%` starts an escape.
auto uriTextError(const std::string& source) -> ValuePtr {
    for (unsigned char c : source) {
        if (c >= 0x80) {
            return uriError("NonASCII", "URI contains non-ASCII text");
        }
    }
    size_t bad = 0;
    if (!validEscapes(source, &bad)) {
        return uriError(
            source[bad] == '%' ? "InvalidEscape" : "InvalidSyntax", "invalid URI text",
            static_cast<int64_t>(bad));
    }
    return nullptr;
}

auto hexValue(char c) -> unsigned {
    return c <= '9' ? c - '0' : (std::tolower(c) - 'a' + 10);
}

auto utf8Codepoints(const std::string& text) -> std::optional<std::vector<uint32_t>>;

// A component decoded from its percent escapes, or nothing when an escape is
// malformed or the bytes it decodes to are not UTF-8 text (`%FF`).
auto decodeComponent(const std::string& text, bool plus) -> std::optional<std::string> {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (plus && text[i] == '+') {
            out += ' ';
        } else if (text[i] == '%') {
            if (i + 2 >= text.size() || !std::isxdigit(static_cast<unsigned char>(text[i + 1])) ||
                !std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
                return std::nullopt;
            }
            out += static_cast<char>((hexValue(text[i + 1]) << 4) | hexValue(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    if (!utf8Codepoints(out)) {
        return std::nullopt;
    }
    return out;
}

auto encodeComponent(const std::string& text, bool form) -> std::string {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
            out << static_cast<char>(c);
        } else if (form && c == ' ') {
            out << '+';
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<unsigned>(c);
        }
    }
    return out.str();
}

auto queryValue(const std::string& source, bool form) -> ValuePtr {
    std::vector<ValuePtr> entries;
    size_t start = 0;
    while (start <= source.size()) {
        auto amp = source.find('&', start);
        auto piece =
            source.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        // An empty piece (an empty query, or "&&") is no entry at all, as in
        // Ruby's decode_www_form.
        if (piece.empty()) {
            if (amp == std::string::npos) {
                break;
            }
            start = amp + 1;
            continue;
        }
        auto equal = piece.find('=');
        auto key = decodeComponent(piece.substr(0, equal), form);
        auto val = equal == std::string::npos ? std::optional<std::string>{}
                                              : decodeComponent(piece.substr(equal + 1), form);
        if (!key || (equal != std::string::npos && !val)) {
            return uriError("InvalidEscape", "invalid percent escape in query");
        }
        entries.push_back(
            Value::tuple(
                {Value::string(*key),
                 equal == std::string::npos ? Value::none() : Value::just(Value::string(*val))}));
        if (amp == std::string::npos) {
            break;
        }
        start = amp + 1;
    }
    return Value::ok(Value::record("URI.Query", {{"entries", Value::list(std::move(entries))}}));
}

auto queryEncode(const ValuePtr& query, bool form) -> std::string {
    auto* record = std::get_if<RecordValue>(&query->data);
    if (!record) {
        return {};
    }
    auto found = record->fields.find("entries");
    if (found == record->fields.end()) {
        return {};
    }
    auto* list = std::get_if<ListValue>(&found->second->data);
    if (!list) {
        return {};
    }
    std::string out;
    for (const auto& entry : list->elements) {
        auto* tuple = std::get_if<TupleValue>(&entry->data);
        if (!tuple || tuple->elements.size() != 2) {
            continue;
        }
        auto* key = std::get_if<StringValue>(&tuple->elements[0]->data);
        if (!key) {
            continue;
        }
        if (!out.empty()) {
            out += '&';
        }
        out += encodeComponent(key->value, form);
        if (auto* option = std::get_if<VariantValue>(&tuple->elements[1]->data);
            option && option->tag == "Just" && !option->args.empty()) {
            if (auto* value = std::get_if<StringValue>(&option->args[0]->data)) {
                out += "=" + encodeComponent(value->value, form);
            }
        }
    }
    return out;
}

auto lowerASCII(std::string text) -> std::string;

// RFC 3986 5.2.4, step for step: `/a/b/..` is `/a/`, and an empty segment
// (`a//b`) is kept. kex_intrinsic_uri:remove_dot_segments does the same.
auto removeDotSegments(std::string input) -> std::string {
    std::string out;
    auto dropLastSegment = [&out] {
        auto slash = out.rfind('/');
        out.erase(slash == std::string::npos ? 0 : slash);
    };
    while (!input.empty()) {
        if (input.starts_with("../")) {
            input.erase(0, 3);
        } else if (input.starts_with("./")) {
            input.erase(0, 2);
        } else if (input.starts_with("/./")) {
            input.erase(0, 2);
        } else if (input == "/.") {
            input = "/";
        } else if (input.starts_with("/../")) {
            input.erase(0, 3);
            dropLastSegment();
        } else if (input == "/..") {
            input = "/";
            dropLastSegment();
        } else if (input == "." || input == "..") {
            input.clear();
        } else {
            auto next = input.find('/', input.front() == '/' ? 1 : 0);
            out += input.substr(0, next);
            input.erase(0, next);
        }
    }
    return out;
}

// RFC 3986 5.3: the text of a URI's parts.
auto composed(const ParsedURI& uri) -> std::string {
    std::string out;
    if (!uri.scheme.empty()) {
        out += uri.scheme + ":";
    }
    if (uri.hasAuthority) {
        out += "//" + uri.authority;
    }
    out += uri.path;
    if (uri.hasQuery) {
        out += "?" + uri.query;
    }
    if (uri.hasFragment) {
        out += "#" + uri.fragment;
    }
    return out;
}

// RFC 3986 5.2.2 (strict): `reference` resolved against the absolute `base`.
// The base's fragment is dropped, and the result is not normalized beyond
// removing dot segments. kex_intrinsic_uri:resolved does the same.
auto resolved(const ParsedURI& base, const ParsedURI& reference) -> ParsedURI {
    ParsedURI target = reference;
    if (!reference.scheme.empty()) {
        target.path = removeDotSegments(reference.path);
        return target;
    }
    target.scheme = base.scheme;
    if (reference.hasAuthority) {
        target.path = removeDotSegments(reference.path);
        return target;
    }
    target.hasAuthority = base.hasAuthority;
    target.authority = base.authority;
    target.hasUserinfo = base.hasUserinfo;
    target.userinfo = base.userinfo;
    target.host = base.host;
    target.port = base.port;
    if (reference.path.empty()) {
        target.path = base.path;
        if (!reference.hasQuery) {
            target.hasQuery = base.hasQuery;
            target.query = base.query;
        }
    } else if (reference.path.front() == '/') {
        target.path = removeDotSegments(reference.path);
    } else if (base.hasAuthority && base.path.empty()) {
        target.path = removeDotSegments("/" + reference.path);
    } else {
        auto slash = base.path.rfind('/');
        target.path = removeDotSegments(
            (slash == std::string::npos ? "" : base.path.substr(0, slash + 1)) + reference.path);
    }
    return target;
}

// RFC 3986 6.2.2 and 6.2.3, the same as kex_intrinsic_uri:normalized: the
// scheme and host lowercased, every escape upper-cased and an escaped
// unreserved character decoded, dot segments removed from a path that starts
// with `/` (a relative path such as `../x` means something else without
// them), the default port of http and https dropped, and an empty http or
// https path written as `/`.
auto normalized(const ParsedURI& uri) -> std::string {
    std::string out;
    if (!uri.scheme.empty()) {
        out += uri.scheme + ":";
    }
    const bool web = uri.scheme == "http" || uri.scheme == "https";
    if (uri.hasAuthority) {
        out += "//";
        if (uri.hasUserinfo) {
            out += uri.userinfo + "@";
        }
        out += lowerASCII(uri.host);
        if (!uri.port.empty() && !((uri.scheme == "http" && uri.port == "80") ||
                                   (uri.scheme == "https" && uri.port == "443"))) {
            out += ":" + uri.port;
        }
    }
    auto escapes = [](const std::string& text) {
        std::string result;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '%' && i + 2 < text.size()) {
                auto decoded = static_cast<unsigned char>(
                    (hexValue(text[i + 1]) << 4) | hexValue(text[i + 2]));
                if (std::isalnum(decoded) || decoded == '-' || decoded == '.' || decoded == '_' ||
                    decoded == '~') {
                    result += static_cast<char>(decoded);
                } else {
                    result +=
                        {'%',
                         static_cast<char>(std::toupper(static_cast<unsigned char>(text[i + 1]))),
                         static_cast<char>(std::toupper(static_cast<unsigned char>(text[i + 2])))};
                }
                i += 2;
            } else {
                result += text[i];
            }
        }
        return result;
    };
    auto path = escapes(uri.path);
    if (path.starts_with('/')) {
        path = removeDotSegments(path);
    } else if (path.empty() && uri.hasAuthority && web) {
        path = "/";
    }
    out += path;
    if (uri.hasQuery) {
        out += "?" + escapes(uri.query);
    }
    if (uri.hasFragment) {
        out += "#" + escapes(uri.fragment);
    }
    return out;
}

auto uriRecord(const std::string& type, std::string source) -> ValuePtr {
    return Value::record(type, {{"source", Value::string(std::move(source))}});
}

auto netError(const std::string& kind, const std::string& operation, const std::string& message)
    -> ValuePtr {
    return Value::error(
        Value::record(
            "Net.NetError", {
                                {"kind", Value::variant(kind, "NetErrorKind")},
                                {"operation", Value::variant(operation, "NetOperation")},
                                {"message", Value::string(message)},
                                {"phase", Value::none()},
                                {"progress", Value::none()},
                            }));
}

auto lowerASCII(std::string text) -> std::string {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

auto utf8Codepoints(const std::string& text) -> std::optional<std::vector<uint32_t>> {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < text.size();) {
        unsigned char c = text[i++];
        uint32_t cp;
        size_t extra;
        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xe0) == 0xc0) {
            cp = c & 0x1f;
            extra = 1;
        } else if ((c & 0xf0) == 0xe0) {
            cp = c & 0x0f;
            extra = 2;
        } else if ((c & 0xf8) == 0xf0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            return std::nullopt;
        }
        if (i + extra > text.size()) {
            return std::nullopt;
        }
        for (size_t j = 0; j < extra; ++j) {
            unsigned char d = text[i++];
            if ((d & 0xc0) != 0x80) {
                return std::nullopt;
            }
            cp = (cp << 6) | (d & 0x3f);
        }
        // An overlong form (`C0 80`) is no UTF-8, as Erlang's unicode module holds.
        constexpr uint32_t kSmallest[] = {0, 0x80, 0x800, 0x10000};
        if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp < kSmallest[extra]) {
            return std::nullopt;
        }
        out.push_back(cp);
    }
    return out;
}

auto punycodeLabel(const std::string& label) -> std::optional<std::string> {
    auto input = utf8Codepoints(label);
    if (!input) {
        return std::nullopt;
    }
    bool allASCII = std::all_of(input->begin(), input->end(), [](uint32_t c) { return c < 128; });
    if (allASCII) {
        return lowerASCII(label);
    }
    auto digit = [](uint32_t d) { return static_cast<char>(d < 26 ? 'a' + d : '0' + d - 26); };
    auto adapt = [](uint64_t delta, uint64_t points, bool first) {
        delta = first ? delta / 700 : delta / 2;
        delta += delta / points;
        uint64_t k = 0;
        while (delta > 455) {
            delta /= 35;
            k += 36;
        }
        return k + 36 * delta / (delta + 38);
    };
    std::string out = "xn--";
    size_t basic = 0;
    for (auto cp : *input) {
        if (cp < 128) {
            out += static_cast<char>(std::tolower(cp));
            ++basic;
        }
    }
    size_t handled = basic;
    if (basic) {
        out += '-';
    }
    uint64_t n = 128, delta = 0, bias = 72;
    while (handled < input->size()) {
        uint64_t m = UINT64_MAX;
        for (auto cp : *input) {
            if (cp >= n && cp < m) {
                m = cp;
            }
        }
        if (m == UINT64_MAX || m - n > (UINT64_MAX - delta) / (handled + 1)) {
            return std::nullopt;
        }
        delta += (m - n) * (handled + 1);
        n = m;
        for (auto cp : *input) {
            if (cp < n) {
                if (++delta == 0) {
                    return std::nullopt;
                }
            }
            if (cp != n) {
                continue;
            }
            uint64_t q = delta;
            for (uint64_t k = 36;; k += 36) {
                uint64_t t = k <= bias ? 1 : (k >= bias + 26 ? 26 : k - bias);
                if (q < t) {
                    break;
                }
                out += digit(t + (q - t) % (36 - t));
                q = (q - t) / (36 - t);
            }
            out += digit(q);
            bias = adapt(delta, handled + 1, handled == basic);
            delta = 0;
            ++handled;
        }
        ++delta;
        ++n;
    }
    return out;
}

auto idnaHost(const std::string& host) -> std::optional<std::string> {
    std::string out;
    size_t start = 0;
    while (start <= host.size()) {
        auto dot = host.find('.', start);
        auto label = host.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (label.empty()) {
            return std::nullopt;
        }
        auto ascii = punycodeLabel(label);
        if (!ascii || ascii->size() > 63) {
            return std::nullopt;
        }
        if (!out.empty()) {
            out += '.';
        }
        out += *ascii;
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    return out.size() <= 253 ? std::optional<std::string>(out) : std::nullopt;
}

auto headerEntries(const ValuePtr& value) -> std::vector<std::pair<std::string, std::string>> {
    std::vector<std::pair<std::string, std::string>> out;
    auto* record = std::get_if<RecordValue>(&value->data);
    if (!record) {
        return out;
    }
    auto found = record->fields.find("entries");
    if (found == record->fields.end()) {
        return out;
    }
    auto* list = std::get_if<ListValue>(&found->second->data);
    if (!list) {
        return out;
    }
    for (const auto& item : list->elements) {
        auto* tuple = std::get_if<TupleValue>(&item->data);
        if (!tuple || tuple->elements.size() != 2) {
            continue;
        }
        auto* name = std::get_if<StringValue>(&tuple->elements[0]->data);
        auto* val = std::get_if<StringValue>(&tuple->elements[1]->data);
        if (name && val) {
            out.emplace_back(name->value, val->value);
        }
    }
    return out;
}

auto headersValue(const std::vector<std::pair<std::string, std::string>>& entries) -> ValuePtr {
    std::vector<ValuePtr> values;
    for (const auto& [name, value] : entries) {
        values.push_back(Value::tuple({Value::string(name), Value::string(value)}));
    }
    return Value::record("Net.HTTP.Headers", {{"entries", Value::list(std::move(values))}});
}

auto redactedURI(std::string source) -> std::string {
    auto scheme = source.find("//");
    if (scheme == std::string::npos) {
        return source;
    }
    auto authorityStart = scheme + 2;
    auto authorityEnd = source.find_first_of("/?#", authorityStart);
    if (authorityEnd == std::string::npos) {
        authorityEnd = source.size();
    }
    auto at = source.rfind('@', authorityEnd);
    if (at == std::string::npos || at < authorityStart) {
        return source;
    }
    auto colon = source.find(':', authorityStart);
    if (colon == std::string::npos || colon > at) {
        return source;
    }
    source.replace(colon + 1, at - colon - 1, "***");
    return source;
}

auto validHeader(const std::string& name, const std::string& value) -> bool {
    if (name.empty()) {
        return false;
    }
    static const std::string separators = "()<>@,;:\\\"/[]?={} \t";
    for (unsigned char c : name) {
        if (c <= 0x20 || c >= 0x7f || separators.find(c) != std::string::npos) {
            return false;
        }
    }
    for (unsigned char c : value) {
        if (c == '\r' || c == '\n' || c == 0 || (c < 0x20 && c != '\t')) {
            return false;
        }
    }
    return true;
}

#ifndef _WIN32
struct IPValue {
    int family = 0;
    std::array<unsigned char, 16> bytes{};
};

// A dotted quad: four octets, each one to three decimal digits with no
// leading zero and at most 255. Shorthand (`127.1`), hex and octal octets,
// signs and spaces are all rejected, since they are how an address slips past
// an allow-list.
auto parseIPv4(std::string_view text, unsigned char* out) -> bool {
    size_t at = 0;
    for (int octet = 0; octet < 4; ++octet) {
        if (octet > 0) {
            if (at >= text.size() || text[at] != '.') {
                return false;
            }
            ++at;
        }
        const auto start = at;
        unsigned value = 0;
        while (at < text.size() && at - start < 4 &&
               std::isdigit(static_cast<unsigned char>(text[at]))) {
            value = value * 10 + static_cast<unsigned>(text[at] - '0');
            ++at;
        }
        const auto digits = at - start;
        if (digits == 0 || digits > 3 || (digits > 1 && text[start] == '0') || value > 255) {
            return false;
        }
        out[octet] = static_cast<unsigned char>(value);
    }
    return at == text.size();
}

// The 16-bit groups of one side of an IPv6 address's `::`, each one to four
// hex digits; a dotted quad may end the address (`last`) as two groups.
auto parseIPv6Groups(std::string_view text, bool last, std::vector<unsigned>& groups) -> bool {
    if (text.empty()) {
        return true;
    }
    size_t at = 0;
    while (true) {
        const auto colon = text.find(':', at);
        const auto group = text.substr(at, colon == std::string_view::npos ? colon : colon - at);
        if (colon == std::string_view::npos && last && group.find('.') != std::string_view::npos) {
            std::array<unsigned char, 4> quad{};
            if (!parseIPv4(group, quad.data())) {
                return false;
            }
            groups.push_back((unsigned{quad[0]} << 8) | quad[1]);
            groups.push_back((unsigned{quad[2]} << 8) | quad[3]);
            return true;
        }
        if (group.empty() || group.size() > 4 ||
            !std::all_of(group.begin(), group.end(), [](char c) {
                return std::isxdigit(static_cast<unsigned char>(c)) != 0;
            })) {
            return false;
        }
        groups.push_back(static_cast<unsigned>(std::stoul(std::string(group), nullptr, 16)));
        if (colon == std::string_view::npos) {
            return true;
        }
        at = colon + 1;
    }
}

// The syntax both backends take, parsed here rather than by the platform's
// inet_pton(3): macOS's takes a leading zero (`010.0.0.1`, which other
// parsers read as octal), a five-digit group (`00042::1`) and a `%zone`
// suffix, glibc's does not, and Emscripten's misplaces the groups around a
// `::` (`2001:db8::42` read back as `0:42::`).
auto parseIP(const std::string& text) -> std::optional<IPValue> {
    IPValue out;
    if (text.find(':') == std::string::npos) {
        if (!parseIPv4(text, out.bytes.data())) {
            return std::nullopt;
        }
        out.family = AF_INET;
        return out;
    }
    const std::string_view view(text);
    const auto gap = view.find("::");
    std::vector<unsigned> head;
    std::vector<unsigned> tail;
    if (gap == std::string_view::npos) {
        if (!parseIPv6Groups(view, true, head) || head.size() != 8) {
            return std::nullopt;
        }
    } else {
        // One `::`, standing for at least one zero group.
        if (view.find("::", gap + 1) != std::string_view::npos ||
            !parseIPv6Groups(view.substr(0, gap), false, head) ||
            !parseIPv6Groups(view.substr(gap + 2), true, tail) || head.size() + tail.size() > 7) {
            return std::nullopt;
        }
        head.resize(8 - tail.size(), 0);
        head.insert(head.end(), tail.begin(), tail.end());
    }
    for (size_t i = 0; i < 8; ++i) {
        out.bytes[2 * i] = static_cast<unsigned char>(head[i] >> 8);
        out.bytes[2 * i + 1] = static_cast<unsigned char>(head[i] & 0xff);
    }
    out.family = AF_INET6;
    return out;
}

// RFC 5952 text, written here because inet_ntop(3) differs by platform (musl
// and emscripten end `::102:304` in a dotted quad, glibc does not): lowercase
// hex groups without leading zeros, the longest run of two or more zero groups
// (the first, on a tie) as `::`, and a dotted quad only after `::ffff:`, an
// IPv4-mapped address.
auto renderIP(const IPValue& value) -> std::string {
    const auto& b = value.bytes;
    auto quad = [&](size_t at) {
        return std::to_string(b[at]) + "." + std::to_string(b[at + 1]) + "." +
               std::to_string(b[at + 2]) + "." + std::to_string(b[at + 3]);
    };
    if (value.family == AF_INET) {
        return quad(0);
    }
    std::array<unsigned, 8> words{};
    for (size_t i = 0; i < 8; ++i) {
        words[i] = (unsigned{b[2 * i]} << 8) | b[2 * i + 1];
    }
    if (std::all_of(words.begin(), words.begin() + 5, [](unsigned w) { return w == 0; }) &&
        words[5] == 0xffff) {
        return "::ffff:" + quad(12);
    }
    size_t best = 8, bestLength = 0;
    for (size_t i = 0; i < 8;) {
        size_t end = i;
        while (end < 8 && words[end] == 0) {
            ++end;
        }
        if (end - i > bestLength) {
            best = i;
            bestLength = end - i;
        }
        i = end == i ? i + 1 : end;
    }
    if (bestLength < 2) {
        best = 8;
    }
    std::ostringstream out;
    out << std::hex;
    for (size_t i = 0; i < 8; ++i) {
        if (i == best) {
            out << "::";
            i += bestLength - 1;
            continue;
        }
        if (i > 0 && i != best + bestLength) {
            out << ':';
        }
        out << words[i];
    }
    return out.str();
}
#endif

auto redactedHeaders(const ValuePtr& headers) -> std::string {
    std::ostringstream out;
    out << "Headers { ";
    bool first = true;
    for (const auto& [name, value] : headerEntries(headers)) {
        if (!first) {
            out << ", ";
        }
        first = false;
        auto key = lowerASCII(name);
        const bool sensitive = key == "authorization" || key == "proxy-authorization" ||
                               key == "cookie" || key == "set-cookie";
        out << name << ": " << (sensitive ? "***" : value);
    }
    out << " }";
    return out.str();
}

} // namespace

// Credential-bearing networking values render redacted wherever they are
// inspected, nested in a list or an Ok too, as kex_io:inspect_string renders
// them on BEAM: a URI's password and a header's credentials as `***`.
auto redactedNetworkValue(const RecordValue& record) -> std::optional<std::string> {
    if (record.typeName == names::kURIRecord || record.typeName == names::kURLRecord) {
        auto source = record.fields.find("source");
        if (source != record.fields.end()) {
            if (const auto* text = std::get_if<StringValue>(&source->second->data)) {
                return redactedURI(text->value);
            }
        }
    } else if (record.typeName == names::kHTTPHeadersRecord) {
        return redactedHeaders(std::make_shared<Value>(Value{record}));
    }
    return std::nullopt;
}

auto Evaluator::registerNetBuiltins() -> void {
    defineIntrinsic("URI.parse", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return uriError("InvalidSyntax", "URI must be text");
        }
        const auto& source = *textOf(args[0]);
        if (auto error = uriTextError(source)) {
            return error;
        }
        URIFailure failure;
        if (!parseURI(source, true, &failure)) {
            return uriError(failure.kind, failure.message, failure.position);
        }
        return Value::ok(uriRecord("URI.URI", source));
    });
    // The same checks as URI.parse, with the same kinds, then a scheme and a
    // host are required. URL.build checks the text it builds with it too.
    auto parseURL = [](const std::string& source) -> ValuePtr {
        if (auto error = uriTextError(source)) {
            return error;
        }
        URIFailure failure;
        auto parsed = parseURI(source, true, &failure);
        if (!parsed) {
            return uriError(failure.kind, failure.message, failure.position);
        }
        if (parsed->scheme.empty()) {
            return uriError("NotAbsolute", "URL requires a scheme");
        }
        if (!parsed->hasAuthority) {
            return uriError("MissingAuthority", "URL requires an authority");
        }
        if (parsed->host.empty()) {
            return uriError("MissingAuthority", "URL requires a host");
        }
        return Value::ok(uriRecord("URI.URL", source));
    };
    defineIntrinsic("URL.parse", [parseURL](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return uriError("InvalidSyntax", "URL must be text");
        }
        return parseURL(*textOf(args[0]));
    });
    defineIntrinsic("URI.fromIRI", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return uriError("InvalidSyntax", "IRI must be text");
        }
        const auto& input = *textOf(args[0]);
        std::string encoded;
        size_t authority = input.find("://"),
               hostStart = authority == std::string::npos ? std::string::npos : authority + 3;
        size_t hostEnd = hostStart == std::string::npos ? std::string::npos
                                                        : input.find_first_of("/:?#", hostStart);
        if (hostEnd == std::string::npos && hostStart != std::string::npos) {
            hostEnd = input.size();
        }
        for (size_t i = 0; i < input.size();) {
            if (i == hostStart) {
                auto display = input.substr(hostStart, hostEnd - hostStart);
                auto ascii = idnaHost(display);
                if (!ascii) {
                    return uriError("InvalidAuthority", "invalid internationalized hostname");
                }
                encoded += *ascii;
                i = hostEnd;
                continue;
            }
            unsigned char c = input[i++];
            if (c < 0x80) {
                encoded += static_cast<char>(c);
            } else {
                std::ostringstream part;
                part << '%' << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
                     << static_cast<unsigned>(c);
                encoded += part.str();
            }
        }
        if (!parseURI(encoded, true)) {
            return uriError("InvalidSyntax", "malformed IRI reference");
        }
        return Value::ok(uriRecord("URI.URI", encoded));
    });
    defineIntrinsic("URL.build", [parseURL](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 4 || !textOf(args[0]) || !textOf(args[1])) {
            return uriError("InvalidSyntax", "URL.build requires scheme, host, path, and query");
        }
        auto scheme = lowerASCII(*textOf(args[0]));
        auto host = lowerASCII(*textOf(args[1]));
        if (scheme.empty() || host.empty()) {
            return uriError("MissingAuthority", "URL requires scheme and host");
        }
        // An international host name is converted with IDNA, as URI.fromIRI
        // converts one: `münich.example` is `xn--mnich-kva.example`.
        if (std::any_of(host.begin(), host.end(), [](unsigned char c) { return c >= 0x80; })) {
            auto ascii = idnaHost(utf8::toLower(host));
            if (!ascii) {
                return uriError("InvalidAuthority", "invalid internationalized hostname");
            }
            host = *ascii;
        }
        std::string source = scheme + "://" + host;
        auto* path = std::get_if<ListValue>(&args[2]->data);
        if (path) {
            for (const auto& segment : path->elements) {
                if (textOf(segment)) {
                    source += "/" + encodeComponent(*textOf(segment), false);
                }
            }
        }
        auto query = queryEncode(args[3], false);
        if (!query.empty()) {
            source += "?" + query;
        }
        return parseURL(source);
    });
    defineIntrinsic("URI.normalize", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        auto parsed = text ? parseURI(*text, false) : std::nullopt;
        return uriRecord("URI.URI", parsed ? normalized(*parsed) : "");
    });
    defineIntrinsic("URL.normalize", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        auto parsed = text ? parseURI(*text, false) : std::nullopt;
        return uriRecord("URI.URL", parsed ? normalized(*parsed) : "");
    });
    auto scheme = [](std::vector<ValuePtr> args) -> ValuePtr {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        auto parsed = text ? parseURI(*text, false) : std::nullopt;
        return parsed && !parsed->scheme.empty() ? Value::just(Value::string(parsed->scheme))
                                                 : Value::none();
    };
    defineIntrinsic("URI.scheme", scheme);
    defineIntrinsic("URL.scheme", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        auto parsed = text ? parseURI(*text, false) : std::nullopt;
        return Value::string(parsed ? parsed->scheme : "");
    });
    auto host = [](std::vector<ValuePtr> args, bool optional) -> ValuePtr {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        auto parsed = text ? parseURI(*text, false) : std::nullopt;
        if (!parsed || parsed->host.empty()) {
            return optional ? Value::none()
                            : Value::record(
                                  "URI.Host",
                                  {{"display", Value::string("")}, {"ascii", Value::string("")}});
        }
        auto ascii = parsed->host;
        std::transform(ascii.begin(), ascii.end(), ascii.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        auto value = Value::record(
            "URI.Host",
            {{"display", Value::string(parsed->host)}, {"ascii", Value::string(ascii)}});
        return optional ? Value::just(value) : value;
    };
    defineIntrinsic(
        "URI.host", [host](std::vector<ValuePtr> args) { return host(std::move(args), true); });
    defineIntrinsic(
        "URL.host", [host](std::vector<ValuePtr> args) { return host(std::move(args), false); });
    auto query = [](std::vector<ValuePtr> args) -> ValuePtr {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        auto parsed = text ? parseURI(*text, false) : std::nullopt;
        if (!parsed || !parsed->hasQuery) {
            return Value::none();
        }
        auto result = queryValue(parsed->query, false);
        auto* ok = std::get_if<VariantValue>(&result->data);
        return ok && !ok->args.empty() ? Value::just(ok->args[0]) : Value::none();
    };
    defineIntrinsic("URI.query", query);
    defineIntrinsic("URL.query", query);
    // The parts of a URI or URL as written; kex_intrinsic_uri reads the same.
    auto parsedText = [](const std::vector<ValuePtr>& args) {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        return text ? parseURI(*text, false) : std::nullopt;
    };
    defineIntrinsic("URI.port", [parsedText](std::vector<ValuePtr> args) -> ValuePtr {
        auto parsed = parsedText(args);
        return parsed && !parsed->port.empty()
                   ? Value::just(Value::integer(static_cast<int64_t>(std::stoul(parsed->port))))
                   : Value::none();
    });
    defineIntrinsic("URI.path", [parsedText](std::vector<ValuePtr> args) -> ValuePtr {
        auto parsed = parsedText(args);
        return Value::string(parsed ? parsed->path : "");
    });
    // The path split at each `/`, a leading one dropped, and each segment
    // decoded; a segment whose escapes are not UTF-8 text stays as written.
    defineIntrinsic("URI.pathSegments", [parsedText](std::vector<ValuePtr> args) -> ValuePtr {
        auto parsed = parsedText(args);
        std::vector<ValuePtr> segments;
        if (parsed && !parsed->path.empty()) {
            auto path = parsed->path.front() == '/' ? parsed->path.substr(1) : parsed->path;
            size_t start = 0;
            while (true) {
                auto slash = path.find('/', start);
                auto segment = path.substr(
                    start, slash == std::string::npos ? std::string::npos : slash - start);
                segments.push_back(
                    Value::string(decodeComponent(segment, false).value_or(segment)));
                if (slash == std::string::npos) {
                    break;
                }
                start = slash + 1;
            }
        }
        return Value::list(std::move(segments));
    });
    defineIntrinsic("URI.fragment", [parsedText](std::vector<ValuePtr> args) -> ValuePtr {
        auto parsed = parsedText(args);
        return parsed && parsed->hasFragment ? Value::just(Value::string(parsed->fragment))
                                             : Value::none();
    });
    defineIntrinsic("URI.userinfo", [parsedText](std::vector<ValuePtr> args) -> ValuePtr {
        auto parsed = parsedText(args);
        return parsed && parsed->hasUserinfo ? Value::just(Value::string(parsed->userinfo))
                                             : Value::none();
    });
    defineIntrinsic("URI.redacted", [](std::vector<ValuePtr> args) {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        return Value::string(text ? redactedURI(*text) : "<invalid URI>");
    });
    defineIntrinsic("URI.queryParse", [](std::vector<ValuePtr> args) {
        return queryValue(args.empty() || !textOf(args[0]) ? "" : *textOf(args[0]), false);
    });
    defineIntrinsic("URI.formParse", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto parsed = queryValue(args.empty() || !textOf(args[0]) ? "" : *textOf(args[0]), true);
        auto* result = std::get_if<VariantValue>(&parsed->data);
        if (!result || result->tag != "Ok" || result->args.empty()) {
            return parsed;
        }
        auto* query = std::get_if<RecordValue>(&result->args[0]->data);
        return Value::ok(Value::record("URI.Form", {{"entries", query->fields.at("entries")}}));
    });
    defineIntrinsic("URI.queryEncode", [](std::vector<ValuePtr> args) {
        return Value::string(args.empty() ? "" : queryEncode(args[0], false));
    });
    defineIntrinsic("URI.formFrom", [](std::vector<ValuePtr> args) -> ValuePtr {
        std::vector<ValuePtr> entries;
        if (!args.empty()) {
            if (auto* list = std::get_if<ListValue>(&args[0]->data)) {
                for (const auto& item : list->elements) {
                    auto* tuple = std::get_if<TupleValue>(&item->data);
                    if (!tuple || tuple->elements.size() != 2) {
                        continue;
                    }
                    entries.push_back(
                        Value::tuple({tuple->elements[0], Value::just(tuple->elements[1])}));
                }
            }
        }
        return Value::record("URI.Form", {{"entries", Value::list(std::move(entries))}});
    });
    defineIntrinsic("URI.formEncode", [](std::vector<ValuePtr> args) {
        return Value::string(args.empty() ? "" : queryEncode(args[0], true));
    });
    defineIntrinsic("URI.resolve", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2 || !textOf(args[0]) || !textOf(args[1])) {
            return uriError("InvalidSyntax", "resolve requires two URIs");
        }
        auto base = parseURI(*textOf(args[0]), false), ref = parseURI(*textOf(args[1]), false);
        if (!base || !ref || base->scheme.empty()) {
            return uriError("NotAbsolute", "base URI must be absolute");
        }
        return Value::ok(uriRecord("URI.URI", composed(resolved(*base, *ref))));
    });
    defineIntrinsic("URL.resolve", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2 || !textOf(args[0]) || !textOf(args[1])) {
            return uriError("InvalidSyntax", "resolve requires URL and URI");
        }
        auto base = parseURI(*textOf(args[0]), false), ref = parseURI(*textOf(args[1]), false);
        if (!base || !ref) {
            return uriError("InvalidSyntax", "malformed URI");
        }
        auto target = resolved(*base, *ref);
        if (!target.hasAuthority || target.host.empty()) {
            return uriError("MissingAuthority", "resolved URL has no authority");
        }
        return Value::ok(uriRecord("URI.URL", composed(target)));
    });

    defineIntrinsic("Net.port", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return netError("Parse", "IP", "port must be between 0 and 65535");
        }
        auto value = asInteger(args[0]);
        if (!value || *value < 0 || *value > 65535) {
            return netError("Parse", "IP", "port must be between 0 and 65535");
        }
        return Value::ok(Value::record("Net.Port", {{"value", integerResult(*value)}}));
    });
    defineIntrinsic("Net.unsupported", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto operation =
            args.empty() || !textOf(args[0]) ? std::string("Backend") : *textOf(args[0]);
        return netError(
            "UnsupportedBackend", operation, operation + " is not available on this backend");
    });
    defineIntrinsic("NetDNS.name", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return netError("Parse", "DNS", "DNS name must be text");
        }
        auto display = *textOf(args[0]);
        auto ascii = idnaHost(display);
        if (!ascii) {
            return netError("Parse", "DNS", "invalid DNS name");
        }
        for (size_t start = 0; start < ascii->size();) {
            auto dot = ascii->find('.', start);
            auto label =
                ascii->substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            if (label.front() == '-' || label.back() == '-' ||
                !std::all_of(label.begin(), label.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == '-';
                })) {
                return netError("Parse", "DNS", "invalid DNS label");
            }
            if (dot == std::string::npos) {
                break;
            }
            start = dot + 1;
        }
        return Value::ok(
            Value::record(
                "Net.DNS.Name",
                {{"display", Value::string(display)}, {"ascii", Value::string(*ascii)}}));
    });
    defineIntrinsic("NetDNS.addresses", [](std::vector<ValuePtr>) -> ValuePtr {
        return netError(
            "UnsupportedBackend", "DNS",
            "DNS is available only through a mock on the tree-walking backend");
    });
    markUnavailable("NetDNS.addresses", kDnsMockOnly);
    for (const char* name :
         {"NetDNS.resolverDefault", "NetDNS.resolver", "NetDNS.resolverWith",
          "NetDNS.resolverAddresses", "NetDNS.lookup"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) -> ValuePtr {
            return netError(
                "UnsupportedBackend", "DNS",
                "DNS is available only through a mock on the tree-walking backend");
        });
        markUnavailable(name, kDnsMockOnly);
    }
    defineIntrinsic("NetDNS.clear", [](std::vector<ValuePtr>) { return Value::unit(); });
    defineIntrinsic("NetDNS.close", [](std::vector<ValuePtr>) { return Value::unit(); });
    defineIntrinsic("NetDNS.statistics", [](std::vector<ValuePtr>) {
        return Value::record(
            "Net.DNS.CacheStatistics", {{"entries", Value::integer(0)},
                                        {"hits", Value::integer(0)},
                                        {"misses", Value::integer(0)},
                                        {"negativeHits", Value::integer(0)},
                                        {"evictions", Value::integer(0)}});
    });
    for (const char* name :
         {"NetWebSocket.connect", "NetWebSocket.send", "NetWebSocket.receiveMessage",
          "NetWebSocket.receiveMessageWithin"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) -> ValuePtr {
            return netError(
                "UnsupportedBackend", "WebSocketClient",
                "WebSocket clients are unavailable on the tree-walking backend");
        });
        markUnavailable(name, "WebSocket clients are unavailable on the tree-walking backend");
    }
    // Unlike the other WebSocket/HTTP-server intrinsics, `upgrade`'s declared
    // return type is `Response<Binary>`, not a `Result` — so the walker
    // reports its unavailability the same way a real server would answer an
    // unsupported request, rather than as a typed error the caller can't
    // actually get back (nothing here calls `.try` on a plain Response).
    defineIntrinsic("NetWebSocket.upgrade", [](std::vector<ValuePtr>) -> ValuePtr {
        std::string message =
            "WebSocket server upgrades are unavailable on the tree-walking backend\n";
        return Value::record(
            "Net.HTTP.Response",
            {
                {"status", Value::record("Net.HTTP.Status", {{"code", Value::integer(501)}})},
                {"headers", headersValue({{"Content-Type", "text/plain; charset=utf-8"}})},
                {"body", Value::binary({message.begin(), message.end()})},
            });
    });
    markUnavailable(
        "NetWebSocket.upgrade",
        "WebSocket server upgrades are unavailable on the tree-walking backend");
    defineIntrinsic("NetWebSocket.session", [](std::vector<ValuePtr>) {
        return Value::record("Net.HTTP.WebSocket.Session", {{"subprotocol", Value::none()}});
    });
    defineIntrinsic("NetWebSocket.close", [](std::vector<ValuePtr>) { return Value::unit(); });
    defineIntrinsic(
        "NetWebSocket.closed?", [](std::vector<ValuePtr>) { return Value::boolean(true); });

#ifndef _WIN32
    defineIntrinsic("NetIP.address", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return netError("Parse", "IP", "address must be text");
        }
        auto parsed = parseIP(*textOf(args[0]));
        if (!parsed) {
            return netError("Parse", "IP", "invalid IP address");
        }
        return Value::ok(uriRecord("Net.IP.Address", renderIP(*parsed)));
    });
    defineIntrinsic("NetIP.network", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return netError("Parse", "IP", "network must be text");
        }
        auto source = *textOf(args[0]);
        auto slash = source.rfind('/');
        if (slash == std::string::npos) {
            return netError("Parse", "IP", "network requires a prefix length");
        }
        auto ip = parseIP(source.substr(0, slash));
        if (!ip) {
            return netError("Parse", "IP", "invalid network address");
        }
        // Plain decimal only: std::stoi would also take a sign, leading
        // spaces and leading zeros, and the BEAM backend takes none of them.
        auto prefixText = source.substr(slash + 1);
        int prefix = -1;
        if (!prefixText.empty() && prefixText.size() <= 3 &&
            (prefixText == "0" || prefixText[0] != '0') &&
            std::all_of(prefixText.begin(), prefixText.end(), [](unsigned char c) {
                return std::isdigit(c) != 0;
            })) {
            prefix = std::stoi(prefixText);
        }
        int bits = ip->family == AF_INET ? 32 : 128;
        if (prefix < 0 || prefix > bits) {
            return netError("Parse", "IP", "invalid network prefix");
        }
        for (int bit = prefix; bit < bits; ++bit) {
            ip->bytes[bit / 8] &= static_cast<unsigned char>(~(1u << (7 - bit % 8)));
        }
        return Value::ok(uriRecord("Net.IP.Network", renderIP(*ip) + "/" + std::to_string(prefix)));
    });
    auto parsedAddressArg = [](const ValuePtr& value) {
        auto text = textOf(value);
        return text ? parseIP(*text) : std::optional<IPValue>{};
    };
    defineIntrinsic("NetIP.addressString", [parsedAddressArg](std::vector<ValuePtr> args) {
        auto ip = args.empty() ? std::optional<IPValue>{} : parsedAddressArg(args[0]);
        return Value::string(ip ? renderIP(*ip) : "");
    });
    defineIntrinsic("NetIP.networkString", [](std::vector<ValuePtr> args) {
        return Value::string(args.empty() || !textOf(args[0]) ? "" : *textOf(args[0]));
    });
    defineIntrinsic("NetIP.version", [parsedAddressArg](std::vector<ValuePtr> args) {
        auto ip = args.empty() ? std::optional<IPValue>{} : parsedAddressArg(args[0]);
        return Value::integer(ip && ip->family == AF_INET6 ? 6 : 4);
    });
    defineIntrinsic("NetIP.loopback?", [parsedAddressArg](std::vector<ValuePtr> args) {
        auto ip = args.empty() ? std::optional<IPValue>{} : parsedAddressArg(args[0]);
        return Value::boolean(
            ip &&
            ((ip->family == AF_INET && ip->bytes[0] == 127) ||
             (ip->family == AF_INET6 &&
              std::all_of(ip->bytes.begin(), ip->bytes.end() - 1, [](auto b) { return b == 0; }) &&
              ip->bytes[15] == 1)));
    });
    defineIntrinsic("NetIP.private?", [parsedAddressArg](std::vector<ValuePtr> args) {
        auto ip = args.empty() ? std::optional<IPValue>{} : parsedAddressArg(args[0]);
        bool yes = ip && ((ip->family == AF_INET &&
                           (ip->bytes[0] == 10 ||
                            (ip->bytes[0] == 172 && ip->bytes[1] >= 16 && ip->bytes[1] <= 31) ||
                            (ip->bytes[0] == 192 && ip->bytes[1] == 168))) ||
                          (ip->family == AF_INET6 && (ip->bytes[0] & 0xfe) == 0xfc));
        return Value::boolean(yes);
    });
    defineIntrinsic("NetIP.unspecified?", [parsedAddressArg](std::vector<ValuePtr> args) {
        auto ip = args.empty() ? std::optional<IPValue>{} : parsedAddressArg(args[0]);
        return Value::boolean(
            ip && std::all_of(
                      ip->bytes.begin(), ip->bytes.begin() + (ip->family == AF_INET ? 4 : 16),
                      [](auto b) { return b == 0; }));
    });
    defineIntrinsic("NetIP.multicast?", [parsedAddressArg](std::vector<ValuePtr> args) {
        auto ip = args.empty() ? std::optional<IPValue>{} : parsedAddressArg(args[0]);
        return Value::boolean(
            ip && ((ip->family == AF_INET && ip->bytes[0] >= 224 && ip->bytes[0] <= 239) ||
                   (ip->family == AF_INET6 && ip->bytes[0] == 0xff)));
    });
    defineIntrinsic("NetIP.prefix", [](std::vector<ValuePtr> args) {
        auto text = args.empty() ? nullptr : textOf(args[0]);
        return Value::integer(text ? std::stoi(text->substr(text->rfind('/') + 1)) : 0);
    });
    defineIntrinsic("NetIP.contains?", [](std::vector<ValuePtr> args) {
        if (args.size() < 2 || !textOf(args[0]) || !textOf(args[1])) {
            return Value::boolean(false);
        }
        auto networkText = *textOf(args[0]);
        auto slash = networkText.rfind('/');
        auto net = parseIP(networkText.substr(0, slash)), ip = parseIP(*textOf(args[1]));
        if (!net || !ip || net->family != ip->family) {
            return Value::boolean(false);
        }
        int prefix = std::stoi(networkText.substr(slash + 1));
        for (int bit = 0; bit < prefix; ++bit) {
            if ((net->bytes[bit / 8] & (1u << (7 - bit % 8))) !=
                (ip->bytes[bit / 8] & (1u << (7 - bit % 8)))) {
                return Value::boolean(false);
            }
        }
        return Value::boolean(true);
    });
    auto networkEdge = [](std::vector<ValuePtr> args, bool last) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return uriRecord("Net.IP.Address", "");
        }
        auto text = *textOf(args[0]);
        auto slash = text.rfind('/');
        auto ip = parseIP(text.substr(0, slash));
        int prefix = std::stoi(text.substr(slash + 1));
        int bits = ip->family == AF_INET ? 32 : 128;
        if (last) {
            for (int bit = prefix; bit < bits; ++bit) {
                ip->bytes[bit / 8] |= static_cast<unsigned char>(1u << (7 - bit % 8));
            }
        }
        return uriRecord("Net.IP.Address", renderIP(*ip));
    };
    defineIntrinsic("NetIP.first", [networkEdge](std::vector<ValuePtr> args) {
        return networkEdge(std::move(args), false);
    });
    defineIntrinsic("NetIP.last", [networkEdge](std::vector<ValuePtr> args) {
        return networkEdge(std::move(args), true);
    });
#endif

    defineIntrinsic("NetHTTP.headers", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto entries =
            args.empty() ? std::vector<std::pair<std::string, std::string>>{}
                         : headerEntries(Value::record("Net.HTTP.Headers", {{"entries", args[0]}}));
        for (auto& [n, v] : entries) {
            if (!validHeader(n, v)) {
                return netError("Parse", "HTTPClient", "invalid HTTP header");
            }
        }
        return Value::ok(headersValue(entries));
    });
    defineIntrinsic("NetHTTP.parseHeaders", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0])) {
            return netError("Parse", "HTTPClient", "headers must be text");
        }
        std::vector<std::pair<std::string, std::string>> entries;
        std::istringstream input(*textOf(args[0]));
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            if (line.front() == ' ' || line.front() == '\t') {
                return netError("Parse", "HTTPClient", "obsolete folded headers are rejected");
            }
            auto colon = line.find(':');
            if (colon == std::string::npos) {
                return netError("Parse", "HTTPClient", "header line requires a colon");
            }
            auto name = line.substr(0, colon), value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                value.erase(value.begin());
            }
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
                value.pop_back();
            }
            if (!validHeader(name, value)) {
                return netError("Parse", "HTTPClient", "invalid HTTP header");
            }
            entries.emplace_back(name, value);
        }
        return Value::ok(headersValue(entries));
    });
    defineIntrinsic("NetHTTP.addHeader", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 3 || !textOf(args[1]) || !textOf(args[2]) ||
            !validHeader(*textOf(args[1]), *textOf(args[2]))) {
            return netError("Parse", "HTTPClient", "invalid HTTP header");
        }
        auto entries = headerEntries(args[0]);
        entries.emplace_back(*textOf(args[1]), *textOf(args[2]));
        return Value::ok(headersValue(entries));
    });
    defineIntrinsic("NetHTTP.removeHeader", [](std::vector<ValuePtr> args) {
        auto entries = headerEntries(args[0]);
        if (args.size() > 1 && textOf(args[1])) {
            auto key = lowerASCII(*textOf(args[1]));
            entries.erase(
                std::remove_if(
                    entries.begin(), entries.end(),
                    [&](auto& e) { return lowerASCII(e.first) == key; }),
                entries.end());
        }
        return headersValue(entries);
    });
    defineIntrinsic("NetHTTP.getAllHeaders", [](std::vector<ValuePtr> args) {
        std::vector<ValuePtr> out;
        if (args.size() > 1 && textOf(args[1])) {
            auto key = lowerASCII(*textOf(args[1]));
            for (auto& [n, v] : headerEntries(args[0])) {
                if (lowerASCII(n) == key) {
                    out.push_back(Value::string(v));
                }
            }
        }
        return Value::list(std::move(out));
    });
    defineIntrinsic("NetHTTP.getHeader", [](std::vector<ValuePtr> args) {
        if (args.size() > 1 && textOf(args[1])) {
            auto key = lowerASCII(*textOf(args[1]));
            for (auto& [n, v] : headerEntries(args[0])) {
                if (lowerASCII(n) == key) {
                    return Value::just(Value::string(v));
                }
            }
        }
        return Value::none();
    });
    defineIntrinsic("NetHTTP.redactedHeaders", [](std::vector<ValuePtr> args) {
        return Value::string(args.empty() ? "Headers {  }" : redactedHeaders(args[0]));
    });
    defineIntrinsic("NetHTTP.status", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto code = args.empty() ? std::optional<mpz_class>{} : asInteger(args[0]);
        if (!code || *code < 100 || *code > 599) {
            return netError("Parse", "HTTPClient", "HTTP status must be between 100 and 599");
        }
        return Value::ok(Value::record("Net.HTTP.Status", {{"code", integerResult(*code)}}));
    });
    defineIntrinsic("NetHTTP.responseBinary", [](std::vector<ValuePtr> args) {
        return Value::record(
            "Net.HTTP.Response", {{"status", Value::record("Net.HTTP.Status", {{"code", args[0]}})},
                                  {"headers", args[2]},
                                  {"body", args[1]}});
    });
    defineIntrinsic("NetHTTP.responseText", [](std::vector<ValuePtr> args) {
        auto text = *textOf(args[1]);
        return Value::record(
            "Net.HTTP.Response",
            {{"status", Value::record("Net.HTTP.Status", {{"code", args[0]}})},
             {"headers", headersValue({{"Content-Type", "text/plain; charset=utf-8"}})},
             {"body", Value::binary({text.begin(), text.end()})}});
    });
    defineIntrinsic("NetHTTP.responseEmpty", [](std::vector<ValuePtr> args) {
        return Value::record(
            "Net.HTTP.Response", {{"status", Value::record("Net.HTTP.Status", {{"code", args[0]}})},
                                  {"headers", headersValue({})},
                                  {"body", Value::binary({})}});
    });
    defineIntrinsic("NetHTTP.get", [](std::vector<ValuePtr>) {
        return netError(
            "UnsupportedBackend", "HTTPClient",
            "HTTP client is not available on the tree-walking backend");
    });
    defineIntrinsic("NetHTTP.request", [](std::vector<ValuePtr>) {
        return netError(
            "UnsupportedBackend", "HTTPClient",
            "HTTP client is not available on the tree-walking backend");
    });
    markUnavailable("NetHTTP.get", kHttpClientMissing);
    markUnavailable("NetHTTP.request", kHttpClientMissing);
    for (const char* name :
         {"NetHTTPServer.start", "NetHTTPServer.serve", "NetHTTPServer.stop",
          "NetHTTPServer.join"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) {
            return netError(
                "UnsupportedBackend", "HTTPServer",
                "HTTP server is not available on the tree-walking backend");
        });
        markUnavailable(name, "HTTP server is not available on the tree-walking backend");
    }
    defineIntrinsic(
        "NetHTTPServer.running?", [](std::vector<ValuePtr>) { return Value::boolean(false); });
    defineIntrinsic(
        "NetHTTPServer.localAddress", [](std::vector<ValuePtr>) { return Value::unit(); });
    for (const char* name :
         {"NetHTTPClient.open", "NetHTTPClient.request", "NetHTTPClient.get",
          "NetHTTPClient.post"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) {
            return netError(
                "UnsupportedBackend", "HTTPClient",
                "HTTP client is not available on the tree-walking backend");
        });
        markUnavailable(name, kHttpClientMissing);
    }
    // What a client's server (`serving Client`) uses for its pool. The walker
    // never starts one, since `NetHTTPClient.open` refuses, so these only
    // answer as if no connection were ever there.
    defineIntrinsic("NetHTTPClient.now", [](std::vector<ValuePtr>) { return Value::integer(0); });
    defineIntrinsic(
        "NetHTTPClient.handOver", [](std::vector<ValuePtr>) { return Value::boolean(false); });
    markUnavailable("NetHTTPClient.handOver", kHttpClientMissing);
    defineIntrinsic(
        "NetHTTPClient.closeConnection", [](std::vector<ValuePtr>) { return Value::unit(); });

    auto socketsMockOnly = [](const std::string& operation) {
        return operation + " is available only through a mock on the tree-walking backend";
    };
    auto unsupportedSocket = [](const std::string& operation) {
        return [operation](std::vector<ValuePtr>) {
            return netError(
                "UnsupportedBackend", operation,
                operation + " is available only through a mock on the tree-walking backend");
        };
    };
    for (const char* name :
         {"NetTCP.connect", "NetTCP.connectWith", "NetTCP.listen", "NetTCP.listenWith",
          "NetTCP.accept", "NetTCP.acceptWithin", "NetTCP.sendAll", "NetTCP.receiveChunk",
          "NetTCP.receiveChunkWithin", "NetTCP.receiveExactly", "NetTCP.receiveExactlyWithin",
          "NetTCP.receiveUntil", "NetTCP.receiveUntilWithin", "NetTCP.receiveLine",
          "NetTCP.receiveLineWithin", "NetTCP.shutdownWrite", "NetTCP.localAddress",
          "NetTCP.peerAddress"}) {
        defineIntrinsic(name, unsupportedSocket("TCP"));
        markUnavailable(name, socketsMockOnly("TCP"));
    }
    for (const char* name :
         {"NetUDP.bind", "NetUDP.bindWith", "NetUDP.sendTo", "NetUDP.receiveFrom",
          "NetUDP.localAddress", "NetUDP.joinMulticast", "NetUDP.leaveMulticast"}) {
        defineIntrinsic(name, unsupportedSocket("UDP"));
        markUnavailable(name, socketsMockOnly("UDP"));
    }
    for (const char* name :
         {"NetUnix.connect", "NetUnix.connectWith", "NetUnix.listen", "NetUnix.listenWith",
          "NetUnix.accept", "NetUnix.sendAll", "NetUnix.receiveChunk", "NetUnix.receiveExactly",
          "NetUnix.receiveUntil", "NetUnix.receiveLine", "NetUnix.shutdownWrite"}) {
        defineIntrinsic(name, unsupportedSocket("Unix"));
        markUnavailable(name, socketsMockOnly("Unix"));
    }
    for (const char* name : {"NetTLS.connect", "NetTLS.sendAll", "NetTLS.receiveChunk"}) {
        defineIntrinsic(name, unsupportedSocket("TLS"));
        markUnavailable(name, socketsMockOnly("TLS"));
    }
    for (const char* name : {"NetTCP.close", "NetUDP.close", "NetUnix.close", "NetTLS.close"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) { return Value::unit(); });
    }
    for (const char* name :
         {"NetTCP.closed?", "NetUDP.closed?", "NetUnix.closed?", "NetTLS.closed?"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) { return Value::boolean(true); });
    }
    defineIntrinsic("NetUnix.address", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty() || !textOf(args[0]) || textOf(args[0])->empty() ||
            textOf(args[0])->front() != '/') {
            return netError("Parse", "Unix", "Unix socket path must be absolute");
        }
        return Value::ok(
            Value::record("Net.Socket.Unix.Address", {{"path", Value::string(*textOf(args[0]))}}));
    });
}

} // namespace kex::interpreter
