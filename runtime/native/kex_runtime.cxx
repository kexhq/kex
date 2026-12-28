// The runtime of the programs `kex --emit-llvm` writes. Compile it with them:
//
//   clang -O2 -std=c++20 -Wno-override-module fact.ll kex_runtime.cxx $(pkg-config --cflags --libs gmp) -o fact
//
// A Kex value is 64 bits. An odd one is an Integer of 63 bits, kept as twice
// itself and one. An even one points to an Object:
//   an Integer beyond 63 bits      its digits, by GMP; never one that fits
//   String                         UTF-8 bytes and how many
//   true, false, None, (), [], an atom, a constructor without fields
//                                  an Atom, one object for each name
//   a record, a constructor        its tag, an Atom, then its fields
//   a tuple, a cell of a list      its parts
//   a function                     its code, how many arguments that takes, and
//                                  the values it captured
//
// Plain C++, linked by `clang` without the C++ standard library: no exceptions,
// `new`, static locals that need a guard, or containers. Memory is allocated,
// and a value taken for the address it is, under "Memory" and nowhere else.
//
// Nothing is freed yet: reference counting comes with the backend's next steps
// (kexhq/kex#1656).
//
// A line `// intrinsic name/arity` says that the function below it answers
// that intrinsic; the compiler reads them, and refuses a program that needs
// another.
#include <gmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static_assert(sizeof(void*) == 8 && sizeof(long) == 8 && GMP_NUMB_BITS == 64);

// ── Types ───────────────────────────────────────────────────────────────────

// A type of its own, so that no number is taken for one, and passed as the
// `i64` the emitted code gives. Reference counting will need a handle that owns
// one: it belongs here, and the functions below take and answer it instead.
enum class Value : int64_t {};

// The ones from Tagged on hold parts.
enum class Kind { Integer, String, Atom, Tagged, Tuple, Cell, Closure };

// Bytes that are only read.
struct Text {
    const char* bytes;
    int64_t count;
};

// What an object holds, or an end of the program for a part it does not have.
struct Parts {
    Value* first;
    int64_t count;

    auto operator[](int64_t index) const -> Value&;
    auto begin() const -> Value* {
        return first;
    }
    auto end() const -> Value* {
        return first + count;
    }
};

// Where the code of a function value starts; the emitted code knows its type.
using Code = void (*)();

static constexpr auto text(const char* literal) -> Text {
    return {literal, static_cast<int64_t>(__builtin_strlen(literal))};
}

// ── Failures ────────────────────────────────────────────────────────────────

static auto write(Text text, FILE* file) -> void {
    fwrite(text.bytes, 1, static_cast<size_t>(text.count), file);
}

[[noreturn]] static auto fail(Text message) -> void {
    fflush(stdout);
    write(text("Error: "), stderr);
    write(message, stderr);
    write(text("\n"), stderr);
    exit(1);
}

[[noreturn]] static auto fail(const char* message) -> void {
    fail(text(message));
}

extern "C" [[noreturn]] auto kex_no_clause() -> void {
    fail("no matching clause");
}

auto Parts::operator[](int64_t index) const -> Value& {
    if (index < 0 || index >= count) {
        fail("a part that a value does not have");
    }
    return first[index];
}

// ── Small Integers ──────────────────────────────────────────────────────────

static constexpr int64_t kSmallMax = INT64_MAX >> 1;
static constexpr int64_t kSmallMin = INT64_MIN >> 1;

static constexpr auto bitsOf(Value value) -> int64_t {
    return static_cast<int64_t>(value);
}

static constexpr auto isSmall(Value value) -> bool {
    return (bitsOf(value) & 1) != 0;
}

static constexpr auto small(int64_t number) -> Value {
    return static_cast<Value>(static_cast<uint64_t>(number) * 2 + 1);
}

static constexpr auto numberOf(Value value) -> int64_t {
    return bitsOf(value) >> 1;
}

static constexpr auto fits(int64_t number) -> bool {
    return number >= kSmallMin && number <= kSmallMax;
}

// ── Memory ──────────────────────────────────────────────────────────────────
//
// The one place that allocates, and that reads what a value points to. What it
// gives the rest carries its length, and is checked to be of the kind asked for.

// What every object starts with. What it holds comes right after.
struct alignas(16) Object {
    Kind kind;
    int64_t count; // of the parts, or of the bytes
};

static auto newObject(Kind kind, int64_t count, size_t size) -> Object* {
    auto* object = static_cast<Object*>(malloc(sizeof(Object) + size));
    if (!object) {
        fail("out of memory");
    }
    *object = {kind, count};
    return object;
}

static auto valueOf(const Object* object) -> Value {
    return static_cast<Value>(reinterpret_cast<int64_t>(object));
}

static auto objectOf(Value value) -> Object* {
    return reinterpret_cast<Object*>(bitsOf(value));
}

static auto isKind(Value value, Kind kind) -> bool {
    return !isSmall(value) && objectOf(value)->kind == kind;
}

static auto isKind(Value value, Kind kind, int64_t count) -> bool {
    return isKind(value, kind) && objectOf(value)->count == count;
}

static auto sameKind(Value a, Value b) -> bool {
    return !isSmall(a) && isKind(b, objectOf(a)->kind, objectOf(a)->count);
}

// Of a value that is not a small Integer.
static auto kindOf(Value value) -> Kind {
    return objectOf(value)->kind;
}

static auto hasParts(Value value) -> bool {
    return !isSmall(value) && kindOf(value) >= Kind::Tagged;
}

static auto partsOf(Value value) -> Parts {
    if (!hasParts(value)) {
        fail("a part of a value that has none");
    }
    auto* object = objectOf(value);
    return {reinterpret_cast<Value*>(object + 1), object->count};
}

// Its parts are to be set before anything reads them.
static auto withParts(Kind kind, int64_t count) -> Value {
    return valueOf(newObject(kind, count, static_cast<size_t>(count) * sizeof(Value)));
}

static auto codeOf(Value closure) -> Code {
    return reinterpret_cast<Code>(bitsOf(partsOf(closure)[0]));
}

// The bytes of a String, or of an atom's name.
static auto textOf(Value value) -> Text {
    if (!isKind(value, Kind::String) && !isKind(value, Kind::Atom)) {
        fail("the text of a value that is not a String");
    }
    const auto* object = objectOf(value);
    return {reinterpret_cast<const char*>(object + 1), object->count};
}

// A String or an atom being written, of `size` bytes at most.
class Writer {
public:
    Writer(Kind kind, int64_t size)
        : m_object(newObject(kind, 0, static_cast<size_t>(size))), m_size(size) {}

    auto add(Text text) -> void {
        if (text.count > m_size - m_object->count) {
            fail("a String longer than its room");
        }
        memcpy(bytes() + m_object->count, text.bytes, static_cast<size_t>(text.count));
        m_object->count += text.count;
    }

    // For a writer with room for them, GMP's sign and final zero included.
    auto addDigits(mpz_srcptr number) -> void {
        mpz_get_str(bytes(), 10, number);
        m_object->count = text(bytes()).count;
    }

    auto value() const -> Value {
        return valueOf(m_object);
    }

private:
    auto bytes() const -> char* {
        return reinterpret_cast<char*>(m_object + 1);
    }

    Object* m_object;
    int64_t m_size;
};

// An Integer too large to be small, which takes `number` over.
static auto bigInteger(mpz_srcptr number) -> Value {
    auto* object = newObject(Kind::Integer, 0, sizeof(*number));
    *reinterpret_cast<mpz_ptr>(object + 1) = *number;
    return valueOf(object);
}

static auto bigOf(Value value) -> mpz_srcptr {
    return reinterpret_cast<mpz_srcptr>(objectOf(value) + 1);
}

// ── Objects ─────────────────────────────────────────────────────────────────

extern "C" auto kex_tagged(int64_t count) -> Value {
    return withParts(Kind::Tagged, count);
}

extern "C" auto kex_tuple(int64_t count) -> Value {
    return withParts(Kind::Tuple, count);
}

extern "C" auto kex_closure(int64_t count) -> Value {
    return withParts(Kind::Closure, count);
}

extern "C" auto kex_cons(Value head, Value tail) -> Value {
    const auto cell = withParts(Kind::Cell, 2);
    const auto parts = partsOf(cell);
    parts[0] = head;
    parts[1] = tail;
    return cell;
}

extern "C" auto kex_set_part(Value value, int64_t index, Value part) -> void {
    partsOf(value)[index] = part;
}

extern "C" auto kex_part(Value value, int64_t index) -> Value {
    return partsOf(value)[index];
}

// A function value's second part is a plain number, how many arguments it takes.
static auto takes(Value closure, int64_t arguments) -> bool {
    return bitsOf(partsOf(closure)[1]) == arguments;
}

extern "C" auto kex_code(Value closure, int64_t arguments) -> Code {
    if (!isKind(closure, Kind::Closure)) {
        fail("not a function");
    }
    if (!takes(closure, arguments)) {
        fail("a function called with another number of arguments");
    }
    return codeOf(closure);
}

// ── Atoms ───────────────────────────────────────────────────────────────────

extern "C" auto kex_string(const char* bytes, int64_t count) -> Value {
    Writer string(Kind::String, count);
    string.add({bytes, count});
    return string.value();
}

static auto stringOf(Text text) -> Value {
    return kex_string(text.bytes, text.count);
}

static auto sameText(Text a, Text b) -> bool {
    return a.count == b.count && memcmp(a.bytes, b.bytes, static_cast<size_t>(a.count)) == 0;
}

// The atoms there are, each once: cells, down to something that is not one.
static Value atoms = small(0);

extern "C" auto kex_atom(const char* bytes, int64_t count) -> Value {
    const Text name = {bytes, count};
    for (auto rest = atoms; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto atom = partsOf(rest)[0];
        if (sameText(textOf(atom), name)) {
            return atom;
        }
    }
    Writer atom(Kind::Atom, count);
    atom.add(name);
    atoms = kex_cons(atom.value(), atoms);
    return atom.value();
}

static auto atomNamed(const char* name) -> Value {
    const auto spelled = text(name);
    return kex_atom(spelled.bytes, spelled.count);
}

// The ones the runtime itself asks for, found when the program starts.
struct KnownAtoms {
    Value yes;
    Value no;
    Value none;
    Value unit;
    Value nil;
    Value emptyMap;
    Value range;
    Value just;
};

static KnownAtoms known;

static auto truth(bool holds) -> Value {
    return holds ? known.yes : known.no;
}

// ── Integers ────────────────────────────────────────────────────────────────

static auto isInteger(Value value) -> bool {
    return isSmall(value) || isKind(value, Kind::Integer);
}

// An Integer as GMP reads it, without a copy, so that there is nothing to free.
class Operand {
public:
    explicit Operand(Value value) {
        if (!isInteger(value)) {
            fail("only Integers can be calculated with yet");
        }
        if (!isSmall(value)) {
            m_number = bigOf(value);
            return;
        }
        const auto number = numberOf(value);
        const auto digit = static_cast<uint64_t>(number);
        m_digit = number < 0 ? 0 - digit : digit;
        m_number = mpz_roinit_n(m_small, &m_digit, number < 0 ? -1 : 1);
    }
    // It points into itself.
    Operand(const Operand&) = delete;
    auto operator=(const Operand&) -> Operand& = delete;

    auto number() const -> mpz_srcptr {
        return m_number;
    }

private:
    mp_limb_t m_digit = 0;
    mpz_t m_small;
    mpz_srcptr m_number;
};

// `number`, taken over: small again when it fits, so that equal Integers are
// kept alike.
static auto integerOf(mpz_ptr number) -> Value {
    if (mpz_fits_slong_p(number) && fits(mpz_get_si(number))) {
        const auto result = small(mpz_get_si(number));
        mpz_clear(number);
        return result;
    }
    return bigInteger(number);
}

using BigOperation = void (*)(mpz_ptr, mpz_srcptr, mpz_srcptr);

static auto calculate(BigOperation operation, Value a, Value b) -> Value {
    const Operand left(a);
    const Operand right(b);
    mpz_t result;
    mpz_init(result);
    operation(result, left.number(), right.number());
    return integerOf(result);
}

// A literal, as it is written.
extern "C" auto kex_integer(const char* digits, int64_t count) -> Value {
    mpz_t number;
    mpz_init(number);
    const bool negative = count > 0 && digits[0] == '-';
    for (int64_t i = negative ? 1 : 0; i < count; i++) {
        mpz_mul_ui(number, number, 10);
        mpz_add_ui(number, number, static_cast<unsigned long>(digits[i] - '0'));
    }
    if (negative) {
        mpz_neg(number, number);
    }
    return integerOf(number);
}

extern "C" auto kex_add(Value a, Value b) -> Value {
    int64_t sum = 0;
    // The one that marks a small Integer is in both.
    if (isSmall(a) && isSmall(b) && !__builtin_add_overflow(bitsOf(a) - 1, bitsOf(b), &sum)) {
        return static_cast<Value>(sum);
    }
    return calculate(mpz_add, a, b);
}

extern "C" auto kex_sub(Value a, Value b) -> Value {
    int64_t difference = 0;
    if (isSmall(a) && isSmall(b) &&
        !__builtin_sub_overflow(bitsOf(a), bitsOf(b) - 1, &difference)) {
        return static_cast<Value>(difference);
    }
    return calculate(mpz_sub, a, b);
}

extern "C" auto kex_mul(Value a, Value b) -> Value {
    int64_t product = 0;
    if (isSmall(a) && isSmall(b) && !__builtin_mul_overflow(numberOf(a), numberOf(b), &product) &&
        fits(product)) {
        return small(product);
    }
    return calculate(mpz_mul, a, b);
}

extern "C" auto kex_neg(Value a) -> Value {
    return kex_sub(small(0), a);
}

// Both round toward zero, as Kex's `/` and `%` do.
extern "C" auto kex_quot(Value a, Value b) -> Value {
    if (b == small(0)) {
        fail("division by zero");
    }
    if (isSmall(a) && isSmall(b) && fits(numberOf(a) / numberOf(b))) {
        return small(numberOf(a) / numberOf(b));
    }
    return calculate(mpz_tdiv_q, a, b);
}

extern "C" auto kex_rem(Value a, Value b) -> Value {
    if (b == small(0)) {
        fail("division by zero");
    }
    if (isSmall(a) && isSmall(b)) {
        return small(numberOf(a) % numberOf(b));
    }
    return calculate(mpz_tdiv_r, a, b);
}

// ── Comparing ───────────────────────────────────────────────────────────────

static auto equal(Value a, Value b) -> bool {
    while (a != b) {
        if (!sameKind(a, b)) {
            return false;
        }
        switch (kindOf(a)) {
            case Kind::Integer: return mpz_cmp(bigOf(a), bigOf(b)) == 0;
            case Kind::String: return sameText(textOf(a), textOf(b));
            case Kind::Atom:
            case Kind::Closure: return false;
            case Kind::Tagged:
            case Kind::Tuple: {
                const auto left = partsOf(a);
                const auto right = partsOf(b);
                for (int64_t i = 0; i < left.count; i++) {
                    if (!equal(left[i], right[i])) {
                        return false;
                    }
                }
                return true;
            }
            case Kind::Cell:
                if (!equal(partsOf(a)[0], partsOf(b)[0])) {
                    return false;
                }
                a = partsOf(a)[1];
                b = partsOf(b)[1];
                break;
        }
    }
    return true;
}

extern "C" auto kex_equal(Value a, Value b) -> Value {
    return truth(equal(a, b));
}

extern "C" auto kex_unequal(Value a, Value b) -> Value {
    return truth(!equal(a, b));
}

// Below zero where `a` comes first, zero where they are the same.
static auto compare(Value a, Value b) -> int {
    if (isSmall(a) && isSmall(b)) {
        return (a > b) - (a < b);
    }
    if (!isInteger(a) || !isInteger(b)) {
        fail("only Integers can be ordered yet");
    }
    const Operand left(a);
    const Operand right(b);
    return mpz_cmp(left.number(), right.number());
}

extern "C" auto kex_less(Value a, Value b) -> Value {
    return truth(compare(a, b) < 0);
}

extern "C" auto kex_greater(Value a, Value b) -> Value {
    return truth(compare(a, b) > 0);
}

extern "C" auto kex_at_most(Value a, Value b) -> Value {
    return truth(compare(a, b) <= 0);
}

extern "C" auto kex_at_least(Value a, Value b) -> Value {
    return truth(compare(a, b) >= 0);
}

extern "C" auto kex_not(Value a) -> Value {
    return truth(a == known.no);
}

// ── What a value is ─────────────────────────────────────────────────────────

extern "C" auto kex_is_tagged(Value value, Value tag, int64_t fields) -> Value {
    return truth(isKind(value, Kind::Tagged, fields + 1) && partsOf(value)[0] == tag);
}

extern "C" auto kex_is_tuple(Value value, int64_t count) -> Value {
    return truth(isKind(value, Kind::Tuple, count));
}

extern "C" auto kex_is_cons(Value value) -> Value {
    return truth(isKind(value, Kind::Cell));
}

extern "C" auto kex_is_integer(Value value) -> Value {
    return truth(isInteger(value));
}

extern "C" auto kex_is_string(Value value) -> Value {
    return truth(isKind(value, Kind::String));
}

extern "C" auto kex_is_atom(Value value) -> Value {
    return truth(isKind(value, Kind::Atom) && value != known.nil && value != known.emptyMap);
}

extern "C" auto kex_is_list(Value value) -> Value {
    return truth(value == known.nil || isKind(value, Kind::Cell));
}

// A record and a variant with fields are tuples too.
extern "C" auto kex_is_any_tuple(Value value) -> Value {
    return truth(isKind(value, Kind::Tuple) || isKind(value, Kind::Tagged));
}

extern "C" auto kex_is_function(Value value) -> Value {
    return truth(isKind(value, Kind::Closure));
}

extern "C" auto kex_takes_arguments(Value value, Value count) -> Value {
    return truth(isKind(value, Kind::Closure) && isSmall(count) && takes(value, numberOf(count)));
}

extern "C" auto kex_tuple_size(Value value) -> Value {
    return small(partsOf(value).count);
}

// ── Showing ─────────────────────────────────────────────────────────────────

// intrinsic kex.show/1
extern "C" auto kex_kex_show(Value value) -> Value {
    if (isKind(value, Kind::String)) {
        return value;
    }
    if (isInteger(value)) {
        const Operand integer(value);
        // Room for a sign and the zero GMP ends it with.
        Writer digits(Kind::String, static_cast<int64_t>(mpz_sizeinbase(integer.number(), 10)) + 2);
        digits.addDigits(integer.number());
        return digits.value();
    }
    if (value == known.unit) {
        return stringOf(text("()"));
    }
    if (value == known.none) {
        return stringOf(text(""));
    }
    if (value == known.yes || value == known.no) {
        return stringOf(textOf(value));
    }
    fail("a value of this type cannot be shown yet");
}

// intrinsic prelude.showValue/1
extern "C" auto kex_prelude_showValue(Value value) -> Value {
    return kex_kex_show(value);
}

// intrinsic integer.text/1
extern "C" auto kex_integer_text(Value value) -> Value {
    return kex_kex_show(value);
}

// The Strings in the tuple `strings`, one after the other.
extern "C" auto kex_join(Value strings) -> Value {
    int64_t count = 0;
    for (const auto string : partsOf(strings)) {
        count += textOf(string).count;
    }
    Writer joined(Kind::String, count);
    for (const auto string : partsOf(strings)) {
        joined.add(textOf(string));
    }
    return joined.value();
}

// intrinsic value.error/1
extern "C" [[noreturn]] auto kex_value_error(Value message) -> Value {
    fail(textOf(kex_kex_show(message)));
}

static auto isRange(Value value) -> bool {
    return isKind(value, Kind::Tagged) && partsOf(value)[0] == known.range;
}

// intrinsic kex.kind/1
// What sort of value it is, as an atom.
extern "C" auto kex_kex_kind(Value value) -> Value {
    if (isInteger(value)) {
        return atomNamed("integer");
    }
    if (value == known.yes || value == known.no) {
        return atomNamed("bool");
    }
    if (value == known.none) {
        return atomNamed("none");
    }
    if (value == known.unit) {
        return atomNamed("other");
    }
    if (value == known.nil) {
        return atomNamed("list");
    }
    if (value == known.emptyMap) {
        return atomNamed("map");
    }
    switch (kindOf(value)) {
        case Kind::Integer: return atomNamed("integer");
        case Kind::String: return atomNamed("string");
        case Kind::Cell: return atomNamed("list");
        case Kind::Atom: return atomNamed("atom");
        case Kind::Tuple: return atomNamed("tuple");
        case Kind::Tagged: return atomNamed(isRange(value) ? "other" : "tuple");
        case Kind::Closure: return atomNamed("other");
    }
    return atomNamed("other");
}

// ── Ranges ──────────────────────────────────────────────────────────────────

// intrinsic range.make/2
extern "C" auto kex_range_make(Value first, Value last) -> Value {
    const auto range = kex_tagged(3);
    const auto parts = partsOf(range);
    parts[0] = known.range;
    parts[1] = first;
    parts[2] = last;
    return range;
}

// intrinsic range.bounds/1
extern "C" auto kex_range_bounds(Value range) -> Value {
    const auto bounds = kex_tuple(2);
    const auto parts = partsOf(bounds);
    parts[0] = partsOf(range)[1];
    parts[1] = partsOf(range)[2];
    return bounds;
}

// intrinsic range.step/1
extern "C" auto kex_range_step(Value range) -> Value {
    return partsOf(range).count == 4 ? partsOf(range)[3] : small(1);
}

// intrinsic range.items/1
extern "C" auto kex_range_items(Value range) -> Value {
    const auto first = partsOf(range)[1];
    const auto last = partsOf(range)[2];
    const auto step = kex_range_step(range);
    if (!isInteger(first) || !isInteger(last)) {
        fail("only a range of Integers can be walked yet");
    }
    const bool up = compare(step, small(0)) > 0;
    // The items follow a cell of its own, which is left out.
    const auto before = kex_cons(first, known.nil);
    auto end = before;
    for (auto at = first; up ? compare(at, last) <= 0 : compare(at, last) >= 0;
         at = kex_add(at, step)) {
        const auto cell = kex_cons(at, known.nil);
        partsOf(end)[1] = cell;
        end = cell;
    }
    return partsOf(before)[1];
}

// ── For any type ────────────────────────────────────────────────────────────
//
// Library functions that find the one for the type of their argument, and so
// reach every type there is. These serve the types there are here, and fail for
// the rest.

// Whether its type may say itself what is equal.
static auto ownEquality(Value value) -> bool {
    if (isKind(value, Kind::Atom)) {
        const auto name = textOf(value);
        return value != known.none && value != known.unit && name.count > 0 &&
               name.bytes[0] >= 'A' && name.bytes[0] <= 'Z';
    }
    return isKind(value, Kind::Tagged) || isKind(value, Kind::Tuple) || isKind(value, Kind::Cell);
}

// intrinsic prelude.==/2
extern "C" auto kex_prelude___(Value a, Value b) -> Value {
    if (ownEquality(a) || ownEquality(b)) {
        fail("values of this type cannot be compared yet");
    }
    return kex_equal(a, b);
}

// intrinsic number.eq/2
extern "C" auto kex_number_eq(Value a, Value b) -> Value {
    return kex_prelude___(a, b);
}

// intrinsic prelude.items/1
extern "C" auto kex_prelude_items(Value value) -> Value {
    if (!isRange(value)) {
        fail("the items of a value of this type cannot be listed yet");
    }
    return kex_range_items(value);
}

static auto isStringNamed(Value value, const char* name) -> bool {
    return isKind(value, Kind::String) && sameText(textOf(value), text(name));
}

// intrinsic prelude.to/Showable/3
extern "C" auto kex_prelude_to_Showable(Value value, Value type, Value) -> Value {
    if (!isInteger(value) || !isKind(type, Kind::Tagged) ||
        !isStringNamed(partsOf(type)[1], "String")) {
        fail("a value of this type cannot be converted yet");
    }
    const auto just = kex_tagged(2);
    const auto parts = partsOf(just);
    parts[0] = known.just;
    parts[1] = kex_kex_show(value);
    return just;
}

// intrinsic io.inspect_plain/1
extern "C" auto kex_io_inspect_plain(Value value) -> Value {
    if (isKind(value, Kind::String)) {
        fail("a String cannot be shown as written yet");
    }
    return kex_kex_show(value);
}

// intrinsic fun.patternMismatch/2
extern "C" [[noreturn]] auto kex_fun_patternMismatch(Value where, Value value) -> Value {
    const auto message = kex_tuple(3);
    const auto parts = partsOf(message);
    parts[0] = where;
    parts[1] = stringOf(text("runtime error: pattern mismatch — got "));
    parts[2] = kex_io_inspect_plain(value);
    kex_value_error(kex_join(message));
}

// ── Output ──────────────────────────────────────────────────────────────────

// intrinsic io.print/1
extern "C" auto kex_io_print(Value value) -> Value {
    write(textOf(kex_kex_show(value)), stdout);
    return known.unit;
}

// intrinsic io.printLine/1
extern "C" auto kex_io_printLine(Value value) -> Value {
    kex_io_print(value);
    write(text("\n"), stdout);
    return known.unit;
}

// ── A program ───────────────────────────────────────────────────────────────

extern "C" auto kex_start() -> void {
    known.yes = atomNamed("true");
    known.no = atomNamed("false");
    known.none = atomNamed("None");
    known.unit = atomNamed("Kex.Unit");
    known.nil = atomNamed("[]");
    known.emptyMap = atomNamed("#{}");
    known.range = atomNamed("Range");
    known.just = atomNamed("Just");
}

extern "C" auto kex_finish() -> void {
    fflush(stdout);
}
