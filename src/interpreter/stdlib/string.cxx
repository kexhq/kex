#include "../evaluator.hxx"
#include "../../common/utf8.hxx"
#include "../../common/unicode_category.hxx"
#include "regex_support.hxx"
#include <algorithm>
#include <cctype>
#include <stdexcept>

#include <pcre2.h>

namespace kex::interpreter {

namespace {

// Extended grapheme clusters (Unicode UAX #29) via PCRE2's `\X`, matching
// `PCRE2_UTF | PCRE2_UCP` — the same options regex.cxx pins for every other
// pattern, so a grapheme cluster here is the same one PCRE2/Erlang's `re`
// agree on elsewhere. `\r\n`, a base character with combining marks, and an
// emoji-plus-modifier sequence each make one cluster; `.chars` (codepoints)
// would give more than one for each of those. Backs both `graphemes` and
// `graphemeCount`, so the two always agree.
auto graphemeClusters(const std::string& text) -> std::vector<std::string> {
    static pcre2_code* pattern = [] {
        int errorCode = 0;
        PCRE2_SIZE errorOffset = 0;
        return pcre2_compile(
            reinterpret_cast<PCRE2_SPTR>("\\X"), 2, PCRE2_UTF | PCRE2_UCP, &errorCode, &errorOffset,
            nullptr);
    }();
    std::vector<std::string> clusters;
    // No PCRE2 build lacks `\X` support; this is defensive, not reachable.
    if (!pattern) {
        for (auto cp : utf8::decode(text)) {
            clusters.push_back(utf8::encode(cp));
        }
        return clusters;
    }

    pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(pattern, nullptr);
    PCRE2_SIZE offset = 0;
    while (offset < text.size()) {
        const int rc = pcre2_match(
            pattern, reinterpret_cast<PCRE2_SPTR>(text.data()), text.size(), offset, 0, matchData,
            nullptr);
        if (rc < 0) {
            break;
        }
        const PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
        const PCRE2_SIZE end = ovector[1] > offset ? ovector[1] : offset + 1;
        clusters.push_back(text.substr(offset, end - offset));
        offset = end;
    }
    pcre2_match_data_free(matchData);
    return clusters;
}

} // namespace

auto regexsupport::splitLiteral(
    const std::string& subject, const std::string& sep, int64_t limit, bool trim)
    -> std::vector<ValuePtr> {
    std::vector<ValuePtr> fields;
    // Every field is kept, so "" is one empty field and "a,b,," ends in two,
    // unless `trim` asks for the empty ones to go. An empty field dropped by
    // `trim` does not count toward `limit`.
    auto keep = [&fields, trim](std::string text) {
        if (!trim || !text.empty()) {
            fields.push_back(Value::string(std::move(text)));
        }
    };
    auto capped = [limit, &fields] {
        return limit > 0 && static_cast<int64_t>(fields.size()) >= limit - 1;
    };
    size_t start = 0;
    if (sep.empty()) {
        // One field per CHARACTER, not per byte: splitting on "" is the
        // string form of `.chars`, and a byte loop cut "é" in half.
        while (start < subject.size() && !capped()) {
            auto width = utf8::sequenceLength(subject, start);
            fields.push_back(Value::string(subject.substr(start, width)));
            start += width;
        }
        if (start < subject.size()) {
            fields.push_back(Value::string(subject.substr(start)));
        }
        return fields;
    }
    size_t pos = 0;
    while (!capped() && (pos = subject.find(sep, start)) != std::string::npos) {
        keep(subject.substr(start, pos - start));
        start = pos + sep.size();
    }
    keep(subject.substr(start));
    return fields;
}

auto Evaluator::registerStringBuiltins() -> void {
    defineModule("String");
    defineModule("Char");
    defineModule("Bool");
    defineModule("Atom");
    defineIntrinsic("Atom.from", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto* text = args.empty() ? nullptr : std::get_if<StringValue>(&args[0]->data);
        return Value::atom(text ? text->value : std::string{});
    });
    defineIntrinsic("Atom.name", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto* atom = args.empty() ? nullptr : std::get_if<AtomValue>(&args[0]->data);
        return Value::string(atom ? atom->name : std::string{});
    });

    // Unicode categories, tested on the FULL codepoint (see
    // src/common/unicode_category.hxx). std::isalpha and friends take a byte,
    // so a codepoint above 255 had to be truncated to reach them — 'ő'
    // (U+0151) truncated to 0x51, which is 'Q'.
    auto isLetter = [](char32_t c) {
        return utf8::categories::inRanges(utf8::categories::letterRanges, c);
    };

    auto regCharPredicate =
        [this](const std::string& publicName, const std::string& intrinsicName, NativeFunc fn) {
            definePublic(publicName, fn);
            defineIntrinsic("Char." + intrinsicName, std::move(fn));
        };

    // Kex.Intrinsic.String.chars — the string's characters as a [Char].
    // Backs the prelude's String `chars` (src/stdlib/string.kex).
    defineIntrinsic("String.chars", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::list({});
        }
        const auto& cps = cachedCodepoints(*str);
        std::vector<ValuePtr> elems;
        elems.reserve(cps.size());
        for (auto cp : cps) {
            elems.push_back(Value::character(cp));
        }
        return Value::list(std::move(elems));
    });

    // Kex.Intrinsic.String.fromChars — the String of a [Char], the way back
    // from `chars` for the String functions that work on the characters.
    defineIntrinsic("String.fromChars", [](std::vector<ValuePtr> args) -> ValuePtr {
        std::string text;
        if (auto* list = args.empty() ? nullptr : std::get_if<ListValue>(&args[0]->data)) {
            for (const auto& element : list->elements) {
                if (auto* c = std::get_if<CharValue>(&element->data)) {
                    text += utf8::encode(c->value);
                }
            }
        }
        return Value::string(std::move(text));
    });

    // The String operations that need no list of its characters, over the
    // codepoints the String caches: what a scanner calls in a loop.
    const auto text = [](const std::vector<ValuePtr>& args) -> const StringValue& {
        static const StringValue empty{};
        auto* str = args.empty() ? nullptr : std::get_if<StringValue>(&args[0]->data);
        return str ? *str : empty;
    };
    defineIntrinsic("String.count", [text](std::vector<ValuePtr> args) -> ValuePtr {
        return Value::integer(static_cast<int64_t>(cachedCodepoints(text(args)).size()));
    });
    defineIntrinsic("String.take", [text](std::vector<ValuePtr> args) -> ValuePtr {
        const auto& cps = cachedCodepoints(text(args));
        const auto n = args.size() < 2 ? 0 : clampedCount(args[1], cps.size());
        return Value::string(utf8::encodeAll({cps.begin(), cps.begin() + n}));
    });
    defineIntrinsic("String.drop", [text](std::vector<ValuePtr> args) -> ValuePtr {
        const auto& cps = cachedCodepoints(text(args));
        const auto n = args.size() < 2 ? 0 : clampedCount(args[1], cps.size());
        return Value::string(utf8::encodeAll({cps.begin() + n, cps.end()}));
    });
    // The character at a 0-based index, in `Just`, or `None` past either end.
    defineIntrinsic("String.at", [text](std::vector<ValuePtr> args) -> ValuePtr {
        const auto& cps = cachedCodepoints(text(args));
        auto* idx = args.size() < 2 ? nullptr : std::get_if<IntValue>(&args[1]->data);
        if (!idx || idx->value < 0 || static_cast<size_t>(idx->value) >= cps.size()) {
            return Value::none();
        }
        return Value::just(Value::character(cps[static_cast<size_t>(idx->value)]));
    });

    // A cursor's view of a String by byte offset, for `Parsing.Input`: the
    // Char whose encoding starts at `offset`, or None at or past the end.
    // `at` counts characters from the start, which BEAM can only do by
    // walking the binary, so a parser calling it per character was quadratic
    // there (kexhq/kex#852).
    defineIntrinsic("String.charAtByte", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto* str = args.empty() ? nullptr : std::get_if<StringValue>(&args[0]->data);
        auto* offset = args.size() < 2 ? nullptr : std::get_if<IntValue>(&args[1]->data);
        if (!str || !offset || offset->value < 0 ||
            static_cast<size_t>(offset->value) >= str->value.size()) {
            return Value::none();
        }
        const auto at = static_cast<size_t>(offset->value);
        const auto width = utf8::sequenceLength(str->value, at);
        const auto decoded = utf8::decode(std::string_view(str->value).substr(at, width));
        return decoded.empty() ? Value::none() : Value::just(Value::character(decoded.front()));
    });

    // The text of `count` bytes from byte offset `from`, clamped to the
    // string, for `Parsing.Input`. A cursor only passes offsets on character
    // boundaries, which it got from `charAtByte`, so the slice is whole text.
    defineIntrinsic("String.byteSlice", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto* str = args.empty() ? nullptr : std::get_if<StringValue>(&args[0]->data);
        auto* from = args.size() < 2 ? nullptr : std::get_if<IntValue>(&args[1]->data);
        auto* count = args.size() < 3 ? nullptr : std::get_if<IntValue>(&args[2]->data);
        if (!str || !from || !count) {
            return Value::string("");
        }
        const auto size = static_cast<int64_t>(str->value.size());
        const auto start = std::min(std::max(from->value, int64_t{0}), size);
        const auto take = std::min(std::max(count->value, int64_t{0}), size - start);
        return Value::string(
            str->value.substr(static_cast<size_t>(start), static_cast<size_t>(take)));
    });

    // c.digit? -> Bool — true for '0'..'9'. UFCS-callable on a Char.
    // Throws for a non-Char receiver rather than silently answering
    // `false` — "hello".digit? or 5.digit? are caller bugs, not "no".
    regCharPredicate("digit?", "is_digit", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            throw ProgramError("digit? expects a Char, got no argument");
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            throw ProgramError("digit? expects a Char, got " + args[0]->typeName());
        }
        return Value::boolean(c->value >= '0' && c->value <= '9');
    });

    regCharPredicate("alpha?", "is_alpha", [isLetter](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            throw ProgramError("alpha? expects a Char, got no argument");
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            throw ProgramError("alpha? expects a Char, got " + args[0]->typeName());
        }
        return Value::boolean(isLetter(c->value));
    });

    regCharPredicate("letter?", "is_letter", [isLetter](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            throw ProgramError("letter? expects a Char, got no argument");
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            throw ProgramError("letter? expects a Char, got " + args[0]->typeName());
        }
        return Value::boolean(isLetter(c->value));
    });

    regCharPredicate("upper?", "is_upper", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            throw ProgramError("upper? expects a Char, got no argument");
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            throw ProgramError("upper? expects a Char, got " + args[0]->typeName());
        }
        return Value::boolean(utf8::categories::inRanges(utf8::categories::upperRanges, c->value));
    });

    regCharPredicate("lower?", "is_lower", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            throw ProgramError("lower? expects a Char, got no argument");
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            throw ProgramError("lower? expects a Char, got " + args[0]->typeName());
        }
        return Value::boolean(utf8::categories::inRanges(utf8::categories::lowerRanges, c->value));
    });

    regCharPredicate("space?", "is_space", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            throw ProgramError("space? expects a Char, got no argument");
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            throw ProgramError("space? expects a Char, got " + args[0]->typeName());
        }
        return Value::boolean(utf8::categories::inRanges(utf8::categories::spaceRanges, c->value));
    });

    defineIntrinsic("Char.codepoint", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(0);
        }
        auto* c = std::get_if<CharValue>(&args[0]->data);
        if (!c) {
            return Value::integer(0);
        }
        // The full codepoint, not a byte: `'日'.codepoint` is 26085.
        return Value::integer(static_cast<int64_t>(c->value));
    });

    // A String has two views: `chars` is the TEXT view (codepoints) and
    // `bytes` is the STORAGE view (the UTF-8 encoding). Kex code needed
    // `BEAM.erlang.binary_to_list` to reach the latter.
    defineIntrinsic("String.bytes", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::list({});
        }
        std::vector<ValuePtr> out;
        out.reserve(str->value.size());
        for (unsigned char byte : str->value) {
            out.push_back(Value::integer(static_cast<int64_t>(byte)));
        }
        return Value::list(std::move(out));
    });

    // The same STORAGE view, without materialising it. `bytes` builds a list,
    // so `s.bytes.count` on a megabyte costs a million values just to answer a
    // number; this reads the buffer directly. Written for a driver handing
    // back a BLOB (docs/sql-types-plan.md, "Bytes"), where the whole point is
    // not to walk the payload. Indexing and slicing bytes is Binary's
    // (`s.to(Binary)`): a cut through a character would make a String that
    // is not UTF-8.
    defineIntrinsic("String.byteSize", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(0);
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        return Value::integer(str ? static_cast<int64_t>(str->value.size()) : 0);
    });

    // Kex.Intrinsic.String.graphemeCount — backs the prelude's
    // `graphemeCount` (src/stdlib/string.kex), distinct from `count`
    // (codepoints, via Kex.Intrinsic.List.length).
    defineIntrinsic("String.graphemeCount", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(0);
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::integer(0);
        }
        return Value::integer(static_cast<int64_t>(graphemeClusters(str->value).size()));
    });

    // Kex.Intrinsic.String.graphemes — the extended grapheme clusters, each
    // as a String. Every other String function works on codepoints.
    defineIntrinsic("String.graphemes", [](std::vector<ValuePtr> args) -> ValuePtr {
        std::vector<ValuePtr> clusters;
        auto* str = args.empty() ? nullptr : std::get_if<StringValue>(&args[0]->data);
        if (str) {
            for (auto& cluster : graphemeClusters(str->value)) {
                clusters.push_back(Value::string(std::move(cluster)));
            }
        }
        return Value::list(std::move(clusters));
    });

    // Ok(String), or Error(InvalidUtf8(offset)) at the first byte that is not
    // part of well-formed UTF-8: FileHandle's ReadError, as a text read
    // reports it. A String is UTF-8 TEXT, so arbitrary bytes are not a String,
    // and they are never turned into replacement characters. A value outside
    // 0..255 is no byte at all, and is reported at its own offset.
    defineIntrinsic("String.fromBytes", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto invalidAt = [](size_t offset) {
            return Value::error(
                Value::variant(
                    "InvalidUtf8", "ReadError", {Value::integer(static_cast<int64_t>(offset))}));
        };
        auto* list = args.empty() ? nullptr : std::get_if<ListValue>(&args[0]->data);
        if (!list) {
            return invalidAt(0);
        }
        std::string out;
        out.reserve(list->elements.size());
        for (const auto& element : list->elements) {
            auto* byte = std::get_if<IntValue>(&element->data);
            if (!byte || byte->value < 0 || byte->value > 255) {
                return invalidAt(out.size());
            }
            out += static_cast<char>(byte->value);
        }
        if (auto offset = utf8::invalidOffset(out)) {
            return invalidAt(*offset);
        }
        return Value::ok(Value::string(std::move(out)));
    });

    defineIntrinsic("String.fromCodepoint", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto* value = std::get_if<IntValue>(&args[0]->data);
        if (!value) {
            return Value::none();
        }
        const auto cp = value->value;
        if (cp < 0 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
            return Value::none();
        }

        std::string result;
        if (cp <= 0x7f) {
            result.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7ff) {
            result.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            result.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else if (cp <= 0xffff) {
            result.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            result.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            result.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            result.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
        return Value::just(Value::string(std::move(result)));
    });

    defineIntrinsic("String.startsWith?", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::boolean(false);
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        auto* pre = std::get_if<StringValue>(&args[1]->data);
        if (!str || !pre) {
            return Value::boolean(false);
        }
        return Value::boolean(str->value.starts_with(pre->value));
    });

    defineIntrinsic("String.endsWith?", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::boolean(false);
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        auto* suf = std::get_if<StringValue>(&args[1]->data);
        if (!str || !suf) {
            return Value::boolean(false);
        }
        return Value::boolean(str->value.ends_with(suf->value));
    });

    defineIntrinsic("String.contains?", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::boolean(false);
        }
        // String.contains?(substr)
        auto* str = std::get_if<StringValue>(&args[0]->data);
        auto* sub = std::get_if<StringValue>(&args[1]->data);
        if (str && sub) {
            return Value::boolean(str->value.find(sub->value) != std::string::npos);
        }
        // [A].contains?(elem)
        auto* list = std::get_if<ListValue>(&args[0]->data);
        if (list) {
            for (const auto& elem : list->elements) {
                if (valuesEqual(elem, args[1])) {
                    return Value::boolean(true);
                }
            }
            return Value::boolean(false);
        }
        // Range.contains?(n)
        if (auto* range = std::get_if<RangeValue>(&args[0]->data)) {
            if (range->step != 1) {
                // Stepped or descending: one of the values the step reaches.
                int64_t code = 0;
                if (auto* i = std::get_if<IntValue>(&args[1]->data); i && !range->isChar) {
                    code = i->value;
                } else if (auto* c = std::get_if<CharValue>(&args[1]->data); c && range->isChar) {
                    code = static_cast<int64_t>(c->value);
                } else {
                    return Value::boolean(false);
                }
                const auto offset = code - range->start;
                const auto towardsEnd = range->step > 0 ? code <= range->end : code >= range->end;
                return Value::boolean(
                    offset % range->step == 0 && offset / range->step >= 0 && towardsEnd);
            }
            if (auto* i = std::get_if<IntValue>(&args[1]->data)) {
                return Value::boolean(i->value >= range->start && i->value <= range->end);
            }
            if (auto* c = std::get_if<CharValue>(&args[1]->data)) {
                return Value::boolean(
                    range->isChar && static_cast<int64_t>(c->value) >= range->start &&
                    static_cast<int64_t>(c->value) <= range->end);
            }
        }
        return Value::boolean(false);
    });

    // Kex.Intrinsic.String.lines — backs `lines` (src/stdlib/string.kex): the
    // fields between `\n`s, each without a trailing `\r`, and without the
    // empty field after a final newline. The BEAM does the same in one pass
    // (kex_intrinsic_string:lines/1).
    defineIntrinsic("String.lines", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto* str = args.empty() ? nullptr : std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::list({});
        }
        const std::string& text = str->value;
        std::vector<ValuePtr> lines;
        std::size_t start = 0;
        while (true) {
            const auto end = text.find('\n', start);
            auto line =
                text.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (end == std::string::npos) {
                if (!line.empty()) {
                    lines.push_back(Value::string(std::move(line)));
                }
                break;
            }
            lines.push_back(Value::string(std::move(line)));
            start = end + 1;
        }
        return Value::list(std::move(lines));
    });

    defineIntrinsic("String.split", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::list({});
        }

        // A Regex separator dispatches to the regex engine, so `str.split(re)`
        // and `str.split(",")` share this one UFCS name. Constructing a Regex
        // requires `using Regex`, so this path is unreachable without it.
        int64_t limit = 0;
        if (args.size() >= 3) {
            if (auto* i = std::get_if<IntValue>(&args[2]->data)) {
                limit = i->value;
            }
        }
        bool trim = false;
        if (args.size() >= 4) {
            if (auto* b = std::get_if<BoolValue>(&args[3]->data)) {
                trim = b->value;
            }
        }
        if (args.size() >= 2 && regexsupport::isRegex(args[1])) {
            if (auto fields = regexsupport::split(str->value, args[1], limit, trim)) {
                return Value::list(std::move(*fields));
            }
            return Value::list({});
        }

        if (args.size() >= 2) {
            auto* sep = std::get_if<StringValue>(&args[1]->data);
            return Value::list(
                regexsupport::splitLiteral(str->value, sep ? sep->value : "", limit, trim));
        }

        // No separator: the words, on runs of whitespace (what
        // `Char.space?` and `trim` call whitespace), with no empty fields.
        std::vector<ValuePtr> words;
        auto codepoints = utf8::decode(str->value);
        auto space = [](char32_t cp) {
            return utf8::categories::inRanges(utf8::categories::spaceRanges, cp);
        };
        auto at = codepoints.begin();
        while (true) {
            at = std::find_if_not(at, codepoints.end(), space);
            if (at == codepoints.end()) {
                break;
            }
            auto end = std::find_if(at, codepoints.end(), space);
            words.push_back(Value::string(utf8::encodeAll({at, end})));
            at = end;
        }
        return Value::list(std::move(words));
    });

    defineIntrinsic("String.replace", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 3) {
            return Value::string("");
        }
        auto* source = std::get_if<StringValue>(&args[0]->data);
        auto* pattern = std::get_if<StringValue>(&args[1]->data);
        auto* replacement = std::get_if<StringValue>(&args[2]->data);
        if (!source || !pattern || !replacement) {
            return Value::string("");
        }

        std::string result;
        if (pattern->value.empty()) {
            // Ruby-style empty-pattern replacement: insert at every Unicode
            // scalar boundary, including before the first and after the last.
            result.reserve(
                source->value.size() + replacement->value.size() * (source->value.size() + 1));
            result += replacement->value;
            for (size_t offset = 0; offset < source->value.size();) {
                const auto lead = static_cast<unsigned char>(source->value[offset]);
                size_t width = lead < 0x80             ? 1
                               : (lead & 0xE0) == 0xC0 ? 2
                               : (lead & 0xF0) == 0xE0 ? 3
                               : (lead & 0xF8) == 0xF0 ? 4
                                                       : 1;
                width = std::min(width, source->value.size() - offset);
                result.append(source->value, offset, width);
                result += replacement->value;
                offset += width;
            }
            return Value::string(std::move(result));
        }

        size_t start = 0;
        while (true) {
            auto match = source->value.find(pattern->value, start);
            if (match == std::string::npos) {
                result.append(source->value, start);
                break;
            }
            result.append(source->value, start, match - start);
            result += replacement->value;
            start = match + pattern->value.size();
        }
        return Value::string(std::move(result));
    });

    // Whitespace is what `Char.space?` says it is, so the trims and the
    // predicate never disagree (NBSP, U+2028, ... included).
    auto trimmed = [](const std::vector<ValuePtr>& args, bool front, bool back) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::string("");
        }
        auto cps = utf8::decode(str->value);
        auto space = [](char32_t cp) {
            return utf8::categories::inRanges(utf8::categories::spaceRanges, cp);
        };
        auto first = front ? std::find_if_not(cps.begin(), cps.end(), space) : cps.begin();
        auto last =
            back ? std::find_if_not(cps.rbegin(), std::make_reverse_iterator(first), space).base()
                 : cps.end();
        return Value::string(utf8::encodeAll({first, last}));
    };
    defineIntrinsic("String.trim", [trimmed](std::vector<ValuePtr> args) -> ValuePtr {
        return trimmed(args, true, true);
    });
    defineIntrinsic("String.trimStart", [trimmed](std::vector<ValuePtr> args) -> ValuePtr {
        return trimmed(args, true, false);
    });
    defineIntrinsic("String.trimEnd", [trimmed](std::vector<ValuePtr> args) -> ValuePtr {
        return trimmed(args, false, true);
    });

    // String.find(s, sub) -> Integer?  (codepoint index of the first match)
    defineIntrinsic("String.find", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::none();
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        auto* sub = std::get_if<StringValue>(&args[1]->data);
        if (!str || !sub) {
            return Value::none();
        }
        auto pos = str->value.find(sub->value);
        if (pos == std::string::npos) {
            return Value::none();
        }
        auto index = utf8::decode(std::string_view(str->value).substr(0, pos)).size();
        return Value::just(Value::integer(static_cast<int64_t>(index)));
    });

    defineIntrinsic("String.upperCase", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        // Char -> Char (so map(&.upperCase) on a String round-trips back to String)
        if (auto* cv = std::get_if<CharValue>(&args[0]->data)) {
            return Value::character(utf8::toUpper(cv->value));
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::string("");
        }
        return Value::string(utf8::toUpper(str->value));
    });

    defineIntrinsic("String.lowerCase", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        // Char -> Char (so map(&.lowerCase) on a String round-trips back to String)
        if (auto* cv = std::get_if<CharValue>(&args[0]->data)) {
            return Value::character(utf8::toLower(cv->value));
        }
        auto* str = std::get_if<StringValue>(&args[0]->data);
        if (!str) {
            return Value::string("");
        }
        return Value::string(utf8::toLower(str->value));
    });
}

} // namespace kex::interpreter
