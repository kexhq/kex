#include "value.hxx"
#include "../common/stack_guard.hxx"
#include "../common/mangle.hxx"
#include "../common/well_known.hxx"
#include "../common/color.hxx"
#include "../common/name_case.hxx"
#include "../common/string_utils.hxx"
#include "../common/utf8.hxx"
#include <algorithm>
#include <utility>
#include <charconv>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_set>
#include <optional>

namespace kex::interpreter {

auto cachedCodepoints(const StringValue& s) -> const std::vector<char32_t>& {
    if (!s.codepointCache) {
        s.codepointCache = std::make_shared<std::vector<char32_t>>(utf8::decode(s.value));
    }
    return *s.codepointCache;
}

namespace {

// `std::to_string` is `%f`: six decimals, no exponent. That silently printed
// every float below ~1e-7 as "0.0" and truncated the rest (pi came out
// "3.141593"), so a literal like `345e-22` could not survive a round trip
// through display. What follows renders the *shortest* digit string that
// reads back as the same double.
//
// runtime/src/kex_io.erl's format_float/1 implements this same algorithm
// digit for digit — the two must agree, since the spec suite diffs walker
// output against BEAM output. Neither side can just use its platform's
// default float formatting: `to_chars` shortest renders 2000000.0 as
// "2e+06" and Erlang's `float_to_list(X, [short])` renders it "2.0e6".
auto formatFloat(double v) -> std::string {
    // Unreachable from Kex code — nonFiniteFloatError makes producing either
    // value an error. Kept so a NaN arriving from a future intrinsic that
    // forgets the check prints as itself instead of as garbage digits.
    if (std::isnan(v)) {
        return "NaN";
    }
    if (std::isinf(v)) {
        return v < 0 ? "-Infinity" : "Infinity";
    }
    if (v == 0.0) {
        return std::signbit(v) ? "-0.0" : "0.0";
    }

    char buf[64];
    auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::scientific);
    std::string s(buf, end);

    bool neg = s[0] == '-';
    if (neg) {
        s.erase(0, 1);
    }

    // Reduce to `digits * 10^power`, the one shape both backends agree on
    // regardless of how their shortest-round-trip primitive spelled it.
    auto epos = s.find('e');
    std::string mantissa = s.substr(0, epos);
    int power = std::stoi(s.substr(epos + 1));
    auto dot = mantissa.find('.');
    if (dot != std::string::npos) {
        power -= static_cast<int>(mantissa.size() - dot - 1);
        mantissa.erase(dot, 1);
    }
    // Canonicalize, so "20 * 10^5" and "2 * 10^6" render identically.
    while (mantissa.size() > 1 && mantissa.back() == '0') {
        mantissa.pop_back();
        power++;
    }

    // Plain notation over the range people actually read as a number,
    // exponent form outside it.
    double mag = std::fabs(v);
    std::string sign = neg ? "-" : "";
    if (mag < 1e-4 || mag >= 1e16) {
        std::string frac = mantissa.size() > 1 ? mantissa.substr(1) : "0";
        int exponent = power + static_cast<int>(mantissa.size()) - 1;
        return sign + mantissa.substr(0, 1) + "." + frac + "e" + std::to_string(exponent);
    }

    if (power >= 0) {
        // Whole number — keep it visibly a float ("2" -> "2000000.0").
        return sign + mantissa + std::string(power, '0') + ".0";
    }
    auto shift = static_cast<size_t>(-power);
    if (mantissa.size() > shift) {
        return sign + mantissa.substr(0, mantissa.size() - shift) + "." +
               mantissa.substr(mantissa.size() - shift);
    }
    return sign + "0." + std::string(shift - mantissa.size(), '0') + mantissa;
}

} // namespace

StreamCell::~StreamCell() {
    // Walk the chain releasing cell by cell rather than letting each tail's
    // destructor call the next one's. `use_count() == 1` stops the walk the
    // moment a cell is still reachable from somewhere else — a stream someone
    // holds a later cell of (any `drop`) must survive its head being dropped.
    auto next = std::move(tail);
    while (next && next.use_count() == 1) {
        auto following = std::move(next->tail);
        next.reset();
        next = std::move(following);
    }
}

auto forceStream(const StreamCellPtr& cell) -> StreamCell* {
    if (!cell) {
        return nullptr; // a null cell is the end of the stream
    }
    if (!cell->forced) {
        cell->forced = true; // set first: a thunk that re-enters its own
                             // cell sees the end rather than looping
        auto thunk = std::move(cell->thunk);
        cell->thunk = nullptr; // release what it captured
        if (thunk) {
            auto [head, tail] = thunk();
            cell->head = std::move(head);
            cell->tail = std::move(tail);
        }
    }
    return cell->head ? cell.get() : nullptr;
}

auto feedOwnerHook() -> std::function<std::function<bool()>()>& {
    static std::function<std::function<bool()>()> hook;
    return hook;
}

auto feedSpent(const std::shared_ptr<FeedState>& state) -> bool {
    if (state && !state->spent && state->ownerAlive && !state->ownerAlive()) {
        state->spent = true;
        state->pull = nullptr;
    }
    return !state || state->spent;
}

auto pullFeed(const std::shared_ptr<FeedState>& state) -> ValuePtr {
    if (feedSpent(state)) {
        return nullptr;
    }
    auto value = state->pull ? state->pull() : nullptr;
    if (!value) {
        // Latch at the end and drop the source, so a spent feed holds no file
        // handle open and a second `each` over it is a no-op rather than a
        // second traversal.
        state->spent = true;
        state->pull = nullptr;
    }
    return value;
}

auto Value::none() -> ValuePtr {
    return std::make_shared<Value>(Value{VariantValue{"None", "Optional", {}, {"X"}, {}}});
}

auto Value::isNone() const -> bool {
    auto* v = std::get_if<VariantValue>(&data);
    return v && v->tag == "None" && v->args.empty();
}

auto Value::unit() -> ValuePtr {
    return std::make_shared<Value>(Value{UnitValue{}});
}

auto Value::integer(int64_t v) -> ValuePtr {
    return std::make_shared<Value>(Value{IntValue{v}});
}

auto Value::bigInteger(mpz_class v) -> ValuePtr {
    return std::make_shared<Value>(Value{BigIntValue{std::move(v)}});
}

auto nearestDouble(const mpz_class& n) -> double {
    constexpr std::size_t kMantissa = std::numeric_limits<double>::digits; // 53
    const std::size_t bits = mpz_sizeinbase(n.get_mpz_t(), 2);
    if (bits <= kMantissa) {
        return n.get_d(); // exact
    }
    // The 53 bits a Float keeps and the one after them, then whether any
    // bit below those is set: enough to round to nearest, ties to even.
    const mpz_class magnitude = abs(n);
    const std::size_t shift = bits - (kMantissa + 1);
    const mpz_class top = magnitude >> shift;
    // Two halves, since an `unsigned long` is 32 bits on some targets (wasm).
    std::uint64_t kept = (std::uint64_t{mpz_class(top >> 32).get_ui()} << 32) |
                         std::uint64_t{mpz_class(top & 0xffffffffU).get_ui()};
    const bool half = (kept & 1U) != 0;
    kept >>= 1;
    const bool below = mpz_scan1(magnitude.get_mpz_t(), 0) < shift;
    if (half && (below || (kept & 1U) != 0)) {
        kept += 1; // 2^53 at most, still exact
    }
    const double rounded = std::ldexp(static_cast<double>(kept), static_cast<int>(shift + 1));
    return sgn(n) < 0 ? -rounded : rounded;
}

auto compareIntegerFloat(const mpz_class& integer, double number) -> std::partial_ordering {
    if (std::isnan(number)) {
        return std::partial_ordering::unordered;
    }
    if (std::isinf(number)) {
        return number > 0 ? std::partial_ordering::less : std::partial_ordering::greater;
    }
    constexpr double kLossless = 9007199254740992.0; // 2^53, as erts_cmp has it
    if (std::fabs(number) >= kLossless) {
        return cmp(integer, mpz_class(number)) <=> 0; // mpz_set_d: exact for a whole number
    }
    return nearestDouble(integer) <=> number;
}

auto asInteger(const ValuePtr& v) -> std::optional<mpz_class> {
    // Deliberately NOT `mpz_class(static_cast<long>(i->value))`: `long` is
    // 64-bit on every native LP64 target this project has ever built on
    // (macOS/Linux), but wasm32 has a 32-bit `long` — that cast would
    // silently truncate any
    // IntValue outside 32-bit range before it ever reached GMP. Round-
    // tripping through decimal string construction is slower but portable
    // regardless of the platform's `long` width, and Integer arithmetic
    // isn't a hot path here (the wasm build's GMP is already the slower
    // portable-C fallback, not hand-tuned assembly, for the same reason).
    if (auto* i = std::get_if<IntValue>(&v->data)) {
        return mpz_class(std::to_string(i->value));
    }
    if (auto* b = std::get_if<BigIntValue>(&v->data)) {
        return b->value;
    }
    return std::nullopt;
}

auto integerResult(mpz_class v) -> ValuePtr {
    // Same reasoning as asInteger: fits_slong_p()/get_si() are tied to the
    // platform's `long` width, not int64_t's — comparing against explicit
    // int64_t bounds (built once, via decimal string, so this doesn't
    // depend on `long` either) is the portable equivalent.
    static const mpz_class kInt64Min(std::to_string(INT64_MIN));
    static const mpz_class kInt64Max(std::to_string(INT64_MAX));
    if (v >= kInt64Min && v <= kInt64Max) {
        return Value::integer(std::stoll(v.get_str()));
    }
    return Value::bigInteger(std::move(v));
}

auto nonFiniteFloatError(double v, const std::string& what) -> std::optional<std::string> {
    if (std::isnan(v)) {
        return what + ": undefined result (NaN)";
    }
    if (std::isinf(v)) {
        return what + ": result overflowed (" + (v < 0 ? "-Infinity" : "Infinity") + ")";
    }
    return std::nullopt;
}

auto parseIntegerInBase(const std::string& text, int base) -> std::optional<mpz_class> {
    if (base < 2 || base > 36) {
        return std::nullopt;
    }
    if (text.empty()) {
        return std::nullopt;
    }
    // mpz_set_str is lenient about embedded whitespace and would accept
    // " 1 2 " as 12; the digit check keeps it to exactly what Kex accepts.
    size_t i = (text[0] == '+' || text[0] == '-') ? 1 : 0;
    if (i == text.size()) {
        return std::nullopt;
    }
    for (size_t d = i; d < text.size(); d++) {
        int value;
        char c = text[d];
        if (c >= '0' && c <= '9') {
            value = c - '0';
        } else if (c >= 'a' && c <= 'z') {
            value = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'Z') {
            value = c - 'A' + 10;
        } else {
            return std::nullopt;
        }
        if (value >= base) {
            return std::nullopt;
        }
    }
    // mpz_set_str reads a "-" but not a "+".
    mpz_class out;
    if (mpz_set_str(out.get_mpz_t(), text.c_str() + (text[0] == '+' ? 1 : 0), base) != 0) {
        return std::nullopt;
    }
    return out;
}

auto Value::floating(double v) -> ValuePtr {
    return std::make_shared<Value>(Value{FloatValue{v}});
}

auto refuseOversizedAtCompileTime(std::size_t bytes) -> void {
    if (t_compileTimeBudget && bytes > CompileTimeBudget::kMaxValue) {
        throw ProgramError(
            "a value of more than " + std::to_string(CompileTimeBudget::kMaxValue >> 20) +
            " MiB is past what compile-time evaluation may build");
    }
}

auto chargeCompileTime(std::size_t bytes) -> void {
    if (!t_compileTimeBudget) {
        return;
    }
    refuseOversizedAtCompileTime(bytes);
    t_compileTimeBudget->built += bytes;
    if (t_compileTimeBudget->built > CompileTimeBudget::kMaxTotal) {
        throw ProgramError(
            "compile-time evaluation built more than " +
            std::to_string(CompileTimeBudget::kMaxTotal >> 20) + " MiB of values");
    }
}

auto Value::string(std::string v) -> ValuePtr {
    chargeCompileTime(v.size());
    return std::make_shared<Value>(Value{StringValue{std::move(v)}});
}

auto Value::binary(std::vector<uint8_t> v) -> ValuePtr {
    chargeCompileTime(v.size());
    return std::make_shared<Value>(Value{BinaryValue{std::move(v)}});
}

auto Value::character(char32_t v) -> ValuePtr {
    return std::make_shared<Value>(Value{CharValue{v}});
}

auto Value::boolean(bool v) -> ValuePtr {
    return std::make_shared<Value>(Value{BoolValue{v}});
}

auto Value::atom(std::string name) -> ValuePtr {
    registerAtom(name);
    return std::make_shared<Value>(Value{AtomValue{std::move(name)}});
}

auto Value::variant(
    std::string tag,
    std::string parentType,
    std::vector<ValuePtr> args,
    std::vector<std::string> typeParams,
    std::vector<int> argParamIndex) -> ValuePtr {
    return std::make_shared<Value>(Value{VariantValue{
        std::move(tag), std::move(parentType), std::move(args), std::move(typeParams),
        std::move(argParamIndex)}});
}

auto Value::just(ValuePtr inner) -> ValuePtr {
    return variant("Just", "Optional", {std::move(inner)}, {"T"}, {0});
}

auto Value::ok(ValuePtr inner) -> ValuePtr {
    return variant("Ok", "Result", {std::move(inner)}, {"T", "E"}, {0});
}

auto Value::error(ValuePtr inner) -> ValuePtr {
    return variant("Error", "Result", {std::move(inner)}, {"T", "E"}, {1});
}

auto Value::module(std::string name) -> ValuePtr {
    return std::make_shared<Value>(Value{ModuleValue{std::move(name)}});
}

auto Value::process(uint64_t pid, class Scheduler* scheduler) -> ValuePtr {
    return std::make_shared<Value>(Value{ProcessValue{pid, scheduler}});
}

auto Value::task(uint64_t pid, class Scheduler* scheduler) -> ValuePtr {
    return std::make_shared<Value>(Value{TaskValue{pid, scheduler}});
}

auto Value::server(uint64_t pid, class Scheduler* scheduler, int64_t timeoutMs) -> ValuePtr {
    return std::make_shared<Value>(Value{ServerValue{pid, scheduler, timeoutMs}});
}

auto Value::server(ServerValue handle) -> ValuePtr {
    return std::make_shared<Value>(Value{std::move(handle)});
}

auto Value::list(std::vector<ValuePtr> elems) -> ValuePtr {
    chargeCompileTime(elems.size() * sizeof(ValuePtr));
    return std::make_shared<Value>(Value{ListValue{ListElements(std::move(elems))}});
}

auto Value::sharedList(ListElements elems) -> ValuePtr {
    return std::make_shared<Value>(Value{ListValue{std::move(elems)}});
}

auto Value::tuple(std::vector<ValuePtr> elems) -> ValuePtr {
    if (elems.empty()) {
        return unit();
    }
    return std::make_shared<Value>(Value{TupleValue{std::move(elems)}});
}

auto Value::record(std::string type, std::unordered_map<std::string, ValuePtr> fields) -> ValuePtr {
    return std::make_shared<Value>(Value{RecordValue{std::move(type), std::move(fields)}});
}

auto Value::isTrue() const -> bool {
    if (isNone()) {
        return false;
    }
    return std::visit(
        [](const auto& v) -> bool {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, BoolValue>) {
                return v.value;
            }
            if constexpr (std::is_same_v<T, UnitValue>) {
                return false;
            }
            // A placeholder has no truth value: answering `true` here would send
            // compile-time evaluation down a branch the running program might not
            // take.
            if constexpr (std::is_same_v<T, PlaceholderValue>) {
                throw PlaceholderMisuse(v.name, "a condition");
            }
            return true;
        },
        data);
}

namespace {

struct RecordFieldOrders {
    std::mutex mutex;
    std::unordered_map<std::string, std::vector<std::string>> byType;
};

auto recordFieldOrders() -> RecordFieldOrders& {
    static RecordFieldOrders orders;
    return orders;
}

} // namespace

auto registerRecordFieldOrder(const std::string& typeName, std::vector<std::string> fields)
    -> void {
    auto& orders = recordFieldOrders();
    const std::lock_guard lock(orders.mutex);
    orders.byType[typeName] = std::move(fields);
}

namespace {

struct AtomTable {
    std::mutex mutex;
    std::unordered_set<std::string> names;
};

auto atomTable() -> AtomTable& {
    static AtomTable table;
    return table;
}

} // namespace

auto registerAtom(const std::string& name) -> void {
    auto& table = atomTable();
    const std::lock_guard lock(table.mutex);
    table.names.insert(name);
}

auto atomExists(const std::string& name) -> bool {
    auto& table = atomTable();
    const std::lock_guard lock(table.mutex);
    return table.names.contains(name);
}

auto recordFieldOrder(const RecordValue& record) -> std::vector<std::string> {
    std::vector<std::string> keys;
    keys.reserve(record.fields.size());
    {
        auto& orders = recordFieldOrders();
        const std::lock_guard lock(orders.mutex);
        if (const auto declared = orders.byType.find(record.typeName);
            declared != orders.byType.end()) {
            for (const auto& name : declared->second) {
                if (record.fields.contains(name)) {
                    keys.push_back(name);
                }
            }
        }
    }
    if (keys.size() == record.fields.size()) {
        return keys;
    }
    std::vector<std::string> rest;
    for (const auto& [key, _] : record.fields) {
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            rest.push_back(key);
        }
    }
    std::sort(rest.begin(), rest.end());
    keys.insert(keys.end(), rest.begin(), rest.end());
    return keys;
}

// An atom as it is written: bare when `:name` can spell it, else quoted
// (`:"two words"`), the lexer's lexAtom / lexQuotedAtom. A lowercase letter
// outside ASCII spells one too (`:árvíz`), as the lexer reads it, and so does
// an `@` inside the name (`:app@host`), which a node name needs. BEAM's
// kex_io:atom_literal/1 applies the same rule.
static auto atomLiteral(const std::string& name) -> std::string {
    const auto codepoints = utf8::decode(name);
    const bool bare = kex::startsLowercase(name) && name[0] != '_' && name.back() != '@' &&
                      name.find("@@") == std::string::npos &&
                      std::all_of(codepoints.begin(), codepoints.end(), [](char32_t c) {
                          if (c >= 0x80) {
                              return utf8::categories::inRanges(utf8::categories::letterRanges, c);
                          }
                          return std::isalnum(static_cast<int>(c)) || c == '_' || c == '@';
                      });
    if (bare) {
        return ":" + name;
    }
    return ":\"" + kex::escapedLiteral(name, '"') + "\"";
}

// A map literal writes an atom key bare — `{ a: 1 }` — so the key's own colon
// must not be doubled onto the `key: value` separator. Rendering it as `:a:`
// produced text the parser rejects, which defeats the point of `inspect`
// ("the type as it is written in source"). Returns the bare name for an atom
// key and nullptr for anything else, which renders as itself.
static auto atomKeyName(const ValuePtr& key) -> const std::string* {
    if (const auto* atom = std::get_if<AtomValue>(&key->data)) {
        return &atom->name;
    }
    return nullptr;
}

auto Value::toString() const -> std::string {
    ensureStackFor("print");
    // A compound value shows as it inspects: what it holds is written the way
    // inspect writes it, strings in quotes, so `"${["a"]}"` is `["a"]` and an
    // `Error(Bad("x"))` keeps its quotes. Only a value on its own shows as its
    // text (a String without quotes). BEAM's kex_io:to_string/1 is the same.
    if (std::holds_alternative<ListValue>(data) || std::holds_alternative<TupleValue>(data) ||
        std::holds_alternative<MapValue>(data) || std::holds_alternative<RecordValue>(data) ||
        (std::holds_alternative<VariantValue>(data) &&
         !std::get<VariantValue>(data).args.empty())) {
        struct Plain {
            bool saved = std::exchange(kex::color::enabled, false);
            ~Plain() {
                kex::color::enabled = saved;
            }
        } plain;
        return inspect(true);
    }
    return std::visit(
        [](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            // Before anything else: text is the one thing a placeholder must never
            // produce, since the result would be baked into the emitted program.
            if constexpr (std::is_same_v<T, PlaceholderValue>) {
                throw PlaceholderMisuse(v.name, "converting it to text");
            } else if constexpr (std::is_same_v<T, UnitValue>) {
                return "()";
            } else if constexpr (std::is_same_v<T, IntValue>) {
                return std::to_string(v.value);
            } else if constexpr (std::is_same_v<T, BigIntValue>) {
                return v.value.get_str();
            } else if constexpr (std::is_same_v<T, FloatValue>) {
                return formatFloat(v.value);
            } else if constexpr (std::is_same_v<T, StringValue>) {
                return v.value;
            } else if constexpr (std::is_same_v<T, BinaryValue>) {
                return "#Binary<" + std::to_string(v.bytes.size()) + " bytes>";
            } else if constexpr (std::is_same_v<T, CharValue>) {
                return utf8::encode(v.value);
            } else if constexpr (std::is_same_v<T, BoolValue>) {
                return v.value ? "true" : "false";
            } else if constexpr (std::is_same_v<T, AtomValue>) {
                return atomLiteral(v.name);
            } else if constexpr (std::is_same_v<T, VariantValue>) {
                if (v.args.empty()) {
                    return v.tag;
                }
                std::string result = v.tag + "(";
                for (size_t i = 0; i < v.args.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += v.args[i]->toString();
                }
                return result + ")";
            } else if constexpr (std::is_same_v<T, ModuleValue>) {
                return v.name;
            } else if constexpr (std::is_same_v<T, ProcessValue>) {
                return "#Process<" + std::to_string(v.pid) + ">";
            } else if constexpr (std::is_same_v<T, TaskValue>) {
                return "#Task<" + std::to_string(v.pid) + ">";
            } else if constexpr (std::is_same_v<T, ServerValue>) {
                return "#Server<" + (v.name.empty() ? std::to_string(v.pid) : v.name) + ">";
            } else if constexpr (std::is_same_v<T, ListValue>) {
                // A [Char] prints as the list it is, so `"hi".chars` is visibly
                // a conversion rather than looking like a no-op.
                std::string result = "[";
                for (size_t i = 0; i < v.elements.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += v.elements[i]->toString();
                }
                return result + "]";
            } else if constexpr (std::is_same_v<T, TupleValue>) {
                std::string result = "(";
                for (size_t i = 0; i < v.elements.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += v.elements[i]->toString();
                }
                return result + ")";
            } else if constexpr (std::is_same_v<T, MapValue>) {
                auto entries = v.entries;
                std::ranges::stable_sort(entries, keyBefore, &std::pair<ValuePtr, ValuePtr>::first);
                if (entries.empty()) {
                    return "{}";
                }
                std::string result = "{ ";
                for (size_t i = 0; i < entries.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    const auto* atomKey = atomKeyName(entries[i].first);
                    result += (atomKey ? *atomKey : entries[i].first->toString()) + ": " +
                              entries[i].second->toString();
                }
                return result + " }";
            } else if constexpr (std::is_same_v<T, RangeValue>) {
                if (v.lower) {
                    return v.lower->toString() + ".." + v.upper->toString();
                }
                std::string bounds = v.isChar
                                         ? std::string("'") + static_cast<char>(v.start) + "'.." +
                                               "'" + static_cast<char>(v.end) + "'"
                                         : std::to_string(v.start) + ".." + std::to_string(v.end);
                // A stepped range shows as it is written: `(1..10).by(2)`.
                if (v.step != 1) {
                    return "(" + bounds + ").by(" + std::to_string(v.step) + ")";
                }
                return bounds;
            } else if constexpr (std::is_same_v<T, StreamValue>) {
                return "<Stream>";
            } else if constexpr (std::is_same_v<T, FeedValue>) {
                return v.state && v.state->spent ? "<Feed: spent>" : "<Feed>";
            } else if constexpr (std::is_same_v<T, FileHandleValue>) {
                return "<FileHandle: \"" + v.path + "\">";
            } else if constexpr (std::is_same_v<T, RecordValue>) {
                // Positional constructor (Just(x), Ok(x), Number(n), ...): fields
                // keyed "0", "1", ... — print as Name(v0, v1, ...) in index order
                // rather than the unordered_map's unspecified iteration order.
                bool positional = !v.fields.empty();
                for (size_t i = 0; positional && i < v.fields.size(); i++) {
                    if (v.fields.find(std::to_string(i)) == v.fields.end()) {
                        positional = false;
                    }
                }
                if (positional) {
                    std::string result = v.typeName + "(";
                    for (size_t i = 0; i < v.fields.size(); i++) {
                        if (i > 0) {
                            result += ", ";
                        }
                        result += v.fields.at(std::to_string(i))->toString();
                    }
                    return result + ")";
                }
                // Declaration order, as BEAM lays a record out.
                const auto keys = recordFieldOrder(v);
                std::string result = v.typeName + " { ";
                bool first = true;
                for (const auto& key : keys) {
                    if (!first) {
                        result += ", ";
                    }
                    result += key + ": " + v.fields.at(key)->toString();
                    first = false;
                }
                return result + " }";
            } else if constexpr (
                std::is_same_v<T, FunctionValue> || std::is_same_v<T, LambdaValue>) {
                // As BEAM shows one: neither backend can show a name the other
                // has (`<function:<lambda>>` against `#Fun<...>`). The walker's
                // `inspect` (the REPL's, `IO.inspect` under `kex`) still shows
                // `<function:NAME>`; BEAM's `IO.inspect` falls back to this.
                return "<function>";
            } else {
                return "?";
            }
        },
        data);
}

auto Value::toRepr() const -> std::string {
    ensureStackFor("show");
    return std::visit(
        [](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, PlaceholderValue>) {
                throw PlaceholderMisuse(v.name, "converting it to text");
            } else if constexpr (std::is_same_v<T, StringValue>) {
                return "\"" + v.value + "\"";
            } else if constexpr (std::is_same_v<T, CharValue>) {
                return "'" + utf8::encode(v.value) + "'";
            } else if constexpr (std::is_same_v<T, ListValue>) {
                std::string result = "[";
                for (size_t i = 0; i < v.elements.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += v.elements[i]->toRepr();
                }
                return result + "]";
            } else if constexpr (std::is_same_v<T, TupleValue>) {
                std::string result = "(";
                for (size_t i = 0; i < v.elements.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += v.elements[i]->toRepr();
                }
                return result + ")";
            } else if constexpr (std::is_same_v<T, MapValue>) {
                std::string result = "{ ";
                for (size_t i = 0; i < v.entries.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    const auto* atomKey = atomKeyName(v.entries[i].first);
                    result += (atomKey ? *atomKey : v.entries[i].first->toRepr()) + ": " +
                              v.entries[i].second->toRepr();
                }
                return result + " }";
            } else if constexpr (std::is_same_v<T, RangeValue>) {
                if (v.lower) {
                    return v.lower->toString() + ".." + v.upper->toString();
                }
                std::string bounds = v.isChar
                                         ? std::string("'") + static_cast<char>(v.start) + "'.." +
                                               "'" + static_cast<char>(v.end) + "'"
                                         : std::to_string(v.start) + ".." + std::to_string(v.end);
                // A stepped range shows as it is written: `(1..10).by(2)`.
                if (v.step != 1) {
                    return "(" + bounds + ").by(" + std::to_string(v.step) + ")";
                }
                return bounds;
            } else if constexpr (std::is_same_v<T, VariantValue>) {
                if (v.args.empty()) {
                    return v.tag;
                }
                std::string result = v.tag + "(";
                for (size_t i = 0; i < v.args.size(); i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += v.args[i]->toRepr();
                }
                return result + ")";
            } else if constexpr (std::is_same_v<T, RecordValue>) {
                bool positional = !v.fields.empty();
                for (size_t i = 0; positional && i < v.fields.size(); i++) {
                    if (v.fields.find(std::to_string(i)) == v.fields.end()) {
                        positional = false;
                    }
                }
                if (positional) {
                    std::string result = v.typeName + "(";
                    for (size_t i = 0; i < v.fields.size(); i++) {
                        if (i > 0) {
                            result += ", ";
                        }
                        result += v.fields.at(std::to_string(i))->toRepr();
                    }
                    return result + ")";
                }
                std::string result = v.typeName + " { ";
                bool first = true;
                for (const auto& [key, val] : v.fields) {
                    if (!first) {
                        result += ", ";
                    }
                    result += key + ": " + val->toRepr();
                    first = false;
                }
                return result + " }";
            } else {
                // For non-string types, toRepr == toString
                Value tmp;
                tmp.data = v;
                return tmp.toString();
            }
        },
        data);
}

// A list's element type as the checker writes a list literal's: the distinct
// element types in the order they first appear, joined into a union
// (`["x", 1]` is a `[String | Integer]`), and `?` for an empty list, whose
// elements nothing shows. Two that differ only in what one element could
// show of a generic type's arguments (`Just(1)` and `None`) are one type,
// the first that shows arguments. BEAM's kex_io:list_type_name/1 is the same.
static auto elementTypeName(const ListElements& elements) -> std::string {
    if (elements.empty()) {
        return "?";
    }
    const auto base = [](const std::string& name) { return name.substr(0, name.find('<')); };
    std::vector<std::string> names;
    for (const auto& element : elements) {
        auto name = element->typeName();
        const auto same = std::find_if(names.begin(), names.end(), [&](const std::string& seen) {
            return base(seen) == base(name);
        });
        if (same == names.end()) {
            names.push_back(std::move(name));
        } else if (same->find('<') == std::string::npos) {
            *same = std::move(name);
        }
    }
    return kex::join(names, " | ");
}

auto Value::typeName() const -> std::string {
    ensureStackFor("name its type");
    return std::visit(
        [](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, PlaceholderValue>) {
                throw PlaceholderMisuse(v.name, "asking for its type");
            } else if constexpr (std::is_same_v<T, UnitValue>) {
                return "Void";
            } else if constexpr (std::is_same_v<T, IntValue>) {
                return "Integer";
            } else if constexpr (std::is_same_v<T, BigIntValue>) {
                return "Integer";
            } else if constexpr (std::is_same_v<T, FloatValue>) {
                return "Float";
            } else if constexpr (std::is_same_v<T, StringValue>) {
                return "String";
            } else if constexpr (std::is_same_v<T, BinaryValue>) {
                return "Binary";
            } else if constexpr (std::is_same_v<T, CharValue>) {
                return "Char";
            } else if constexpr (std::is_same_v<T, BoolValue>) {
                return "Bool";
            } else if constexpr (std::is_same_v<T, AtomValue>) {
                return "Atom";
            } else if constexpr (std::is_same_v<T, VariantValue>) {
                std::string base =
                    v.parentType.empty() ? v.tag : kex::mangle::memberOf(v.parentType);
                if (v.typeParams.empty()) {
                    return base;
                }
                std::vector<std::string> resolved(v.typeParams.size(), "?");
                bool anyResolved = false;
                for (size_t i = 0; i < v.args.size() && i < v.argParamIndex.size(); i++) {
                    int pi = v.argParamIndex[i];
                    if (pi >= 0 && static_cast<size_t>(pi) < resolved.size()) {
                        resolved[static_cast<size_t>(pi)] = v.args[i]->typeName();
                        anyResolved = true;
                    }
                }
                // Zero-arg variant of a generic type (e.g. None) carries no
                // payload to infer params from — show the bare type name.
                if (!anyResolved) {
                    return base;
                }
                std::string result = base + "<";
                for (size_t i = 0; i < resolved.size(); i++) {
                    if (i) {
                        result += ", ";
                    }
                    result += resolved[i];
                }
                return result + ">";
            } else if constexpr (std::is_same_v<T, ModuleValue>) {
                return "Module";
            } else if constexpr (std::is_same_v<T, ProcessValue>) {
                return "Process";
            } else if constexpr (std::is_same_v<T, TaskValue>) {
                return "Task";
            } else if constexpr (std::is_same_v<T, ServerValue>) {
                return "Server";
            } else if constexpr (std::is_same_v<T, ListValue>) {
                return "[" + elementTypeName(v.elements) + "]";
            } else if constexpr (std::is_same_v<T, TupleValue>) {
                return "Tuple";
            } else if constexpr (std::is_same_v<T, MapValue>) {
                return "Map";
            } else if constexpr (std::is_same_v<T, RangeValue>) {
                return "Range";
            } else if constexpr (std::is_same_v<T, StreamValue>) {
                return "Stream";
            } else if constexpr (std::is_same_v<T, FeedValue>) {
                return "Feed";
            } else if constexpr (std::is_same_v<T, FileHandleValue>) {
                return "FileHandle";
            } else if constexpr (std::is_same_v<T, RecordValue>) {
                return v.typeName;
            } else if constexpr (std::is_same_v<T, FunctionValue>) {
                return "Function";
            } else if constexpr (std::is_same_v<T, LambdaValue>) {
                return "Lambda";
            } else {
                return "Unknown";
            }
        },
        data);
}

// A String is its OWN type, NOT a [Char] — `chars` converts one to the other
// and `join("")` converts back. A [Char] is an ordinary list: it prints as a
// list and is never equal to a String. Char is likewise its own type, not a
// 1-character String.
//
// Keeping String and [Char] as one type would mean String could never own a
// function whose meaning differs from the list one: `contains?` is substring on
// a String and membership on a [Char], and there is no single right answer
// while they share a type.
auto stringText(const ValuePtr& v) -> std::optional<std::string> {
    if (auto* s = std::get_if<StringValue>(&v->data)) {
        return s->value;
    }
    return std::nullopt;
}

// Like stringText, but also renders a bare Char as text — for "what text
// would concatenating this produce" (`'a' + 'b'` is "ab"), not "is this the
// same type as String" (valuesEqual, pattern matching).
auto textContent(const ValuePtr& v) -> std::optional<std::string> {
    if (auto* c = std::get_if<CharValue>(&v->data)) {
        return utf8::encode(c->value);
    }
    return stringText(v);
}

auto rangeLength(const RangeValue& range) -> int64_t {
    if (range.step > 0) {
        return range.start <= range.end ? (range.end - range.start) / range.step + 1 : 0;
    }
    return range.start >= range.end ? (range.start - range.end) / -range.step + 1 : 0;
}

auto rangeElements(const RangeValue& range) -> std::vector<ValuePtr> {
    if (range.lower || range.upper) {
        throw ProgramError("Float ranges cannot be enumerated");
    }
    std::vector<ValuePtr> elements;
    const auto n = rangeLength(range);
    refuseOversizedAtCompileTime(
        static_cast<std::size_t>(std::min<int64_t>(n, INT64_MAX / 16)) * sizeof(ValuePtr));
    elements.reserve(static_cast<size_t>(n));
    for (int64_t k = 0; k < n; k++) {
        const auto code = range.start + k * range.step;
        elements.push_back(
            range.isChar ? Value::character(static_cast<char32_t>(code)) : Value::integer(code));
    }
    return elements;
}

namespace {

thread_local EqualityHooks t_equality;

} // namespace

EqualityScope::EqualityScope(EqualityHooks hooks)
    : m_previous(std::exchange(t_equality, std::move(hooks))) {}

EqualityScope::~EqualityScope() {
    t_equality = std::move(m_previous);
}

namespace {

// Where a key's kind comes in Erlang's term order. The BEAM holds a Bool, an
// Atom, `()` and a variant without a payload as atoms; a Char, a tuple, a
// record and any other variant as tuples.
enum class KeyRank { Number, Atom, Tuple, Map, List, Binary, Other };

auto keyAtom(const Value& key) -> std::optional<std::string> {
    if (const auto* atom = std::get_if<AtomValue>(&key.data)) {
        return atom->name;
    }
    if (const auto* flag = std::get_if<BoolValue>(&key.data)) {
        return flag->value ? "true" : "false";
    }
    if (const auto* variant = std::get_if<VariantValue>(&key.data);
        variant && variant->args.empty()) {
        return kex::mangle::constructorTag(variant->parentType, variant->tag);
    }
    return std::nullopt;
}

auto keyRank(const ValuePtr& key) -> KeyRank {
    const auto& data = key->data;
    if (std::holds_alternative<IntValue>(data) || std::holds_alternative<BigIntValue>(data) ||
        std::holds_alternative<FloatValue>(data)) {
        return KeyRank::Number;
    }
    if (keyAtom(*key)) {
        return KeyRank::Atom;
    }
    if (std::holds_alternative<StringValue>(data)) {
        return KeyRank::Binary;
    }
    if (std::holds_alternative<ListValue>(data)) {
        return KeyRank::List;
    }
    if (std::holds_alternative<MapValue>(data)) {
        return KeyRank::Map;
    }
    if (std::holds_alternative<CharValue>(data) || std::holds_alternative<TupleValue>(data) ||
        std::holds_alternative<VariantValue>(data) || std::holds_alternative<RecordValue>(data)) {
        return KeyRank::Tuple;
    }
    return KeyRank::Other;
}

auto compareKeys(const ValuePtr& a, const ValuePtr& b) -> std::partial_ordering;

auto compareElements(const auto& a, const auto& b) -> std::partial_ordering {
    for (size_t i = 0; i < std::min(a.size(), b.size()); i++) {
        if (const auto order = compareKeys(a[i], b[i]); order != 0) {
            return order;
        }
    }
    return a.size() <=> b.size();
}

auto compareKeys(const ValuePtr& a, const ValuePtr& b) -> std::partial_ordering {
    ensureStackFor("order");
    // The common key, without a detour through GMP.
    if (const auto* ai = std::get_if<IntValue>(&a->data)) {
        if (const auto* bi = std::get_if<IntValue>(&b->data)) {
            return ai->value <=> bi->value;
        }
    }
    const auto rank = keyRank(a);
    if (const auto order = rank <=> keyRank(b); order != 0) {
        return order;
    }
    if (rank == KeyRank::Number) {
        const auto* af = std::get_if<FloatValue>(&a->data);
        const auto* bf = std::get_if<FloatValue>(&b->data);
        if (af && bf) {
            return af->value <=> bf->value;
        }
        if (af) {
            return 0 <=> compareIntegerFloat(*asInteger(b), af->value);
        }
        if (bf) {
            return compareIntegerFloat(*asInteger(a), bf->value);
        }
        return cmp(*asInteger(a), *asInteger(b)) <=> 0;
    }
    if (rank == KeyRank::Atom) {
        return *keyAtom(*a) <=> *keyAtom(*b);
    }
    if (rank == KeyRank::Binary) {
        return std::get<StringValue>(a->data).value <=> std::get<StringValue>(b->data).value;
    }
    if (rank == KeyRank::List) {
        return compareElements(
            std::get<ListValue>(a->data).elements, std::get<ListValue>(b->data).elements);
    }
    if (const auto* ac = std::get_if<CharValue>(&a->data)) {
        if (const auto* bc = std::get_if<CharValue>(&b->data)) {
            return ac->value <=> bc->value;
        }
    }
    // The size of a tuple comes before its elements, and a variant's tag is
    // the first of them.
    if (const auto* at = std::get_if<TupleValue>(&a->data)) {
        if (const auto* bt = std::get_if<TupleValue>(&b->data)) {
            const auto size = at->elements.size() <=> bt->elements.size();
            return size != 0 ? size : compareElements(at->elements, bt->elements);
        }
    }
    if (const auto* av = std::get_if<VariantValue>(&a->data)) {
        if (const auto* bv = std::get_if<VariantValue>(&b->data)) {
            if (const auto size = av->args.size() <=> bv->args.size(); size != 0) {
                return size;
            }
            const auto tag = kex::mangle::constructorTag(av->parentType, av->tag) <=>
                             kex::mangle::constructorTag(bv->parentType, bv->tag);
            return tag != 0 ? tag : compareElements(av->args, bv->args);
        }
    }
    return a->toString() <=> b->toString();
}

} // namespace

auto keyBefore(const ValuePtr& a, const ValuePtr& b) -> bool {
    return compareKeys(a, b) < 0;
}

auto valuesEqual(const ValuePtr& a, const ValuePtr& b) -> bool {
    ensureStackFor("compare");
    if (!a && !b) {
        return true;
    }
    if (!a || !b) {
        return false;
    }

    if (std::holds_alternative<StringValue>(a->data) ||
        std::holds_alternative<StringValue>(b->data)) {
        auto at = stringText(a);
        auto bt = stringText(b);
        if (at && bt) {
            return *at == *bt;
        }
    }

    // IntValue and BigIntValue are both just `Integer` — compare across
    // representations rather than requiring an exact variant match (the
    // generic std::visit below only compares same-variant).
    if (auto av = asInteger(a)) {
        if (auto bv = asInteger(b)) {
            return *av == *bv;
        }
    }

    // Mixed Integer/Float compares numerically, matching the promotion the
    // arithmetic and ordering operators do. Without this `1 <= 1.0` and
    // `1 >= 1.0` would both hold while `1 == 1.0` was false.
    {
        const auto* af = std::get_if<FloatValue>(&a->data);
        const auto* bf = std::get_if<FloatValue>(&b->data);
        if (af && !bf) {
            if (auto bi = asInteger(b)) {
                return compareIntegerFloat(*bi, af->value) == 0;
            }
        } else if (bf && !af) {
            if (auto ai = asInteger(a)) {
                return compareIntegerFloat(*ai, bf->value) == 0;
            }
        }
    }

    // A plain number beside a value of a `Numeric` type: as one of that type
    // (`Rational.of(2, 2) == 1`, kexhq/kex#1490).
    if (t_equality.lift) {
        const auto isNumber = [](const ValuePtr& value) {
            return std::holds_alternative<FloatValue>(value->data) || asInteger(value).has_value();
        };
        const auto lifted = [&](const ValuePtr& number, const ValuePtr& like) -> ValuePtr {
            const auto* record = std::get_if<RecordValue>(&like->data);
            if (!record || record->typeName == names::kMeasureRecord || !isNumber(number)) {
                return nullptr;
            }
            return t_equality.lift(number, like);
        };
        if (const auto left = lifted(a, b)) {
            return valuesEqual(left, b);
        }
        if (const auto right = lifted(b, a)) {
            return valuesEqual(a, right);
        }
    }

    // A measure is its quantity (units.kex): two compare by dimension and
    // canonical value, whatever unit each displays in, wherever they are
    // (a list of durations, a record holding one), as numbers compare across
    // the numeric tower.
    {
        const auto quantity =
            [](const ValuePtr& value) -> std::optional<std::pair<ValuePtr, ValuePtr>> {
            const auto* record = std::get_if<RecordValue>(&value->data);
            if (!record || record->typeName != names::kMeasureRecord) {
                return std::nullopt;
            }
            const auto canonical = record->fields.find(names::kMeasureCanonical);
            const auto unit = record->fields.find(names::kMeasureUnit);
            if (canonical == record->fields.end() || unit == record->fields.end()) {
                return std::nullopt;
            }
            const auto* definition = std::get_if<RecordValue>(&unit->second->data);
            if (!definition) {
                return std::nullopt;
            }
            const auto dimension = definition->fields.find(names::kUnitDimension);
            if (dimension == definition->fields.end()) {
                return std::nullopt;
            }
            return std::pair{canonical->second, dimension->second};
        };
        if (const auto left = quantity(a)) {
            if (const auto right = quantity(b)) {
                return valuesEqual(left->second, right->second) &&
                       valuesEqual(left->first, right->first);
            }
        }
    }

    // Comparing a placeholder cannot yield `false` — the running program's
    // value might well be equal — so it must not answer at all.
    for (const auto* side : {&a, &b}) {
        if (const auto* ph = std::get_if<PlaceholderValue>(&(*side)->data)) {
            throw PlaceholderMisuse(ph->name, "comparing it");
        }
    }

    if (std::holds_alternative<UnitValue>(a->data) || std::holds_alternative<UnitValue>(b->data)) {
        return a->data.index() == b->data.index();
    }

    // Two values of one type with its own `compare`: equal when it answers
    // Equal, as Comparable's `==` is.
    const auto tagged = [](const ValuePtr& value) {
        return std::holds_alternative<RecordValue>(value->data) ||
               std::holds_alternative<VariantValue>(value->data);
    };
    if (t_equality.declared && tagged(a) && tagged(b)) {
        if (const auto declared = t_equality.declared(a, b)) {
            return *declared;
        }
    }

    return std::visit(
        [&b](const auto& av) -> bool {
            using AT = std::decay_t<decltype(av)>;
            auto* bv = std::get_if<AT>(&b->data);
            if (!bv) {
                return false;
            }

            if constexpr (std::is_same_v<AT, IntValue>) {
                return av.value == bv->value;
            } else if constexpr (std::is_same_v<AT, FloatValue>) {
                return av.value == bv->value;
            } else if constexpr (std::is_same_v<AT, StringValue>) {
                return av.value == bv->value;
            } else if constexpr (std::is_same_v<AT, CharValue>) {
                return av.value == bv->value;
            } else if constexpr (std::is_same_v<AT, BoolValue>) {
                return av.value == bv->value;
            } else if constexpr (std::is_same_v<AT, AtomValue>) {
                return av.name == bv->name;
            } else if constexpr (std::is_same_v<AT, ProcessValue>) {
                return av.pid == bv->pid;
            } else if constexpr (std::is_same_v<AT, TaskValue>) {
                return av.pid == bv->pid;
            } else if constexpr (std::is_same_v<AT, ServerValue>) {
                return av.pid == bv->pid && av.name == bv->name;
            } else if constexpr (std::is_same_v<AT, ListValue>) {
                if (av.elements.size() != bv->elements.size()) {
                    return false;
                }
                for (size_t i = 0; i < av.elements.size(); i++) {
                    if (!valuesEqual(av.elements[i], bv->elements[i])) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<AT, TupleValue>) {
                if (av.elements.size() != bv->elements.size()) {
                    return false;
                }
                for (size_t i = 0; i < av.elements.size(); i++) {
                    if (!valuesEqual(av.elements[i], bv->elements[i])) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<AT, BinaryValue>) {
                return av.bytes == bv->bytes;
            } else if constexpr (std::is_same_v<AT, RangeValue>) {
                if (av.lower || bv->lower) {
                    return av.lower && bv->lower && valuesEqual(av.lower, bv->lower) &&
                           valuesEqual(av.upper, bv->upper);
                }
                return av.isChar == bv->isChar && av.start == bv->start && av.end == bv->end &&
                       av.step == bv->step;
            } else if constexpr (std::is_same_v<AT, MapValue>) {
                if (av.entries.size() != bv->entries.size()) {
                    return false;
                }
                for (const auto& [key, val] : av.entries) {
                    bool found = false;
                    for (const auto& [bkey, bval] : bv->entries) {
                        if (valuesEqual(key, bkey)) {
                            if (!valuesEqual(val, bval)) {
                                return false;
                            }
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<AT, VariantValue>) {
                if (av.tag != bv->tag || (!av.parentType.empty() && !bv->parentType.empty() &&
                                          av.parentType != bv->parentType)) {
                    return false;
                }
                if (av.args.size() != bv->args.size()) {
                    return false;
                }
                for (size_t i = 0; i < av.args.size(); i++) {
                    if (!valuesEqual(av.args[i], bv->args[i])) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<AT, RecordValue>) {
                // Structural equality — same type, same fields. Without this,
                // `==` on any record/ADT value (Just(x) == Just(y), Ok(x) ==
                // Ok(y), two instances of a user record, ...) always falls
                // through to `false` here, silently breaking every comparison
                // that isn't covered by an explicit operator overload.
                if (av.typeName != bv->typeName) {
                    return false;
                }
                if (av.fields.size() != bv->fields.size()) {
                    return false;
                }
                for (const auto& [key, val] : av.fields) {
                    auto it = bv->fields.find(key);
                    if (it == bv->fields.end()) {
                        return false;
                    }
                    if (!valuesEqual(val, it->second)) {
                        return false;
                    }
                }
                return true;
            } else {
                return false;
            }
        },
        a->data);
}

// A URI, URL or HTTP headers value with its credentials written as `***`
// (stdlib/net.cxx), or nothing for any other record.
auto redactedNetworkValue(const RecordValue& record) -> std::optional<std::string>;

auto Value::inspect(bool shown) const -> std::string {
    using namespace kex::color;
    auto c = [](const char* code) -> const char* { return apply(code); };

    std::function<std::string(const Value&)> rec = [&](const Value& v) -> std::string {
        ensureStackFor("inspect");
        return std::visit(
            [&](const auto& node) -> std::string {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, PlaceholderValue>) {
                    throw PlaceholderMisuse(node.name, "converting it to text");
                } else if constexpr (std::is_same_v<T, UnitValue>) {
                    return std::string(c(gray)) + "()" + c(reset);
                } else if constexpr (std::is_same_v<T, IntValue>) {
                    return std::string(c(yellow)) + std::to_string(node.value) + c(reset);
                } else if constexpr (std::is_same_v<T, BigIntValue>) {
                    return std::string(c(yellow)) + node.value.get_str() + c(reset);
                } else if constexpr (std::is_same_v<T, FloatValue>) {
                    return std::string(c(yellow)) + formatFloat(node.value) + c(reset);
                } else if constexpr (std::is_same_v<T, StringValue>) {
                    // Escaped as a literal is written, so the text reads back
                    // as this String: `"a\"b"`, not `"a"b"`.
                    return std::string(c(green)) + "\"" + kex::escapedLiteral(node.value, '"') +
                           "\"" + c(reset);
                } else if constexpr (std::is_same_v<T, BinaryValue>) {
                    return std::string(c(gray)) + "#Binary<" + std::to_string(node.bytes.size()) +
                           " bytes>" + c(reset);
                } else if constexpr (std::is_same_v<T, CharValue>) {
                    return std::string(c(green)) + "'" +
                           kex::escapedLiteral(utf8::encode(node.value), '\'') + "'" + c(reset);
                } else if constexpr (std::is_same_v<T, BoolValue>) {
                    return std::string(c(magenta)) + (node.value ? "true" : "false") + c(reset);
                } else if constexpr (std::is_same_v<T, AtomValue>) {
                    return std::string(c(purple)) + atomLiteral(node.name) + c(reset);
                } else if constexpr (std::is_same_v<T, VariantValue>) {
                    if (node.args.empty()) {
                        return std::string(c(cyan)) + node.tag + c(reset);
                    }
                    std::string result = std::string(c(cyan)) + node.tag + c(reset) + "(";
                    for (size_t i = 0; i < node.args.size(); i++) {
                        if (i > 0) {
                            result += ", ";
                        }
                        result += rec(*node.args[i]);
                    }
                    return result + ")";
                } else if constexpr (std::is_same_v<T, ModuleValue>) {
                    return std::string(c(cyan)) + node.name + c(reset);
                } else if constexpr (std::is_same_v<T, ProcessValue>) {
                    return std::string(c(gray)) + "#Process<" + std::to_string(node.pid) + ">" +
                           c(reset);
                } else if constexpr (std::is_same_v<T, TaskValue>) {
                    return std::string(c(gray)) + "#Task<" + std::to_string(node.pid) + ">" +
                           c(reset);
                } else if constexpr (std::is_same_v<T, ServerValue>) {
                    return std::string(c(gray)) + "#Server<" +
                           (node.name.empty() ? std::to_string(node.pid) : node.name) + ">" +
                           c(reset);
                } else if constexpr (std::is_same_v<T, ListValue>) {
                    std::string result = "[";
                    for (size_t i = 0; i < node.elements.size(); i++) {
                        if (i > 0) {
                            result += ", ";
                        }
                        result += rec(*node.elements[i]);
                    }
                    return result + "]";
                } else if constexpr (std::is_same_v<T, TupleValue>) {
                    std::string result = "(";
                    for (size_t i = 0; i < node.elements.size(); i++) {
                        if (i > 0) {
                            result += ", ";
                        }
                        result += rec(*node.elements[i]);
                    }
                    return result + ")";
                } else if constexpr (std::is_same_v<T, MapValue>) {
                    if (node.entries.empty()) {
                        return "{}";
                    }
                    // Keys come in order, as BEAM's map, which keeps none, has
                    // to show them: inspected too, or `{ x: 1, label: "p" }.inspected`
                    // kept the order written on the walker only.
                    auto entries = node.entries;
                    std::ranges::stable_sort(
                        entries, keyBefore, &std::pair<ValuePtr, ValuePtr>::first);
                    std::string result = "{ ";
                    for (size_t i = 0; i < entries.size(); i++) {
                        if (i > 0) {
                            result += ", ";
                        }
                        const auto* atomKey = atomKeyName(entries[i].first);
                        result += (atomKey ? std::string(c(purple)) + *atomKey + c(reset)
                                           : rec(*entries[i].first)) +
                                  ": " + rec(*entries[i].second);
                    }
                    return result + " }";
                } else if constexpr (std::is_same_v<T, RangeValue>) {
                    if (node.lower) {
                        return rec(*node.lower) + ".." + rec(*node.upper);
                    }
                    std::string bounds =
                        node.isChar ? std::string(c(green)) + "'" + static_cast<char>(node.start) +
                                          "'" + c(reset) + ".." + std::string(c(green)) + "'" +
                                          static_cast<char>(node.end) + "'" + c(reset)
                                    : std::string(c(yellow)) + std::to_string(node.start) +
                                          c(reset) + ".." + std::string(c(yellow)) +
                                          std::to_string(node.end) + c(reset);
                    if (node.step != 1) {
                        return "(" + bounds + ").by(" + std::string(c(yellow)) +
                               std::to_string(node.step) + c(reset) + ")";
                    }
                    return bounds;
                } else if constexpr (std::is_same_v<T, StreamValue>) {
                    return std::string(c(gray)) + "<Stream>" + c(reset);
                } else if constexpr (std::is_same_v<T, FeedValue>) {
                    return std::string(c(gray)) +
                           (node.state && node.state->spent ? "<Feed: spent>" : "<Feed>") +
                           c(reset);
                } else if constexpr (std::is_same_v<T, FileHandleValue>) {
                    return std::string(c(gray)) + "<FileHandle: \"" +
                           kex::escapedLiteral(node.path, '"') + "\">" + c(reset);
                } else if constexpr (std::is_same_v<T, RecordValue>) {
                    // Nested in a container too, as BEAM's inspect_string does.
                    if (auto redacted = redactedNetworkValue(node)) {
                        return *redacted;
                    }
                    // A Rational inspects as `(n/d)` and a Complex as
                    // `(re+imi)`, as their inspectValue does, nested in
                    // another value too; BEAM's inspect_string does the same.
                    if (node.typeName == kex::names::kRationalRecord) {
                        const auto numerator = node.fields.find("numerator");
                        const auto denominator = node.fields.find("denominator");
                        if (numerator != node.fields.end() && denominator != node.fields.end()) {
                            return std::string(c(yellow)) + "(" + numerator->second->toString() +
                                   "/" + denominator->second->toString() + ")" + c(reset);
                        }
                    }
                    if (node.typeName == kex::names::kComplexRecord) {
                        const auto re = node.fields.find("re");
                        const auto im = node.fields.find("im");
                        if (re != node.fields.end() && im != node.fields.end()) {
                            // By the text, as Complex.showValue: a negative
                            // zero keeps its sign.
                            const auto imText = im->second->toString();
                            const auto* sign = imText.starts_with('-') ? "" : "+";
                            return std::string(c(yellow)) + "(" + re->second->toString() + sign +
                                   imText + "i)" + c(reset);
                        }
                    }
                    bool positional = !node.fields.empty();
                    for (size_t i = 0; positional && i < node.fields.size(); i++) {
                        if (node.fields.find(std::to_string(i)) == node.fields.end()) {
                            positional = false;
                        }
                    }
                    if (positional) {
                        std::string result = std::string(c(cyan)) + node.typeName + c(reset) + "(";
                        for (size_t i = 0; i < node.fields.size(); i++) {
                            if (i > 0) {
                                result += ", ";
                            }
                            result += rec(*node.fields.at(std::to_string(i)));
                        }
                        return result + ")";
                    }
                    std::string result = std::string(c(cyan)) + node.typeName + c(reset) + " { ";
                    bool first = true;
                    for (const auto& key : recordFieldOrder(node)) {
                        if (!first) {
                            result += ", ";
                        }
                        result += key + ": " + rec(*node.fields.at(key));
                        first = false;
                    }
                    return result + " }";
                } else if constexpr (
                    std::is_same_v<T, FunctionValue> || std::is_same_v<T, LambdaValue>) {
                    // Shown, a function is `<function>`, as BEAM shows one.
                    if (shown) {
                        return std::string(c(gray)) + "<function>" + c(reset);
                    }
                    if constexpr (std::is_same_v<T, FunctionValue>) {
                        return std::string(c(gray)) + "<function:" + node.name + ">" + c(reset);
                    } else {
                        return std::string(c(gray)) + "<lambda>" + c(reset);
                    }
                } else {
                    return "?";
                }
            },
            v.data);
    };
    return rec(*this);
}

auto dispatchTypeName(const ValuePtr& v) -> std::string {
    return std::visit(
        [](const auto& d) -> std::string {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, PlaceholderValue>) {
                throw PlaceholderMisuse(d.name, "dispatching a function on it");
            } else if constexpr (std::is_same_v<T, RecordValue>) {
                return d.typeName;
            } else if constexpr (std::is_same_v<T, VariantValue>) {
                return d.tag;
            } else if constexpr (std::is_same_v<T, AtomValue>) {
                return "Atom";
            } else if constexpr (std::is_same_v<T, TupleValue>) {
                return "Tuple";
            } else if constexpr (std::is_same_v<T, UnitValue>) {
                return "Void";
            } else if constexpr (std::is_same_v<T, ListValue>) {
                return "List";
            } else if constexpr (std::is_same_v<T, MapValue>) {
                return "Map";
            } else if constexpr (std::is_same_v<T, FileHandleValue>) {
                return "FileHandle";
            } else if constexpr (std::is_same_v<T, ProcessValue>) {
                return "Process";
            } else if constexpr (std::is_same_v<T, TaskValue>) {
                return "Task";
            } else if constexpr (std::is_same_v<T, ServerValue>) {
                return "Server";
            } else if constexpr (std::is_same_v<T, IntValue> || std::is_same_v<T, BigIntValue>) {
                return "Integer";
            } else if constexpr (std::is_same_v<T, FloatValue>) {
                return "Float";
            } else if constexpr (std::is_same_v<T, BoolValue>) {
                return "Bool";
            } else if constexpr (std::is_same_v<T, CharValue>) {
                return "Char";
            } else if constexpr (std::is_same_v<T, StringValue>) {
                return "String";
            } else if constexpr (std::is_same_v<T, BinaryValue>) {
                return "Binary";
            } else if constexpr (std::is_same_v<T, RangeValue>) {
                return "Range";
            } else if constexpr (std::is_same_v<T, StreamValue>) {
                return "Stream";
            } else if constexpr (std::is_same_v<T, FeedValue>) {
                return "Feed";
            } else {
                return "";
            }
        },
        v->data);
}

auto dispatchSupertypes(const std::string& typeName) -> std::vector<std::string> {
    // Integer and Float are the concrete levels of Number, so a
    // `make Number do ... end` block applies to both. Listed most- to
    // least-specific; the concrete type is tried before any of these, so a
    // type that defines the function itself still wins.
    if (typeName == "Integer" || typeName == "Int" || typeName == "Float") {
        return {"Number"};
    }
    return {};
}

auto matchesTypeName(const std::string& name, const ValuePtr& v) -> bool {
    return std::visit(
        [&name](const auto& d) -> bool {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, StringValue>) {
                return name == "String";
            } else if constexpr (std::is_same_v<T, BinaryValue>) {
                return name == "Binary";
            } else if constexpr (std::is_same_v<T, IntValue> || std::is_same_v<T, BigIntValue>) {
                return name == "Int" || name == "Integer";
            } else if constexpr (std::is_same_v<T, FloatValue>) {
                return name == "Float";
            } else if constexpr (std::is_same_v<T, BoolValue>) {
                return name == "Bool";
            } else if constexpr (std::is_same_v<T, AtomValue>) {
                return name == "Atom";
            } else if constexpr (std::is_same_v<T, CharValue>) {
                return name == "Char";
            } else if constexpr (std::is_same_v<T, ListValue>) {
                return name == kex::names::kListType;
            } else if constexpr (std::is_same_v<T, TupleValue>) {
                return name == "Tuple";
            } else if constexpr (std::is_same_v<T, MapValue>) {
                return name == kex::names::kMapType;
            } else if constexpr (std::is_same_v<T, RangeValue>) {
                return name == "Range";
            } else if constexpr (std::is_same_v<T, StreamValue>) {
                return name == "Stream";
            } else if constexpr (std::is_same_v<T, FeedValue>) {
                return name == "Feed";
            } else {
                return false;
            }
        },
        v->data);
}

auto defaultEvalAllowList() -> const std::vector<std::string>& {
    static const std::vector<std::string> allow = {"Math",    "List", "String",
                                                   "Integer", "Map",  "Stream"};
    return allow;
}

} // namespace kex::interpreter

namespace kex::interpreter {

auto clampedCount(const ValuePtr& count, size_t size) -> size_t {
    if (auto* n = std::get_if<IntValue>(&count->data)) {
        return n->value <= 0 ? 0 : std::min(static_cast<size_t>(n->value), size);
    }
    if (auto* big = std::get_if<BigIntValue>(&count->data)) {
        return sgn(big->value) <= 0 ? 0 : size;
    }
    return 0;
}

auto durationNanoseconds(const ValuePtr& value) -> std::optional<mpz_class> {
    const auto* record = std::get_if<RecordValue>(&value->data);
    if (!record || record->typeName != names::kMeasureRecord) {
        return std::nullopt;
    }
    const auto unit = record->fields.find(names::kMeasureUnit);
    if (unit == record->fields.end()) {
        return std::nullopt;
    }
    const auto* definition = std::get_if<RecordValue>(&unit->second->data);
    if (!definition) {
        return std::nullopt;
    }
    const auto dimension = definition->fields.find(names::kUnitDimension);
    const auto* atom = dimension == definition->fields.end()
                           ? nullptr
                           : std::get_if<AtomValue>(&dimension->second->data);
    if (!atom || atom->name != "time") {
        return std::nullopt;
    }
    const auto canonical = record->fields.find(names::kMeasureCanonical);
    if (canonical == record->fields.end()) {
        return std::nullopt;
    }
    return asInteger(canonical->second);
}

auto timeoutMilliseconds(const ValuePtr& timeout) -> std::optional<int64_t> {
    if (const auto* milliseconds = std::get_if<IntValue>(&timeout->data)) {
        return std::max<int64_t>(0, milliseconds->value);
    }
    const auto nanoseconds = durationNanoseconds(timeout);
    if (!nanoseconds) {
        return std::nullopt;
    }
    if (sgn(*nanoseconds) <= 0) {
        return 0;
    }
    mpz_class milliseconds = (*nanoseconds + 999999) / 1000000;
    if (!milliseconds.fits_slong_p()) {
        return std::numeric_limits<int64_t>::max();
    }
    return milliseconds.get_si();
}

} // namespace kex::interpreter

namespace kex::interpreter {

namespace {

// The values being freed by the outermost destructor running on this
// thread: each one dying while it drains hands its children here rather than
// freeing them inside its own destructor.
thread_local std::vector<ValuePtr>* t_dying = nullptr;

auto releaseChildren(Value& value, std::vector<ValuePtr>& into) -> void {
    const auto take = [&](std::vector<ValuePtr>& children) {
        for (auto& child : children) {
            if (child) {
                into.push_back(std::move(child));
            }
        }
    };
    std::visit(
        [&](auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ListValue>) {
                node.elements.releaseInto(into);
            } else if constexpr (std::is_same_v<T, TupleValue>) {
                take(node.elements);
            } else if constexpr (std::is_same_v<T, VariantValue>) {
                take(node.args);
            } else if constexpr (std::is_same_v<T, MapValue>) {
                for (auto& [key, entry] : node.entries) {
                    into.push_back(std::move(key));
                    into.push_back(std::move(entry));
                }
            } else if constexpr (std::is_same_v<T, RecordValue>) {
                for (auto& [_, field] : node.fields) {
                    into.push_back(std::move(field));
                }
            }
        },
        value.data);
}

} // namespace

Value::~Value() {
    if (t_dying) {
        releaseChildren(*this, *t_dying);
        return;
    }
    std::vector<ValuePtr> dying;
    t_dying = &dying;
    releaseChildren(*this, dying);
    while (!dying.empty()) {
        // Freed here when this was its last owner, its own children joining
        // the list instead of being freed beneath it.
        auto next = std::move(dying.back());
        dying.pop_back();
        next.reset();
    }
    t_dying = nullptr;
}

} // namespace kex::interpreter

namespace kex::interpreter {

auto ensureStackFor(const char* what) -> void {
    // Past a call's own check, which names the function (src/common/stack_guard.hxx).
    if (kex::stack::nearEnd(128 * 1024)) {
        throw ProgramError(std::string("runtime error: a value nested too deeply to ") + what);
    }
}

} // namespace kex::interpreter
