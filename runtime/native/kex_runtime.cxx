// The runtime of the programs `kex --emit-llvm` writes. Compile it with them:
//
//   clang -O2 -std=c++20 -fno-exceptions -Wno-override-module fact.ll kex_runtime.cxx $(pkg-config --cflags --libs gmp) -o fact
//
// A program with regular expressions needs PCRE2 too: the compiler then writes
// `KEX_USES_PCRE2` before all this, and `libpcre2-8` belongs beside `gmp` above.
//
// A Kex value is 64 bits. An odd one is an Integer of 63 bits, kept as twice
// itself and one. An even one points to an Object:
//   an Integer beyond 63 bits      its digits, by GMP; never one that fits
//   Float                          a double, always finite; where the emitted
//                                  code knows that it has one, a bare double
//   String                         UTF-8 bytes and how many
//   true, false, None, (), [], an atom, a constructor without fields
//                                  an Atom, one object for each name
//   a record, a constructor        its tag, an Atom, then its fields; a Char's
//                                  is its code point
//   a tuple, a cell of a list      its parts
//   a map                          a node of a tree: a key, its value, the nodes
//                                  before and after it, and how many there are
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
// A line `// intrinsic name/arity` says that the function below it implements
// that intrinsic; the compiler reads them, and refuses a program that needs
// another.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <gmp.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef KEX_USES_PCRE2
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#endif

// Not declared by every system's headers.
extern "C" char** environ;

static_assert(sizeof(void*) == 8 && sizeof(long) == 8 && GMP_NUMB_BITS == 64);

// ── Types ───────────────────────────────────────────────────────────────────

// A type of its own, so that no number is taken for one, and passed as the
// `i64` the emitted code gives. Reference counting will need a handle that owns
// one: it belongs here, and the functions below take and return it instead.
enum class Value : int64_t {};

// The ones from Tagged on hold parts.
enum class Kind { Integer, Float, String, Atom, Tagged, Tuple, Cell, Map, Closure };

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

// What the runtime knows of a record or a constructor: its type, its name, a
// record's fields or null, and its type's own `showValue` and `compare` or null.
// The emitted code has one for each that the program makes.
struct Shape {
    Text tag;
    int64_t arity;
    Text type;
    Text owner;
    Text name;
    const Text* fields;
    Value (*show)(Value);
    Value (*compare)(Value, Value);
    Value (*fromNumber)(Value, Value);
};
extern "C" const Shape kex_shapes[];
extern "C" const int64_t kex_shape_count;

// Gives every type there is, as `("record", "Point", fields)` with a tuple of name,
// type, whether it is optional, whether it has a default, and that as a function;
// and `("sum", "Shape", constructors)` with a tuple of name, types and tag. Null in
// a program that never asks.
extern "C" Value (*const kex_layouts)();

// Call a function value; the emitted code has them, whose calls C++ cannot make.
extern "C" auto kex_apply0(Value function) -> Value;
extern "C" auto kex_apply1(Value function, Value a) -> Value;
extern "C" auto kex_apply2(Value function, Value a, Value b) -> Value;
extern "C" auto kex_apply3(Value function, Value a, Value b, Value c) -> Value;
extern "C" auto kex_apply4(Value function, Value a, Value b, Value c, Value d) -> Value;
extern "C" auto kex_apply5(Value function, Value a, Value b, Value c, Value d, Value e) -> Value;
extern "C" auto kex_apply6(Value function, Value a, Value b, Value c, Value d, Value e, Value f)
    -> Value;

// Code that takes so many arguments and calls `kex_call` with them, for a
// function value that takes another number.
static constexpr int64_t kMostArguments = 6;
extern "C" const Code kex_calls[kMostArguments + 1];

// ── Failures ────────────────────────────────────────────────────────────────

static auto write(Text text, FILE* file) -> void {
    fwrite(text.bytes, 1, static_cast<size_t>(text.count), file);
}

// The program's own output, which `Mock.IO` can take instead of the terminal.
static auto say(Text text, FILE* file) -> void;

// Where a `trying` goes on when something in it fails: C's `setjmp`, which the
// emitted code calls with it. The code keeps it in 512 bytes of its frame.
struct Handler {
    jmp_buf place;
    Handler* outer;
    // The one of a function that `.try` leaves takes only that.
    bool tryOnly;
    // The number of the call a `return` in a block goes back to, which takes
    // nothing else, or 0.
    int64_t call;
    // The `calledAt` there.
    Value site;
};
static_assert(sizeof(Handler) <= 512 && alignof(Handler) <= 16);

// The innermost, and what failed on the way to it.
static Handler* handlers = nullptr;
static Value failure{};

// Where the program called the library function it is in, a String, or zero.
static Value calledAt{};

extern "C" auto kex_try_begin(Handler* handler, int64_t tryOnly) -> void {
    handler->outer = handlers;
    handler->tryOnly = tryOnly != 0;
    handler->call = 0;
    handler->site = calledAt;
    handlers = handler;
}

extern "C" auto kex_try_end(const Handler* handler) -> void {
    handlers = handler->outer;
}

extern "C" auto kex_failure() -> Value {
    return failure;
}

[[noreturn]] static auto goOnWith(Value value) -> void {
    const auto* handler = handlers;
    handlers = handler->outer;
    calledAt = handler->site;
    failure = value;
    _longjmp(const_cast<Handler*>(handler)->place, 1);
}

[[noreturn]] static auto endWith(Text a, Text b, Text c, Text d) -> void {
    fflush(stdout);
    const Text parts[] = {text("Error: "), a, b, c, d, text("\n")};
    for (const auto part : parts) {
        write(part, stderr);
    }
    exit(1);
}

// No `rescue` takes this: it would need memory.
[[noreturn]] static auto outOfMemory() -> void {
    endWith(text("out of memory"), text(""), text(""), text(""));
}

static auto joined(Text a, Text b, Text c, Text d) -> Value;
static auto stringOf(Text text) -> Value;
static auto textOf(Value value) -> Text;

static auto startsWith(Text string, Text start) -> bool {
    return string.count >= start.count &&
           memcmp(string.bytes, start.bytes, static_cast<size_t>(start.count)) == 0;
}

// Whether `message` has a place before it: "file:line:column: runtime error: ".
static auto namesPlace(Text message) -> bool {
    const auto error = text(": runtime error: ");
    for (int64_t i = 0; i < message.count; i++) {
        if (!startsWith({message.bytes + i, message.count - i}, error)) {
            continue;
        }
        // The column, then the line.
        auto at = i;
        int numbers = 0;
        while (numbers < 2) {
            const auto end = at;
            while (at > 0 && message.bytes[at - 1] >= '0' && message.bytes[at - 1] <= '9') {
                at--;
            }
            if (at == end || at == 0 || message.bytes[at - 1] != ':') {
                break;
            }
            at--;
            numbers++;
        }
        if (numbers == 2) {
            return true;
        }
    }
    return false;
}

// A failure's message, which names the place the program called the library at
// unless it names one.
static auto placed(Text message) -> Value {
    if (calledAt == Value{} || startsWith(message, text("assertion failed")) ||
        namesPlace(message)) {
        return stringOf(message);
    }
    const auto error = text("runtime error: ");
    const auto skipped = startsWith(message, error) ? error.count : 0;
    return joined(
        textOf(calledAt), text(": "), error, {message.bytes + skipped, message.count - skipped});
}

// intrinsic value.enter/1
// Before a call of a library function at `site`: where the one around it was
// called.
extern "C" auto kex_value_enter(Value site) -> Value {
    const auto outer = calledAt;
    calledAt = site;
    return outer;
}

// intrinsic value.leave/2
// After it, with what it gave.
extern "C" auto kex_value_leave(Value outer, Value result) -> Value {
    calledAt = outer;
    return result;
}

// A failure, with these after one another as its message: what a `rescue` gets,
// or the end of the program.
[[noreturn]] static auto failWith(Text a, Text b = text(""), Text c = text(""), Text d = text(""))
    -> void {
    while (handlers && (handlers->tryOnly || handlers->call != 0)) {
        handlers = handlers->outer;
    }
    const auto message = placed(textOf(joined(a, b, c, d)));
    if (handlers) {
        goOnWith(message);
    }
    endWith(textOf(message), text(""), text(""), text(""));
}

[[noreturn]] static auto fail(Text message) -> void {
    failWith(message);
}

[[noreturn]] static auto fail(const char* message) -> void {
    failWith(text(message));
}

// What an operation written at `site` ("file:line:column: ") fails with, as on
// BEAM.
[[noreturn]] static auto failAt(Text site, Text what, Text more = text("")) -> void {
    failWith(site, text("runtime error: "), what, more);
}

[[noreturn]] static auto failAbout(Text what, Text why) -> void {
    failWith(what, why);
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
        outOfMemory();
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

static auto valueOfCode(Code code) -> Value {
    return static_cast<Value>(reinterpret_cast<int64_t>(code));
}

// The bytes of a String, or of an atom's name.
static auto textOf(Value value) -> Text {
    if (!isKind(value, Kind::String) && !isKind(value, Kind::Atom)) {
        fail("the text of a value that is not a String");
    }
    const auto* object = objectOf(value);
    return {reinterpret_cast<const char*>(object + 1), object->count};
}

// A String or an atom being written, in room for `size` bytes that grows.
class Writer {
public:
    Writer(Kind kind, int64_t size)
        : m_object(newObject(kind, 0, static_cast<size_t>(size))), m_size(size) {}

    auto add(Text text) -> void {
        if (text.count > m_size - m_object->count) {
            m_size = (m_object->count + text.count) * 2;
            m_object = static_cast<Object*>(
                realloc(m_object, sizeof(Object) + static_cast<size_t>(m_size)));
            if (!m_object) {
                outOfMemory();
            }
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

static auto joined(Text a, Text b, Text c, Text d) -> Value {
    Writer out(Kind::String, a.count + b.count + c.count + d.count);
    const Text parts[] = {a, b, c, d};
    for (const auto part : parts) {
        out.add(part);
    }
    return out.value();
}

// An Integer too large to be small, which takes `number` over.
static auto bigInteger(mpz_srcptr number) -> Value {
    auto* object = newObject(Kind::Integer, 0, sizeof(*number));
    *reinterpret_cast<mpz_ptr>(object + 1) = *number;
    return valueOf(object);
}

static auto bigOf(Value value) -> mpz_srcptr {
    return reinterpret_cast<mpz_srcptr>(objectOf(value) + 1);
}

extern "C" auto kex_float(double number) -> Value {
    auto* object = newObject(Kind::Float, 0, sizeof(number));
    *reinterpret_cast<double*>(object + 1) = number;
    return valueOf(object);
}

extern "C" auto kex_float_value(Value value) -> double {
    if (!isKind(value, Kind::Float)) {
        fail("a value that is not a Float where one was to be");
    }
    return *reinterpret_cast<const double*>(objectOf(value) + 1);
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

// The code to call it by with so many arguments, which it need not take.
extern "C" auto kex_code(Value closure, int64_t arguments) -> Code {
    if (!isKind(closure, Kind::Closure)) {
        fail("not a function");
    }
    if (takes(closure, arguments)) {
        return codeOf(closure);
    }
    if (arguments > kMostArguments) {
        fail("a function called with so many more arguments than it takes");
    }
    return kex_calls[arguments];
}

static auto applyAll(Value closure, Parts args) -> Value {
    const auto* a = args.first;
    switch (args.count) {
        case 0: return kex_apply0(closure);
        case 1: return kex_apply1(closure, a[0]);
        case 2: return kex_apply2(closure, a[0], a[1]);
        case 3: return kex_apply3(closure, a[0], a[1], a[2]);
        case 4: return kex_apply4(closure, a[0], a[1], a[2], a[3]);
        case 5: return kex_apply5(closure, a[0], a[1], a[2], a[3], a[4]);
        case 6: return kex_apply6(closure, a[0], a[1], a[2], a[3], a[4], a[5]);
        default: fail("a function value cannot take so many arguments yet");
    }
}

// `args` with those of `more` after them.
static auto withMore(Parts args, Parts more) -> Value {
    const auto all = kex_tuple(args.count + more.count);
    int64_t at = 0;
    for (const auto part : args) {
        partsOf(all)[at++] = part;
    }
    for (const auto part : more) {
        partsOf(all)[at++] = part;
    }
    return all;
}

// Calls a block that reassigns variables around it, which kex_fun_threadStates
// made `closure` of: their values are the head of the cell it holds. The block
// takes them after its arguments, and gives its result with the new ones.
static auto threadedStep(Value closure, Parts args) -> Value {
    const auto state = partsOf(partsOf(closure)[3]);
    const auto result = applyAll(partsOf(closure)[2], partsOf(withMore(args, {state.first, 1})));
    state[0] = partsOf(result)[1];
    return partsOf(result)[0];
}

// Calls a function value that does not take as many arguments as the tuple
// `given` has. One of several parameters takes a tuple of as many apart, or
// waits for the rest; one of none ignores them; and what it gives takes those
// too many.
//
// One that waits is a function value too, of this code, with the one it calls
// and what that has been given.
extern "C" auto kex_call(Value closure, Value given) -> Value {
    const auto args = partsOf(given);
    const auto taken = bitsOf(partsOf(closure)[1]);
    if (args.count == taken && isKind(partsOf(closure)[3], Kind::Cell)) {
        return threadedStep(closure, args);
    }
    if (args.count == taken) {
        return applyAll(partsOf(closure)[2], partsOf(withMore(partsOf(partsOf(closure)[3]), args)));
    }
    if (args.count == 1 && isKind(args[0], Kind::Tuple, taken)) {
        return applyAll(closure, partsOf(args[0]));
    }
    if (args.count < taken) {
        const auto left = taken - args.count;
        if (left > kMostArguments) {
            fail("a function that waits for so many arguments cannot be made yet");
        }
        const auto waiting = kex_closure(4);
        const auto parts = partsOf(waiting);
        parts[0] = valueOfCode(kex_calls[left]);
        parts[1] = static_cast<Value>(left);
        parts[2] = closure;
        parts[3] = given;
        return waiting;
    }
    const auto result = applyAll(closure, {args.first, taken});
    if (taken == 0 && !isKind(result, Kind::Closure)) {
        return result;
    }
    return applyAll(result, {args.first + taken, args.count - taken});
}

// intrinsic fun.threadStates/3
// Runs a statement whose blocks reassign variables around it.
extern "C" auto kex_fun_threadStates(Value blocks, Value initial, Value statement) -> Value {
    const auto state = kex_cons(initial, initial);
    int64_t count = 0;
    for (auto rest = blocks; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        count++;
    }
    const auto steps = kex_tuple(count);
    int64_t at = 0;
    for (auto rest = blocks; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto block = partsOf(rest)[0];
        const auto left = bitsOf(partsOf(block)[1]) - 1;
        if (left > kMostArguments) {
            fail("a block of so many parameters cannot reassign variables yet");
        }
        const auto step = kex_closure(4);
        const auto parts = partsOf(step);
        parts[0] = valueOfCode(kex_calls[left]);
        parts[1] = static_cast<Value>(left);
        parts[2] = block;
        parts[3] = state;
        partsOf(steps)[at++] = step;
    }
    const auto both = kex_tuple(2);
    partsOf(both)[0] = applyAll(statement, partsOf(steps));
    partsOf(both)[1] = partsOf(state)[0];
    return both;
}

// intrinsic fun.threadState/3
extern "C" auto kex_fun_threadState(Value block, Value initial, Value statement) -> Value {
    return kex_fun_threadStates(kex_cons(block, initial), initial, statement);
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
    Value voidValue;
    Value nil;
    Value emptyMap;
    Value range;
    Value character;
    Value just;
    Value ok;
    Value error;
    Value less;
    Value equal;
    Value greater;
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

// ── Numbers ─────────────────────────────────────────────────────────────────

static auto isFloat(Value value) -> bool {
    return isKind(value, Kind::Float);
}

static auto isNumber(Value value) -> bool {
    return isInteger(value) || isFloat(value);
}

// The Float nearest to a number, the even one of two as near; infinite for an
// Integer past them all.
static auto nearestFloat(Value value) -> double {
    if (isFloat(value)) {
        return kex_float_value(value);
    }
    if (isSmall(value)) {
        return static_cast<double>(numberOf(value));
    }
    // Its first 64 bits, the last of them set where any after it is, round as
    // all of it does.
    const auto* number = bigOf(value);
    const auto bits = mpz_sizeinbase(number, 2);
    const auto left = bits > 64 ? bits - 64 : 0;
    if (left > 1024) {
        return mpz_sgn(number) < 0 ? -__builtin_inf() : __builtin_inf();
    }
    mpz_t first;
    mpz_init(first);
    mpz_tdiv_q_2exp(first, number, left);
    auto digit = mpz_getlimbn(first, 0);
    mpz_clear(first);
    if (left > 0 && mpz_scan1(number, 0) < left) {
        digit |= 1;
    }
    const auto size = __builtin_ldexp(static_cast<double>(digit), static_cast<int>(left));
    return mpz_sgn(number) < 0 ? -size : size;
}

// Numbered as the emitted code asks for them (src/backend/llvm.cxx).
enum class Operation : int64_t { Add, Subtract, Multiply, Divide, Power };

static auto calculated(Operation operation, double a, double b) -> double {
    switch (operation) {
        case Operation::Add: return a + b;
        case Operation::Subtract: return a - b;
        case Operation::Multiply: return a * b;
        case Operation::Divide: return a / b;
        case Operation::Power: return pow(a, b);
    }
    return 0;
}

// Why `operation` on two numbers gives no Float.
[[noreturn]] static auto arithmeticFailed(Operation operation, double a, double b, Text site)
    -> void {
    if (operation == Operation::Divide && b == 0) {
        failAt(site, text("division by zero"));
    }
    const auto sign = [](bool negative) { return text(negative ? "-Infinity)" : "Infinity)"); };
    const bool first = __builtin_fabs(a) >= __builtin_fabs(b);
    switch (operation) {
        case Operation::Add:
            failAt(site, text("Float addition: result overflowed ("), sign(first ? a < 0 : b < 0));
        case Operation::Subtract:
            failAt(
                site, text("Float subtraction: result overflowed ("), sign(first ? a < 0 : b >= 0));
        case Operation::Multiply:
            failAt(
                site, text("Float multiplication: result overflowed ("), sign((a < 0) != (b < 0)));
        case Operation::Divide:
            failAt(site, text("Float division: result overflowed ("), sign((a < 0) != (b < 0)));
        case Operation::Power:
            failAt(
                site, text("exponentiation: result overflowed ("),
                sign(a < 0 && fabs(fmod(b, 2)) == 1));
    }
    fail("an operation there is not");
}

extern "C" [[noreturn]] auto
kex_float_failed(Operation operation, double a, double b, const char* site, int64_t count) -> void {
    arithmeticFailed(operation, a, b, {site, count});
}

// Two numbers, not both Integers.
static auto calculateFloats(Operation operation, Value a, Value b, Text site) -> Value {
    if (!isNumber(a) || !isNumber(b)) {
        fail("only numbers can be calculated with yet");
    }
    const auto left = nearestFloat(a);
    const auto right = nearestFloat(b);
    const auto result = calculated(operation, left, right);
    if (!__builtin_isfinite(left) || !__builtin_isfinite(right) || !__builtin_isfinite(result)) {
        arithmeticFailed(operation, left, right, site);
    }
    return kex_float(result);
}

static auto add(Value a, Value b, Text site) -> Value {
    int64_t sum = 0;
    // The one that marks a small Integer is in both.
    if (isSmall(a) && isSmall(b) && !__builtin_add_overflow(bitsOf(a) - 1, bitsOf(b), &sum)) {
        return static_cast<Value>(sum);
    }
    return isInteger(a) && isInteger(b) ? calculate(mpz_add, a, b)
                                        : calculateFloats(Operation::Add, a, b, site);
}

static auto subtract(Value a, Value b, Text site) -> Value {
    int64_t difference = 0;
    if (isSmall(a) && isSmall(b) &&
        !__builtin_sub_overflow(bitsOf(a), bitsOf(b) - 1, &difference)) {
        return static_cast<Value>(difference);
    }
    return isInteger(a) && isInteger(b) ? calculate(mpz_sub, a, b)
                                        : calculateFloats(Operation::Subtract, a, b, site);
}

static auto multiply(Value a, Value b, Text site) -> Value {
    int64_t product = 0;
    if (isSmall(a) && isSmall(b) && !__builtin_mul_overflow(numberOf(a), numberOf(b), &product) &&
        fits(product)) {
        return small(product);
    }
    return isInteger(a) && isInteger(b) ? calculate(mpz_mul, a, b)
                                        : calculateFloats(Operation::Multiply, a, b, site);
}

// Of two Integers rounded toward zero, as Kex's `/` and `%` do.
static auto divide(Value a, Value b, Text site) -> Value {
    if (b == small(0)) {
        failAt(site, text("division by zero"));
    }
    if (isSmall(a) && isSmall(b) && fits(numberOf(a) / numberOf(b))) {
        return small(numberOf(a) / numberOf(b));
    }
    return isInteger(a) && isInteger(b) ? calculate(mpz_tdiv_q, a, b)
                                        : calculateFloats(Operation::Divide, a, b, site);
}

extern "C" auto kex_add(Value a, Value b, const char* site, int64_t count) -> Value {
    return add(a, b, {site, count});
}

extern "C" auto kex_sub(Value a, Value b, const char* site, int64_t count) -> Value {
    return subtract(a, b, {site, count});
}

extern "C" auto kex_mul(Value a, Value b, const char* site, int64_t count) -> Value {
    return multiply(a, b, {site, count});
}

extern "C" auto kex_div(Value a, Value b, const char* site, int64_t count) -> Value {
    return divide(a, b, {site, count});
}

extern "C" auto kex_neg(Value a) -> Value {
    return isFloat(a) ? kex_float(-kex_float_value(a)) : subtract(small(0), a, text(""));
}

extern "C" auto kex_rem(Value a, Value b) -> Value {
    if (b == small(0)) {
        fail("modulo by zero");
    }
    if (isSmall(a) && isSmall(b)) {
        return small(numberOf(a) % numberOf(b));
    }
    return calculate(mpz_tdiv_r, a, b);
}

// intrinsic integer.modulo/2
// With the sign of `b`, where kex_rem has that of `a`.
extern "C" auto kex_integer_modulo(Value a, Value b) -> Value {
    return kex_rem(add(kex_rem(a, b), b, text("")), b);
}

static auto power(Value a, Value b, Text site) -> Value {
    if (!isInteger(a) || !isInteger(b) || (isSmall(b) && numberOf(b) < 0)) {
        return calculateFloats(Operation::Power, a, b, site);
    }
    if (!isSmall(b)) {
        fail("a power too large to calculate");
    }
    auto result = small(1);
    auto factor = a;
    for (auto left = numberOf(b); left > 0; left >>= 1) {
        if (left & 1) {
            result = multiply(result, factor, text(""));
        }
        if (left > 1) {
            factor = multiply(factor, factor, text(""));
        }
    }
    return result;
}

extern "C" auto kex_pow(Value a, Value b, const char* site, int64_t count) -> Value {
    return power(a, b, {site, count});
}

// ── Bits ────────────────────────────────────────────────────────────────────

// intrinsic bits.and/2
extern "C" auto kex_bits_and(Value a, Value b) -> Value {
    return calculate(mpz_and, a, b);
}

// intrinsic bits.or/2
extern "C" auto kex_bits_or(Value a, Value b) -> Value {
    return calculate(mpz_ior, a, b);
}

// intrinsic bits.xor/2
extern "C" auto kex_bits_xor(Value a, Value b) -> Value {
    return calculate(mpz_xor, a, b);
}

// intrinsic bits.not/1
extern "C" auto kex_bits_not(Value number) -> Value {
    return subtract(small(-1), number, text(""));
}

// Where a bit is, for the function `name`.
static auto placeOfBit(Value at, const char* name) -> mp_bitcnt_t {
    if (!isSmall(at) ? mpz_sgn(Operand(at).number()) < 0 : numberOf(at) < 0) {
        fail(textOf(joined(
            text("Bits."), text(name), text(": bit position cannot be negative"), text(""))));
    }
    return isSmall(at) ? static_cast<mp_bitcnt_t>(numberOf(at)) : ~mp_bitcnt_t{0};
}

// A bit that is to be set takes this much room.
static auto placeOfSetBit(Value at, const char* name) -> mp_bitcnt_t {
    const auto place = placeOfBit(at, name);
    constexpr auto kMostBits = mp_bitcnt_t{1} << 32;
    if (place >= kMostBits) {
        fail("the Integer is too large");
    }
    return place;
}

static auto shifted(void (*shift)(mpz_ptr, mpz_srcptr, mp_bitcnt_t), Value number, mp_bitcnt_t by)
    -> Value {
    mpz_t result;
    mpz_init(result);
    shift(result, Operand(number).number(), by);
    return integerOf(result);
}

static auto bitAlone(Value at, const char* name) -> Value {
    return shifted(mpz_mul_2exp, small(1), placeOfSetBit(at, name));
}

// intrinsic bits.shiftLeft/2
extern "C" auto kex_bits_shiftLeft(Value number, Value by) -> Value {
    return shifted(mpz_mul_2exp, number, placeOfSetBit(by, "shiftLeft"));
}

// intrinsic bits.shiftRight/2
extern "C" auto kex_bits_shiftRight(Value number, Value by) -> Value {
    return shifted(mpz_fdiv_q_2exp, number, placeOfBit(by, "shiftRight"));
}

// intrinsic bits.test?/2
extern "C" auto kex_bits_test_(Value number, Value at) -> Value {
    return truth(mpz_tstbit(Operand(number).number(), placeOfBit(at, "test?")) != 0);
}

// intrinsic bits.set/2
extern "C" auto kex_bits_set(Value number, Value at) -> Value {
    return kex_bits_or(number, bitAlone(at, "set"));
}

// intrinsic bits.clear/2
extern "C" auto kex_bits_clear(Value number, Value at) -> Value {
    return kex_bits_and(number, kex_bits_not(bitAlone(at, "clear")));
}

// intrinsic bits.toggle/2
extern "C" auto kex_bits_toggle(Value number, Value at) -> Value {
    return kex_bits_xor(number, bitAlone(at, "toggle"));
}

static auto failIfNegative(Value number, const char* message) -> void {
    if (mpz_sgn(Operand(number).number()) < 0) {
        fail(message);
    }
}

// intrinsic bits.count/1
extern "C" auto kex_bits_count(Value number) -> Value {
    failIfNegative(number, "Bits.count is undefined for a negative Integer");
    return small(static_cast<int64_t>(mpz_popcount(Operand(number).number())));
}

// intrinsic bits.width/1
extern "C" auto kex_bits_width(Value number) -> Value {
    failIfNegative(number, "Bits.width is undefined for a negative Integer");
    return number == small(0)
               ? number
               : small(static_cast<int64_t>(mpz_sizeinbase(Operand(number).number(), 2)));
}

// intrinsic number.pow/3
extern "C" auto kex_number_pow(Value a, Value b, Value site) -> Value {
    return power(a, b, textOf(site));
}

// The Float `number` that `what` gives, unless there is none.
static auto mathResult(Text what, double number) -> Value {
    if (__builtin_isnan(number)) {
        failAbout(what, text(": undefined result (NaN)"));
    }
    if (!__builtin_isfinite(number)) {
        failAbout(
            what,
            text(
                number < 0 ? ": result overflowed (-Infinity)" : ": result overflowed (Infinity)"));
    }
    return kex_float(number);
}

// A number `what` is given, as a machine's.
static auto mathNumber(Text what, Value value) -> double {
    const auto number = nearestFloat(value);
    if (!__builtin_isfinite(number)) {
        failAbout(what, text(": the Integer is too large for a Float"));
    }
    return number;
}

static auto math(Text what, double (*operation)(double), Value value) -> Value {
    return mathResult(what, operation(mathNumber(what, value)));
}

// intrinsic number.sqrt/1
extern "C" auto kex_number_sqrt(Value value) -> Value {
    return math(text("sqrt"), sqrt, value);
}

// intrinsic math.sqrt/1
extern "C" auto kex_math_sqrt(Value value) -> Value {
    return math(text("Math.sqrt"), sqrt, value);
}

// intrinsic math.sin/1
extern "C" auto kex_math_sin(Value value) -> Value {
    return math(text("Math.sin"), sin, value);
}

// intrinsic math.cos/1
extern "C" auto kex_math_cos(Value value) -> Value {
    return math(text("Math.cos"), cos, value);
}

// intrinsic math.tan/1
extern "C" auto kex_math_tan(Value value) -> Value {
    return math(text("Math.tan"), tan, value);
}

// intrinsic math.asin/1
extern "C" auto kex_math_asin(Value value) -> Value {
    return math(text("Math.asin"), asin, value);
}

// intrinsic math.acos/1
extern "C" auto kex_math_acos(Value value) -> Value {
    return math(text("Math.acos"), acos, value);
}

// intrinsic math.atan/1
extern "C" auto kex_math_atan(Value value) -> Value {
    return math(text("Math.atan"), atan, value);
}

// intrinsic math.sinh/1
extern "C" auto kex_math_sinh(Value value) -> Value {
    return math(text("Math.sinh"), sinh, value);
}

// intrinsic math.cosh/1
extern "C" auto kex_math_cosh(Value value) -> Value {
    return math(text("Math.cosh"), cosh, value);
}

// intrinsic math.tanh/1
extern "C" auto kex_math_tanh(Value value) -> Value {
    return math(text("Math.tanh"), tanh, value);
}

// intrinsic math.exp/1
extern "C" auto kex_math_exp(Value value) -> Value {
    return math(text("Math.exp"), exp, value);
}

// A logarithm, which an Integer past the Floats has too. `base` is the natural
// one of its base.
static auto logarithm(Text what, double (*operation)(double), double base, Value value) -> double {
    if (isFloat(value) || __builtin_isfinite(nearestFloat(value)) || mpz_sgn(bigOf(value)) < 0) {
        return operation(mathNumber(what, value));
    }
    const auto shift = mpz_sizeinbase(bigOf(value), 2) - 53;
    mpz_t first;
    mpz_init(first);
    mpz_tdiv_q_2exp(first, bigOf(value), shift);
    const auto natural = log(mpz_get_d(first)) + static_cast<double>(shift) * log(2.0);
    mpz_clear(first);
    return natural / base;
}

// intrinsic math.log/1
extern "C" auto kex_math_log_1(Value value) -> Value {
    const auto what = text("Math.log");
    return mathResult(what, logarithm(what, log, 1, value));
}

// intrinsic math.log/2
extern "C" auto kex_math_log_2(Value value, Value base) -> Value {
    const auto what = text("Math.log");
    return mathResult(what, logarithm(what, log, 1, value) / logarithm(what, log, 1, base));
}

// intrinsic math.log2/1
extern "C" auto kex_math_log2(Value value) -> Value {
    const auto what = text("Math.log2");
    return mathResult(what, logarithm(what, log2, log(2.0), value));
}

// intrinsic math.log10/1
extern "C" auto kex_math_log10(Value value) -> Value {
    const auto what = text("Math.log10");
    return mathResult(what, logarithm(what, log10, log(10.0), value));
}

// intrinsic math.pow/2
extern "C" auto kex_math_pow(Value a, Value b) -> Value {
    const auto what = text("Math.pow");
    return mathResult(what, pow(mathNumber(what, a), mathNumber(what, b)));
}

// intrinsic math.atan2/2
extern "C" auto kex_math_atan2(Value y, Value x) -> Value {
    const auto what = text("Math.atan2");
    return mathResult(what, atan2(mathNumber(what, y), mathNumber(what, x)));
}

// intrinsic math.hypot/2
// Scaled where the squares would leave the Floats and the result does not.
extern "C" auto kex_math_hypot(Value x, Value y) -> Value {
    const auto what = text("Math.hypot");
    const auto a = __builtin_fabs(mathNumber(what, x));
    const auto b = __builtin_fabs(mathNumber(what, y));
    const auto large = a > b ? a : b;
    const auto small = a > b ? b : a;
    if (large == 0) {
        return kex_float(0);
    }
    if (large < 1e150 && small > 1e-150) {
        return kex_float(sqrt(a * a + b * b));
    }
    const auto ratio = small / large;
    return mathResult(what, large * sqrt(1 + ratio * ratio));
}

// intrinsic math.cbrt/1
// The whole root of a whole cube.
extern "C" auto kex_math_cbrt(Value value) -> Value {
    const auto number = mathNumber(text("Math.cbrt"), value);
    const auto size = __builtin_fabs(number);
    const auto root = pow(size, 1.0 / 3.0);
    const auto whole = round(root);
    const auto nearest = whole * whole * whole == size ? whole : root;
    return kex_float(number < 0 ? -nearest : nearest);
}

// intrinsic float.formatFixed/2
// A Float with so many decimals, a tie going away from zero where C takes the
// even digit. A Float has at most 1074 decimals, so all of them are asked for.
extern "C" auto kex_float_formatFixed(Value value, Value places) -> Value {
    if (!isFloat(value) || !isSmall(places) || numberOf(places) < 0 || numberOf(places) > 15) {
        fail("decimal places must be between 0 and 15");
    }
    // A zero before them, for what is carried.
    char digits[1500] = "0";
    const auto number = kex_float_value(value);
    snprintf(digits + 1, sizeof digits - 1, "%.1074f", __builtin_fabs(number));
    const auto point = strchr(digits, '.') - digits;
    const auto end = numberOf(places) == 0 ? point : point + 1 + numberOf(places);
    if (digits[numberOf(places) == 0 ? point + 1 : end] >= '5') {
        auto at = end - 1;
        while (digits[at] == '9' || digits[at] == '.') {
            digits[at] = digits[at] == '.' ? '.' : '0';
            at--;
        }
        digits[at]++;
    }
    const auto start = digits[0] == '0' ? 1 : 0;
    const Text written = {digits + start, end - start};
    bool isZero = true;
    for (int64_t i = 0; i < written.count; i++) {
        isZero = isZero && (written.bytes[i] == '0' || written.bytes[i] == '.');
    }
    Writer out(Kind::String, written.count + 1);
    out.add(text(number < 0 && !isZero ? "-" : ""));
    out.add(written);
    return out.value();
}

// A Float that is a whole number, as an Integer.
static auto integerFrom(double whole) -> Value {
    if (__builtin_fabs(whole) < 0x1p62) {
        return small(static_cast<int64_t>(whole));
    }
    mpz_t number;
    mpz_init_set_d(number, whole);
    return integerOf(number);
}

enum class Rounding { Down, Up, Nearest, TowardZero };

// `value` as an Integer. A half is rounded away from zero.
static auto rounded(Value value, Rounding rounding) -> Value {
    if (isInteger(value)) {
        return value;
    }
    const auto number = kex_float_value(value);
    // From there on every Float is a whole number.
    if (__builtin_fabs(number) >= 0x1p52) {
        return integerFrom(number);
    }
    const auto whole = static_cast<int64_t>(number);
    const auto over = number - static_cast<double>(whole);
    switch (rounding) {
        case Rounding::Down: return small(over < 0 ? whole - 1 : whole);
        case Rounding::Up: return small(over > 0 ? whole + 1 : whole);
        case Rounding::Nearest:
            return small(over >= 0.5 ? whole + 1 : over <= -0.5 ? whole - 1 : whole);
        case Rounding::TowardZero: return small(whole);
    }
    return small(whole);
}

// intrinsic number.floor/1
extern "C" auto kex_number_floor(Value value) -> Value {
    return rounded(value, Rounding::Down);
}

// intrinsic number.ceil/1
extern "C" auto kex_number_ceil(Value value) -> Value {
    return rounded(value, Rounding::Up);
}

// intrinsic number.round/1
extern "C" auto kex_number_round(Value value) -> Value {
    return rounded(value, Rounding::Nearest);
}

// intrinsic number.toInteger/1
extern "C" auto kex_number_toInteger(Value value) -> Value {
    return rounded(value, Rounding::TowardZero);
}

// intrinsic math.floor/1
extern "C" auto kex_math_floor(Value value) -> Value {
    return kex_number_floor(value);
}

// intrinsic number.abs/1
extern "C" auto kex_number_abs(Value value) -> Value {
    if (isFloat(value)) {
        return kex_float(__builtin_fabs(kex_float_value(value)));
    }
    const Operand number(value);
    return mpz_sgn(number.number()) < 0 ? kex_neg(value) : value;
}

// intrinsic math.abs/1
extern "C" auto kex_math_abs(Value value) -> Value {
    return kex_number_abs(value);
}

static auto isStringNamed(Value value, const char* name) -> bool {
    return isKind(value, Kind::String) && sameText(textOf(value), text(name));
}

// Whether `name` ends in `.` and `last`: `Shapes.Circle` in `Circle`.
static auto isInside(Text name, Text last) -> bool {
    const auto before = name.count - last.count;
    return before > 0 && name.bytes[before - 1] == '.' &&
           sameText({name.bytes + before, last.count}, last);
}

// The Shape of a record, a constructor or an atom, or null for none.
static auto shapeOf(Value value) -> const Shape* {
    const bool tagged = isKind(value, Kind::Tagged);
    if (!tagged && !isKind(value, Kind::Atom)) {
        return nullptr;
    }
    const auto tag = textOf(tagged ? partsOf(value)[0] : value);
    const auto arity = tagged ? partsOf(value).count - 1 : 0;
    for (int64_t i = 0; i < kex_shape_count; i++) {
        if (kex_shapes[i].arity == arity && sameText(kex_shapes[i].tag, tag)) {
            return &kex_shapes[i];
        }
    }
    return nullptr;
}

static auto isMap(Value value) -> bool {
    return value == known.emptyMap || isKind(value, Kind::Map);
}

static auto isRange(Value value) -> bool {
    return isKind(value, Kind::Tagged) && partsOf(value)[0] == known.range;
}

// The constructors of the library that need no Shape.
static auto isResult(Value tag) -> bool {
    return tag == known.just || tag == known.ok || tag == known.error;
}

static auto isChar(Value value) -> bool {
    return isKind(value, Kind::Tagged) && partsOf(value)[0] == known.character;
}

static auto isBinary(Value value) -> bool {
    return isKind(value, Kind::Tagged, 2) && partsOf(value)[0] == atomNamed("Binary");
}

static auto codePointOf(Value character) -> int64_t {
    if (!isChar(character)) {
        fail("the code point of a value that is not a Char");
    }
    return numberOf(partsOf(character)[1]);
}

extern "C" auto kex_char(int64_t codePoint) -> Value {
    const auto character = kex_tagged(2);
    const auto parts = partsOf(character);
    parts[0] = known.character;
    parts[1] = small(codePoint);
    return character;
}

static auto isList(Value value) -> bool {
    return value == known.nil || isKind(value, Kind::Cell);
}

// intrinsic list.length/1
extern "C" auto kex_list_length(Value list) -> Value {
    int64_t count = 0;
    for (auto rest = list; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        count++;
    }
    return small(count);
}

// ── Comparing ───────────────────────────────────────────────────────────────

// Byte by byte, which for UTF-8 is by code point.
static auto compareText(Text a, Text b) -> int {
    const auto shorter = a.count < b.count ? a.count : b.count;
    const int first = memcmp(a.bytes, b.bytes, static_cast<size_t>(shorter));
    return first != 0 ? first : (a.count > b.count) - (a.count < b.count);
}

static auto areStrings(Value a, Value b) -> bool {
    return isKind(a, Kind::String) && isKind(b, Kind::String);
}

static auto order(Value a, Value b) -> int;

// Below zero where `a` comes first, zero where they are the same. Numbers are
// compared exactly: no Integer is rounded to a Float for it.
static auto compare(Value a, Value b) -> int {
    if (isSmall(a) && isSmall(b)) {
        return (a > b) - (a < b);
    }
    if (areStrings(a, b)) {
        return compareText(textOf(a), textOf(b));
    }
    if (isChar(a) && isChar(b)) {
        return compare(partsOf(a)[1], partsOf(b)[1]);
    }
    if (!isNumber(a) || !isNumber(b)) {
        return order(a, b);
    }
    if (isFloat(a) && isFloat(b)) {
        const auto left = kex_float_value(a);
        const auto right = kex_float_value(b);
        return (left > right) - (left < right);
    }
    if (isFloat(a)) {
        return -compare(b, a);
    }
    const Operand left(a);
    if (isFloat(b)) {
        return mpz_cmp_d(left.number(), kex_float_value(b));
    }
    const Operand right(b);
    return mpz_cmp(left.number(), right.number());
}

// Whether numbers are equal by value, `1` and `1.0`, or only as the same
// value of the same type.
enum class Numbers { ByValue, Exactly };

extern "C" auto kex_map_entries(Value map) -> Value;
static auto sizeOf(Value map) -> int64_t;
static auto keyOrder(Value a, Value b) -> int;
extern "C" auto kex_map_keys(Value map) -> Value;
extern "C" auto kex_map_values(Value map) -> Value;

static auto equal(Value a, Value b, Numbers numbers) -> bool {
    while (a != b) {
        if (numbers == Numbers::ByValue && isNumber(a) && isNumber(b)) {
            return compare(a, b) == 0;
        }
        if (!sameKind(a, b)) {
            return false;
        }
        switch (kindOf(a)) {
            case Kind::Integer: return mpz_cmp(bigOf(a), bigOf(b)) == 0;
            // `0.0` is not `-0.0` here.
            case Kind::Float:
                return __builtin_bit_cast(int64_t, kex_float_value(a)) ==
                       __builtin_bit_cast(int64_t, kex_float_value(b));
            case Kind::String: return sameText(textOf(a), textOf(b));
            case Kind::Atom:
            case Kind::Closure: return false;
            case Kind::Map:
                a = kex_map_entries(a);
                b = kex_map_entries(b);
                break;
            case Kind::Tagged:
            case Kind::Tuple: {
                const auto left = partsOf(a);
                const auto right = partsOf(b);
                for (int64_t i = 0; i < left.count; i++) {
                    if (!equal(left[i], right[i], numbers)) {
                        return false;
                    }
                }
                return true;
            }
            case Kind::Cell:
                if (!equal(partsOf(a)[0], partsOf(b)[0], numbers)) {
                    return false;
                }
                a = partsOf(a)[1];
                b = partsOf(b)[1];
                break;
        }
    }
    return true;
}

// What two values' type says of their order, if it has a `compare` that does.
// Has `number` be a value of the type of `like`, where that is a `Numeric` one:
// `1` is `1/1` beside a Rational.
static auto lift(Value& number, Value like) -> void {
    const auto* shape = isNumber(number) ? shapeOf(like) : nullptr;
    if (shape && shape->fromNumber) {
        number = shape->fromNumber(like, number);
    }
}

struct OwnOrder {
    bool known;
    int order;
};

static auto ownOrder(Value a, Value b) -> OwnOrder {
    const auto* left = shapeOf(a);
    const auto* right = left && left->compare ? shapeOf(b) : nullptr;
    if (!right || right->compare != left->compare) {
        return {false, 0};
    }
    const auto order = left->compare(a, b);
    if (order == known.less) {
        return {true, -1};
    }
    return {order == known.equal || order == known.greater, order == known.greater ? 1 : 0};
}

// The program ends where only the library knows how a value compares.
static auto refuseForeign(Value value) -> void {
    if (isKind(value, Kind::Tagged) && !isRange(value) && !isChar(value) && !isBinary(value) &&
        !isResult(partsOf(value)[0]) && !shapeOf(value)) {
        fail("values of these types cannot be compared yet");
    }
}

// An atom is before a value with fields, as Empty is before Node(1).
static auto kindOrder(Value value) -> int {
    if (isKind(value, Kind::Atom)) {
        return 1;
    }
    if (!isKind(value, Kind::Tagged) && !isKind(value, Kind::Tuple)) {
        fail("values of these types have no order");
    }
    return 2;
}

// The order `sort`, `min` and `max` go by: a type's own `compare`, else by what
// a value holds, in turn.
static auto order(Value a, Value b) -> int {
    while (a != b) {
        if ((isNumber(a) && isNumber(b)) || areStrings(a, b) || (isChar(a) && isChar(b))) {
            return compare(a, b);
        }
        lift(a, b);
        lift(b, a);
        if (const auto own = ownOrder(a, b); own.known) {
            return own.order;
        }
        refuseForeign(a);
        refuseForeign(b);
        if (isList(a) && isList(b)) {
            if (a == known.nil || b == known.nil) {
                return a == known.nil ? -1 : 1;
            }
            if (const int first = order(partsOf(a)[0], partsOf(b)[0]); first != 0) {
                return first;
            }
            a = partsOf(a)[1];
            b = partsOf(b)[1];
            continue;
        }
        if (const int kinds = kindOrder(a) - kindOrder(b); kinds != 0) {
            return kinds;
        }
        if (isKind(a, Kind::Atom)) {
            return compareText(textOf(a), textOf(b));
        }
        const auto left = partsOf(a);
        const auto right = partsOf(b);
        if (left.count != right.count) {
            return left.count < right.count ? -1 : 1;
        }
        for (int64_t i = 0; i < left.count; i++) {
            if (const int part = order(left[i], right[i]); part != 0) {
                return part;
            }
        }
        return 0;
    }
    return 0;
}

// Kex's `==`: numbers by value, a type with its own `compare` by that, and the
// rest by what they hold.
static auto same(Value a, Value b) -> bool {
    while (a != b) {
        if (isNumber(a) && isNumber(b)) {
            return compare(a, b) == 0;
        }
        lift(a, b);
        lift(b, a);
        if (const auto own = ownOrder(a, b); own.known) {
            return own.order == 0;
        }
        refuseForeign(a);
        refuseForeign(b);
        if (!sameKind(a, b)) {
            return false;
        }
        if (isKind(a, Kind::Cell)) {
            if (!same(partsOf(a)[0], partsOf(b)[0])) {
                return false;
            }
            a = partsOf(a)[1];
            b = partsOf(b)[1];
            continue;
        }
        if (isKind(a, Kind::Map)) {
            if (sizeOf(a) != sizeOf(b)) {
                return false;
            }
            auto others = kex_map_entries(b);
            for (auto rest = kex_map_entries(a); isKind(rest, Kind::Cell);
                 rest = partsOf(rest)[1]) {
                const auto entry = partsOf(partsOf(rest)[0]);
                const auto other = partsOf(partsOf(others)[0]);
                if (keyOrder(entry[0], other[0]) != 0 || !same(entry[1], other[1])) {
                    return false;
                }
                others = partsOf(others)[1];
            }
            return true;
        }
        if (!isKind(a, Kind::Tagged) && !isKind(a, Kind::Tuple)) {
            return equal(a, b, Numbers::ByValue);
        }
        const auto left = partsOf(a);
        const auto right = partsOf(b);
        for (int64_t i = 0; i < left.count; i++) {
            if (!same(left[i], right[i])) {
                return false;
            }
        }
        return true;
    }
    return true;
}

extern "C" auto kex_equal(Value a, Value b) -> Value {
    return truth(equal(a, b, Numbers::Exactly));
}

extern "C" auto kex_unequal(Value a, Value b) -> Value {
    return truth(!equal(a, b, Numbers::Exactly));
}

extern "C" auto kex_same_number(Value a, Value b) -> Value {
    return truth(equal(a, b, Numbers::ByValue));
}

extern "C" auto kex_other_number(Value a, Value b) -> Value {
    return truth(!equal(a, b, Numbers::ByValue));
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

extern "C" auto kex_is_map(Value value) -> Value {
    return truth(isMap(value));
}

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

extern "C" auto kex_is_float(Value value) -> Value {
    return truth(isFloat(value));
}

extern "C" auto kex_is_number(Value value) -> Value {
    return truth(isNumber(value));
}

extern "C" auto kex_is_string(Value value) -> Value {
    return truth(isKind(value, Kind::String));
}

extern "C" auto kex_is_atom(Value value) -> Value {
    return truth(isKind(value, Kind::Atom) && value != known.nil && value != known.emptyMap);
}

extern "C" auto kex_is_list(Value value) -> Value {
    return truth(isList(value));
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

// The digits of a Float above zero, the last of them worth ten to the `power`.
struct Digits {
    char text[17];
    int count;
    int power;
};

// The `count` digits nearest to `number`, or with `above` the next ones up.
static auto digitsOf(double number, int count, bool above) -> Digits {
    // One digit, a point, the others, and an exponent.
    char written[32];
    snprintf(written, sizeof written, "%.*e", count - 1, number);
    Digits digits = {};
    digits.count = count;
    digits.text[0] = written[0];
    if (count > 1) {
        memcpy(digits.text + 1, written + 2, static_cast<size_t>(count - 1));
    }
    const auto* exponent = strchr(written, 'e');
    digits.power = static_cast<int>(strtol(exponent + 1, nullptr, 10)) - (count - 1);
    if (above) {
        int at = count - 1;
        while (at >= 0 && digits.text[at] == '9') {
            digits.text[at--] = '0';
        }
        if (at >= 0) {
            digits.text[at]++;
        } else {
            digits.text[0] = '1';
            digits.power++;
        }
    }
    return digits;
}

static auto readsAs(const Digits& digits, double number) -> bool {
    char written[32];
    snprintf(written, sizeof written, "%.*se%d", digits.count, digits.text, digits.power);
    return strtod(written, nullptr) == number;
}

// The fewest digits that are read back as `number`, those nearest to it. 15
// always are of a number that has so few, which the smallest Floats need not
// have; and just above a power of two the nearest digits of a length may be
// too far below it where the next ones up are not.
static auto shortestDigits(double number) -> Digits {
    const bool powerOfTwo = (__builtin_bit_cast(uint64_t, number) << 12) == 0;
    Digits digits = {};
    for (int count = number < 0x1p-1022 ? 1 : 15; count <= 17; count++) {
        digits = digitsOf(number, count, false);
        if (readsAs(digits, number)) {
            break;
        }
        if (powerOfTwo && count < 17) {
            digits = digitsOf(number, count, true);
            if (readsAs(digits, number)) {
                break;
            }
        }
    }
    while (digits.count > 1 && digits.text[digits.count - 1] == '0') {
        digits.count--;
        digits.power++;
    }
    return digits;
}

// As every backend writes a Float: `2.0`, `0.001`, `1.5e20`.
static auto floatText(double number) -> Value {
    Writer out(Kind::String, 32);
    if (__builtin_signbit(number)) {
        out.add(text("-"));
    }
    const auto magnitude = __builtin_fabs(number);
    if (magnitude == 0) {
        out.add(text("0.0"));
        return out.value();
    }
    const auto digits = shortestDigits(magnitude);
    const auto zeros = [&](int count) {
        for (int i = 0; i < count; i++) {
            out.add(text("0"));
        }
    };
    const auto digitsFrom = [&](int first, int count) { out.add({digits.text + first, count}); };
    if (magnitude < 1.0e-4 || magnitude >= 1.0e16) {
        digitsFrom(0, 1);
        out.add(text("."));
        if (digits.count > 1) {
            digitsFrom(1, digits.count - 1);
        } else {
            zeros(1);
        }
        char exponent[16];
        snprintf(exponent, sizeof exponent, "e%d", digits.power + digits.count - 1);
        out.add(text(exponent));
        return out.value();
    }
    // How many digits come before the point.
    const int whole = digits.count + digits.power;
    if (digits.power >= 0) {
        digitsFrom(0, digits.count);
        zeros(digits.power);
        out.add(text(".0"));
    } else if (whole > 0) {
        digitsFrom(0, whole);
        out.add(text("."));
        digitsFrom(whole, digits.count - whole);
    } else {
        out.add(text("0."));
        zeros(-whole);
        digitsFrom(0, digits.count);
    }
    return out.value();
}

// Text as a literal writes it: a String's by default, a Char's in single quotes.
static auto addQuoted(Writer& out, Text written, char quote = '"') -> void {
    out.add({&quote, 1});
    for (int64_t i = 0; i < written.count; i++) {
        const char* at = written.bytes + i;
        switch (*at) {
            case '\\': out.add(text("\\\\")); break;
            case '\n': out.add(text("\\n")); break;
            case '\r': out.add(text("\\r")); break;
            case '\t': out.add(text("\\t")); break;
            case '\x1b': out.add(text("\\e")); break;
            case '\0': out.add(text("\\0")); break;
            default:
                if (*at == quote) {
                    out.add(text("\\"));
                    out.add({at, 1});
                } else if (*at == '$' && i + 1 < written.count && at[1] == '{') {
                    out.add(text("\\$"));
                } else if (static_cast<unsigned char>(*at) < 0x20 || *at == 0x7f) {
                    char escaped[5];
                    snprintf(escaped, sizeof escaped, "\\x%02X", static_cast<unsigned>(*at));
                    out.add(text(escaped));
                } else {
                    out.add({at, 1});
                }
        }
    }
    out.add({&quote, 1});
}

static auto addUtf8(Writer& out, int64_t codePoint) -> void {
    const auto byte = [&](int64_t bits) {
        const char each = static_cast<char>(bits);
        out.add({&each, 1});
    };
    // Six bits in each byte that continues it.
    const auto more = [&](int shift) { byte(0x80 | ((codePoint >> shift) & 0x3f)); };
    if (codePoint < 0x80) {
        byte(codePoint);
    } else if (codePoint < 0x800) {
        byte(0xc0 | (codePoint >> 6));
        more(0);
    } else if (codePoint < 0x10000) {
        byte(0xe0 | (codePoint >> 12));
        more(6);
        more(0);
    } else {
        byte(0xf0 | (codePoint >> 18));
        more(12);
        more(6);
        more(0);
    }
}

// A Char's text.
static auto charText(Value character) -> Text {
    Writer out(Kind::String, 4);
    addUtf8(out, codePointOf(character));
    return textOf(out.value());
}

// Whether it is of the library's Ordering, whose values the runtime makes.
static auto isOrdering(Value value) -> bool {
    return value == known.less || value == known.equal || value == known.greater;
}

static auto isLower(char c) -> bool {
    return c >= 'a' && c <= 'z';
}

// An atom as it is written: `:name`, or `:"two words"`; as a map's key, without
// the colon.
static auto addAtom(Writer& out, Text name, bool key) -> void {
    if (name.count == 0 || !isLower(name.bytes[0])) {
        fail("a value of this type cannot be shown yet");
    }
    bool bare = name.bytes[name.count - 1] != '@';
    for (int64_t i = 0; i < name.count; i++) {
        const char c = name.bytes[i];
        if (static_cast<unsigned char>(c) >= 0x80) {
            // Whether it is a letter takes Unicode's tables.
            fail("an atom beyond ASCII cannot be shown yet");
        }
        bare = bare && (isLower(c) || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || (c == '@' && name.bytes[i - 1] != '@'));
    }
    out.add(text(key ? "" : ":"));
    if (bare) {
        out.add(name);
    } else {
        addQuoted(out, name);
    }
}

static auto addShown(Writer& out, Value value) -> void;
static auto addInspected(Writer& out, Value value, bool key = false) -> void;

// Each of `values` as a program writes it, with its name before it if it has one.
static auto addAll(Writer& out, Parts values, const Text* names) -> void;

extern "C" auto kex_binary_render(Value binary) -> Value;
extern "C" auto kex_kex_show(Value value) -> Value;

static auto isAtomNamed(Value value, const char* name) -> bool {
    return isKind(value, Kind::Atom) && sameText(textOf(value), text(name));
}

// Whether a program can write such a value: none of a type that says nothing of
// its values, as `Process`, which only this runtime makes.
static auto isDeclared(const Shape* shape) -> bool {
    return shape && shape->name.count > 0;
}

static auto isMade(Value value, const char* type) -> bool {
    return isKind(value, Kind::Tagged, 2) && isAtomNamed(partsOf(value)[0], type) &&
           !isDeclared(shapeOf(value));
}

static auto isProcess(Value value) -> bool {
    return isMade(value, "Process");
}

static auto isReference(Value value) -> bool {
    return isMade(value, "Reference");
}

extern "C" auto kex_is_process(Value value) -> Value {
    return truth(isProcess(value));
}

extern "C" auto kex_is_reference(Value value) -> Value {
    return truth(isReference(value));
}

// A record or a constructor with fields.
static auto addTagged(Writer& out, Value value) -> void {
    const auto parts = partsOf(value);
    const Parts fields = {parts.first + 1, parts.count - 1};
    if (isRange(value)) {
        const bool stepped = fields.count == 3;
        out.add(text(stepped ? "(" : ""));
        addInspected(out, fields[0]);
        out.add(text(".."));
        addInspected(out, fields[1]);
        if (stepped) {
            out.add(text(").by("));
            addShown(out, fields[2]);
            out.add(text(")"));
        }
        return;
    }
    const auto* shape = shapeOf(value);
    if (!isDeclared(shape) && isBinary(value)) {
        out.add(textOf(kex_binary_render(value)));
        return;
    }
    if (!isDeclared(shape)) {
        if (isProcess(value) || isReference(value)) {
            out.add(text(isProcess(value) ? "#Process<" : "#Reference<"));
            addShown(out, fields[0]);
        } else if (isMade(value, "Sender")) {
            const auto call = partsOf(fields[0]);
            out.add(text("Sender { pid: #Process<"));
            addShown(out, call[0]);
            out.add(text(">, ref: #Reference<"));
            addShown(out, call[1]);
            out.add(text("> }"));
            return;
        } else if (shape) {
            out.add(text("<"));
            out.add(shape->type);
        }
        if (shape) {
            out.add(text(">"));
            return;
        }
    }
    const bool rational = isAtomNamed(parts[0], "Rational.Rational");
    if (fields.count == 2 && (rational || isAtomNamed(parts[0], "Complex.Complex"))) {
        out.add(text("("));
        addShown(out, fields[0]);
        const auto second = textOf(kex_kex_show(fields[1]));
        out.add(text(rational ? "/" : startsWith(second, text("-")) ? "" : "+"));
        out.add(second);
        out.add(text(rational ? ")" : "i)"));
        return;
    }
    if (!shape && !isResult(parts[0])) {
        fail("a value of this type cannot be shown yet");
    }
    out.add(shape ? shape->name : textOf(parts[0]));
    const bool record = shape && shape->fields;
    out.add(text(record ? " { " : "("));
    addAll(out, fields, record ? shape->fields : nullptr);
    out.add(text(record ? " }" : ")"));
}

// A value as a program writes it: what `inspect` gives, and how one inside
// another shows.
static auto addInspected(Writer& out, Value value, bool key) -> void {
    if (isKind(value, Kind::String)) {
        addQuoted(out, textOf(value));
    } else if (isChar(value)) {
        addQuoted(out, charText(value), '\'');
    } else if (value == known.none) {
        out.add(text("None"));
    } else if (value == known.emptyMap) {
        out.add(text("{}"));
    } else if (value == known.nil) {
        out.add(text("[]"));
    } else if (isKind(value, Kind::Cell)) {
        out.add(text("["));
        for (auto rest = value; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
            out.add(text(rest == value ? "" : ", "));
            addInspected(out, partsOf(rest)[0]);
        }
        out.add(text("]"));
    } else if (isKind(value, Kind::Map)) {
        const auto entries = kex_map_entries(value);
        for (auto rest = entries; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
            const auto entry = partsOf(partsOf(rest)[0]);
            out.add(text(rest == entries ? "{ " : ", "));
            addInspected(out, entry[0], true);
            out.add(text(": "));
            addInspected(out, entry[1]);
        }
        out.add(text(" }"));
    } else if (isKind(value, Kind::Tuple)) {
        out.add(text("("));
        addAll(out, partsOf(value), nullptr);
        out.add(text(")"));
    } else if (isKind(value, Kind::Closure)) {
        out.add(text("<function>"));
    } else if (isKind(value, Kind::Tagged)) {
        addTagged(out, value);
    } else if (
        isInteger(value) || isFloat(value) || value == known.voidValue || value == known.yes ||
        value == known.no) {
        addShown(out, value);
    } else if (const auto* shape = shapeOf(value)) {
        out.add(shape->name);
        out.add(text(shape->fields ? " {}" : ""));
    } else if (isOrdering(value)) {
        out.add(textOf(value));
    } else {
        addAtom(out, textOf(value), key);
    }
}

static auto addAll(Writer& out, Parts values, const Text* names) -> void {
    for (int64_t i = 0; i < values.count; i++) {
        out.add(text(i == 0 ? "" : ", "));
        if (names) {
            out.add(names[i]);
            out.add(text(": "));
        }
        addInspected(out, values[i]);
    }
}

// A value's text, whatever its type says of it.
static auto addShown(Writer& out, Value value) -> void {
    if (isInteger(value)) {
        const Operand integer(value);
        // Room for a sign and the zero GMP ends it with.
        Writer digits(Kind::String, static_cast<int64_t>(mpz_sizeinbase(integer.number(), 10)) + 2);
        digits.addDigits(integer.number());
        out.add(textOf(digits.value()));
    } else if (isFloat(value)) {
        out.add(textOf(floatText(kex_float_value(value))));
    } else if (value == known.voidValue) {
        out.add(text("()"));
    } else if (isKind(value, Kind::String) || value == known.yes || value == known.no) {
        out.add(textOf(value));
    } else if (isChar(value)) {
        addUtf8(out, codePointOf(value));
    } else {
        addInspected(out, value);
    }
}

// Room for most values, before the text has to move.
static constexpr int64_t kShownRoom = 32;

// intrinsic kex.show/1
extern "C" auto kex_kex_show(Value value) -> Value {
    if (isKind(value, Kind::String)) {
        return value;
    }
    Writer out(Kind::String, kShownRoom);
    addShown(out, value);
    return out.value();
}

// intrinsic io.inspect_plain/1
extern "C" auto kex_io_inspect_plain(Value value) -> Value {
    Writer out(Kind::String, kShownRoom);
    addInspected(out, value);
    return out.value();
}

// intrinsic kex.inspect/2
extern "C" auto kex_kex_inspect(Value value, Value) -> Value {
    return kex_io_inspect_plain(value);
}

// intrinsic prelude.inspectValue/2
extern "C" auto kex_prelude_inspectValue(Value value, Value) -> Value {
    return kex_io_inspect_plain(value);
}

static auto setting(const char* name) -> Text {
    const auto* value = getenv(name);
    return text(value ? value : "");
}

// Whether styles are written: as the environment says, else to a terminal.
static auto isStyled() -> bool {
    if (setting("NO_COLOR").count > 0) {
        return false;
    }
    const auto colors = setting("KEX_COLORS");
    if (sameText(colors, text("0")) || sameText(colors, text("1"))) {
        return sameText(colors, text("1"));
    }
    const auto forced = setting("FORCE_COLOR");
    return (forced.count > 0 && !sameText(forced, text("0"))) || isatty(STDOUT_FILENO) == 1;
}

// intrinsic console.enabled?/0
extern "C" auto kex_console_enabled_() -> Value {
    return truth(isStyled());
}

static auto styled(const char* code) -> Value {
    return stringOf(text(isStyled() ? code : ""));
}

// intrinsic console.Reset/0
extern "C" auto kex_console_Reset() -> Value {
    return styled(
        "\x1b"
        "[0m");
}

// intrinsic console.Bold/0
extern "C" auto kex_console_Bold() -> Value {
    return styled(
        "\x1b"
        "[1m");
}

// intrinsic console.Dim/0
extern "C" auto kex_console_Dim() -> Value {
    return styled(
        "\x1b"
        "[2m");
}

// intrinsic console.Italic/0
extern "C" auto kex_console_Italic() -> Value {
    return styled(
        "\x1b"
        "[3m");
}

// intrinsic console.Underline/0
extern "C" auto kex_console_Underline() -> Value {
    return styled(
        "\x1b"
        "[4m");
}

// intrinsic console.Blink/0
extern "C" auto kex_console_Blink() -> Value {
    return styled(
        "\x1b"
        "[5m");
}

// intrinsic console.Reverse/0
extern "C" auto kex_console_Reverse() -> Value {
    return styled(
        "\x1b"
        "[7m");
}

// intrinsic console.Hidden/0
extern "C" auto kex_console_Hidden() -> Value {
    return styled(
        "\x1b"
        "[8m");
}

// intrinsic console.Strikethrough/0
extern "C" auto kex_console_Strikethrough() -> Value {
    return styled(
        "\x1b"
        "[9m");
}

// intrinsic console.Red/0
extern "C" auto kex_console_Red() -> Value {
    return styled(
        "\x1b"
        "[31m");
}

// intrinsic console.Green/0
extern "C" auto kex_console_Green() -> Value {
    return styled(
        "\x1b"
        "[32m");
}

// intrinsic console.Yellow/0
extern "C" auto kex_console_Yellow() -> Value {
    return styled(
        "\x1b"
        "[33m");
}

// intrinsic console.Blue/0
extern "C" auto kex_console_Blue() -> Value {
    return styled(
        "\x1b"
        "[34m");
}

// intrinsic console.Magenta/0
extern "C" auto kex_console_Magenta() -> Value {
    return styled(
        "\x1b"
        "[35m");
}

// intrinsic console.Cyan/0
extern "C" auto kex_console_Cyan() -> Value {
    return styled(
        "\x1b"
        "[36m");
}

// intrinsic console.White/0
extern "C" auto kex_console_White() -> Value {
    return styled(
        "\x1b"
        "[37m");
}

// intrinsic console.Gray/0
extern "C" auto kex_console_Gray() -> Value {
    return styled(
        "\x1b"
        "[90m");
}

// intrinsic console.Purple/0
extern "C" auto kex_console_Purple() -> Value {
    return styled(
        "\x1b"
        "[95m");
}

// intrinsic console.Clear/0
extern "C" auto kex_console_Clear() -> Value {
    return styled(
        "\x1b"
        "[2J\x1b"
        "[H");
}

// intrinsic console.Home/0
extern "C" auto kex_console_Home() -> Value {
    return styled(
        "\x1b"
        "[H");
}

// intrinsic console.ClearLine/0
extern "C" auto kex_console_ClearLine() -> Value {
    return styled(
        "\x1b"
        "[2K\r");
}

// intrinsic console.colorize/2
extern "C" auto kex_console_colorize(Value string, Value color) -> Value {
    if (!isStyled()) {
        return string;
    }
    Writer out(Kind::String, textOf(string).count + 16);
    out.add(textOf(color));
    out.add(textOf(string));
    out.add(textOf(kex_console_Reset()));
    return out.value();
}

static auto addTypeName(Writer& out, Value value) -> void;

static auto typeNameOf(Value value) -> Text {
    Writer out(Kind::String, kShownRoom);
    addTypeName(out, value);
    return textOf(out.value());
}

// How much of a type's name comes before what it is of: `Optional<`.
static auto baseOf(Text name) -> Text {
    const auto* open =
        static_cast<const char*>(memchr(name.bytes, '<', static_cast<size_t>(name.count)));
    return open ? Text{name.bytes, open - name.bytes} : name;
}

// The types of a list's elements, each once: `String | Integer`. One is
// `Optional` where another shows of what: `Optional<Integer>`.
static auto addElementTypes(Writer& out, Value list) -> void {
    // The first element of each type, and how many there are.
    const auto names = kex_tuple(numberOf(kex_list_length(list)));
    int64_t count = 0;
    for (auto rest = list; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto name = typeNameOf(partsOf(rest)[0]);
        int64_t at = 0;
        while (at < count && !sameText(baseOf(textOf(partsOf(names)[at])), baseOf(name))) {
            at++;
        }
        if (at == count) {
            partsOf(names)[count++] = stringOf(name);
        } else if (const auto seen = textOf(partsOf(names)[at]); baseOf(seen).count == seen.count) {
            partsOf(names)[at] = stringOf(name);
        }
    }
    for (int64_t i = 0; i < count; i++) {
        out.add(text(i == 0 ? "" : " | "));
        out.add(textOf(partsOf(names)[i]));
    }
    if (count == 0) {
        out.add(text("?"));
    }
}

// A value's type, as far as the value shows it.
static auto addTypeName(Writer& out, Value value) -> void {
    if (isList(value)) {
        out.add(text("["));
        addElementTypes(out, value);
        out.add(text("]"));
        return;
    }
    if (isKind(value, Kind::Tagged) && isResult(partsOf(value)[0])) {
        const auto tag = partsOf(value)[0];
        out.add(text(tag == known.just ? "Optional<" : tag == known.ok ? "Result<" : "Result<?, "));
        addTypeName(out, partsOf(value)[1]);
        out.add(text(tag == known.ok ? ", ?>" : ">"));
        return;
    }
    const auto* shape = shapeOf(value);
    out.add(
        isInteger(value)                          ? text("Integer")
        : isFloat(value)                          ? text("Float")
        : isKind(value, Kind::String)             ? text("String")
        : value == known.yes || value == known.no ? text("Bool")
        : isKind(value, Kind::Tuple)              ? text("Tuple")
        : value == known.voidValue                ? text("Void")
        : isMap(value)                            ? text("Map")
        : value == known.none                     ? text("Optional")
        : isRange(value)                          ? text("Range")
        : isChar(value)                           ? text("Char")
        : shape                                   ? shape->type
        : isBinary(value)                         ? text("Binary")
        : isOrdering(value)                       ? text("Ordering")
        : isKind(value, Kind::Atom)               ? text("Atom")
                                                  : text("Any"));
}

// intrinsic atom.from/1
extern "C" auto kex_atom_from(Value value) -> Value {
    const auto name = textOf(value);
    return kex_atom(name.bytes, name.count);
}

// intrinsic atom.name/1
extern "C" auto kex_atom_name(Value value) -> Value {
    return stringOf(textOf(value));
}

// intrinsic io.value_type_name/1
extern "C" auto kex_io_value_type_name(Value value) -> Value {
    return stringOf(typeNameOf(value));
}

static auto typeWith(Text name, Value args) -> Value {
    const auto type = kex_tagged(4);
    const auto parts = partsOf(type);
    parts[0] = atomNamed("Type");
    parts[1] = stringOf(name);
    parts[2] = args;
    parts[3] = known.yes;
    return type;
}

static auto typeWith(const char* name) -> Value {
    return typeWith(text(name), known.nil);
}

static auto listOf(Value only) -> Value {
    return kex_cons(only, known.nil);
}

extern "C" auto kex_type_ofValue(Value value) -> Value;

// The type all of a list's elements are of.
static auto commonType(Value list) -> Value {
    if (!isKind(list, Kind::Cell)) {
        return typeWith("?");
    }
    const auto first = kex_type_ofValue(partsOf(list)[0]);
    for (auto rest = partsOf(list)[1]; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        if (!same(first, kex_type_ofValue(partsOf(rest)[0]))) {
            return typeWith("Any");
        }
    }
    return first;
}

// intrinsic type.ofValue/1
// A value's type, as a value of `Type`.
extern "C" auto kex_type_ofValue(Value value) -> Value {
    if (kex_is_tagged(value, atomNamed("Type"), 3) == known.yes) {
        return value;
    }
    if (isList(value)) {
        return typeWith(text("List"), listOf(commonType(value)));
    }
    if (value == known.emptyMap) {
        return typeWith("Map");
    }
    if (isMap(value)) {
        return typeWith(
            text("Map"),
            kex_cons(commonType(kex_map_keys(value)), listOf(commonType(kex_map_values(value)))));
    }
    if (isKind(value, Kind::Tuple)) {
        auto types = known.nil;
        for (int64_t i = partsOf(value).count - 1; i >= 0; i--) {
            types = kex_cons(kex_type_ofValue(partsOf(value)[i]), types);
        }
        return typeWith(text("Tuple"), types);
    }
    if (isKind(value, Kind::Closure)) {
        return typeWith("Function");
    }
    if (value == known.none) {
        return typeWith(text("Optional"), listOf(typeWith("?")));
    }
    if (isKind(value, Kind::Tagged) && isResult(partsOf(value)[0])) {
        const auto tag = partsOf(value)[0];
        const auto held = kex_type_ofValue(partsOf(value)[1]);
        return tag == known.just ? typeWith(text("Optional"), listOf(held))
               : tag == known.ok ? typeWith(text("Result"), kex_cons(held, listOf(typeWith("?"))))
                                 : typeWith(text("Result"), kex_cons(typeWith("?"), listOf(held)));
    }
    const auto* shape = shapeOf(value);
    return typeWith(shape ? shape->owner : typeNameOf(value), known.nil);
}

// intrinsic io.inspectRendered/2
extern "C" auto kex_io_inspectRendered(Value value, Value rendered) -> Value {
    say(textOf(rendered), stderr);
    say(text(" : "), stderr);
    say(typeNameOf(value), stderr);
    say(text("\n"), stderr);
    return value;
}

// intrinsic prelude.showValue/1
// A value's text for users, which its type may write itself.
extern "C" auto kex_prelude_showValue(Value value) -> Value {
    while (isKind(value, Kind::Tagged, 2) &&
           (partsOf(value)[0] == known.just || partsOf(value)[0] == known.ok)) {
        value = partsOf(value)[1];
    }
    if (value == known.none) {
        return stringOf(text(""));
    }
    const auto* shape = shapeOf(value);
    return shape && shape->show ? shape->show(value) : kex_kex_show(value);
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
    if (value == known.voidValue) {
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
        case Kind::Float: return atomNamed("float");
        case Kind::String: return atomNamed("string");
        case Kind::Cell: return atomNamed("list");
        case Kind::Atom: return atomNamed("atom");
        case Kind::Map: return atomNamed("map");
        case Kind::Tuple: return atomNamed("tuple");
        case Kind::Tagged:
            return atomNamed(
                isChar(value)                       ? "char"
                : isRange(value) || isBinary(value) ? "other"
                                                    : "tuple");
        case Kind::Closure: return atomNamed("other");
    }
    return atomNamed("other");
}

// ── Ranges ──────────────────────────────────────────────────────────────────

// A list being written from its first element on.
class ListWriter {
public:
    auto add(Value element) -> void {
        const auto cell = kex_cons(element, known.nil);
        if (m_first == known.nil) {
            m_first = cell;
        } else {
            partsOf(m_last)[1] = cell;
        }
        m_last = cell;
    }

    // The list, followed by the elements of `rest`.
    auto before(Value rest) const -> Value {
        if (m_first == known.nil) {
            return rest;
        }
        partsOf(m_last)[1] = rest;
        return m_first;
    }

private:
    Value m_first = known.nil;
    Value m_last = known.nil;
};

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

// intrinsic range.first/1
extern "C" auto kex_range_first(Value range) -> Value {
    return partsOf(range)[1];
}

// intrinsic range.last/1
extern "C" auto kex_range_last(Value range) -> Value {
    return partsOf(range)[2];
}

// intrinsic range.step/1
extern "C" auto kex_range_step(Value range) -> Value {
    return partsOf(range).count == 4 ? partsOf(range)[3] : small(1);
}

// Whether a range between them has steps, which one of Floats does not.
static auto isStepped(Value first, Value last) -> bool {
    return (isInteger(first) && isInteger(last)) || (isChar(first) && isChar(last));
}

// What a range counts with: an Integer, or a Char's code point.
static auto placeOf(Value value) -> Value {
    return isChar(value) ? partsOf(value)[1] : value;
}

// intrinsic range.by/2
extern "C" auto kex_range_by(Value range, Value step) -> Value {
    const auto first = partsOf(range)[1];
    const auto last = partsOf(range)[2];
    if (step == small(0)) {
        fail("a range's step cannot be 0");
    }
    if (!isStepped(first, last)) {
        fail("Float ranges cannot be stepped");
    }
    if (step == small(1)) {
        return kex_range_make(first, last);
    }
    const auto stepped = kex_tagged(4);
    const auto parts = partsOf(stepped);
    parts[0] = known.range;
    parts[1] = first;
    parts[2] = last;
    parts[3] = step;
    return stepped;
}

// intrinsic range.items/1
extern "C" auto kex_range_items(Value range) -> Value {
    const auto first = partsOf(range)[1];
    const auto last = partsOf(range)[2];
    const auto step = kex_range_step(range);
    if (!isStepped(first, last)) {
        fail("Float ranges cannot be enumerated");
    }
    const bool up = compare(step, small(0)) > 0;
    const auto end = placeOf(last);
    ListWriter items;
    for (auto at = placeOf(first); up ? compare(at, end) <= 0 : compare(at, end) >= 0;
         at = add(at, step, text(""))) {
        items.add(isChar(first) ? kex_char(numberOf(at)) : at);
    }
    return items.before(known.nil);
}

// intrinsic range.reverse/1
// From the last element there is, which the end need not be.
extern "C" auto kex_range_reverse(Value range) -> Value {
    const auto first = partsOf(range)[1];
    const auto last = partsOf(range)[2];
    if (!isStepped(first, last)) {
        fail("Float ranges cannot be enumerated");
    }
    const auto step = kex_range_step(range);
    const auto start = placeOf(first);
    const int direction = compare(placeOf(last), start);
    if (compare(step, small(0)) > 0 ? direction < 0 : direction > 0) {
        return range;
    }
    const auto steps = divide(subtract(placeOf(last), start, text("")), step, text(""));
    const auto end = add(start, multiply(steps, step, text("")), text(""));
    return kex_range_by(
        kex_range_make(isChar(first) ? kex_char(numberOf(end)) : end, first), kex_neg(step));
}

// intrinsic range.member/2
extern "C" auto kex_range_member(Value range, Value value) -> Value {
    const auto first = partsOf(range)[1];
    const auto last = partsOf(range)[2];
    if (!isStepped(first, last)) {
        return truth(compare(value, first) >= 0 && compare(value, last) <= 0);
    }
    if (!isStepped(first, value)) {
        return known.no;
    }
    const auto step = kex_range_step(range);
    const bool up = compare(step, small(0)) > 0;
    if (compare(value, up ? first : last) < 0 || compare(value, up ? last : first) > 0) {
        return known.no;
    }
    return truth(kex_rem(subtract(placeOf(value), placeOf(first), text("")), step) == small(0));
}

// ── Lists ───────────────────────────────────────────────────────────────────

// Room for one, after the constructor's name.
static auto taggedOf(Value tag, Value a) -> Value {
    const auto made = kex_tagged(2);
    partsOf(made)[0] = tag;
    partsOf(made)[1] = a;
    return made;
}

static auto taggedOf(Value tag, Value a, Value b) -> Value {
    const auto made = kex_tagged(3);
    partsOf(made)[0] = tag;
    partsOf(made)[1] = a;
    partsOf(made)[2] = b;
    return made;
}

static auto justOf(Value value) -> Value {
    const auto just = kex_tagged(2);
    const auto parts = partsOf(just);
    parts[0] = known.just;
    parts[1] = value;
    return just;
}

// The elements of a list or a range, as a list.
static auto elementsOf(Value value) -> Value {
    if (isRange(value)) {
        return kex_range_items(value);
    }
    if (!isList(value)) {
        fail("the elements of a value that is not a list");
    }
    return value;
}

// How many `count` asks for, of a thing there cannot be more of than fit.
static auto howMany(Value count) -> int64_t {
    if (!isInteger(count)) {
        fail("a count that is not an Integer");
    }
    return isSmall(count) ? numberOf(count) : mpz_sgn(bigOf(count)) < 0 ? 0 : INT64_MAX;
}

// intrinsic list.at/2
extern "C" auto kex_list_at(Value list, Value index) -> Value {
    if (!isSmall(index) || numberOf(index) < 0) {
        return known.none;
    }
    auto rest = list;
    for (auto left = numberOf(index); left > 0 && isKind(rest, Kind::Cell); left--) {
        rest = partsOf(rest)[1];
    }
    return isKind(rest, Kind::Cell) ? justOf(partsOf(rest)[0]) : known.none;
}

// Whether it counts as true.
static auto isTruthy(Value value) -> bool {
    return value != known.no && value != known.none && value != known.voidValue;
}

// intrinsic list.find/2
extern "C" auto kex_list_find(Value list, Value block) -> Value {
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto element = partsOf(rest)[0];
        if (isTruthy(kex_apply1(block, element))) {
            return justOf(element);
        }
    }
    return known.none;
}

// The first element that no other is further than, in the direction of `sign`,
// by what `block` gives for it if there is one.
static auto furthest(Value list, const Value* block, int sign) -> Value {
    const auto keyOf = [&](Value element) { return block ? kex_apply1(*block, element) : element; };
    const auto elements = elementsOf(list);
    if (elements == known.nil) {
        return known.none;
    }
    auto found = partsOf(elements)[0];
    auto foundKey = keyOf(found);
    for (auto rest = partsOf(elements)[1]; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto element = partsOf(rest)[0];
        const auto key = keyOf(element);
        const int against = order(key, foundKey);
        if (sign > 0 ? against > 0 : against < 0) {
            found = element;
            foundKey = key;
        }
    }
    return justOf(found);
}

// intrinsic list.max/1
extern "C" auto kex_list_max(Value list) -> Value {
    return furthest(list, nullptr, 1);
}

// intrinsic list.min/1
extern "C" auto kex_list_min(Value list) -> Value {
    return furthest(list, nullptr, -1);
}

// intrinsic list.maxBy/2
extern "C" auto kex_list_maxBy(Value list, Value block) -> Value {
    return furthest(list, &block, 1);
}

// intrinsic list.minBy/2
extern "C" auto kex_list_minBy(Value list, Value block) -> Value {
    return furthest(list, &block, -1);
}

// intrinsic list.first/1
extern "C" auto kex_list_first(Value list) -> Value {
    return isKind(list, Kind::Cell) ? justOf(partsOf(list)[0]) : known.none;
}

// intrinsic list.last/1
extern "C" auto kex_list_last(Value list) -> Value {
    auto found = known.none;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        found = rest;
    }
    return found == known.none ? found : justOf(partsOf(found)[0]);
}

// intrinsic list.reverse/1
extern "C" auto kex_list_reverse(Value list) -> Value {
    auto reversed = known.nil;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        reversed = kex_cons(partsOf(rest)[0], reversed);
    }
    return reversed;
}

// intrinsic lists.append/2
extern "C" auto kex_lists_append(Value first, Value second) -> Value {
    ListWriter joined;
    for (auto rest = elementsOf(first); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        joined.add(partsOf(rest)[0]);
    }
    return joined.before(second);
}

// intrinsic list.push/2
extern "C" auto kex_list_push(Value list, Value value) -> Value {
    return kex_lists_append(list, kex_cons(value, known.nil));
}

// intrinsic list.take/2
extern "C" auto kex_list_take(Value list, Value count) -> Value {
    ListWriter taken;
    auto rest = elementsOf(list);
    for (auto left = howMany(count); left > 0 && isKind(rest, Kind::Cell); left--) {
        taken.add(partsOf(rest)[0]);
        rest = partsOf(rest)[1];
    }
    return taken.before(known.nil);
}

// intrinsic list.drop/2
extern "C" auto kex_list_drop(Value list, Value count) -> Value {
    auto rest = elementsOf(list);
    for (auto left = howMany(count); left > 0 && isKind(rest, Kind::Cell); left--) {
        rest = partsOf(rest)[1];
    }
    return rest;
}

// intrinsic list.sum/1
extern "C" auto kex_list_sum(Value list) -> Value {
    auto sum = small(0);
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        sum = add(sum, partsOf(rest)[0], text(""));
    }
    return sum;
}

// intrinsic list.fillRest/2
// Ends a list that is being built, or goes on with it: nothing else has seen it yet.
extern "C" auto kex_list_fillRest(Value last, Value rest) -> Value {
    partsOf(last)[1] = rest;
    return known.voidValue;
}

// intrinsic list.filledRest/1
extern "C" auto kex_list_filledRest(Value first) -> Value {
    return partsOf(first)[1];
}

// intrinsic lists.reverse/2
// The elements of `list` from the last to the first, and then those of `tail`.
extern "C" auto kex_lists_reverse(Value list, Value tail) -> Value {
    auto reversed = tail;
    for (auto rest = list; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        reversed = kex_cons(partsOf(rest)[0], reversed);
    }
    return reversed;
}

// intrinsic list.product/1
extern "C" auto kex_list_product(Value list) -> Value {
    auto product = small(1);
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        product = multiply(product, partsOf(rest)[0], text(""));
    }
    return product;
}

// intrinsic list.map/2
extern "C" auto kex_list_map(Value list, Value block) -> Value {
    ListWriter mapped;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        mapped.add(kex_apply1(block, partsOf(rest)[0]));
    }
    return mapped.before(known.nil);
}

// intrinsic list.flatMap/2
extern "C" auto kex_list_flatMap(Value list, Value block) -> Value {
    ListWriter mapped;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        auto inner = elementsOf(kex_apply1(block, partsOf(rest)[0]));
        for (; isKind(inner, Kind::Cell); inner = partsOf(inner)[1]) {
            mapped.add(partsOf(inner)[0]);
        }
    }
    return mapped.before(known.nil);
}

// intrinsic list.foldLeft/3
extern "C" auto kex_list_foldLeft(Value list, Value first, Value block) -> Value {
    auto value = first;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        value = kex_apply2(block, value, partsOf(rest)[0]);
    }
    return value;
}

// Those of a list for which `block` holds as `wanted`.
static auto chosenFrom(Value list, Value block, bool wanted) -> Value {
    ListWriter chosen;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto element = partsOf(rest)[0];
        if (isTruthy(kex_apply1(block, element)) == wanted) {
            chosen.add(element);
        }
    }
    return chosen.before(known.nil);
}

// intrinsic list.filter/2
extern "C" auto kex_list_filter(Value list, Value block) -> Value {
    return chosenFrom(list, block, true);
}

// intrinsic list.reject/2
extern "C" auto kex_list_reject(Value list, Value block) -> Value {
    return chosenFrom(list, block, false);
}

// intrinsic list.indexOf/2
extern "C" auto kex_list_indexOf(Value list, Value value) -> Value {
    int64_t at = 0;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        if (same(value, partsOf(rest)[0])) {
            return justOf(small(at));
        }
        at++;
    }
    return known.none;
}

// intrinsic list.member/2
extern "C" auto kex_list_member(Value value, Value list) -> Value {
    return truth(kex_list_indexOf(list, value) != known.none);
}

// intrinsic list.partition/2
extern "C" auto kex_list_partition(Value list, Value block) -> Value {
    ListWriter chosen;
    ListWriter others;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto element = partsOf(rest)[0];
        (isTruthy(kex_apply1(block, element)) ? chosen : others).add(element);
    }
    const auto both = kex_tuple(2);
    partsOf(both)[0] = chosen.before(known.nil);
    partsOf(both)[1] = others.before(known.nil);
    return both;
}

// Whether `block` holds as `wanted` for any element.
static auto anyIs(Value list, Value block, bool wanted) -> bool {
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        if (isTruthy(kex_apply1(block, partsOf(rest)[0])) == wanted) {
            return true;
        }
    }
    return false;
}

// intrinsic list.all?/2
extern "C" auto kex_list_all_(Value list, Value block) -> Value {
    return truth(!anyIs(list, block, false));
}

// intrinsic list.any?/2
extern "C" auto kex_list_any_(Value list, Value block) -> Value {
    return truth(anyIs(list, block, true));
}

// intrinsic list.join/2
extern "C" auto kex_list_join_2(Value list, Value between) -> Value {
    Writer out(Kind::String, kShownRoom);
    const auto separator = kex_kex_show(between);
    const auto elements = elementsOf(list);
    for (auto rest = elements; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        out.add(rest == elements ? text("") : textOf(separator));
        addShown(out, partsOf(rest)[0]);
    }
    return out.value();
}

// intrinsic list.join/1
extern "C" auto kex_list_join_1(Value list) -> Value {
    return kex_list_join_2(list, stringOf(text("")));
}

// intrinsic list.count/2
extern "C" auto kex_list_count(Value list, Value block) -> Value {
    return kex_list_length(chosenFrom(list, block, true));
}

// intrinsic list.each/2
extern "C" auto kex_list_each(Value list, Value block) -> Value {
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        kex_apply1(block, partsOf(rest)[0]);
    }
    return known.voidValue;
}

// intrinsic list.flatten/1
extern "C" auto kex_list_flatten(Value list) -> Value {
    ListWriter flat;
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        auto inner = elementsOf(partsOf(rest)[0]);
        for (; isKind(inner, Kind::Cell); inner = partsOf(inner)[1]) {
            flat.add(partsOf(inner)[0]);
        }
    }
    return flat.before(known.nil);
}

// intrinsic list.get/2
extern "C" auto kex_list_get_2(Value list, Value index) -> Value {
    return kex_list_at(list, index);
}

// intrinsic list.get/3
extern "C" auto kex_list_get_3(Value list, Value index, Value otherwise) -> Value {
    const auto found = kex_list_at(list, index);
    return found == known.none ? otherwise : partsOf(found)[1];
}

// Whether `b` goes before `a`, which comes first as they are. `block` is what
// the program orders them by, where it does.
using GoesBefore = bool (*)(Value b, Value a, Value block);

// Two lists in order as one, with equal elements of `first` before those of
// `second`.
static auto merged(Value first, Value second, GoesBefore goesBefore, Value block) -> Value {
    ListWriter out;
    while (isKind(first, Kind::Cell) && isKind(second, Kind::Cell)) {
        auto& from = goesBefore(partsOf(second)[0], partsOf(first)[0], block) ? second : first;
        out.add(partsOf(from)[0]);
        from = partsOf(from)[1];
    }
    return out.before(isKind(first, Kind::Cell) ? first : second);
}

// The first `count` elements of `list` in order.
static auto sorted(Value list, int64_t count, GoesBefore goesBefore, Value block) -> Value {
    if (count == 0) {
        return known.nil;
    }
    if (count == 1) {
        return kex_cons(partsOf(list)[0], known.nil);
    }
    const auto half = count / 2;
    return merged(
        sorted(list, half, goesBefore, block),
        sorted(kex_list_drop(list, small(half)), count - half, goesBefore, block), goesBefore,
        block);
}

static auto allSorted(Value list, GoesBefore goesBefore, Value block) -> Value {
    const auto elements = elementsOf(list);
    return sorted(elements, numberOf(kex_list_length(elements)), goesBefore, block);
}

// intrinsic list.sort/1
extern "C" auto kex_list_sort_1(Value list) -> Value {
    return allSorted(list, [](Value b, Value a, Value) { return order(b, a) < 0; }, known.none);
}

// intrinsic list.sort/2
// In the order a block gives, which keeps those it does not tell apart as they are.
extern "C" auto kex_list_sort_2(Value list, Value block) -> Value {
    return allSorted(
        list,
        [](Value b, Value a, Value by) { return isAtomNamed(kex_apply2(by, a, b), "Greater"); },
        block);
}

// intrinsic list.sortKeyed/1
// Pairs of a key and an element, in the order of the keys.
extern "C" auto kex_list_sortKeyed(Value pairs) -> Value {
    return allSorted(
        pairs, [](Value b, Value a, Value) { return order(partsOf(b)[0], partsOf(a)[0]) < 0; },
        known.none);
}

// intrinsic lists.all/2
// Whether all elements are of a type, for a pattern.
extern "C" auto kex_lists_all(Value test, Value list) -> Value {
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        if (kex_apply1(test, partsOf(rest)[0]) != known.yes) {
            return known.no;
        }
    }
    return known.yes;
}

// intrinsic tuple.items/1
extern "C" auto kex_tuple_items(Value value) -> Value {
    if (isList(value)) {
        return value;
    }
    ListWriter items;
    if (isKind(value, Kind::Tuple)) {
        for (const auto part : partsOf(value)) {
            items.add(part);
        }
    }
    return items.before(known.nil);
}

// intrinsic value.tuple_to_list/1
extern "C" auto kex_value_tuple_to_list(Value value) -> Value {
    return kex_tuple_items(value);
}

// intrinsic list.zip/2
extern "C" auto kex_list_zip(Value list, Value other) -> Value {
    ListWriter pairs;
    auto others = elementsOf(other);
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell) && isKind(others, Kind::Cell);
         rest = partsOf(rest)[1]) {
        const auto pair = kex_tuple(2);
        partsOf(pair)[0] = partsOf(rest)[0];
        partsOf(pair)[1] = partsOf(others)[0];
        pairs.add(pair);
        others = partsOf(others)[1];
    }
    return pairs.before(known.nil);
}

// intrinsic fun.applyItem/2
extern "C" auto kex_fun_applyItem(Value block, Value item) -> Value {
    return kex_apply1(block, item);
}

// intrinsic fun.applyIndexed/3
// With an item and its index, which comes last: after the parts of a tuple where
// it takes them.
extern "C" auto kex_fun_applyIndexed(Value block, Value item, Value index) -> Value {
    if (takes(block, 1)) {
        return kex_apply1(block, item);
    }
    if (!isKind(item, Kind::Tuple) || partsOf(item).count < 2 ||
        !takes(block, partsOf(item).count + 1)) {
        return kex_apply2(block, item, index);
    }
    Value last[] = {index};
    return applyAll(block, partsOf(withMore(partsOf(item), {last, 1})));
}

// ── Maps ────────────────────────────────────────────────────────────────────
//
// A tree in the order of its keys, which is Erlang's order of terms: `1` and
// `1.0` are one key. No side of a node is more than three times the other, so a
// tree is not deep, and a changed one shares what did not change.

struct Entry {
    Value key;
    Value value;
    Value left;
    Value right;
    int64_t size; // of the whole tree it is the top of
};

static auto entryOf(Value node) -> Entry {
    if (!isKind(node, Kind::Map)) {
        fail("an entry of a value that is not a map with one");
    }
    const auto parts = partsOf(node);
    return {parts[0], parts[1], parts[2], parts[3], numberOf(parts[4])};
}

static auto sizeOf(Value map) -> int64_t {
    if (!isMap(map)) {
        fail("the size of a value that is not a map");
    }
    return map == known.emptyMap ? 0 : entryOf(map).size;
}

static auto nodeOf(Value key, Value value, Value left, Value right) -> Value {
    const auto node = withParts(Kind::Map, 5);
    const auto parts = partsOf(node);
    parts[0] = key;
    parts[1] = value;
    parts[2] = left;
    parts[3] = right;
    parts[4] = small(sizeOf(left) + sizeOf(right) + 1);
    return node;
}

static auto isMeasure(Value value) -> bool {
    return isKind(value, Kind::Tagged, 4) && sameText(textOf(partsOf(value)[0]), text("Measure"));
}

// Which sort of key comes first.
static auto keyRank(Value key) -> int {
    if (isNumber(key)) {
        return 0;
    }
    if (isMeasure(key)) {
        fail("a measure cannot be the key of a map yet");
    }
    if (isMap(key)) {
        return 3;
    }
    if (key == known.nil) {
        return 4;
    }
    switch (kindOf(key)) {
        case Kind::Atom: return 1;
        case Kind::Tagged:
        case Kind::Tuple: return 2;
        case Kind::Cell: return 5;
        case Kind::String: return 6;
        case Kind::Integer:
        case Kind::Float:
        case Kind::Map:
        case Kind::Closure: break;
    }
    fail("a value of this type cannot be the key of a map");
}

// The order of keys, which a type's own `compare` does not change.
static auto keyOrder(Value a, Value b) -> int {
    while (a != b) {
        if (const int ranks = keyRank(a) - keyRank(b); ranks != 0) {
            return ranks;
        }
        if (isNumber(a) || isKind(a, Kind::String)) {
            return compare(a, b);
        }
        if (isMap(a)) {
            if (sizeOf(a) != sizeOf(b)) {
                return sizeOf(a) < sizeOf(b) ? -1 : 1;
            }
            const int keys = keyOrder(kex_map_keys(a), kex_map_keys(b));
            return keys != 0 ? keys : keyOrder(kex_map_values(a), kex_map_values(b));
        }
        if (isKind(a, Kind::Atom)) {
            return compareText(textOf(a), textOf(b));
        }
        if (isKind(a, Kind::Cell)) {
            if (const int first = keyOrder(partsOf(a)[0], partsOf(b)[0]); first != 0) {
                return first;
            }
            a = partsOf(a)[1];
            b = partsOf(b)[1];
            continue;
        }
        const auto left = partsOf(a);
        const auto right = partsOf(b);
        if (left.count != right.count) {
            return left.count < right.count ? -1 : 1;
        }
        for (int64_t i = 0; i < left.count; i++) {
            if (const int part = keyOrder(left[i], right[i]); part != 0) {
                return part;
            }
        }
        return 0;
    }
    return 0;
}

// A node where one side may have become too large for the other.
static auto balanced(Value key, Value value, Value left, Value right) -> Value {
    if (sizeOf(left) + sizeOf(right) > 1) {
        if (sizeOf(right) > 3 * sizeOf(left)) {
            const auto top = entryOf(right);
            if (sizeOf(top.left) < 2 * sizeOf(top.right)) {
                return nodeOf(top.key, top.value, nodeOf(key, value, left, top.left), top.right);
            }
            const auto inner = entryOf(top.left);
            return nodeOf(
                inner.key, inner.value, nodeOf(key, value, left, inner.left),
                nodeOf(top.key, top.value, inner.right, top.right));
        }
        if (sizeOf(left) > 3 * sizeOf(right)) {
            const auto top = entryOf(left);
            if (sizeOf(top.right) < 2 * sizeOf(top.left)) {
                return nodeOf(top.key, top.value, top.left, nodeOf(key, value, top.right, right));
            }
            const auto inner = entryOf(top.right);
            return nodeOf(
                inner.key, inner.value, nodeOf(top.key, top.value, top.left, inner.left),
                nodeOf(key, value, inner.right, right));
        }
    }
    return nodeOf(key, value, left, right);
}

// The node of a key, or the empty map.
static auto findKey(Value map, Value key) -> Value {
    auto at = map;
    while (sizeOf(at) > 0) {
        const auto entry = entryOf(at);
        const int against = keyOrder(key, entry.key);
        if (against == 0) {
            break;
        }
        at = against < 0 ? entry.left : entry.right;
    }
    return at;
}

// intrinsic map.put/3
// A key that is there stays as it was written.
extern "C" auto kex_map_put(Value map, Value key, Value value) -> Value {
    if (sizeOf(map) == 0) {
        return nodeOf(key, value, map, map);
    }
    const auto entry = entryOf(map);
    const int against = keyOrder(key, entry.key);
    if (against == 0) {
        return nodeOf(entry.key, value, entry.left, entry.right);
    }
    return against < 0
               ? balanced(entry.key, entry.value, kex_map_put(entry.left, key, value), entry.right)
               : balanced(entry.key, entry.value, entry.left, kex_map_put(entry.right, key, value));
}

// intrinsic map.delete/2
extern "C" auto kex_map_delete(Value map, Value key) -> Value {
    if (sizeOf(map) == 0) {
        return map;
    }
    const auto entry = entryOf(map);
    const int against = keyOrder(key, entry.key);
    if (against < 0) {
        return balanced(entry.key, entry.value, kex_map_delete(entry.left, key), entry.right);
    }
    if (against > 0) {
        return balanced(entry.key, entry.value, entry.left, kex_map_delete(entry.right, key));
    }
    if (sizeOf(entry.left) == 0) {
        return entry.right;
    }
    if (sizeOf(entry.right) == 0) {
        return entry.left;
    }
    // The first one after it takes its place.
    auto first = entryOf(entry.right);
    while (sizeOf(first.left) > 0) {
        first = entryOf(first.left);
    }
    return balanced(first.key, first.value, entry.left, kex_map_delete(entry.right, first.key));
}

// intrinsic map.getWithDefault/3
extern "C" auto kex_map_getWithDefault(Value map, Value key, Value otherwise) -> Value {
    const auto found = findKey(map, key);
    return found == known.emptyMap ? otherwise : entryOf(found).value;
}

// intrinsic map.get/2
extern "C" auto kex_map_get(Value map, Value key) -> Value {
    const auto found = findKey(map, key);
    return found == known.emptyMap ? known.none : justOf(entryOf(found).value);
}

// intrinsic map.has?/2
extern "C" auto kex_map_has_(Value map, Value key) -> Value {
    return truth(findKey(map, key) != known.emptyMap);
}

// intrinsic map.count/1
extern "C" auto kex_map_count(Value map) -> Value {
    return small(sizeOf(map));
}

// Goes over a map from its first key on, giving each entry to `visit`.
template <typename Visit>
static auto eachEntry(Value map, const Visit& visit) -> void {
    if (sizeOf(map) > 0) {
        const auto entry = entryOf(map);
        eachEntry(entry.left, visit);
        visit(entry);
        eachEntry(entry.right, visit);
    }
}

// intrinsic map.keys/1
extern "C" auto kex_map_keys(Value map) -> Value {
    ListWriter keys;
    eachEntry(map, [&](const Entry& entry) { keys.add(entry.key); });
    return keys.before(known.nil);
}

// intrinsic map.values/1
extern "C" auto kex_map_values(Value map) -> Value {
    ListWriter values;
    eachEntry(map, [&](const Entry& entry) { values.add(entry.value); });
    return values.before(known.nil);
}

// intrinsic map.entries/1
extern "C" auto kex_map_entries(Value map) -> Value {
    ListWriter entries;
    eachEntry(map, [&](const Entry& entry) {
        const auto pair = kex_tuple(2);
        partsOf(pair)[0] = entry.key;
        partsOf(pair)[1] = entry.value;
        entries.add(pair);
    });
    return entries.before(known.nil);
}

// intrinsic map.fromEntries/1
extern "C" auto kex_map_fromEntries(Value entries) -> Value {
    auto map = known.emptyMap;
    for (auto rest = elementsOf(entries); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto entry = partsOf(partsOf(rest)[0]);
        map = kex_map_put(map, entry[0], entry[1]);
    }
    return map;
}

// intrinsic map.merge/2
extern "C" auto kex_map_merge(Value map, Value other) -> Value {
    eachEntry(other, [&](const Entry& entry) { map = kex_map_put(map, entry.key, entry.value); });
    return map;
}

// What the compiler reads and writes maps with itself, the key first.

// intrinsic maps.from_list/1
extern "C" auto kex_maps_from_list(Value entries) -> Value {
    return kex_map_fromEntries(entries);
}

// intrinsic maps.is_key/2
extern "C" auto kex_maps_is_key(Value key, Value map) -> Value {
    return kex_map_has_(map, key);
}

// intrinsic maps.get/2
extern "C" auto kex_maps_get_2(Value key, Value map) -> Value {
    return entryOf(findKey(map, key)).value;
}

// intrinsic maps.get/3
extern "C" auto kex_maps_get_3(Value key, Value map, Value otherwise) -> Value {
    return kex_map_getWithDefault(map, key, otherwise);
}

// intrinsic maps.put/3
extern "C" auto kex_maps_put(Value key, Value value, Value map) -> Value {
    return kex_map_put(map, key, value);
}

// Whether its type, or that of something in it, says how it compares.
static auto ordersItself(Value value) -> bool {
    if (const auto* shape = shapeOf(value); shape && shape->compare) {
        return true;
    }
    if (isKind(value, Kind::Map)) {
        value = kex_map_entries(value);
    }
    for (; isKind(value, Kind::Cell); value = partsOf(value)[1]) {
        if (ordersItself(partsOf(value)[0])) {
            return true;
        }
    }
    if (isKind(value, Kind::Tagged) || isKind(value, Kind::Tuple)) {
        for (const auto part : partsOf(value)) {
            if (ordersItself(part)) {
                return true;
            }
        }
    }
    return false;
}

// intrinsic list.uniq/1
extern "C" auto kex_list_uniq(Value list) -> Value {
    const auto elements = elementsOf(list);
    const bool oneByOne = ordersItself(elements);
    auto kept = known.nil;
    auto seen = known.emptyMap;
    for (auto rest = elements; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto element = partsOf(rest)[0];
        const auto found = oneByOne ? kex_list_member(element, kept) : kex_map_has_(seen, element);
        if (found == known.no) {
            kept = kex_cons(element, kept);
            seen = oneByOne ? seen : kex_map_put(seen, element, known.yes);
        }
    }
    return kex_list_reverse(kept);
}

// ── Strings ─────────────────────────────────────────────────────────────────

static auto isContinuation(char byte) -> bool {
    return (static_cast<unsigned char>(byte) & 0xc0) == 0x80;
}

// How many bytes the first `count` characters take.
static auto bytesOf(Text string, int64_t count) -> int64_t {
    int64_t at = 0;
    for (; count > 0 && at < string.count; count--) {
        at++;
        while (at < string.count && isContinuation(string.bytes[at])) {
            at++;
        }
    }
    return at;
}

static auto after(Text string, int64_t bytes) -> Text {
    return {string.bytes + bytes, string.count - bytes};
}

// Where `part`, which is not empty, is in `string`, or -1.
static auto offsetOf(Text string, Text part) -> int64_t {
    const auto* found = static_cast<const char*>(memmem(
        string.bytes, static_cast<size_t>(string.count), part.bytes,
        static_cast<size_t>(part.count)));
    return found ? found - string.bytes : -1;
}

static auto charactersIn(Text string) -> int64_t {
    int64_t count = 0;
    for (int64_t i = 0; i < string.count; i++) {
        count += isContinuation(string.bytes[i]) ? 0 : 1;
    }
    return count;
}

// intrinsic string.count/1
extern "C" auto kex_string_count(Value string) -> Value {
    return small(charactersIn(textOf(string)));
}

// The Char that `string`, which is not empty, starts with.
static auto firstChar(Text string) -> Value {
    const auto count = bytesOf(string, 1);
    const auto lead = static_cast<unsigned char>(string.bytes[0]);
    // The first of several bytes says how many there are, before its own bits.
    int64_t codePoint = count == 1 ? lead : lead & (0x7f >> count);
    for (int64_t i = 1; i < count; i++) {
        codePoint = codePoint << 6 | (static_cast<unsigned char>(string.bytes[i]) & 0x3f);
    }
    return kex_char(codePoint);
}

// Whether it is a String of `count` characters or more.
extern "C" auto kex_has_characters(Value value, int64_t count) -> Value {
    if (!isKind(value, Kind::String)) {
        return known.no;
    }
    const auto string = textOf(value);
    return truth(count == 0 || bytesOf(string, count - 1) < string.count);
}

// Whether it is a String of `count` characters.
extern "C" auto kex_is_characters(Value value, int64_t count) -> Value {
    return truth(
        kex_has_characters(value, count) == known.yes &&
        bytesOf(textOf(value), count) == textOf(value).count);
}

// The Char at `index`, which there is.
extern "C" auto kex_char_at(Value string, int64_t index) -> Value {
    const auto text = textOf(string);
    return firstChar(after(text, bytesOf(text, index)));
}

extern "C" auto kex_after_characters(Value string, int64_t count) -> Value {
    const auto text = textOf(string);
    return stringOf(after(text, bytesOf(text, count)));
}

// intrinsic string.at/2
extern "C" auto kex_string_at(Value string, Value index) -> Value {
    if (!isSmall(index) || numberOf(index) < 0) {
        return known.none;
    }
    const auto text = textOf(string);
    const auto rest = after(text, bytesOf(text, numberOf(index)));
    return rest.count == 0 ? known.none : justOf(firstChar(rest));
}

// intrinsic string.chars/1
extern "C" auto kex_string_chars(Value string) -> Value {
    ListWriter chars;
    for (auto rest = textOf(string); rest.count > 0; rest = after(rest, bytesOf(rest, 1))) {
        chars.add(firstChar(rest));
    }
    return chars.before(known.nil);
}

// intrinsic string.fromChars/1
extern "C" auto kex_string_fromChars(Value list) -> Value {
    Writer out(Kind::String, kShownRoom);
    for (auto rest = elementsOf(list); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        addUtf8(out, codePointOf(partsOf(rest)[0]));
    }
    return out.value();
}

// intrinsic string.fromCodepoint/1
extern "C" auto kex_string_fromCodepoint(Value value) -> Value {
    if (!isSmall(value) || numberOf(value) < 0 || numberOf(value) > 0x10ffff ||
        (numberOf(value) >= 0xd800 && numberOf(value) <= 0xdfff)) {
        return known.none;
    }
    Writer out(Kind::String, 4);
    addUtf8(out, numberOf(value));
    return justOf(out.value());
}

// intrinsic string.find/2
extern "C" auto kex_string_find(Value string, Value part) -> Value {
    const auto text = textOf(string);
    const auto at = textOf(part).count == 0 ? 0 : offsetOf(text, textOf(part));
    return at < 0 ? known.none : justOf(small(charactersIn({text.bytes, at})));
}

#ifdef KEX_USES_PCRE2
static auto isRegex(Value value) -> bool;
static auto splitBy(Value regex, Text subject, int64_t most, bool trim) -> Value;
#endif

// intrinsic string.split/4
// At most `limit` fields if that is above zero, without the empty ones for `trim`.
extern "C" auto kex_string_split_4(Value string, Value separator, Value limit, Value trim)
    -> Value {
    auto left = textOf(string);
#ifdef KEX_USES_PCRE2
    if (isRegex(separator)) {
        return splitBy(separator, left, howMany(limit), trim == known.yes);
    }
#endif
    const auto between = textOf(separator);
    const auto asked = howMany(limit);
    const auto most = asked > 0 ? asked : INT64_MAX;
    ListWriter fields;
    int64_t count = 0;
    const auto keep = [&](Text field) {
        if (field.count > 0 || trim != known.yes) {
            fields.add(stringOf(field));
            count++;
        }
    };
    if (between.count == 0) {
        // One for each character.
        while (left.count > 0 && count < most - 1) {
            const auto bytes = bytesOf(left, 1);
            keep({left.bytes, bytes});
            left = after(left, bytes);
        }
        if (left.count > 0) {
            keep(left);
        }
        return fields.before(known.nil);
    }
    while (count < most - 1) {
        const auto at = offsetOf(left, between);
        if (at < 0) {
            break;
        }
        keep({left.bytes, at});
        left = after(left, at + between.count);
    }
    keep(left);
    return fields.before(known.nil);
}

// intrinsic string.lines/1
extern "C" auto kex_string_lines(Value string) -> Value {
    auto left = textOf(string);
    ListWriter lines;
    for (bool last = false; !last;) {
        const auto end = offsetOf(left, text("\n"));
        last = end < 0;
        Text line = {left.bytes, last ? left.count : end};
        if (line.count > 0 && line.bytes[line.count - 1] == '\r') {
            line.count--;
        }
        if (!last || line.count > 0) {
            lines.add(stringOf(line));
        }
        left = last ? left : after(left, end + 1);
    }
    return lines.before(known.nil);
}

// intrinsic string.take/2
extern "C" auto kex_string_take(Value string, Value count) -> Value {
    const auto text = textOf(string);
    return stringOf({text.bytes, bytesOf(text, howMany(count))});
}

// intrinsic string.drop/2
extern "C" auto kex_string_drop(Value string, Value count) -> Value {
    const auto text = textOf(string);
    return stringOf(after(text, bytesOf(text, howMany(count))));
}

// intrinsic string.contains?/2
extern "C" auto kex_string_contains_(Value string, Value part) -> Value {
    return truth(textOf(part).count == 0 || offsetOf(textOf(string), textOf(part)) >= 0);
}

// intrinsic string.startsWith?/2
extern "C" auto kex_string_startsWith_(Value string, Value start) -> Value {
    return truth(startsWith(textOf(string), textOf(start)));
}

// intrinsic string.endsWith?/2
extern "C" auto kex_string_endsWith_(Value string, Value end) -> Value {
    const auto text = textOf(string);
    const auto before = text.count - textOf(end).count;
    return truth(before >= 0 && sameText(after(text, before), textOf(end)));
}

// intrinsic string.replace/3
extern "C" auto kex_string_replace(Value string, Value part, Value by) -> Value {
    auto left = textOf(string);
    const auto wanted = textOf(part);
    const auto other = textOf(by);
    Writer out(Kind::String, left.count);
    if (wanted.count == 0) {
        // It is before each character and at the end.
        out.add(other);
        while (left.count > 0) {
            const auto bytes = bytesOf(left, 1);
            out.add({left.bytes, bytes});
            out.add(other);
            left = after(left, bytes);
        }
        return out.value();
    }
    for (auto at = offsetOf(left, wanted); at >= 0; at = offsetOf(left, wanted)) {
        out.add({left.bytes, at});
        out.add(other);
        left = after(left, at + wanted.count);
    }
    out.add(left);
    return out.value();
}

// How many bytes of Unicode's White_Space `string` starts with, or 0.
static auto spaceAt(Text string) -> int64_t {
    if (string.count > 0 &&
        (string.bytes[0] == ' ' || (string.bytes[0] >= '\t' && string.bytes[0] <= '\r'))) {
        return 1;
    }
    static constexpr const char* kSpaces[] = {"\u0085", "\u00a0", "\u1680", "\u2000", "\u2001",
                                              "\u2002", "\u2003", "\u2004", "\u2005", "\u2006",
                                              "\u2007", "\u2008", "\u2009", "\u200a", "\u2028",
                                              "\u2029", "\u202f", "\u205f", "\u3000"};
    for (const auto* space : kSpaces) {
        if (startsWith(string, text(space))) {
            return text(space).count;
        }
    }
    return 0;
}

// intrinsic string.split/1
// Its words.
extern "C" auto kex_string_split_1(Value string) -> Value {
    ListWriter words;
    auto left = textOf(string);
    while (left.count > 0) {
        int64_t count = 0;
        while (count < left.count && spaceAt(after(left, count)) == 0) {
            count++;
        }
        if (count > 0) {
            words.add(stringOf({left.bytes, count}));
        }
        left = after(left, count);
        left = after(left, spaceAt(left));
    }
    return words.before(known.nil);
}

static auto trimmedStart(Text string) -> Text {
    while (const auto bytes = spaceAt(string)) {
        string = after(string, bytes);
    }
    return string;
}

static auto trimmedEnd(Text string) -> Text {
    while (string.count > 0) {
        auto last = string.count - 1;
        while (last > 0 && isContinuation(string.bytes[last])) {
            last--;
        }
        if (spaceAt(after(string, last)) == 0) {
            break;
        }
        string.count = last;
    }
    return string;
}

// intrinsic string.trimStart/1
extern "C" auto kex_string_trimStart(Value string) -> Value {
    return stringOf(trimmedStart(textOf(string)));
}

// intrinsic string.trimEnd/1
extern "C" auto kex_string_trimEnd(Value string) -> Value {
    return stringOf(trimmedEnd(textOf(string)));
}

// intrinsic string.trim/1
extern "C" auto kex_string_trim(Value string) -> Value {
    return stringOf(trimmedEnd(trimmedStart(textOf(string))));
}

// Each letter from `first` on in the other case.
static auto inCase(Value value, char first, char other) -> Value {
    const auto from = isChar(value) ? charText(value) : textOf(value);
    Writer out(Kind::String, from.count);
    for (int64_t i = 0; i < from.count; i++) {
        const char c = from.bytes[i];
        if (static_cast<unsigned char>(c) >= 0x80) {
            // Which has another case takes Unicode's tables.
            fail("the case of text beyond ASCII cannot be changed yet");
        }
        const char changed =
            c >= first && c < first + 26 ? static_cast<char>(c - first + other) : c;
        out.add({&changed, 1});
    }
    return isChar(value) ? firstChar(textOf(out.value())) : out.value();
}

// intrinsic string.upperCase/1
extern "C" auto kex_string_upperCase(Value string) -> Value {
    return inCase(string, 'a', 'A');
}

// intrinsic string.lowerCase/1
extern "C" auto kex_string_lowerCase(Value string) -> Value {
    return inCase(string, 'A', 'a');
}

// ── Characters ──────────────────────────────────────────────────────────────

// intrinsic char.codepoint/1
extern "C" auto kex_char_codepoint(Value character) -> Value {
    return small(codePointOf(character));
}

static auto isBetween(int64_t codePoint, char first, char last) -> bool {
    return codePoint >= first && codePoint <= last;
}

// The code point of a Char, to be asked what it is.
static auto asciiOf(Value character) -> int64_t {
    const auto codePoint = codePointOf(character);
    if (codePoint >= 0x80) {
        // Which are letters takes Unicode's tables.
        fail("whether a character beyond ASCII is a letter cannot be asked yet");
    }
    return codePoint;
}

// intrinsic char.is_digit/1
extern "C" auto kex_char_is_digit(Value character) -> Value {
    return truth(isBetween(codePointOf(character), '0', '9'));
}

// intrinsic char.is_upper/1
extern "C" auto kex_char_is_upper(Value character) -> Value {
    return truth(isBetween(asciiOf(character), 'A', 'Z'));
}

// intrinsic char.is_lower/1
extern "C" auto kex_char_is_lower(Value character) -> Value {
    return truth(isBetween(asciiOf(character), 'a', 'z'));
}

// intrinsic char.is_alpha/1
extern "C" auto kex_char_is_alpha(Value character) -> Value {
    return truth(isBetween(asciiOf(character) | 0x20, 'a', 'z'));
}

// intrinsic char.is_letter/1
extern "C" auto kex_char_is_letter(Value character) -> Value {
    return kex_char_is_alpha(character);
}

// intrinsic char.is_space/1
extern "C" auto kex_char_is_space(Value character) -> Value {
    return truth(spaceAt(charText(character)) > 0);
}

// ── Records ─────────────────────────────────────────────────────────────────

// intrinsic type.updateRecord/3
extern "C" auto kex_type_updateRecord(Value record, Value name, Value value) -> Value {
    const auto* shape = shapeOf(record);
    for (int64_t i = 0; shape && shape->fields && i < shape->arity; i++) {
        if (sameText(shape->fields[i], textOf(name))) {
            const auto parts = partsOf(record);
            const auto updated = kex_tagged(parts.count);
            for (int64_t each = 0; each < parts.count; each++) {
                partsOf(updated)[each] = each == i + 1 ? value : parts[each];
            }
            return updated;
        }
    }
    fail("only a field that a record has can be assigned");
}

// `(kind, name, parts)` of a type (kex_layouts), or `()` for none: that exact
// one, the one its last part names, or the only one that ends in it.
static auto layoutOf(const char* kind, Text name) -> Value {
    static Value layouts{};
    static bool isAsked = false;
    if (!isAsked) {
        layouts = kex_layouts();
        isAsked = true;
    }
    auto last = name;
    for (int64_t i = 0; i < name.count; i++) {
        if (name.bytes[i] == '.') {
            last = {name.bytes + i + 1, name.count - i - 1};
        }
    }
    auto byLast = known.voidValue;
    auto ending = known.voidValue;
    int64_t endings = 0;
    for (auto rest = layouts; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto layout = partsOf(rest)[0];
        if (!isStringNamed(partsOf(layout)[0], kind)) {
            continue;
        }
        const auto each = textOf(partsOf(layout)[1]);
        if (sameText(each, name)) {
            return layout;
        }
        if (sameText(each, last)) {
            byLast = layout;
        }
        if (isInside(each, name)) {
            ending = layout;
            endings++;
        }
    }
    return byLast != known.voidValue ? byLast : endings == 1 ? ending : known.voidValue;
}

// The fields or the constructors of a type, none where there is no such type.
static auto partsOfLayout(const char* kind, Value name) -> Value {
    const auto layout = layoutOf(kind, textOf(name));
    return layout == known.voidValue ? known.nil : partsOf(layout)[2];
}

// The first `count` parts of each, as tuples, or for one the part itself.
static auto firstParts(Value tuples, int64_t count) -> Value {
    ListWriter out;
    for (auto rest = tuples; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto parts = partsOf(partsOf(rest)[0]);
        if (count == 1) {
            out.add(parts[0]);
            continue;
        }
        const auto tuple = kex_tuple(count);
        for (int64_t i = 0; i < count; i++) {
            partsOf(tuple)[i] = parts[i];
        }
        out.add(tuple);
    }
    return out.before(known.nil);
}

// intrinsic type.recordValues/1
// A record's fields, in the order they are declared in.
extern "C" auto kex_type_recordValues(Value value) -> Value {
    const auto* shape = isKind(value, Kind::Tagged) ? shapeOf(value) : nullptr;
    if (!shape || !shape->fields) {
        return known.none;
    }
    auto values = known.nil;
    for (int64_t i = partsOf(value).count - 1; i > 0; i--) {
        values = kex_cons(partsOf(value)[i], values);
    }
    return justOf(values);
}

// intrinsic type.recordField/2
extern "C" auto kex_type_recordField(Value value, Value name) -> Value {
    const auto* shape = isKind(value, Kind::Tagged) ? shapeOf(value) : nullptr;
    for (int64_t i = 0; shape && shape->fields && i < shape->arity; i++) {
        if (sameText(shape->fields[i], textOf(name))) {
            return justOf(partsOf(value)[i + 1]);
        }
    }
    return known.none;
}

// intrinsic type.fieldLayoutsOf/1
extern "C" auto kex_type_fieldLayoutsOf(Value name) -> Value {
    return firstParts(partsOfLayout("record", name), 4);
}

// intrinsic type.fieldsOf/1
extern "C" auto kex_type_fieldsOf(Value name) -> Value {
    return firstParts(partsOfLayout("record", name), 1);
}

// intrinsic type.constructorLayoutsOf/1
extern "C" auto kex_type_constructorLayoutsOf(Value name) -> Value {
    return firstParts(partsOfLayout("sum", name), 2);
}

// intrinsic type.constructorsOf/1
extern "C" auto kex_type_constructorsOf(Value name) -> Value {
    return firstParts(partsOfLayout("sum", name), 1);
}

// `List<Integer>`, of a value of `Type`.
static auto writeType(Writer& out, Value type) -> void {
    out.add(textOf(partsOf(type)[1]));
    auto before = text("<");
    for (auto rest = partsOf(type)[2]; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        out.add(before);
        writeType(out, partsOf(rest)[0]);
        before = text(", ");
    }
    if (partsOf(type)[2] != known.nil) {
        out.add(text(">"));
    }
}

static constexpr const char* kCheckedTypes[] = {"String", "Integer", "Float",   "Bool",
                                                "Char",   "List",    "Map",     "Range",
                                                "Result", "Tuple",   "Function"};

static auto isCheckedType(Text name) -> bool {
    for (const auto* each : kCheckedTypes) {
        if (sameText(name, text(each))) {
            return true;
        }
    }
    return layoutOf("record", name) != known.voidValue || layoutOf("sum", name) != known.voidValue;
}

// Whether `value` may be where a value of `type` is declared.
static auto accepts(Value type, Value value) -> bool {
    const auto name = textOf(partsOf(type)[1]);
    const auto args = partsOf(type)[2];
    const bool hasFirst = isKind(args, Kind::Cell);
    const auto first = hasFirst ? partsOf(args)[0] : known.none;
    if (sameText(name, text("Any"))) {
        return true;
    }
    if (sameText(name, text("Optional"))) {
        return value == known.none ||
               (isKind(value, Kind::Tagged, 2) && partsOf(value)[0] == known.just &&
                (!hasFirst || accepts(first, partsOf(value)[1])));
    }
    if (sameText(name, text("List")) && hasFirst && isList(value)) {
        for (auto rest = value; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
            if (!accepts(first, partsOf(rest)[0])) {
                return false;
            }
        }
        return true;
    }
    if (sameText(name, text("Map")) && hasFirst && isKind(partsOf(args)[1], Kind::Cell) &&
        isMap(value)) {
        const auto second = partsOf(partsOf(args)[1])[0];
        bool all = true;
        eachEntry(value, [&](const Entry& entry) {
            all = all && accepts(first, entry.key) && accepts(second, entry.value);
        });
        return all;
    }
    const auto actual = textOf(partsOf(kex_type_ofValue(value))[1]);
    return sameText(actual, name) || isInside(actual, name) || isInside(name, actual) ||
           !isCheckedType(name);
}

static auto addPart(Writer& out, Text part) -> void {
    out.add(part);
}

static auto addPart(Writer& out, const char* part) -> void {
    out.add(text(part));
}

static auto addPart(Writer& out, Value type) -> void {
    writeType(out, type);
}

// `Error` with the parts one after the other, a type written out.
template <typename... Parts>
static auto errorWith(const Parts&... parts) -> Value {
    Writer out(Kind::String, kShownRoom);
    (addPart(out, parts), ...);
    const auto error = kex_tagged(2);
    partsOf(error)[0] = known.error;
    partsOf(error)[1] = out.value();
    return error;
}

static auto okOf(Value value) -> Value {
    const auto ok = kex_tagged(2);
    partsOf(ok)[0] = known.ok;
    partsOf(ok)[1] = value;
    return ok;
}

// The value of the constructor or record `tag` with these fields; one without
// any is the tag.
static auto taggedWith(Value tag, Value fields) -> Value {
    if (fields == known.nil) {
        return tag;
    }
    const auto made = kex_tagged(numberOf(kex_list_length(fields)) + 1);
    partsOf(made)[0] = tag;
    int64_t at = 1;
    for (auto rest = fields; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        partsOf(made)[at++] = partsOf(rest)[0];
    }
    return made;
}

// The first key that names no field, in `wrong`: whether there is one.
static auto hasUnknownField(Value fields, Value values, Value& wrong) -> bool {
    for (auto keys = kex_map_keys(values); isKind(keys, Kind::Cell); keys = partsOf(keys)[1]) {
        wrong = partsOf(keys)[0];
        bool isField = false;
        for (auto rest = fields; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
            isField = isField || same(partsOf(partsOf(rest)[0])[0], wrong);
        }
        if (!isField) {
            return true;
        }
    }
    return false;
}

// intrinsic type.construct/2
// A record of the type `name` with these fields, by their names.
extern "C" auto kex_type_construct(Value name, Value values) -> Value {
    const auto layout = layoutOf("record", textOf(name));
    if (layout == known.voidValue) {
        return errorWith("not a record type: ", textOf(name));
    }
    if (!isMap(values)) {
        return errorWith("expected a map of field values");
    }
    Value wrong{};
    if (hasUnknownField(partsOf(layout)[2], values, wrong)) {
        const auto quote = text(isKind(wrong, Kind::String) ? "\"" : "");
        return errorWith(
            "unknown field ", quote, textOf(kex_prelude_showValue(wrong)), quote, " for ",
            textOf(name));
    }
    ListWriter fields;
    for (auto rest = partsOf(layout)[2]; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto field = partsOf(partsOf(rest)[0]);
        const auto type = field[1];
        const bool isOptional = field[2] == known.yes;
        const bool hasDefault = field[3] == known.yes;
        const auto found = kex_map_get(values, field[0]);
        if (found == known.none || (isOptional && partsOf(found)[1] == atomNamed("JSON.Null"))) {
            if (!hasDefault && !isOptional) {
                return errorWith("missing field \"", textOf(field[0]), "\" for ", textOf(name));
            }
            fields.add(hasDefault ? applyAll(field[4], {nullptr, 0}) : known.none);
            continue;
        }
        const auto value = partsOf(found)[1];
        const auto args = partsOf(type)[2];
        if (accepts(type, value)) {
            fields.add(value);
        } else if (isOptional && isKind(args, Kind::Cell) && accepts(partsOf(args)[0], value)) {
            fields.add(justOf(value));
        } else {
            return errorWith(
                "field \"", textOf(field[0]), "\" of ", textOf(name), " expects ", type, ", got ",
                kex_type_ofValue(value));
        }
    }
    const auto tag = textOf(partsOf(layout)[1]);
    return okOf(taggedWith(kex_atom(tag.bytes, tag.count), fields.before(known.nil)));
}

// intrinsic type.constructVariant/3
// A value of the sum type `name`, by its constructor's name.
extern "C" auto kex_type_constructVariant(Value name, Value constructor, Value given) -> Value {
    const auto layout = layoutOf("sum", textOf(name));
    if (layout == known.voidValue) {
        return errorWith("not a sum type: ", textOf(name));
    }
    for (auto rest = partsOf(layout)[2]; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto found = partsOf(partsOf(rest)[0]);
        if (!same(found[0], constructor)) {
            continue;
        }
        const auto takes = kex_list_length(found[1]);
        if (takes != kex_list_length(given)) {
            return errorWith(
                textOf(constructor), " takes ", textOf(kex_kex_show(takes)), " argument(s), got ",
                textOf(kex_kex_show(kex_list_length(given))));
        }
        auto type = found[1];
        for (auto args = given; isKind(args, Kind::Cell); args = partsOf(args)[1]) {
            if (!accepts(partsOf(type)[0], partsOf(args)[0])) {
                return errorWith(
                    textOf(constructor), " expects ", partsOf(type)[0], ", got ",
                    kex_type_ofValue(partsOf(args)[0]));
            }
            type = partsOf(type)[1];
        }
        const auto tag = textOf(found[2]);
        return okOf(taggedWith(kex_atom(tag.bytes, tag.count), given));
    }
    return errorWith(textOf(name), " has no constructor ", textOf(constructor));
}

// intrinsic io.call_field_or_fail/5
// A function that a field of a record holds, called as a function of it.
extern "C" auto kex_io_call_field_or_fail(Value record, Value name, Value args, Value site, Value)
    -> Value {
    const auto* shape = shapeOf(record);
    for (int64_t i = 0; shape && shape->fields && i < shape->arity; i++) {
        const auto field = partsOf(record)[i + 1];
        if (!sameText(shape->fields[i], textOf(name)) || !isKind(field, Kind::Closure)) {
            continue;
        }
        const auto given = kex_tuple(numberOf(kex_list_length(args)));
        int64_t at = 0;
        for (auto rest = args; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
            partsOf(given)[at++] = partsOf(rest)[0];
        }
        return applyAll(field, partsOf(given));
    }
    Writer out(Kind::String, kShownRoom);
    out.add(text("the function "));
    out.add(textOf(name));
    out.add(text(" of a value of the type "));
    addTypeName(out, record);
    out.add(text(" cannot be found yet"));
    failAt(textOf(site), textOf(out.value()));
}

// ── For any type ────────────────────────────────────────────────────────────
//
// Library functions that find the one for the type of their argument, and so
// reach every type there is. These serve the types there are here, and fail for
// the rest.

// intrinsic prelude.==/2
extern "C" auto kex_prelude___(Value a, Value b) -> Value {
    return truth(same(a, b));
}

// intrinsic prelude.compare/2
extern "C" auto kex_prelude_compare(Value a, Value b) -> Value {
    const int found = order(a, b);
    return found < 0 ? known.less : found > 0 ? known.greater : known.equal;
}

// intrinsic number.eq/2
extern "C" auto kex_number_eq(Value a, Value b) -> Value {
    return kex_prelude___(a, b);
}

// intrinsic number.neq/2
extern "C" auto kex_number_neq(Value a, Value b) -> Value {
    return kex_not(kex_prelude___(a, b));
}

// intrinsic number.add/2
extern "C" auto kex_number_add(Value a, Value b) -> Value {
    const auto isText = [](Value value) { return isKind(value, Kind::String) || isChar(value); };
    if (isText(a) && isText(b)) {
        const auto strings = kex_tuple(2);
        partsOf(strings)[0] = kex_kex_show(a);
        partsOf(strings)[1] = kex_kex_show(b);
        return kex_join(strings);
    }
    if (isList(a) && isList(b)) {
        return kex_lists_append(a, b);
    }
    return add(a, b, text(""));
}

// intrinsic number.sub/3
extern "C" auto kex_number_sub(Value a, Value b, Value site) -> Value {
    return subtract(a, b, textOf(site));
}

// intrinsic number.mul/3
extern "C" auto kex_number_mul(Value a, Value b, Value site) -> Value {
    return multiply(a, b, textOf(site));
}

// intrinsic number.divide/3
extern "C" auto kex_number_divide(Value a, Value b, Value site) -> Value {
    return divide(a, b, textOf(site));
}

// intrinsic number.lt/3
extern "C" auto kex_number_lt(Value a, Value b, Value) -> Value {
    return kex_less(a, b);
}

// intrinsic number.gt/3
extern "C" auto kex_number_gt(Value a, Value b, Value) -> Value {
    return kex_greater(a, b);
}

// intrinsic number.lte/3
extern "C" auto kex_number_lte(Value a, Value b, Value) -> Value {
    return kex_at_most(a, b);
}

// intrinsic number.gte/3
extern "C" auto kex_number_gte(Value a, Value b, Value) -> Value {
    return kex_at_least(a, b);
}

// Whether it is an atom a program writes as one, and no value of a type.
static auto isPlainAtom(Value value) -> bool {
    return sameText(typeNameOf(value), text("Atom"));
}

static auto binaryOf(Text bytes) -> Value;
static auto notUtf8(Text bytes) -> int64_t;

// The digit a byte stands for, 99 for one that is none.
static auto digitOf(char byte) -> int64_t {
    if (byte >= '0' && byte <= '9') {
        return byte - '0';
    }
    if (byte >= 'a' && byte <= 'z') {
        return byte - 'a' + 10;
    }
    return byte >= 'A' && byte <= 'Z' ? byte - 'A' + 10 : 99;
}

static auto digitsFrom(Text digits, int64_t at, int64_t radix) -> int64_t {
    int64_t count = 0;
    while (at + count < digits.count && digitOf(digits.bytes[at + count]) < radix) {
        count++;
    }
    return count;
}

// `written` with a zero after it, as C reads text.
static auto terminated(Text written) -> const char* {
    Writer copy(Kind::String, written.count + 1);
    copy.add(written);
    copy.add({"", 1});
    return textOf(copy.value()).bytes;
}

// The base a conversion names, or 0 for a value that is none.
static auto radixOf(Value value) -> int64_t {
    const auto radix = isSmall(value) ? numberOf(value) : 0;
    return radix >= 2 && radix <= 36 ? radix : 0;
}

// The Integer that `written` writes with digits alone, or `None`.
static auto integerIn(Text written, int64_t radix) -> Value {
    const int64_t start = written.count > 0 && written.bytes[0] == '-' ? 1 : 0;
    const auto digits = digitsFrom(written, start, radix);
    if (digits == 0 || start + digits != written.count) {
        return known.none;
    }
    mpz_t number;
    mpz_init_set_str(number, terminated(written), static_cast<int>(radix));
    return justOf(integerOf(number));
}

// Without a plus sign before a number.
static auto withoutPlus(Text written) -> Text {
    const bool plus = written.count > 1 && written.bytes[0] == '+' && written.bytes[1] != '+' &&
                      written.bytes[1] != '-';
    return plus ? after(written, 1) : written;
}

// The Float that `written` writes as Kex does, or `None`.
static auto floatIn(Text written) -> Value {
    int64_t at = written.count > 0 && written.bytes[0] == '-' ? 1 : 0;
    const auto whole = digitsFrom(written, at, 10);
    at += whole;
    if (whole == 0) {
        return known.none;
    }
    if (at < written.count && written.bytes[at] == '.') {
        const auto fraction = digitsFrom(written, at + 1, 10);
        if (fraction == 0) {
            return known.none;
        }
        at += 1 + fraction;
    }
    if (at < written.count && (written.bytes[at] == 'e' || written.bytes[at] == 'E')) {
        at++;
        if (at < written.count && (written.bytes[at] == '+' || written.bytes[at] == '-')) {
            at++;
        }
        const auto exponent = digitsFrom(written, at, 10);
        if (exponent == 0) {
            return known.none;
        }
        at += exponent;
    }
    if (at != written.count) {
        return known.none;
    }
    const auto number = strtod(terminated(written), nullptr);
    return __builtin_isfinite(number) ? justOf(kex_float(number)) : known.none;
}

// intrinsic integer.fromDigits/2
extern "C" auto kex_integer_fromDigits(Value written, Value radix) -> Value {
    return isKind(written, Kind::String) && radixOf(radix) != 0
               ? integerIn(textOf(written), radixOf(radix))
               : known.none;
}

// intrinsic float.scaleUnit/3
// The place between two Floats, both of them included, that `unit` is from 0 to 1.
extern "C" auto kex_float_scaleUnit(Value low, Value high, Value unit) -> Value {
    if (!isFloat(low) || !isFloat(high) || nearestFloat(low) > nearestFloat(high)) {
        fail("Random.float: bounds must be finite and ascending");
    }
    const double place =
        nearestFloat(low) * (1 - nearestFloat(unit)) + nearestFloat(high) * nearestFloat(unit);
    return place > nearestFloat(high) ? high : place < nearestFloat(low) ? low : kex_float(place);
}

// intrinsic float.fromDigits/1
extern "C" auto kex_float_fromDigits(Value written) -> Value {
    return isKind(written, Kind::String) ? floatIn(textOf(written)) : known.none;
}

// Whether an Integer has a place among those of `bits` bits.
static auto fitsIn(Value value, size_t bits, bool hasSign) -> bool {
    const Operand integer(value);
    if (mpz_sgn(integer.number()) >= 0) {
        return mpz_sizeinbase(integer.number(), 2) <= bits - (hasSign ? 1 : 0);
    }
    mpz_t rest;
    mpz_init(rest);
    mpz_com(rest, integer.number());
    const bool fitting = hasSign && mpz_sizeinbase(rest, 2) <= bits - 1;
    mpz_clear(rest);
    return fitting;
}

struct Sized {
    const char* name;
    size_t bits;
    bool hasSign;
};
static constexpr Sized kSized[] = {
    {"Byte", 8, false},    {"UInt8", 8, false},   {"UInt16", 16, false},
    {"UInt32", 32, false}, {"UInt64", 64, false}, {"Int8", 8, true},
    {"Int16", 16, true},   {"Int32", 32, true},   {"Int64", 64, true}};
// The types nothing of another one is converted to.
static constexpr const char* kUnconverted[] = {"Map",      "Tuple",  "Char", "Function",
                                               "Optional", "Result", "Range"};

// The name of a type: of a value of `Type`, or an atom, as a type is written.
static auto typeNamed(Value type) -> Value {
    if (isKind(type, Kind::Atom)) {
        return stringOf(textOf(type));
    }
    return kex_is_tagged(type, atomNamed("Type"), 3) == known.yes ? partsOf(type)[1]
                                                                  : stringOf(text(""));
}

// intrinsic fun.convertTo/2
// A value as one of the type, which `type` is a value of, or `None`.
extern "C" auto kex_fun_convertTo_2(Value value, Value type) -> Value {
    const auto name = typeNamed(type);
    if (isStringNamed(name, "String")) {
        if (isBinary(value)) {
            const auto bytes = textOf(partsOf(value)[1]);
            return notUtf8(bytes) < 0 ? justOf(stringOf(bytes)) : known.none;
        }
        return justOf(isPlainAtom(value) ? stringOf(textOf(value)) : kex_kex_show(value));
    }
    if (isStringNamed(name, "Integer")) {
        if (isKind(value, Kind::String)) {
            return integerIn(withoutPlus(textOf(value)), 10);
        }
        return isChar(value)     ? justOf(partsOf(value)[1])
               : isNumber(value) ? justOf(kex_number_toInteger(value))
                                 : known.none;
    }
    if (isStringNamed(name, "Float")) {
        if (isKind(value, Kind::String)) {
            return floatIn(withoutPlus(textOf(value)));
        }
        if (!isNumber(value)) {
            return known.none;
        }
        const auto number = nearestFloat(value);
        return __builtin_isfinite(number) ? justOf(kex_float(number)) : known.none;
    }
    if (isStringNamed(name, "Bool")) {
        return value == known.yes || value == known.no ? justOf(value) : known.none;
    }
    for (const auto& each : kSized) {
        if (isStringNamed(name, each.name)) {
            return isInteger(value) && fitsIn(value, each.bits, each.hasSign) ? justOf(value)
                                                                              : known.none;
        }
    }
    if (isStringNamed(name, "List")) {
        if (isList(value) || isRange(value)) {
            return justOf(elementsOf(value));
        }
        if (!isKind(value, Kind::Tuple)) {
            return known.none;
        }
        const auto parts = partsOf(value);
        ListWriter list;
        for (int64_t i = 0; i < parts.count; i++) {
            list.add(parts[i]);
        }
        return justOf(list.before(known.nil));
    }
    if (isStringNamed(name, "Atom")) {
        if (isKind(value, Kind::String)) {
            for (auto rest = atoms; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
                if (sameText(textOf(partsOf(rest)[0]), textOf(value))) {
                    return justOf(partsOf(rest)[0]);
                }
            }
            return known.none;
        }
        return isPlainAtom(value) ? justOf(value) : known.none;
    }
    for (const auto* each : kUnconverted) {
        if (isStringNamed(name, each)) {
            return known.none;
        }
    }
    if (isStringNamed(name, "Binary")) {
        if (isKind(value, Kind::String)) {
            return justOf(binaryOf(textOf(value)));
        }
        return isBinary(value) ? justOf(value) : known.none;
    }
    for (int64_t i = 0; i < kex_shape_count; i++) {
        if (sameText(kex_shapes[i].owner, textOf(name))) {
            return known.none;
        }
    }
    fail("a value cannot be converted to this type yet");
}

// intrinsic fun.convertTo/3
// Between an Integer and a String of its digits in a base.
extern "C" auto kex_fun_convertTo_3(Value value, Value type, Value radix) -> Value {
    const auto name = typeNamed(type);
    const auto base = radixOf(radix);
    if (base == 0) {
        return known.none;
    }
    if (isStringNamed(name, "String") && isInteger(value)) {
        const Operand integer(value);
        // GMP makes the room, for a sign and the zero at its end too.
        auto* digits = mpz_get_str(nullptr, static_cast<int>(base), integer.number());
        return justOf(stringOf(text(digits)));
    }
    return isStringNamed(name, "Integer") && isKind(value, Kind::String)
               ? integerIn(withoutPlus(textOf(value)), base)
               : known.none;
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

// ── JSON ────────────────────────────────────────────────────────────────────
//
// The library reads and writes JSON in Kex too. These do the same faster, and
// give None for what they leave to it: text that is not JSON, for it says what
// is wrong and where, and values with no plain form in JSON.

// How many lists and objects may be in each other, before it is the library's.
static constexpr int kDeepestJson = 1000;

class JsonReader {
public:
    JsonReader(Text text, bool allowsComments)
        : m_text(text), m_null(atomNamed("JSON.Null")), m_allowsComments(allowsComments) {}

    // `Just` the whole text's value, or None.
    auto document() -> Value {
        const auto result = value();
        skipSpace();
        return m_isLeft || m_at != m_text.count ? known.none : justOf(result);
    }

private:
    // Leaves the text to the library. The value is never used.
    auto leave() -> Value {
        m_isLeft = true;
        return known.none;
    }

    // The byte `ahead` of the next one, or 0 past the end: no text of JSON has one.
    auto peek(int64_t ahead = 0) const -> char {
        return m_at + ahead < m_text.count ? m_text.bytes[m_at + ahead] : '\0';
    }

    // Goes past a comment, if there is one: whether there was.
    auto skipComment() -> bool {
        if (!m_allowsComments || peek() != '/' || (peek(1) != '/' && peek(1) != '*')) {
            return false;
        }
        const bool isLine = peek(1) == '/';
        m_at += 2;
        while (m_at < m_text.count) {
            if (isLine && peek() == '\n') {
                return true;
            }
            if (!isLine && peek() == '*' && peek(1) == '/') {
                m_at += 2;
                return true;
            }
            m_at++;
        }
        m_isLeft = m_isLeft || !isLine;
        return isLine;
    }

    // The next byte that is no space, which stays the next one.
    auto skipSpace() -> char {
        while (true) {
            const auto next = peek();
            if (next == ' ' || next == '\n' || next == '\r' || next == '\t') {
                m_at++;
            } else if (!skipComment()) {
                return next;
            }
        }
    }

    // Goes past `first` or `second`, whichever is next: whether it was `first`.
    auto isFirstOf(char first, char second) -> bool {
        const auto next = skipSpace();
        if (m_isLeft || (next != first && next != second)) {
            leave();
            return false;
        }
        m_at++;
        return next == first;
    }

    auto value() -> Value {
        switch (skipSpace()) {
            case '"': return string();
            case '{': return object();
            case '[': return array();
            case 't': return word("true", known.yes);
            case 'f': return word("false", known.no);
            case 'n': return word("null", m_null);
            default: return number();
        }
    }

    auto word(const char* spelled, Value meant) -> Value {
        const auto whole = text(spelled);
        if (!startsWith(after(m_text, m_at), whole)) {
            return leave();
        }
        m_at += whole.count;
        return meant;
    }

    // Goes past digits: whether there were any.
    auto skipDigits() -> bool {
        const auto count = digitsFrom(m_text, m_at, 10);
        m_at += count;
        return count > 0;
    }

    auto number() -> Value {
        const auto start = m_at;
        m_at += peek() == '-' ? 1 : 0;
        const bool isZero = peek() == '0';
        const auto digits = m_at;
        if (!skipDigits() || (isZero && m_at - digits > 1)) {
            return leave();
        }
        bool isWhole = true;
        if (peek() == '.') {
            isWhole = false;
            m_at++;
            if (!skipDigits()) {
                return leave();
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            isWhole = false;
            m_at++;
            m_at += peek() == '+' || peek() == '-' ? 1 : 0;
            if (!skipDigits()) {
                return leave();
            }
        }
        const Text written = {m_text.bytes + start, m_at - start};
        if (isWhole && m_at - digits <= 18) {
            int64_t whole = 0;
            for (auto at = digits; at < m_at; at++) {
                whole = whole * 10 + (m_text.bytes[at] - '0');
            }
            return small(digits > start ? -whole : whole);
        }
        const auto read = isWhole ? integerIn(written, 10) : floatIn(written);
        return read == known.none ? leave() : partsOf(read)[1];
    }

    auto string() -> Value {
        const auto start = ++m_at;
        while (static_cast<unsigned char>(peek()) >= ' ' && peek() != '"' && peek() != '\\') {
            m_at++;
        }
        const Text plain = {m_text.bytes + start, m_at - start};
        if (peek() == '"') {
            m_at++;
            return stringOf(plain);
        }
        Writer out(Kind::String, plain.count * 2 + 16);
        out.add(plain);
        while (peek() != '"') {
            if (static_cast<unsigned char>(peek()) < ' ') {
                return leave();
            }
            if (peek() == '\\') {
                addEscape(out);
                if (m_isLeft) {
                    return known.none;
                }
                continue;
            }
            out.add({m_text.bytes + m_at, 1});
            m_at++;
        }
        m_at++;
        return out.value();
    }

    auto addEscape(Writer& out) -> void {
        const auto escaped = peek(1);
        m_at += 2;
        switch (escaped) {
            case '"': return out.add(text("\""));
            case '\\': return out.add(text("\\"));
            case '/': return out.add(text("/"));
            case 'b': return out.add(text("\b"));
            case 'f': return out.add(text("\f"));
            case 'n': return out.add(text("\n"));
            case 'r': return out.add(text("\r"));
            case 't': return out.add(text("\t"));
            case 'u': break;
            default: leave(); return;
        }
        auto codePoint = hexQuad();
        // The first half of a character, which the second has to follow.
        if (codePoint >= 0xD800 && codePoint < 0xDC00) {
            const bool isFollowed = peek() == '\\' && peek(1) == 'u';
            m_at += 2;
            const auto second = isFollowed ? hexQuad() : -1;
            codePoint = second >= 0xDC00 && second < 0xE000
                            ? 0x10000 + ((codePoint - 0xD800) << 10) + (second - 0xDC00)
                            : -1;
        } else if (codePoint >= 0xDC00 && codePoint < 0xE000) {
            codePoint = -1;
        }
        if (codePoint < 0) {
            leave();
            return;
        }
        addUtf8(out, codePoint);
    }

    // The number of four hexadecimal digits, or -1.
    auto hexQuad() -> int64_t {
        int64_t number = 0;
        for (int i = 0; i < 4; i++) {
            const auto digit = digitOf(peek());
            if (digit >= 16) {
                return -1;
            }
            number = number * 16 + digit;
            m_at++;
        }
        return number;
    }

    auto array() -> Value {
        m_at++;
        if (skipSpace() == ']') {
            m_at++;
            return known.nil;
        }
        if (++m_depth > kDeepestJson) {
            return leave();
        }
        ListWriter elements;
        do {
            elements.add(value());
        } while (isFirstOf(',', ']'));
        m_depth--;
        return elements.before(known.nil);
    }

    auto object() -> Value {
        m_at++;
        if (skipSpace() == '}') {
            m_at++;
            return known.emptyMap;
        }
        if (++m_depth > kDeepestJson) {
            return leave();
        }
        auto map = known.emptyMap;
        do {
            if (skipSpace() != '"') {
                return leave();
            }
            const auto key = string();
            isFirstOf(':', ':');
            const auto each = value();
            if (m_isLeft) {
                return known.none;
            }
            // The last of two with one key stays, as in the library.
            map = kex_map_put(map, key, each);
        } while (isFirstOf(',', '}'));
        m_depth--;
        return map;
    }

    Text m_text;
    Value m_null;
    bool m_allowsComments;
    int64_t m_at = 0;
    int m_depth = 0;
    bool m_isLeft = false;
};

// intrinsic json.decode/1
extern "C" auto kex_json_decode(Value written) -> Value {
    return JsonReader(textOf(written), false).document();
}

// intrinsic json.decodeCommented/1
extern "C" auto kex_json_decodeCommented(Value written) -> Value {
    return JsonReader(textOf(written), true).document();
}

// What is wrong, and where: the library finds that itself.
// intrinsic json.locateError/2
extern "C" auto kex_json_locateError(Value, Value) -> Value {
    return known.none;
}

static auto addJsonString(Writer& out, Text string) -> void {
    out.add(text("\""));
    int64_t start = 0;
    for (int64_t at = 0; at < string.count; at++) {
        const auto byte = string.bytes[at];
        if (static_cast<unsigned char>(byte) >= ' ' && byte != '"' && byte != '\\') {
            continue;
        }
        out.add({string.bytes + start, at - start});
        start = at + 1;
        switch (byte) {
            case '"': out.add(text("\\\"")); break;
            case '\\': out.add(text("\\\\")); break;
            case '\b': out.add(text("\\b")); break;
            case '\f': out.add(text("\\f")); break;
            case '\n': out.add(text("\\n")); break;
            case '\r': out.add(text("\\r")); break;
            case '\t': out.add(text("\\t")); break;
            default:
                out.add(text(byte < 16 ? "\\u000" : "\\u001"));
                out.add({&"0123456789abcdef"[byte % 16], 1});
        }
    }
    out.add(after(string, start));
    out.add(text("\""));
}

// Writes `value`: whether it could, for the rest is the library's.
static auto addJson(Writer& out, Value value, int depth) -> bool;

static auto addJsonObject(Writer& out, Value map, int depth) -> bool {
    bool isFirst = true;
    out.add(text("{"));
    for (auto rest = kex_map_entries(map); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto entry = partsOf(partsOf(rest)[0]);
        const bool isAtom = isKind(entry[0], Kind::Atom) && isPlainAtom(entry[0]);
        if (!isAtom && !isKind(entry[0], Kind::String)) {
            return false;
        }
        out.add(text(isFirst ? "" : ","));
        isFirst = false;
        addJsonString(out, textOf(entry[0]));
        out.add(text(":"));
        if (!addJson(out, entry[1], depth)) {
            return false;
        }
    }
    out.add(text("}"));
    return true;
}

static auto addJsonRecord(Writer& out, Value record, int depth) -> bool {
    const auto* shape = shapeOf(record);
    // A `Type` is a record with other fields than `Type.of` tells of it.
    if (!shape || !shape->fields || sameText(shape->tag, text("Type"))) {
        return false;
    }
    for (int64_t i = 0; i < shape->arity; i++) {
        out.add(text(i == 0 ? "{" : ","));
        addJsonString(out, shape->fields[i]);
        out.add(text(":"));
        if (!addJson(out, partsOf(record)[i + 1], depth)) {
            return false;
        }
    }
    out.add(text("}"));
    return true;
}

static auto addJson(Writer& out, Value value, int depth) -> bool {
    if (depth > kDeepestJson) {
        return false;
    }
    if (isKind(value, Kind::String)) {
        addJsonString(out, textOf(value));
        return true;
    }
    if (isNumber(value) || value == known.yes || value == known.no) {
        addShown(out, value);
        return true;
    }
    if (isList(value)) {
        out.add(text("["));
        for (auto rest = value; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
            out.add(text(rest == value ? "" : ","));
            if (!addJson(out, partsOf(rest)[0], depth + 1)) {
                return false;
            }
        }
        out.add(text("]"));
        return true;
    }
    if (isMap(value)) {
        return addJsonObject(out, value, depth + 1);
    }
    if (value == known.none ||
        (isKind(value, Kind::Atom) && sameText(textOf(value), text("JSON.Null")))) {
        out.add(text("null"));
        return true;
    }
    if (!isKind(value, Kind::Tagged)) {
        return false;
    }
    return partsOf(value)[0] == known.just ? addJson(out, partsOf(value)[1], depth + 1)
                                           : addJsonRecord(out, value, depth + 1);
}

// intrinsic json.encode/1
extern "C" auto kex_json_encode(Value value) -> Value {
    Writer out(Kind::String, kShownRoom);
    return addJson(out, value, 0) ? justOf(out.value()) : known.none;
}

// ── Bytes ───────────────────────────────────────────────────────────────────

// How many bytes the UTF-8 character at `at` has, or 0 when none starts there.
static auto characterBytes(Text string, int64_t at) -> int64_t {
    const auto byteAt = [&](int64_t index) -> int {
        return index < string.count ? static_cast<unsigned char>(string.bytes[index]) : 0;
    };
    const auto first = byteAt(at);
    if (first < 0x80) {
        return at < string.count ? 1 : 0;
    }
    const int64_t count = first >= 0xc2 && first < 0xe0   ? 2
                          : first >= 0xe0 && first < 0xf0 ? 3
                          : first >= 0xf0 && first < 0xf5 ? 4
                                                          : 0;
    for (int64_t i = 1; i < count; i++) {
        if ((byteAt(at + i) & 0xc0) != 0x80) {
            return 0;
        }
    }
    const auto second = byteAt(at + 1);
    // Longer than it has to be, half of a pair of UTF-16, or past the last one.
    const bool isNone = (first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
                        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90);
    return isNone ? 0 : count;
}

// Where the bytes stop being UTF-8, or -1.
static auto notUtf8(Text bytes) -> int64_t {
    for (int64_t at = 0; at < bytes.count;) {
        const auto count = characterBytes(bytes, at);
        if (count == 0) {
            return at;
        }
        at += count;
    }
    return -1;
}

// `count` of the bytes from `from` on, or as many as there are.
static auto slice(Text bytes, int64_t from, int64_t count) -> Text {
    const auto start = from < 0 ? 0 : from > bytes.count ? bytes.count : from;
    const auto left = bytes.count - start;
    return {bytes.bytes + start, count < 0 ? 0 : count > left ? left : count};
}

// intrinsic string.fromBytes/1
extern "C" auto kex_string_fromBytes(Value values) -> Value {
    Writer out(Kind::String, 64);
    int64_t wrong = -1;
    for (auto rest = values; wrong < 0 && isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto byte = partsOf(rest)[0];
        if (!isSmall(byte) || numberOf(byte) < 0 || numberOf(byte) > 255) {
            wrong = textOf(out.value()).count;
        } else {
            const char each = static_cast<char>(numberOf(byte));
            out.add({&each, 1});
        }
    }
    wrong = wrong < 0 ? notUtf8(textOf(out.value())) : wrong;
    return wrong < 0 ? taggedOf(known.ok, out.value())
                     : taggedOf(known.error, taggedOf(atomNamed("InvalidUtf8"), small(wrong)));
}

static auto byteList(Text bytes) -> Value {
    ListWriter list;
    for (int64_t i = 0; i < bytes.count; i++) {
        list.add(small(static_cast<unsigned char>(bytes.bytes[i])));
    }
    return list.before(known.nil);
}

// intrinsic string.byteSize/1
extern "C" auto kex_string_byteSize(Value string) -> Value {
    return small(isKind(string, Kind::String) ? textOf(string).count : 0);
}

// intrinsic string.bytes/1
extern "C" auto kex_string_bytes(Value string) -> Value {
    return isKind(string, Kind::String) ? byteList(textOf(string)) : known.nil;
}

// intrinsic string.byteSlice/3
extern "C" auto kex_string_byteSlice(Value string, Value from, Value count) -> Value {
    if (!isKind(string, Kind::String) || !isInteger(from) || !isInteger(count)) {
        return stringOf(text(""));
    }
    return stringOf(slice(textOf(string), howMany(from), howMany(count)));
}

// intrinsic string.charAtByte/2
extern "C" auto kex_string_charAtByte(Value string, Value at) -> Value {
    if (!isKind(string, Kind::String) || !isSmall(at) || numberOf(at) < 0) {
        return known.none;
    }
    const auto whole = textOf(string);
    const auto count = characterBytes(whole, numberOf(at));
    if (count == 0) {
        return known.none;
    }
    const auto characters = kex_string_chars(stringOf(slice(whole, numberOf(at), count)));
    return justOf(partsOf(characters)[0]);
}

// A Binary: its bytes are kept as a String's are.
static auto binaryOf(Text bytes) -> Value {
    const auto binary = kex_tagged(2);
    partsOf(binary)[0] = atomNamed("Binary");
    partsOf(binary)[1] = stringOf(bytes);
    return binary;
}

static auto contentOf(Value binary) -> Text {
    return textOf(partsOf(binary)[1]);
}

// intrinsic binary.fromBytes/1
extern "C" auto kex_binary_fromBytes(Value values) -> Value {
    Writer bytes(Kind::String, 16);
    for (auto rest = elementsOf(values); isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto value = partsOf(rest)[0];
        if (!isSmall(value) || numberOf(value) < 0 || numberOf(value) > 255) {
            failAbout(textOf(kex_kex_show(value)), text(" is not a byte"));
        }
        const auto byte = static_cast<char>(numberOf(value));
        bytes.add({&byte, 1});
    }
    return binaryOf(textOf(bytes.value()));
}

// intrinsic binary.bytes/1
extern "C" auto kex_binary_bytes(Value binary) -> Value {
    return byteList(contentOf(binary));
}

// intrinsic binary.length/1
extern "C" auto kex_binary_length(Value binary) -> Value {
    return small(contentOf(binary).count);
}

// intrinsic binary.at/2
extern "C" auto kex_binary_at(Value binary, Value index) -> Value {
    const auto bytes = contentOf(binary);
    if (!isSmall(index) || numberOf(index) < 0 || numberOf(index) >= bytes.count) {
        return known.none;
    }
    return justOf(small(static_cast<unsigned char>(bytes.bytes[numberOf(index)])));
}

// intrinsic binary.take/2
extern "C" auto kex_binary_take(Value binary, Value count) -> Value {
    return binaryOf(slice(contentOf(binary), 0, howMany(count)));
}

// intrinsic binary.drop/2
extern "C" auto kex_binary_drop(Value binary, Value count) -> Value {
    return binaryOf(slice(contentOf(binary), howMany(count), INT64_MAX));
}

// intrinsic binary.concat/2
extern "C" auto kex_binary_concat(Value a, Value b) -> Value {
    Writer bytes(Kind::String, contentOf(a).count + contentOf(b).count);
    bytes.add(contentOf(a));
    bytes.add(contentOf(b));
    return binaryOf(textOf(bytes.value()));
}

// Which of `digits` the byte is, or -1.
static auto indexIn(const char* digits, char byte) -> int {
    const auto* found = byte ? strchr(digits, byte) : nullptr;
    return found ? static_cast<int>(found - digits) : -1;
}

static constexpr auto kHexDigits = "0123456789abcdef";
static constexpr auto kBase64Digits =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// intrinsic binary.hex/1
extern "C" auto kex_binary_hex(Value binary) -> Value {
    const auto bytes = contentOf(binary);
    Writer out(Kind::String, bytes.count * 2);
    for (int64_t i = 0; i < bytes.count; i++) {
        const auto byte = static_cast<unsigned char>(bytes.bytes[i]);
        out.add({&kHexDigits[byte >> 4], 1});
        out.add({&kHexDigits[byte & 15], 1});
    }
    return out.value();
}

// intrinsic binary.fromHex/1
extern "C" auto kex_binary_fromHex(Value string) -> Value {
    if (!isKind(string, Kind::String) || textOf(string).count % 2 != 0) {
        return known.none;
    }
    const auto digits = textOf(string);
    Writer out(Kind::String, digits.count / 2);
    for (int64_t i = 0; i < digits.count; i += 2) {
        const auto high = indexIn(kHexDigits, digits.bytes[i]);
        const auto low = indexIn(kHexDigits, digits.bytes[i + 1]);
        if (high < 0 || low < 0) {
            return known.none;
        }
        const auto byte = static_cast<char>(high * 16 + low);
        out.add({&byte, 1});
    }
    return justOf(binaryOf(textOf(out.value())));
}

// intrinsic binary.base64/1
extern "C" auto kex_binary_base64(Value binary) -> Value {
    const auto bytes = contentOf(binary);
    Writer out(Kind::String, bytes.count * 4 / 3 + 4);
    for (int64_t i = 0; i < bytes.count; i += 3) {
        // Three bytes are four digits of six bits; what is missing is `=`.
        const auto left = bytes.count - i;
        int group = 0;
        for (int64_t j = 0; j < 3; j++) {
            group = group * 256 + (j < left ? static_cast<unsigned char>(bytes.bytes[i + j]) : 0);
        }
        for (int64_t j = 0; j < 4; j++) {
            out.add(j <= left ? Text{&kBase64Digits[(group >> (18 - 6 * j)) & 63], 1} : text("="));
        }
    }
    return out.value();
}

// intrinsic binary.fromBase64/1
extern "C" auto kex_binary_fromBase64(Value string) -> Value {
    if (!isKind(string, Kind::String) || textOf(string).count % 4 != 0) {
        return known.none;
    }
    auto digits = textOf(string);
    for (int i = 0; i < 2 && digits.count > 0 && digits.bytes[digits.count - 1] == '='; i++) {
        digits.count--;
    }
    Writer out(Kind::String, digits.count);
    int bits = 0;
    int held = 0;
    for (int64_t i = 0; i < digits.count; i++) {
        const auto digit = indexIn(kBase64Digits, digits.bytes[i]);
        if (digit < 0) {
            return known.none;
        }
        held = (held << 6 | digit) & 0xffff;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            const auto byte = static_cast<char>(held >> bits);
            out.add({&byte, 1});
        }
    }
    const auto binary = binaryOf(textOf(out.value()));
    // Bits left over at its end are to be zero.
    return sameText(textOf(kex_binary_base64(binary)), textOf(string)) ? justOf(binary)
                                                                       : known.none;
}

// intrinsic binary.render/1
extern "C" auto kex_binary_render(Value binary) -> Value {
    char shown[48];
    snprintf(
        shown, sizeof shown, "#Binary<%lld bytes>",
        static_cast<long long>(contentOf(binary).count));
    return stringOf(text(shown));
}

// ── Digests and chance ──────────────────────────────────────────────────────

static auto turned(uint32_t word, int by) -> uint32_t {
    return word >> by | word << (32 - by);
}

// SHA-256, whose tables are the first 32 bits after the point of the square and
// the cube roots of the first primes.
class Sha256 {
public:
    Sha256() {
        int found = 0;
        for (int n = 2; found < 64; n++) {
            bool isPrime = true;
            for (int by = 2; by * by <= n; by++) {
                isPrime = isPrime && n % by != 0;
            }
            if (isPrime) {
                if (found < 8) {
                    m_sums[found] = firstBits(sqrt(n));
                }
                m_rounds[found++] = firstBits(cbrt(n));
            }
        }
    }

    auto hex(Text bytes) -> Value {
        int64_t at = 0;
        for (; bytes.count - at >= 64; at += 64) {
            addBlock(reinterpret_cast<const unsigned char*>(bytes.bytes) + at);
        }
        // The rest, a one, and how many bits there were in the last eight bytes.
        unsigned char end[128] = {};
        const auto left = bytes.count - at;
        memcpy(end, bytes.bytes + at, static_cast<size_t>(left));
        end[left] = 0x80;
        const int64_t size = left < 56 ? 64 : 128;
        for (int i = 0; i < 8; i++) {
            end[size - 1 - i] = static_cast<unsigned char>(bytes.count * 8 >> (i * 8));
        }
        for (int64_t i = 0; i < size; i += 64) {
            addBlock(end + i);
        }
        char written[65];
        for (int i = 0; i < 8; i++) {
            snprintf(written + i * 8, 9, "%08x", m_sums[i]);
        }
        return stringOf({written, 64});
    }

private:
    static auto firstBits(double root) -> uint32_t {
        return static_cast<uint32_t>((root - floor(root)) * 0x1p32);
    }

    auto addBlock(const unsigned char* block) -> void {
        uint32_t words[64];
        for (int i = 0; i < 16; i++) {
            const auto* at = block + i * 4;
            words[i] = uint32_t{at[0]} << 24 | uint32_t{at[1]} << 16 | uint32_t{at[2]} << 8 | at[3];
        }
        for (int i = 16; i < 64; i++) {
            const auto a = words[i - 15];
            const auto b = words[i - 2];
            words[i] = words[i - 16] + (turned(a, 7) ^ turned(a, 18) ^ a >> 3) + words[i - 7] +
                       (turned(b, 17) ^ turned(b, 19) ^ b >> 10);
        }
        uint32_t s[8];
        memcpy(s, m_sums, sizeof s);
        for (int i = 0; i < 64; i++) {
            const auto one = s[7] + (turned(s[4], 6) ^ turned(s[4], 11) ^ turned(s[4], 25)) +
                             ((s[4] & s[5]) ^ (~s[4] & s[6])) + m_rounds[i] + words[i];
            const auto two = (turned(s[0], 2) ^ turned(s[0], 13) ^ turned(s[0], 22)) +
                             ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            memmove(s + 1, s, 7 * sizeof *s);
            s[4] += one;
            s[0] = one + two;
        }
        for (int i = 0; i < 8; i++) {
            m_sums[i] += s[i];
        }
    }

    uint32_t m_sums[8];
    uint32_t m_rounds[64];
};

// intrinsic digest.sha256/1
extern "C" auto kex_digest_sha256(Value value) -> Value {
    return Sha256().hex(isKind(value, Kind::String) ? textOf(value) : contentOf(value));
}

// Up to 256 bytes, the most the system gives at once.
static auto fillRandom(void* bytes, int64_t count) -> void {
    if (getentropy(bytes, static_cast<size_t>(count)) != 0) {
        fail("the system has no random bytes");
    }
}

// intrinsic random.secureBytes/1
extern "C" auto kex_random_secureBytes(Value count) -> Value {
    Writer out(Kind::String, 256);
    char bytes[256];
    for (auto left = numberOf(count); left > 0; left -= 256) {
        const int64_t now = left < 256 ? left : 256;
        fillRandom(bytes, now);
        out.add({bytes, now});
    }
    return binaryOf(textOf(out.value()));
}

// intrinsic retry.randomUnit/0
extern "C" auto kex_retry_randomUnit() -> Value {
    uint64_t bits = 0;
    fillRandom(&bits, sizeof bits);
    return kex_float(static_cast<double>(bits >> 11) / 0x1p53);
}

// intrinsic kex.hash/1
// FNV-1a of what the value looks like, so that equal ones are the same.
extern "C" auto kex_kex_hash(Value value) -> Value {
    const auto shown = textOf(kex_io_inspect_plain(value));
    uint32_t hash = 0x811c9dc5;
    for (int64_t i = 0; i < shown.count; i++) {
        hash = (hash ^ static_cast<unsigned char>(shown.bytes[i])) * 0x01000193;
    }
    return small(hash);
}

// ── Time ────────────────────────────────────────────────────────────────────

static auto nanosecondsOf(clockid_t clock) -> Value {
    timespec now{};
    clock_gettime(clock, &now);
    return add(
        multiply(small(now.tv_sec), small(1000000000), text("")), small(now.tv_nsec), text(""));
}

// intrinsic time.nowNanos/0
extern "C" auto kex_time_nowNanos() -> Value {
    return nanosecondsOf(CLOCK_REALTIME);
}

// intrinsic time.monotonicNanos/0
extern "C" auto kex_time_monotonicNanos() -> Value {
    return nanosecondsOf(CLOCK_MONOTONIC);
}

// intrinsic time.localOffset/1
// Seconds east of UTC at that second; UTC before 1902, as on BEAM.
extern "C" auto kex_time_localOffset(Value seconds) -> Value {
    if (!isSmall(seconds) || numberOf(seconds) < -2145916800) {
        return small(0);
    }
    const time_t instant = numberOf(seconds);
    tm local{};
    return small(localtime_r(&instant, &local) ? local.tm_gmtoff : 0);
}

// ── Regular expressions ─────────────────────────────────────────────────────
//
// By PCRE2, which the interpreter uses too and Erlang's `re` is built on.

// Each character that is not a letter, a digit or `_` with `\` before it: a
// `\Q...\E` around `text` would end at an `\E` in it.
static auto addEscaped(Writer& out, Text text) -> void {
    for (int64_t i = 0; i < text.count; i++) {
        const auto c = text.bytes[i];
        const bool plain = (c & 0x80) != 0 || c == '_' || (c >= '0' && c <= '9') ||
                           (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!plain) {
            out.add({"\\", 1});
        }
        out.add({text.bytes + i, 1});
    }
}

// intrinsic regex.quote/1
extern "C" auto kex_regex_quote(Value string) -> Value {
    const auto text = textOf(string);
    Writer out(Kind::String, text.count * 2);
    addEscaped(out, text);
    return out.value();
}

#ifdef KEX_USES_PCRE2

static auto isRegex(Value value) -> bool {
    static constexpr auto tag = text("Regex.Regex");
    return isKind(value, Kind::Tagged, 2) && isKind(partsOf(value)[0], Kind::Atom) &&
           sameText(textOf(partsOf(value)[0]), tag);
}

static auto regexOf(Value source) -> Value {
    return taggedOf(atomNamed("Regex.Regex"), source);
}

// A pattern and what PCRE2 made of it, kept for the next use: a program has few.
struct Pattern {
    Value source;
    pcre2_code* code;
    Pattern* next;
};
static Pattern* patterns = nullptr;

// Why a pattern is none, and at which byte of it.
struct Mistake {
    Value message;
    int64_t at;
};

static auto compiled(Value source, Mistake& mistake) -> pcre2_code* {
    const auto written = textOf(source);
    for (const auto* each = patterns; each; each = each->next) {
        if (sameText(textOf(each->source), written)) {
            return each->code;
        }
    }
    int error = 0;
    PCRE2_SIZE at = 0;
    auto* code = pcre2_compile(
        reinterpret_cast<PCRE2_SPTR>(written.bytes), static_cast<size_t>(written.count),
        PCRE2_UTF | PCRE2_UCP, &error, &at, nullptr);
    if (!code) {
        char message[256] = "";
        pcre2_get_error_message(error, reinterpret_cast<PCRE2_UCHAR*>(message), sizeof message);
        mistake = {stringOf(text(message)), static_cast<int64_t>(at)};
        return nullptr;
    }
    auto* kept = static_cast<Pattern*>(malloc(sizeof(Pattern)));
    if (!kept) {
        outOfMemory();
    }
    *kept = {source, code, patterns};
    patterns = kept;
    return code;
}

// Goes through what a reader sees as one character each.
template <typename Visit>
static auto eachGrapheme(Text string, const Visit& visit) -> void {
    Mistake mistake{};
    auto* code = compiled(stringOf(text("\\X")), mistake);
    auto* data = pcre2_match_data_create_from_pattern(code, nullptr);
    if (!data) {
        outOfMemory();
    }
    while (string.count > 0 &&
           pcre2_match(
               code, reinterpret_cast<PCRE2_SPTR>(string.bytes), static_cast<size_t>(string.count),
               0, PCRE2_ANCHORED | PCRE2_NO_UTF_CHECK, data, nullptr) > 0) {
        const auto count = static_cast<int64_t>(pcre2_get_ovector_pointer(data)[1]);
        visit(Text{string.bytes, count});
        string = after(string, count);
    }
    pcre2_match_data_free(data);
}

// intrinsic string.graphemes/1
extern "C" auto kex_string_graphemes(Value string) -> Value {
    ListWriter graphemes;
    eachGrapheme(textOf(string), [&](Text each) { graphemes.add(stringOf(each)); });
    return graphemes.before(known.nil);
}

// intrinsic string.graphemeCount/1
extern "C" auto kex_string_graphemeCount(Value string) -> Value {
    int64_t count = 0;
    eachGrapheme(textOf(string), [&](Text) { count++; });
    return small(count);
}

// The matches of a Regex in `subject`, from left to right.
class Matches {
public:
    Matches(Value regex, Text subject) : m_subject(subject) {
        Mistake mistake{};
        m_code = compiled(partsOf(regex)[1], mistake);
        m_data = m_code ? pcre2_match_data_create_from_pattern(m_code, nullptr) : nullptr;
    }
    Matches(const Matches&) = delete;
    auto operator=(const Matches&) -> Matches& = delete;
    ~Matches() {
        pcre2_match_data_free(m_data);
    }

    // Goes to the next one, if there is one. After an empty one, a character on.
    auto next() -> bool {
        if (!m_data || m_next > m_subject.count) {
            return false;
        }
        m_groups = pcre2_match(
            m_code, reinterpret_cast<PCRE2_SPTR>(m_subject.bytes),
            static_cast<size_t>(m_subject.count), static_cast<size_t>(m_next), 0, m_data, nullptr);
        if (m_groups == PCRE2_ERROR_NOMATCH) {
            return false;
        }
        if (m_groups < 0) {
            // Not "no match": a check that rejects what it finds would let it pass.
            fail("regex match gave up: the pattern backtracks too much on this input");
        }
        m_next = end();
        if (isEmpty()) {
            m_next += m_next < m_subject.count ? bytesOf(after(m_subject, m_next), 1) : 1;
        }
        return true;
    }

    auto start() const -> int64_t {
        return static_cast<int64_t>(offsets()[0]);
    }
    auto end() const -> int64_t {
        return static_cast<int64_t>(offsets()[1]);
    }
    auto isEmpty() const -> bool {
        return start() == end();
    }
    // Those it has, the whole match included, though some may be unset.
    auto groups() const -> int {
        return m_groups;
    }
    auto isSet(int group) const -> bool {
        return group < m_groups && offsets()[2 * group] != PCRE2_UNSET;
    }
    auto group(int group) const -> Text {
        const auto* at = offsets() + 2 * group;
        return {m_subject.bytes + at[0], static_cast<int64_t>(at[1] - at[0])};
    }

    // It as a `Match`: a group that took no part is not in its captures.
    auto value() -> Value {
        auto captures = known.emptyMap;
        for (int i = 0; i < m_groups; i++) {
            if (isSet(i)) {
                captures = kex_map_put(captures, small(i), stringOf(group(i)));
            }
        }
        uint32_t names = 0;
        uint32_t size = 0;
        PCRE2_SPTR table = nullptr;
        pcre2_pattern_info(m_code, PCRE2_INFO_NAMECOUNT, &names);
        pcre2_pattern_info(m_code, PCRE2_INFO_NAMEENTRYSIZE, &size);
        pcre2_pattern_info(m_code, PCRE2_INFO_NAMETABLE, &table);
        for (uint32_t i = 0; i < names; i++) {
            // The group's number in two bytes, then its name.
            const auto* entry = table + i * size;
            const int number = entry[0] * 256 + entry[1];
            if (isSet(number)) {
                captures = kex_map_put(
                    captures, atomNamed(reinterpret_cast<const char*>(entry + 2)),
                    stringOf(group(number)));
            }
        }
        m_characters += charactersIn({m_subject.bytes + m_counted, start() - m_counted});
        m_counted = start();
        return taggedOf(atomNamed("Regex.Match"), captures, small(m_characters));
    }

private:
    auto offsets() const -> const PCRE2_SIZE* {
        return pcre2_get_ovector_pointer(m_data);
    }

    Text m_subject;
    pcre2_code* m_code;
    pcre2_match_data* m_data;
    int m_groups = 0;
    int64_t m_next = 0;
    // So many characters in the bytes before `m_counted`.
    int64_t m_characters = 0;
    int64_t m_counted = 0;
};

// intrinsic regex.compile/1
extern "C" auto kex_regex_compile(Value source) -> Value {
    Mistake mistake{};
    if (compiled(source, mistake)) {
        return taggedOf(known.ok, regexOf(source));
    }
    const auto error = kex_tagged(4);
    const auto parts = partsOf(error);
    parts[0] = atomNamed("Regex.RegexError");
    parts[1] = source;
    parts[2] = small(charactersIn({textOf(source).bytes, mistake.at}));
    parts[3] = mistake.message;
    return taggedOf(known.error, error);
}

// intrinsic regex.tag/2
// What is written between the values is the pattern's, and they only text.
extern "C" auto kex_regex_tag(Value written, Value values) -> Value {
    Writer out(Kind::String, 64);
    for (; isKind(written, Kind::Cell); written = partsOf(written)[1]) {
        out.add(textOf(partsOf(written)[0]));
        if (isKind(values, Kind::Cell)) {
            addEscaped(out, textOf(kex_prelude_showValue(partsOf(values)[0])));
            values = partsOf(values)[1];
        }
    }
    const auto source = out.value();
    Mistake mistake{};
    if (!compiled(source, mistake)) {
        failWith(text("invalid regex `"), textOf(source), text("`: "), textOf(mistake.message));
    }
    return regexOf(source);
}

// intrinsic regex.validate/1
// None, or the byte where it is wrong and why.
extern "C" auto kex_regex_validate(Value source) -> Value {
    Mistake mistake{};
    if (compiled(source, mistake)) {
        return known.none;
    }
    const auto found = kex_tuple(2);
    partsOf(found)[0] = small(mistake.at);
    partsOf(found)[1] = mistake.message;
    return justOf(found);
}

// intrinsic regex.matches/2
extern "C" auto kex_regex_matches(Value subject, Value regex) -> Value {
    Matches matches(regex, textOf(subject));
    return matches.next() ? justOf(matches.value()) : known.none;
}

// intrinsic regex.matches?/2
extern "C" auto kex_regex_matches_(Value subject, Value regex) -> Value {
    return Matches(regex, textOf(subject)).next() ? known.yes : known.no;
}

// intrinsic regex.scan/2
extern "C" auto kex_regex_scan(Value subject, Value regex) -> Value {
    Matches matches(regex, textOf(subject));
    ListWriter found;
    while (matches.next()) {
        found.add(matches.value());
    }
    return found.before(known.nil);
}

// intrinsic regex.replace/4
// At most `limit` of them if that is above zero, by a text or what a block gives.
extern "C" auto kex_regex_replace_4(Value subject, Value regex, Value by, Value limit) -> Value {
    const auto string = textOf(subject);
    const auto asked = howMany(limit);
    Matches matches(regex, string);
    Writer out(Kind::String, string.count);
    int64_t copied = 0;
    for (int64_t count = 0; (asked <= 0 || count < asked) && matches.next(); count++) {
        out.add({string.bytes + copied, matches.start() - copied});
        const bool isText = isKind(by, Kind::String);
        out.add(textOf(isText ? by : kex_prelude_showValue(kex_apply1(by, matches.value()))));
        copied = matches.end();
    }
    out.add(after(string, copied));
    return out.value();
}

// intrinsic regex.replace/3
extern "C" auto kex_regex_replace_3(Value subject, Value regex, Value by) -> Value {
    return kex_regex_replace_4(subject, regex, by, small(0));
}

// The fields between the matches, with the groups of each match after the field
// before it; at most `most` if that is above zero.
static auto splitBy(Value regex, Text subject, int64_t most, bool trim) -> Value {
    Matches matches(regex, subject);
    ListWriter fields;
    int64_t count = 0;
    const auto keep = [&](Text field) {
        if (!trim || field.count > 0) {
            fields.add(stringOf(field));
            count++;
        }
    };
    int64_t from = 0;
    while (matches.next() && (most <= 0 || count < most - 1)) {
        // An empty match next to the last one, or at the end, separates nothing.
        if (matches.isEmpty() && (matches.start() == from || matches.start() == subject.count)) {
            continue;
        }
        keep({subject.bytes + from, matches.start() - from});
        for (int i = 1; i < matches.groups(); i++) {
            if (matches.isSet(i)) {
                keep(matches.group(i));
            }
        }
        from = matches.end();
    }
    keep(after(subject, from));
    return fields.before(known.nil);
}

// intrinsic regex.split/3
extern "C" auto kex_regex_split(Value subject, Value separator, Value limit) -> Value {
    return kex_string_split_4(subject, separator, limit, known.no);
}

#endif

// ── Mocks ───────────────────────────────────────────────────────────────────
//
// What `Mock.*` puts in place of the files, the environment and the console,
// for tests. All of it is in maps of Kex's, so a test's are undone by putting
// back the ones from before it.

struct Mocks {
    Value files;     // what is in each, by its path
    Value places;    // how far an open one is read
    Value folders;   // by their paths
    Value onRead;    // the block asked before `files`, or none
    Value variables; // `Just` what each is, or none where it is not set
};
static Mocks mocks;

static struct {
    bool isMocked;
    Value output;
    Value input; // the lines left
} console;

static bool mocksAllowed = false;

// The emitted code of a spec calls it, or of a program with `--allow-mocks`.
extern "C" auto kex_allow_mocks() -> void {
    mocksAllowed = true;
}

static auto needMocks(Text what) -> void {
    if (!mocksAllowed) {
        failWith(
            what, text(
                      " is test-only — Mock.* runs in spec files (*.spec.kex), the REPL, or with "
                      "--allow-mocks"));
    }
}

// intrinsic test.require_mocks_allowed/1
extern "C" auto kex_test_require_mocks_allowed(Value what) -> Value {
    needMocks(textOf(what));
    return known.voidValue;
}

// What the mocked file at `path` holds, or none where there is none.
static auto mockedAt(Value path) -> Value {
    if (mocks.onRead == known.none) {
        return kex_map_getWithDefault(mocks.files, path, known.none);
    }
    const auto found = kex_apply1(mocks.onRead, path);
    return isKind(found, Kind::Tagged, 2) && partsOf(found)[0] == known.just
               ? kex_kex_show(partsOf(found)[1])
               : found;
}

static auto isMockedFolder(Value path) -> bool {
    return kex_map_has_(mocks.folders, path) == known.yes;
}

// The names of those of `mocked` that are in the mocked folder at `path`.
static auto mockedIn(Value path, Value mocked) -> Value {
    const auto folder = joined(textOf(path), text("/"), text(""), text(""));
    const auto start = textOf(folder);
    ListWriter names;
    eachEntry(mocked, [&](const Entry& entry) {
        const auto each = textOf(entry.key);
        if (each.count > start.count && sameText({each.bytes, start.count}, start) &&
            offsetOf(after(each, start.count), text("/")) < 0) {
            names.add(stringOf(after(each, start.count)));
        }
    });
    return names.before(known.nil);
}

static auto mockFile(Value path, Value content) -> void {
    mocks.files = kex_map_put(mocks.files, path, kex_kex_show(content));
    mocks.places = kex_map_put(mocks.places, path, small(0));
}

// intrinsic fs.file/2
extern "C" auto kex_fs_file(Value path, Value content) -> Value {
    needMocks(text("Mock.FS.File"));
    mockFile(path, content);
    return known.voidValue;
}

// intrinsic fs.files/1
extern "C" auto kex_fs_files(Value entries) -> Value {
    needMocks(text("Mock.FS.files"));
    eachEntry(entries, [](const Entry& entry) { mockFile(entry.key, entry.value); });
    return known.voidValue;
}

// intrinsic fs.directory/1
extern "C" auto kex_fs_directory(Value path) -> Value {
    needMocks(text("Mock.FS.Directory"));
    mocks.folders = kex_map_put(mocks.folders, path, known.yes);
    return known.voidValue;
}

// intrinsic fs.onRead/1
extern "C" auto kex_fs_onRead(Value block) -> Value {
    needMocks(text("Mock.FS.onRead"));
    mocks.onRead = block;
    return known.voidValue;
}

// intrinsic fs.clear/0
extern "C" auto kex_fs_clear() -> Value {
    needMocks(text("Mock.FS.clear"));
    mocks.files = known.emptyMap;
    mocks.places = known.emptyMap;
    mocks.folders = known.emptyMap;
    mocks.onRead = known.none;
    return known.voidValue;
}

// intrinsic env.mockSet/2
extern "C" auto kex_env_mockSet(Value name, Value value) -> Value {
    needMocks(text("Mock.ENV.set"));
    mocks.variables = kex_map_put(mocks.variables, name, justOf(value));
    return known.voidValue;
}

// intrinsic env.mockVars/1
extern "C" auto kex_env_mockVars(Value entries) -> Value {
    eachEntry(entries, [](const Entry& entry) { kex_env_mockSet(entry.key, entry.value); });
    return known.voidValue;
}

// intrinsic env.mockUnset/1
extern "C" auto kex_env_mockUnset(Value name) -> Value {
    needMocks(text("Mock.ENV.unset"));
    mocks.variables = kex_map_put(mocks.variables, name, known.none);
    return known.voidValue;
}

// intrinsic env.mockClear/0
extern "C" auto kex_env_mockClear() -> Value {
    needMocks(text("Mock.ENV.clear"));
    mocks.variables = known.emptyMap;
    return known.voidValue;
}

static auto say(Text bytes, FILE* file) -> void {
    if (console.isMocked) {
        console.output = joined(textOf(console.output), bytes, text(""), text(""));
        return;
    }
    if (file == stderr) {
        fflush(stdout);
    }
    write(bytes, file);
}

// intrinsic io.ioMockClear/0
extern "C" auto kex_io_ioMockClear() -> Value {
    needMocks(text("Mock.IO.clear"));
    console.output = stringOf(text(""));
    console.input = known.nil;
    return known.voidValue;
}

// intrinsic io.ioMockStart/0
extern "C" auto kex_io_ioMockStart() -> Value {
    needMocks(text("Mock.IO.start"));
    console.isMocked = true;
    return kex_io_ioMockClear();
}

// intrinsic io.ioMockStop/0
extern "C" auto kex_io_ioMockStop() -> Value {
    needMocks(text("Mock.IO.stop"));
    console.isMocked = false;
    return known.voidValue;
}

// intrinsic io.ioMockOutput/0
extern "C" auto kex_io_ioMockOutput() -> Value {
    needMocks(text("Mock.IO.output"));
    return console.isMocked ? console.output : stringOf(text(""));
}

// intrinsic io.ioMockInput/1
extern "C" auto kex_io_ioMockInput(Value lines) -> Value {
    needMocks(text("Mock.IO.input"));
    if (console.isMocked) {
        console.input =
            kex_lists_append(console.input, isList(lines) ? lines : kex_cons(lines, known.nil));
    }
    return known.voidValue;
}

// The next of the lines the console was given, or none.
static auto mockedLine() -> Value {
    if (!isKind(console.input, Kind::Cell)) {
        return known.none;
    }
    const auto line = partsOf(console.input)[0];
    console.input = partsOf(console.input)[1];
    return kex_kex_show(line);
}

// ── Files ───────────────────────────────────────────────────────────────────

// Why the system refused something, as a FileErrorReason.
static auto reasonOf(int code) -> Value {
    const char* other = "eio";
    switch (code) {
        case ENOENT: return atomNamed("FS.NotFound");
        case EACCES:
        case EPERM: return atomNamed("FS.PermissionDenied");
        case EISDIR: return atomNamed("FS.IsDirectory");
        case EEXIST: return atomNamed("FS.Exists");
        case ENOTEMPTY: return atomNamed("FS.NotEmpty");
        case EINVAL: other = "einval"; break;
        case ENOTDIR: other = "enotdir"; break;
        case ENAMETOOLONG: other = "enametoolong"; break;
        case ENOSPC: other = "enospc"; break;
        case EROFS: other = "erofs"; break;
        case EBUSY: other = "ebusy"; break;
        case ELOOP: other = "eloop"; break;
        case EMFILE: other = "emfile"; break;
        case ENXIO: other = "enxio"; break;
        case EXDEV: other = "exdev"; break;
        case ETXTBSY: other = "etxtbsy"; break;
        default: break;
    }
    return taggedOf(atomNamed("FS.Other"), stringOf(text(other)));
}

// `Ok(())`, or `Error` with why not.
static auto done(bool worked) -> Value {
    return worked ? taggedOf(known.ok, known.voidValue) : taggedOf(known.error, reasonOf(errno));
}

// A path as the system takes it, ended by a zero, for as long as this is there.
class PathOf {
public:
    explicit PathOf(Value path) {
        const auto name = textOf(path);
        if (memchr(name.bytes, 0, static_cast<size_t>(name.count))) {
            errno = EINVAL;
            return;
        }
        m_text = strndup(name.bytes, static_cast<size_t>(name.count));
    }
    PathOf(const PathOf&) = delete;
    auto operator=(const PathOf&) -> PathOf& = delete;
    ~PathOf() {
        free(m_text);
    }
    // False with `errno` when no path can be so named.
    explicit operator bool() const {
        return m_text != nullptr;
    }
    auto text() const -> const char* {
        return m_text;
    }

private:
    char* m_text = nullptr;
};

// A file open for as long as this is there.
class File {
public:
    File(Value path, int flags) {
        const PathOf name(path);
        m_file = name ? open(name.text(), flags | O_CLOEXEC, 0666) : -1;
    }
    File(const File&) = delete;
    auto operator=(const File&) -> File& = delete;
    ~File() {
        if (m_file >= 0) {
            close(m_file);
        }
    }
    explicit operator bool() const {
        return m_file >= 0;
    }

    // Its bytes to the end, added to `out`. False with `errno` when that failed.
    auto readAll(Writer& out) const -> bool {
        char part[65536];
        for (;;) {
            const auto count = read(m_file, part, sizeof part);
            if (count == 0) {
                return true;
            }
            if (count > 0) {
                out.add({part, count});
            } else if (errno != EINTR) {
                return false;
            }
        }
    }

    auto writeAll(Text bytes) const -> bool {
        while (bytes.count > 0) {
            const auto count = ::write(m_file, bytes.bytes, static_cast<size_t>(bytes.count));
            if (count >= 0) {
                bytes = {bytes.bytes + count, bytes.count - count};
            } else if (errno != EINTR) {
                return false;
            }
        }
        return true;
    }

private:
    int m_file;
};

// The bytes of the file at `path` as a String, or none with `errno`.
static auto bytesIn(Value path) -> Value {
    if (const auto mocked = mockedAt(path); mocked != known.none) {
        return mocked;
    }
    Writer bytes(Kind::String, 4096);
    const File file(path, O_RDONLY);
    return file && file.readAll(bytes) ? bytes.value() : known.none;
}

static auto readFailed(Value path) -> Value {
    return taggedOf(known.error, taggedOf(atomNamed("FS.ReadFailed"), path, reasonOf(errno)));
}

// intrinsic file.read/1
extern "C" auto kex_file_read(Value path) -> Value {
    const auto bytes = bytesIn(path);
    if (bytes == known.none) {
        return readFailed(path);
    }
    const auto wrong = notUtf8(textOf(bytes));
    return wrong < 0
               ? taggedOf(known.ok, bytes)
               : taggedOf(known.error, taggedOf(atomNamed("FS.InvalidUtf8"), path, small(wrong)));
}

// intrinsic digest.fileSha256/1
extern "C" auto kex_digest_fileSha256(Value path) -> Value {
    const auto bytes = bytesIn(path);
    return bytes == known.none ? known.none : justOf(Sha256().hex(textOf(bytes)));
}

// intrinsic file.readBytes/1
extern "C" auto kex_file_readBytes(Value path) -> Value {
    const auto bytes = bytesIn(path);
    return bytes == known.none ? readFailed(path) : taggedOf(known.ok, binaryOf(textOf(bytes)));
}

static auto writeTo(Value path, Text bytes) -> Value {
    if (mockedAt(path) != known.none) {
        mocks.files = kex_map_put(mocks.files, path, stringOf(bytes));
        return done(true);
    }
    const File file(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (file && file.writeAll(bytes)) {
        return done(true);
    }
    return taggedOf(known.error, taggedOf(atomNamed("FS.WriteFailed"), path, reasonOf(errno)));
}

// intrinsic file.write/2
extern "C" auto kex_file_write(Value path, Value content) -> Value {
    return writeTo(path, textOf(kex_kex_show(content)));
}

// intrinsic file.writeBytes/2
extern "C" auto kex_file_writeBytes(Value path, Value content) -> Value {
    return writeTo(path, contentOf(content));
}

// intrinsic file.append/2
extern "C" auto kex_file_append(Value path, Value content) -> Value {
    if (const auto mocked = mockedAt(path); mocked != known.none) {
        return writeTo(
            path,
            textOf(joined(textOf(mocked), textOf(kex_kex_show(content)), text(""), text(""))));
    }
    const File file(path, O_WRONLY | O_CREAT | O_APPEND);
    return done(file && file.writeAll(textOf(kex_kex_show(content))));
}

// What the system knows of a path; `isThere` is false with `errno`.
struct PathInfo {
    bool isThere = false;
    struct stat info{};

    explicit PathInfo(Value path, bool follow = true) {
        const PathOf name(path);
        isThere = name && (follow ? stat(name.text(), &info) : lstat(name.text(), &info)) == 0;
    }
    auto isDirectory() const -> bool {
        return isThere && S_ISDIR(info.st_mode);
    }
    auto isFile() const -> bool {
        return isThere && S_ISREG(info.st_mode);
    }
};

// intrinsic file.exists?/1
extern "C" auto kex_file_exists_(Value path) -> Value {
    return truth(mockedAt(path) != known.none || PathInfo(path).isFile());
}

// intrinsic file.file?/1
extern "C" auto kex_file_file_(Value path) -> Value {
    return kex_file_exists_(path);
}

// intrinsic file.directory?/1
extern "C" auto kex_file_directory_(Value path) -> Value {
    return truth(isMockedFolder(path) || PathInfo(path).isDirectory());
}

// intrinsic file.size/1
extern "C" auto kex_file_size(Value path) -> Value {
    if (const auto mocked = mockedAt(path); mocked != known.none) {
        return taggedOf(known.ok, small(textOf(mocked).count));
    }
    const PathInfo entry(path);
    if (entry.isDirectory()) {
        errno = EISDIR;
    }
    return entry.isThere && !entry.isDirectory() ? taggedOf(known.ok, small(entry.info.st_size))
                                                 : done(false);
}

// intrinsic file.delete/1
extern "C" auto kex_file_delete(Value path) -> Value {
    if (mockedAt(path) != known.none) {
        mocks.files = kex_map_delete(mocks.files, path);
        return done(true);
    }
    if (PathInfo(path, false).isDirectory()) {
        errno = EISDIR;
        return done(false);
    }
    const PathOf name(path);
    return done(name && unlink(name.text()) == 0);
}

// intrinsic file.copy/2
extern "C" auto kex_file_copy(Value from, Value to) -> Value {
    if (const auto mocked = mockedAt(from); mocked != known.none) {
        mockFile(to, mocked);
        return done(true);
    }
    const auto bytes = bytesIn(from);
    if (bytes == known.none) {
        return done(false);
    }
    const File file(to, O_WRONLY | O_CREAT | O_TRUNC);
    return done(file && file.writeAll(textOf(bytes)));
}

// intrinsic file.rename/2
extern "C" auto kex_file_rename(Value from, Value to) -> Value {
    if (const auto mocked = mockedAt(from); mocked != known.none) {
        mockFile(to, mocked);
        return kex_file_delete(from);
    }
    const PathOf source(from);
    const PathOf target(to);
    return done(source && target && rename(source.text(), target.text()) == 0);
}

// intrinsic file.changeMode/2
extern "C" auto kex_file_changeMode(Value path, Value mode) -> Value {
    const PathOf name(path);
    if (!isSmall(mode) || numberOf(mode) < 0 || numberOf(mode) > 07777) {
        errno = EINVAL;
        return done(false);
    }
    if (mockedAt(path) != known.none) {
        return done(true);
    }
    return done(name && chmod(name.text(), static_cast<mode_t>(numberOf(mode))) == 0);
}

// intrinsic file.symlink?/1
extern "C" auto kex_file_symlink_(Value path) -> Value {
    const PathInfo entry(path, false);
    return truth(entry.isThere && S_ISLNK(entry.info.st_mode));
}

// intrinsic file.info/1
// `Ok((kind, size, when it changed))`.
extern "C" auto kex_file_info(Value path) -> Value {
    const PathInfo entry(path, false);
    if (!entry.isThere) {
        return done(false);
    }
    const auto mode = entry.info.st_mode;
    const auto found = kex_tuple(3);
    partsOf(found)[0] = atomNamed(
        S_ISREG(mode)   ? "file"
        : S_ISDIR(mode) ? "directory"
        : S_ISLNK(mode) ? "symlink"
                        : "other");
    partsOf(found)[1] = small(entry.info.st_size);
    partsOf(found)[2] = small(entry.info.st_mtime);
    return taggedOf(known.ok, found);
}

// intrinsic file.canonical/1
extern "C" auto kex_file_canonical(Value path) -> Value {
    const PathOf name(path);
    auto* whole = name ? realpath(name.text(), nullptr) : nullptr;
    if (!whole) {
        return readFailed(path);
    }
    const auto string = stringOf(text(whole));
    free(whole);
    return taggedOf(known.ok, string);
}

// ── Folders ─────────────────────────────────────────────────────────────────

// intrinsic directory.exists?/1
extern "C" auto kex_directory_exists_(Value path) -> Value {
    return kex_file_directory_(path);
}

// intrinsic directory.directory?/1
extern "C" auto kex_directory_directory_(Value path) -> Value {
    return kex_file_directory_(path);
}

// intrinsic directory.file?/1
extern "C" auto kex_directory_file_(Value path) -> Value {
    return kex_file_file_(path);
}

// intrinsic directory.create/1
// With those it is in, and well if it is there already.
extern "C" auto kex_directory_create(Value path) -> Value {
    if (isMockedFolder(path)) {
        return done(true);
    }
    const PathOf name(path);
    if (!name) {
        return done(false);
    }
    auto* part = strdup(name.text());
    if (!part) {
        outOfMemory();
    }
    bool worked = true;
    const auto count = text(part).count;
    for (int64_t i = 1; worked && i <= count; i++) {
        if (part[i] != '/' && part[i] != 0) {
            continue;
        }
        const auto end = part[i];
        part[i] = 0;
        struct stat about;
        worked = mkdir(part, 0777) == 0 || errno == EEXIST;
        if (worked && stat(part, &about) == 0 && !S_ISDIR(about.st_mode)) {
            errno = end == 0 ? EEXIST : ENOTDIR;
            worked = false;
        }
        part[i] = end;
    }
    const auto why = errno;
    free(part);
    errno = why;
    return done(worked);
}

// intrinsic directory.createPrivate/1
extern "C" auto kex_directory_createPrivate(Value path) -> Value {
    const PathOf name(path);
    return done(name && mkdir(name.text(), S_IRWXU) == 0);
}

// intrinsic directory.delete/1
extern "C" auto kex_directory_delete(Value path) -> Value {
    if (isMockedFolder(path)) {
        mocks.folders = kex_map_delete(mocks.folders, path);
        return done(true);
    }
    const PathOf name(path);
    const bool worked = name && rmdir(name.text()) == 0;
    if (!worked && errno == EEXIST) {
        errno = ENOTEMPTY;
    }
    return done(worked);
}

// intrinsic directory.deleteAll/1
// Never what a link in it points at.
extern "C" auto kex_directory_deleteAll(Value path) -> Value {
    const PathInfo entry(path, false);
    if (!entry.isDirectory()) {
        errno = entry.isThere ? ENOTDIR : errno;
        return done(false);
    }
    const PathOf name(path);
    const auto deleteOne = [](const char* each, const struct stat*, int, struct FTW*) {
        return remove(each);
    };
    return done(nftw(name.text(), deleteOne, 16, FTW_DEPTH | FTW_PHYS) == 0);
}

// The names in the folder that `keeps` says yes for, by its path for each.
static auto entriesIn(Value path, Value (*keeps)(Value)) -> Value {
    const PathOf name(path);
    dirent** found = nullptr;
    const auto count = name ? scandir(name.text(), &found, nullptr, nullptr) : -1;
    if (count < 0) {
        return done(false);
    }
    ListWriter names;
    for (int i = 0; i < count; i++) {
        const auto each = text(found[i]->d_name);
        if (!sameText(each, text(".")) && !sameText(each, text("..")) &&
            (!keeps || keeps(joined(textOf(path), text("/"), each, text(""))) == known.yes)) {
            names.add(stringOf(each));
        }
        free(found[i]);
    }
    free(found);
    return taggedOf(known.ok, kex_list_sort_1(names.before(known.nil)));
}

// intrinsic directory.list/1
extern "C" auto kex_directory_list(Value path) -> Value {
    if (isMockedFolder(path)) {
        return taggedOf(
            known.ok, kex_lists_append(mockedIn(path, mocks.files), mockedIn(path, mocks.folders)));
    }
    return entriesIn(path, nullptr);
}

// intrinsic directory.files/1
extern "C" auto kex_directory_files(Value path) -> Value {
    if (isMockedFolder(path)) {
        return taggedOf(known.ok, mockedIn(path, mocks.files));
    }
    return entriesIn(path, &kex_file_file_);
}

// intrinsic directory.directories/1
extern "C" auto kex_directory_directories(Value path) -> Value {
    if (isMockedFolder(path)) {
        return taggedOf(known.ok, mockedIn(path, mocks.folders));
    }
    return entriesIn(path, &kex_file_directory_);
}

// intrinsic directory.current/0
extern "C" auto kex_directory_current() -> Value {
    auto* path = getcwd(nullptr, 0);
    const auto string = stringOf(text(path ? path : ""));
    free(path);
    return string;
}

// intrinsic directory.home/0
extern "C" auto kex_directory_home() -> Value {
    const auto* home = getenv("HOME");
    return home ? justOf(stringOf(text(home))) : known.none;
}

// intrinsic directory.temporary/0
extern "C" auto kex_directory_temporary() -> Value {
    const char* const names[] = {"TMPDIR", "TEMP", "TMP"};
    for (const auto* name : names) {
        const auto* value = getenv(name);
        if (value && *value) {
            auto path = text(value);
            while (path.count > 1 && path.bytes[path.count - 1] == '/') {
                path.count--;
            }
            return stringOf(path);
        }
    }
    return stringOf(text("/tmp"));
}

// ── Open files ──────────────────────────────────────────────────────────────
//
// A FileHandle holds the number its file has here and its path. The first three
// are the standard streams, which stay open. A mocked file's is kMocked.

struct Open {
    FILE* file; // null once it is closed
    bool wrote; // last, and did not read
};
static Open* opened = nullptr;
static int64_t openedCount = 0;

static auto handleFor(FILE* file, Value path) -> Value {
    auto* more =
        static_cast<Open*>(realloc(opened, static_cast<size_t>(openedCount + 1) * sizeof(Open)));
    if (!more) {
        outOfMemory();
    }
    opened = more;
    opened[openedCount] = {file, false};
    return taggedOf(atomNamed("FileHandle"), small(openedCount++), path);
}

static auto standardHandle(int64_t number) -> Value {
    static Value handles[3];
    if (openedCount == 0) {
        handles[0] = handleFor(stdin, stringOf(text("<stdin>")));
        handles[1] = handleFor(stdout, stringOf(text("<stdout>")));
        handles[2] = handleFor(stderr, stringOf(text("<stderr>")));
    }
    return handles[number];
}

// intrinsic io.stdin/0
extern "C" auto kex_io_stdin() -> Value {
    return standardHandle(0);
}

// intrinsic io.stdout/0
extern "C" auto kex_io_stdout() -> Value {
    return standardHandle(1);
}

// intrinsic io.stderr/0
extern "C" auto kex_io_stderr() -> Value {
    return standardHandle(2);
}

static auto numberIn(Value handle) -> int64_t {
    return numberOf(partsOf(handle)[1]);
}

constexpr int64_t kMocked = -1;

static auto isMocked(Value handle) -> bool {
    return numberIn(handle) == kMocked;
}

static auto isStandard(Value handle) -> bool {
    return numberIn(handle) < 3 && !isMocked(handle);
}

// Whether what it reads are the lines given to the console.
static auto isGiven(Value handle) -> bool {
    return console.isMocked && numberIn(handle) == 0;
}

// What is left to read of a mocked file.
static auto mockedRest(Value handle) -> Text {
    const auto path = partsOf(handle)[2];
    const auto content = mockedAt(path);
    const auto bytes = content == known.none ? text("") : textOf(content);
    const auto place = numberOf(kex_map_getWithDefault(mocks.places, path, small(0)));
    return place < bytes.count ? after(bytes, place) : text("");
}

static auto seekMocked(Value handle, int64_t place) -> void {
    mocks.places = kex_map_put(mocks.places, partsOf(handle)[2], small(place));
}

// The first `count` bytes of what is left, which are then read.
static auto takeMocked(Value handle, int64_t count) -> Text {
    const auto rest = mockedRest(handle);
    const auto place = kex_map_getWithDefault(mocks.places, partsOf(handle)[2], small(0));
    const Text taken = {rest.bytes, count < rest.count ? count : rest.count};
    seekMocked(handle, numberOf(place) + taken.count);
    return taken;
}

// The file to read from, or null; to write to for `writes`. C wants a seek
// between the two.
static auto fileOf(Value handle, bool writes) -> FILE* {
    auto& open = opened[numberIn(handle)];
    if (open.file && open.wrote != writes) {
        if (!isStandard(handle)) {
            fseek(open.file, 0, SEEK_CUR);
        }
        open.wrote = writes;
    }
    if (open.file == stdin) {
        // What was asked for is seen before the answer is waited for.
        fflush(stdout);
    }
    return open.file;
}

static auto readFailed() -> Value {
    return taggedOf(known.error, atomNamed("ReadFailed"));
}

static auto nothingRead(FILE* file) -> Value {
    return ferror(file) ? readFailed() : taggedOf(known.ok, known.none);
}

// `Ok(text)`, or `Ok(Just(text))` for a part of the file.
static auto textRead(Text bytes, bool isPart) -> Value {
    const auto wrong = notUtf8(bytes);
    if (wrong >= 0) {
        return taggedOf(known.error, taggedOf(atomNamed("InvalidUtf8"), small(wrong)));
    }
    const auto string = stringOf(bytes);
    return taggedOf(known.ok, isPart ? justOf(string) : string);
}

static auto isOutput(Value handle) -> bool {
    return numberIn(handle) == 1 || numberIn(handle) == 2;
}

// The file, or null and why not in `errno`.
static auto openedFile(Value path, const char* how) -> FILE* {
    standardHandle(0);
    const PathOf name(path);
    auto* file = name ? fopen(name.text(), how) : nullptr;
    struct stat about;
    if (file && fstat(fileno(file), &about) == 0 && S_ISDIR(about.st_mode)) {
        fclose(file);
        errno = EISDIR;
        return nullptr;
    }
    if (file) {
        fcntl(fileno(file), F_SETFD, FD_CLOEXEC);
    }
    return file;
}

// intrinsic file.open/2
extern "C" auto kex_file_open(Value path, Value mode) -> Value {
    const auto asked = textOf(mode);
    if (const auto mocked = mockedAt(path); mocked != known.none) {
        const auto handle = taggedOf(atomNamed("FileHandle"), small(kMocked), path);
        if (sameText(asked, text("FS.Write"))) {
            mocks.files = kex_map_put(mocks.files, path, stringOf(text("")));
        }
        seekMocked(handle, sameText(asked, text("FS.Append")) ? textOf(mocked).count : 0);
        return taggedOf(known.ok, handle);
    }
    const auto* how = sameText(asked, text("FS.Write"))       ? "w"
                      : sameText(asked, text("FS.Append"))    ? "a"
                      : sameText(asked, text("FS.ReadWrite")) ? "r+"
                                                              : "r";
    auto* file = openedFile(path, how);
    return file
               ? taggedOf(known.ok, handleFor(file, path))
               : taggedOf(known.error, taggedOf(atomNamed("FS.OpenFailed"), path, reasonOf(errno)));
}

// The next line without its end, until the next is read; false if there is none.
static auto lineRead(FILE* file, Text& read) -> bool {
    static char* line = nullptr;
    static size_t size = 0;
    auto count = getline(&line, &size, file);
    if (count < 0) {
        return false;
    }
    if (line[count - 1] == '\n') {
        count--;
        if (count > 0 && line[count - 1] == '\r') {
            count--;
        }
    }
    read = {line, count};
    return true;
}

// The next line of a mocked file, or of the console's; false if there is none.
static auto mockedLineRead(Value handle, Text& read) -> bool {
    if (isGiven(handle)) {
        const auto line = mockedLine();
        read = line == known.none ? text("") : textOf(line);
        return line != known.none;
    }
    const auto rest = mockedRest(handle);
    const auto end = offsetOf(rest, text("\n"));
    read = {rest.bytes, end < 0 ? rest.count : end};
    takeMocked(handle, read.count + 1);
    return rest.count > 0;
}

static auto isPretend(Value handle) -> bool {
    return isMocked(handle) || isGiven(handle);
}

// intrinsic filehandle.readLine/1
extern "C" auto kex_filehandle_readLine(Value handle) -> Value {
    Text line;
    if (isPretend(handle)) {
        return mockedLineRead(handle, line) ? textRead(line, true) : taggedOf(known.ok, known.none);
    }
    if (isOutput(handle)) {
        return taggedOf(known.ok, known.none);
    }
    auto* file = fileOf(handle, false);
    if (!file) {
        return readFailed();
    }
    return lineRead(file, line) ? textRead(line, true) : nothingRead(file);
}

// How many bytes the character has that starts with this one.
static auto widthAfter(unsigned char lead) -> int64_t {
    return lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : lead >= 0xc2 ? 2 : 1;
}

static auto mockedCharacter(Value handle) -> Value {
    if (!isGiven(handle)) {
        const auto rest = mockedRest(handle);
        return rest.count == 0
                   ? taggedOf(known.ok, known.none)
                   : textRead(
                         takeMocked(handle, widthAfter(static_cast<unsigned char>(rest.bytes[0]))),
                         true);
    }
    for (auto line = mockedLine(); line != known.none; line = mockedLine()) {
        const auto bytes = textOf(line);
        if (bytes.count == 0) {
            continue;
        }
        const auto width = widthAfter(static_cast<unsigned char>(bytes.bytes[0]));
        if (width < bytes.count) {
            console.input = kex_cons(stringOf(after(bytes, width)), console.input);
        }
        return textRead({bytes.bytes, width < bytes.count ? width : bytes.count}, true);
    }
    return taggedOf(known.ok, known.none);
}

// intrinsic filehandle.readChar/1
extern "C" auto kex_filehandle_readChar(Value handle) -> Value {
    if (isPretend(handle)) {
        return mockedCharacter(handle);
    }
    if (isOutput(handle)) {
        return taggedOf(known.ok, known.none);
    }
    auto* file = fileOf(handle, false);
    if (!file) {
        return readFailed();
    }
    const auto lead = getc(file);
    if (lead == EOF) {
        return nothingRead(file);
    }
    char bytes[4] = {static_cast<char>(lead)};
    const auto width = widthAfter(static_cast<unsigned char>(lead));
    int64_t count = 1;
    while (count < width) {
        const auto next = getc(file);
        if (next == EOF) {
            break;
        }
        bytes[count++] = static_cast<char>(next);
    }
    return textRead({bytes, count}, true);
}

// What is left of the file, or none.
static auto restOf(Value handle) -> Value {
    if (isMocked(handle)) {
        return stringOf(takeMocked(handle, mockedRest(handle).count));
    }
    if (isGiven(handle)) {
        Writer given(Kind::String, kShownRoom);
        for (Text line; mockedLineRead(handle, line);) {
            given.add(line);
            given.add(text("\n"));
        }
        return given.value();
    }
    auto* file = isOutput(handle) ? nullptr : fileOf(handle, false);
    if (!file) {
        return known.none;
    }
    Writer out(Kind::String, 4096);
    char part[65536];
    for (;;) {
        const auto count = fread(part, 1, sizeof part, file);
        out.add({part, static_cast<int64_t>(count)});
        if (count < sizeof part) {
            return ferror(file) ? known.none : out.value();
        }
    }
}

// intrinsic filehandle.read/1
extern "C" auto kex_filehandle_read(Value handle) -> Value {
    const auto rest = restOf(handle);
    return rest == known.none ? readFailed() : textRead(textOf(rest), false);
}

// intrinsic filehandle.readBytes/1
extern "C" auto kex_filehandle_readBytes(Value handle) -> Value {
    const auto rest = restOf(handle);
    return rest == known.none ? readFailed() : taggedOf(known.ok, binaryOf(textOf(rest)));
}

// intrinsic filehandle.getChunk/2
// At most `limit` bytes; of the standard input a line, so that none waits.
extern "C" auto kex_filehandle_getChunk(Value handle, Value limit) -> Value {
    if (isPretend(handle) && howMany(limit) > 0) {
        Text part;
        if (isGiven(handle)) {
            return mockedLineRead(handle, part)
                       ? taggedOf(
                             known.ok,
                             justOf(binaryOf(textOf(joined(part, text("\n"), text(""), text(""))))))
                       : taggedOf(known.ok, known.none);
        }
        part = takeMocked(handle, howMany(limit));
        return taggedOf(known.ok, part.count == 0 ? known.none : justOf(binaryOf(part)));
    }
    auto* file = isOutput(handle) ? nullptr : fileOf(handle, false);
    const auto most = howMany(limit);
    if (!file || most <= 0) {
        return readFailed();
    }
    Writer out(Kind::String, 4096);
    int64_t count = 0;
    while (count < most) {
        const auto byte = getc(file);
        if (byte == EOF) {
            break;
        }
        const auto read = static_cast<char>(byte);
        out.add({&read, 1});
        count++;
        if (file == stdin && read == '\n') {
            break;
        }
    }
    return count == 0 ? nothingRead(file)
                      : taggedOf(known.ok, justOf(binaryOf(textOf(out.value()))));
}

// intrinsic filehandle.eof?/1
extern "C" auto kex_filehandle_eof_(Value handle) -> Value {
    if (isStandard(handle)) {
        return known.no;
    }
    if (isMocked(handle)) {
        return truth(mockedRest(handle).count == 0);
    }
    auto* file = fileOf(handle, false);
    const auto next = file ? getc(file) : EOF;
    if (next != EOF) {
        ungetc(next, file);
    } else if (file) {
        clearerr(file);
    }
    return next == EOF ? known.yes : known.no;
}

// What is written is in the file at once, for whoever reads it. False with
// `errno`.
static auto writeThrough(Value handle, Text bytes) -> bool {
    if (isMocked(handle)) {
        const auto path = partsOf(handle)[2];
        const auto content = mockedAt(path);
        mocks.files = kex_map_put(
            mocks.files, path,
            joined(content == known.none ? text("") : textOf(content), bytes, text(""), text("")));
        return true;
    }
    if (console.isMocked && isOutput(handle)) {
        say(bytes, stdout);
        return true;
    }
    auto* file = fileOf(handle, true);
    if (!file || file == stdin) {
        errno = EBADF;
        return false;
    }
    if (file == stderr) {
        fflush(stdout);
    }
    write(bytes, file);
    const bool worked = (file == stdout || fflush(file) == 0) && !ferror(file);
    clearerr(file);
    return worked;
}

// intrinsic filehandle.print/2
extern "C" auto kex_filehandle_print(Value handle, Value content) -> Value {
    writeThrough(handle, textOf(kex_kex_show(content)));
    return known.voidValue;
}

// intrinsic filehandle.printLine/2
extern "C" auto kex_filehandle_printLine(Value handle, Value content) -> Value {
    writeThrough(
        handle, textOf(joined(textOf(kex_kex_show(content)), text("\n"), text(""), text(""))));
    return known.voidValue;
}

// intrinsic filehandle.put/2
extern "C" auto kex_filehandle_put(Value handle, Value content) -> Value {
    if (writeThrough(handle, textOf(isBinary(content) ? partsOf(content)[1] : content))) {
        return taggedOf(known.ok, known.voidValue);
    }
    const auto why = !opened[numberIn(handle)].file ? text("closed")
                     : errno == EBADF               ? text("ebadf")
                     : errno == ENOSPC              ? text("enospc")
                     : errno == EPIPE               ? text("epipe")
                                                    : text("eio");
    return taggedOf(known.error, taggedOf(atomNamed("WriteFailed"), stringOf(why)));
}

// intrinsic filehandle.seek/2
extern "C" auto kex_filehandle_seek(Value handle, Value offset) -> Value {
    if (isMocked(handle) && isSmall(offset) && numberOf(offset) >= 0) {
        seekMocked(handle, numberOf(offset));
        return taggedOf(known.ok, known.voidValue);
    }
    if (isMocked(handle)) {
        return readFailed();
    }
    auto* file = opened[numberIn(handle)].file;
    if (isStandard(handle) || !file || !isSmall(offset) || numberOf(offset) < 0 ||
        fseek(file, numberOf(offset), SEEK_SET) != 0) {
        return readFailed();
    }
    return taggedOf(known.ok, known.voidValue);
}

// intrinsic filehandle.reset/1
extern "C" auto kex_filehandle_reset(Value handle) -> Value {
    return kex_filehandle_seek(handle, small(0));
}

// intrinsic filehandle.close/1
extern "C" auto kex_filehandle_close(Value handle) -> Value {
    if (isMocked(handle)) {
        return known.voidValue;
    }
    auto& open = opened[numberIn(handle)];
    if (!isStandard(handle) && open.file) {
        fclose(open.file);
        open.file = nullptr;
    }
    return known.voidValue;
}

// intrinsic io.prompt/2
// Without the completions, which are for a line editor.
extern "C" auto kex_io_prompt(Value prompt, Value) -> Value {
    say(textOf(prompt), stdout);
    return kex_filehandle_readLine(standardHandle(0));
}

// ── Feeds and streams ───────────────────────────────────────────────────────
//
// Both hold one tuple that is written to: which of the steps below comes next,
// and the two values it needs. A feed has one such place, so reading it moves
// it on. A stream has one for each element, which keeps what it worked out.

enum class Step {
    End,      // nothing more
    Known,    // the element, and the stream after it
    Listed,   // the list that is left
    Lines,    // the handle to read; closed at the end if the second is true
    Start,    // the first element, and the block that makes the next of one
    After,    // the element before, and that block
    Mapped,   // where to take from, and the block
    Filtered, // the same
    Taken,    // the stream, or the feed, to take from
};

static auto runningNumber() -> int64_t;
static auto hasEnded(int64_t process) -> bool;

// `owner` is the process that made a feed, and with which it ends; a stream's is
// none, so below zero.
static auto stepping(const char* tag, Step step, Value a, Value b, int64_t owner) -> Value {
    const auto place = kex_tuple(4);
    partsOf(place)[3] = small(owner);
    partsOf(place)[0] = small(static_cast<int64_t>(step));
    partsOf(place)[1] = a;
    partsOf(place)[2] = b;
    return taggedOf(atomNamed(tag), place);
}

static auto feedOf(Step step, Value a, Value b) -> Value {
    return stepping("Feed", step, a, b, runningNumber());
}

static auto streamOf(Step step, Value a, Value b) -> Value {
    return stepping("Stream", step, a, b, -1);
}

static auto placeIn(Value source) -> Parts {
    return partsOf(partsOf(source)[1]);
}

static auto stepOf(Value source) -> Step {
    const auto place = placeIn(source);
    return hasEnded(numberOf(place[3])) ? Step::End : static_cast<Step>(numberOf(place[0]));
}

static auto become(Value source, Step step, Value a, Value b) -> void {
    const auto place = placeIn(source);
    place[0] = small(static_cast<int64_t>(step));
    place[1] = a;
    place[2] = b;
}

static auto endHere(Value source) -> void {
    become(source, Step::End, known.nil, known.nil);
}

// The first element and the stream after it; false at the end.
static auto split(Value stream, Value& element, Value& rest) -> bool;

// The next element of a feed, which is then past it; false at the end.
static auto pull(Value feed, Value& element) -> bool {
    const auto place = placeIn(feed);
    switch (stepOf(feed)) {
        case Step::Listed:
            if (isKind(place[1], Kind::Cell)) {
                element = partsOf(place[1])[0];
                place[1] = partsOf(place[1])[1];
                return true;
            }
            break;
        case Step::Lines: {
            Text line;
            auto* file = isMocked(place[1]) ? nullptr : fileOf(place[1], false);
            if (isMocked(place[1]) ? mockedLineRead(place[1], line)
                                   : file && lineRead(file, line)) {
                element = stringOf(line);
                return true;
            }
            if (place[2] == known.yes) {
                kex_filehandle_close(place[1]);
            }
            break;
        }
        case Step::Mapped:
            if (pull(place[1], element)) {
                element = kex_apply1(place[2], element);
                return true;
            }
            break;
        case Step::Filtered:
            while (pull(place[1], element)) {
                if (isTruthy(kex_apply1(place[2], element))) {
                    return true;
                }
            }
            break;
        case Step::Taken:
            if (Value rest = known.nil; split(place[1], element, rest)) {
                place[1] = rest;
                return true;
            }
            break;
        default: break;
    }
    endHere(feed);
    return false;
}

static auto split(Value stream, Value& element, Value& rest) -> bool {
    const auto place = placeIn(stream);
    const auto a = place[1];
    const auto b = place[2];
    switch (stepOf(stream)) {
        case Step::Known: break;
        case Step::Start: become(stream, Step::Known, a, streamOf(Step::After, a, b)); break;
        case Step::After: {
            const auto next = kex_apply1(b, a);
            become(stream, Step::Known, next, streamOf(Step::After, next, b));
            break;
        }
        case Step::Mapped:
            if (split(a, element, rest)) {
                const auto mapped = kex_apply1(b, element);
                become(stream, Step::Known, mapped, streamOf(Step::Mapped, rest, b));
            } else {
                endHere(stream);
            }
            break;
        case Step::Filtered: {
            auto from = a;
            auto found = false;
            while (!found && split(from, element, rest)) {
                found = isTruthy(kex_apply1(b, element));
                from = rest;
            }
            if (found) {
                become(stream, Step::Known, element, streamOf(Step::Filtered, rest, b));
            } else {
                endHere(stream);
            }
            break;
        }
        case Step::Taken:
            if (pull(a, element)) {
                become(stream, Step::Known, element, streamOf(Step::Taken, a, known.nil));
            } else {
                endHere(stream);
            }
            break;
        default: endHere(stream);
    }
    if (stepOf(stream) == Step::End) {
        return false;
    }
    element = place[1];
    rest = place[2];
    return true;
}

// intrinsic feed.empty/0
extern "C" auto kex_feed_empty() -> Value {
    return feedOf(Step::End, known.nil, known.nil);
}

// intrinsic feed.elements/1
extern "C" auto kex_feed_elements(Value list) -> Value {
    return feedOf(Step::Listed, elementsOf(list), known.nil);
}

// intrinsic feed.pull/1
extern "C" auto kex_feed_pull(Value feed) -> Value {
    Value element = known.nil;
    return pull(feed, element) ? justOf(element) : known.none;
}

// intrinsic feed.spent?/1
extern "C" auto kex_feed_spent_(Value feed) -> Value {
    return truth(stepOf(feed) == Step::End);
}

// intrinsic feed.take/2
extern "C" auto kex_feed_take(Value feed, Value count) -> Value {
    ListWriter taken;
    Value element = known.nil;
    for (auto left = howMany(count); left > 0 && pull(feed, element); left--) {
        taken.add(element);
    }
    return taken.before(known.nil);
}

// intrinsic feed.drop/2
extern "C" auto kex_feed_drop(Value feed, Value count) -> Value {
    Value element = known.nil;
    for (auto left = howMany(count); left > 0 && pull(feed, element); left--) {}
    return feed;
}

// intrinsic feed.map/2
extern "C" auto kex_feed_map(Value feed, Value block) -> Value {
    return feedOf(Step::Mapped, feed, block);
}

// intrinsic feed.filter/2
extern "C" auto kex_feed_filter(Value feed, Value block) -> Value {
    return feedOf(Step::Filtered, feed, block);
}

// intrinsic feed.each/2
extern "C" auto kex_feed_each(Value feed, Value block) -> Value {
    for (Value element = known.nil; pull(feed, element);) {
        kex_apply1(block, element);
    }
    return known.voidValue;
}

// intrinsic feed.collect/1
extern "C" auto kex_feed_collect(Value feed) -> Value {
    ListWriter collected;
    for (Value element = known.nil; pull(feed, element);) {
        collected.add(element);
    }
    return collected.before(known.nil);
}

// intrinsic feed.toStream/1
extern "C" auto kex_feed_toStream(Value feed) -> Value {
    return streamOf(Step::Taken, feed, known.nil);
}

// intrinsic stream.empty/0
extern "C" auto kex_stream_empty() -> Value {
    return streamOf(Step::End, known.nil, known.nil);
}

// intrinsic stream.generate/2
extern "C" auto kex_stream_generate(Value first, Value block) -> Value {
    return streamOf(Step::Start, first, block);
}

// intrinsic stream.take/2
extern "C" auto kex_stream_take(Value stream, Value count) -> Value {
    ListWriter taken;
    Value element = known.nil;
    for (auto left = howMany(count); left > 0 && split(stream, element, stream); left--) {
        taken.add(element);
    }
    return taken.before(known.nil);
}

// intrinsic stream.drop/2
extern "C" auto kex_stream_drop(Value stream, Value count) -> Value {
    Value element = known.nil;
    for (auto left = howMany(count); left > 0 && split(stream, element, stream); left--) {}
    return stream;
}

// intrinsic stream.map/2
extern "C" auto kex_stream_map(Value stream, Value block) -> Value {
    return streamOf(Step::Mapped, stream, block);
}

// intrinsic stream.filter/2
extern "C" auto kex_stream_filter(Value stream, Value block) -> Value {
    return streamOf(Step::Filtered, stream, block);
}

// intrinsic stream.each/2
extern "C" auto kex_stream_each(Value stream, Value block) -> Value {
    for (Value element = known.nil; split(stream, element, stream);) {
        kex_apply1(block, element);
    }
    return known.voidValue;
}

// intrinsic stream.toFeed/1
extern "C" auto kex_stream_toFeed(Value stream) -> Value {
    return feedOf(Step::Taken, stream, known.nil);
}

// intrinsic filehandle.feed/1
extern "C" auto kex_filehandle_feed(Value handle) -> Value {
    return isStandard(handle) ? known.none : justOf(feedOf(Step::Lines, handle, known.no));
}

// intrinsic file.feed/1
extern "C" auto kex_file_feed(Value path) -> Value {
    if (mockedAt(path) != known.none) {
        const auto handle = taggedOf(atomNamed("FileHandle"), small(kMocked), path);
        ListWriter lines;
        seekMocked(handle, 0);
        for (Text line; mockedLineRead(handle, line);) {
            lines.add(stringOf(line));
        }
        seekMocked(handle, 0);
        return taggedOf(known.ok, kex_feed_elements(lines.before(known.nil)));
    }
    auto* file = openedFile(path, "r");
    return file ? taggedOf(known.ok, feedOf(Step::Lines, handleFor(file, path), known.yes))
                : taggedOf(known.error, reasonOf(errno));
}
// ── Output ──────────────────────────────────────────────────────────────────

// intrinsic io.print/1
extern "C" auto kex_io_print(Value value) -> Value {
    say(textOf(kex_kex_show(value)), stdout);
    return known.voidValue;
}

// intrinsic io.printLine/1
extern "C" auto kex_io_printLine(Value value) -> Value {
    kex_io_print(value);
    say(text("\n"), stdout);
    return known.voidValue;
}

// A failed `.try` goes to the innermost `trying`, whichever it is.
extern "C" [[noreturn]] auto kex_try_failed(Value value) -> void {
    while (handlers && handlers->call != 0) {
        handlers = handlers->outer;
    }
    if (!handlers) {
        failWith(text(".try failed with no rescue handler: "), textOf(kex_kex_show(value)));
    }
    goOnWith(value);
}

// intrinsic return.scope/1
// Calls a function's whole body, with the number that a `return` in one of its
// blocks names this call by.
extern "C" auto kex_return_scope(Value body) -> Value {
    static int64_t calls = 0;
    Handler handler;
    kex_try_begin(&handler, 0);
    handler.call = ++calls;
    if (_setjmp(handler.place) != 0) {
        return failure;
    }
    const auto result = kex_apply1(body, small(handler.call));
    kex_try_end(&handler);
    return result;
}

// intrinsic return.leave/2
// Goes back to that call, or gives the value where it is over or another process's.
extern "C" auto kex_return_leave(Value call, Value value) -> Value {
    for (auto* each = handlers; each; each = each->outer) {
        if (each->call == numberOf(call)) {
            handlers = each;
            goOnWith(value);
        }
    }
    return value;
}

// ── Tests ───────────────────────────────────────────────────────────────────

struct TestCounts {
    int depth;
    int64_t passed;
    int64_t failed;
    int64_t skipped;
};
static TestCounts tests{};

// What a `describe` runs around its cases, in lists with the last one first.
struct TestHooks {
    Value before = known.nil;
    Value after = known.nil;
    Value afterAll = known.nil;
    TestHooks* outer = nullptr;
};
static TestHooks* testHooks = nullptr;

// Whether something failed, and with what.
struct Attempt {
    bool failed = false;
    Value value{};
};

// Calls `block`. A `.try` leaves it with an `Error`, which is a failure here;
// `what` says of what.
static auto attempt(Value block, const char* what) -> Attempt {
    Handler handler;
    kex_try_begin(&handler, 0);
    if (_setjmp(handler.place) != 0) {
        return {true, failure};
    }
    const auto result = kex_apply0(block);
    kex_try_end(&handler);
    if (isKind(result, Kind::Tagged, 2) && partsOf(result)[0] == known.error) {
        return {
            true, joined(
                      text(".try propagated out of the "), text(what), text(": "),
                      textOf(kex_kex_show(partsOf(result)[1])))};
    }
    return {};
}

// Runs all of the blocks, whichever fail: the first failure.
static auto attemptAll(Value blocks) -> Attempt {
    Attempt first;
    for (auto rest = blocks; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        const auto next = attempt(partsOf(rest)[0], "test body");
        first = first.failed ? first : next;
    }
    return first;
}

// Fails with what an attempt did, if it failed.
static auto goOnFailing(const Attempt& attempted) -> void {
    if (attempted.failed && isKind(attempted.value, Kind::String)) {
        fail(textOf(attempted.value));
    }
    if (attempted.failed) {
        kex_try_failed(attempted.value);
    }
}

static auto print(Text string) -> void {
    write(string, stdout);
}

static auto indentTest() -> void {
    for (int i = 0; i < tests.depth; i++) {
        print(text("  "));
    }
}

// intrinsic test.describe/3
extern "C" auto kex_test_describe(Value name, Value block, Value) -> Value {
    indentTest();
    print(textOf(kex_kex_show(name)));
    print(text("\n"));
    tests.depth++;
    TestHooks hooks;
    hooks.outer = testHooks;
    testHooks = &hooks;
    const auto body = attempt(block, "describe body");
    const auto after = attemptAll(hooks.afterAll);
    testHooks = hooks.outer;
    tests.depth--;
    goOnFailing(body);
    goOnFailing(after);
    return known.none;
}

// The hooks before a case, the outermost `describe`'s first.
static auto attemptBefore(const TestHooks* hooks) -> Attempt {
    if (!hooks) {
        return {};
    }
    auto failed = attemptBefore(hooks->outer);
    for (auto rest = kex_list_reverse(hooks->before); !failed.failed && isKind(rest, Kind::Cell);
         rest = partsOf(rest)[1]) {
        failed = attempt(partsOf(rest)[0], "test body");
    }
    return failed;
}

// intrinsic test.it/3
extern "C" auto kex_test_it(Value name, Value block, Value) -> Value {
    const auto outerMocks = mocks;
    auto result = attemptBefore(testHooks);
    if (!result.failed) {
        result = attempt(block, "test body");
    }
    for (const auto* hooks = testHooks; hooks; hooks = hooks->outer) {
        const auto after = attemptAll(hooks->after);
        result = result.failed ? result : after;
    }
    mocks = outerMocks;
    (result.failed ? tests.failed : tests.passed)++;
    indentTest();
    print(textOf(result.failed ? kex_console_Red() : kex_console_Green()));
    print(text(result.failed ? "✗" : "✓"));
    print(textOf(kex_console_Reset()));
    print(text(" "));
    print(textOf(kex_kex_show(name)));
    if (result.failed) {
        print(text(": "));
        print(textOf(
            isKind(result.value, Kind::String) ? result.value
                                               : kex_io_inspect_plain(result.value)));
    }
    print(text("\n"));
    return known.none;
}

// intrinsic test.skip/3
extern "C" auto kex_test_skip(Value name, Value reason, Value) -> Value {
    tests.skipped++;
    indentTest();
    print(text("? "));
    print(textOf(kex_kex_show(name)));
    print(text(" ("));
    print(textOf(kex_kex_show(reason)));
    print(text(")\n"));
    return known.none;
}

// Whether a hook is for the whole `describe`, not for each of its cases.
static auto isForAll(const char* which, Value scope) -> bool {
    if (!testHooks) {
        failAbout(text(which), text(" must be declared inside describe"));
    }
    const bool all = scope == atomNamed("all");
    if (!all && scope != atomNamed("each")) {
        fail("test hook scope must be :each or :all");
    }
    return all;
}

// intrinsic test.before/2
extern "C" auto kex_test_before_2(Value scope, Value block) -> Value {
    if (!isForAll("before", scope)) {
        testHooks->before = kex_cons(block, testHooks->before);
    } else {
        goOnFailing(attempt(block, "before(:all) hook"));
    }
    return known.voidValue;
}

// intrinsic test.before/1
extern "C" auto kex_test_before_1(Value block) -> Value {
    return kex_test_before_2(atomNamed("each"), block);
}

// intrinsic test.after/2
extern "C" auto kex_test_after_2(Value scope, Value block) -> Value {
    auto& hooks = isForAll("after", scope) ? testHooks->afterAll : testHooks->after;
    hooks = kex_cons(block, hooks);
    return known.voidValue;
}

// intrinsic test.after/1
extern "C" auto kex_test_after_1(Value block) -> Value {
    return kex_test_after_2(atomNamed("each"), block);
}

// intrinsic test.assert_at/2
extern "C" auto kex_test_assert_at_2(Value holds, Value) -> Value {
    if (!isTruthy(holds)) {
        fail("assertion failed");
    }
    return known.yes;
}

// intrinsic test.assert_at/3
extern "C" auto kex_test_assert_at_3(Value holds, Value message, Value) -> Value {
    if (!isTruthy(holds)) {
        failAbout(text("assertion failed: "), textOf(kex_kex_show(message)));
    }
    return known.yes;
}

// intrinsic test.maybe_print_summary/0
// What the cases came to, if there were any; a failed one fails the program.
extern "C" auto kex_test_maybe_print_summary() -> Value {
    if (tests.passed + tests.failed + tests.skipped == 0) {
        return known.voidValue;
    }
    printf(
        "\n%lld passed, %lld failed", static_cast<long long>(tests.passed),
        static_cast<long long>(tests.failed));
    if (tests.skipped > 0) {
        printf(", %lld skipped", static_cast<long long>(tests.skipped));
    }
    printf("\n");
    if (tests.failed > 0) {
        fflush(stdout);
        exit(1);
    }
    return known.voidValue;
}

// ── Processes ───────────────────────────────────────────────────────────────
//
// They take turns on one thread: each has a stack, and runs until it waits for
// a message or for a time. Values never change, so a message is not copied.

// How much of the stack a program may use, which is little more than Linux
// leaves free below it, and how much each process after the first.
static constexpr rlim_t kStackSize = rlim_t{120} << 20;
static constexpr int64_t kProcessStack = int64_t{64} << 20;
static constexpr int64_t kGuard = 1 << 16;
static constexpr int64_t kNever = INT64_MAX;

// The stack that is in use.
static const char* stackStart = nullptr;
static int64_t stackSize = static_cast<int64_t>(kStackSize);

struct Process;

// A process a supervisor keeps going, and how it starts: `(:worker, block)`,
// `(:server, (name, block))` or `(:supervisor, (strategy, children))`.
struct Child {
    Value start;
    Process* process;
};

// How many restarts a supervisor may take in how long, and how long a child may
// take to end.
constexpr int kRestarts = 10;
constexpr int64_t kRestartsWithin = int64_t{60} * 1000000000;
constexpr int64_t kShutdown = int64_t{5} * 1000000000;

struct Supervisor {
    Value strategy;
    Child* children;
    int64_t count;
    // When its last restarts were, the next of which replaces the oldest.
    int64_t restarts[kRestarts];
    int64_t restartCount;
};

struct Process {
    int64_t number;
    // Where its stack is, and how far it got on it. The first has the program's.
    char* memory;
    const char* stackStart;
    void* place;
    Value body;
    // The task it is, which it tells `owner` the end of, or zero.
    Value task;
    Process* owner;
    // The messages in the order they came, the last of them, and the one before
    // what a `receive` looks at, which is the empty list at the first.
    Value messages;
    Value last;
    Value before;
    // When a `receive` gives up, and when this goes on without a message.
    int64_t deadline;
    int64_t wakeAt;
    bool isReady;
    bool hasEnded;
    Process* next; // that is ready
    // Of a server: what it keeps, what chooses its slots and hooks, and the
    // process that started it.
    bool isServer;
    bool hasStarted;
    Value state;
    Value slots;
    Value hooks;
    Value context;
    Value sender; // whose call it is at
    Process* starter;
    Supervisor* supervisor;
    Process* stopper; // the supervisor that waits for its end
    Value links;      // the processes that end with it
    // The server whose reply this waits for, to its call of this number.
    Process* asked;
    int64_t calls;
    Value reply;
    // What the runtime keeps for it while others run.
    Handler* handlers;
    Value failure;
    Value calledAt;
    Mocks mocks;
};

static Process firstProcess{};
static Process* running = nullptr;
static Process** processes = nullptr;
static int64_t processCount = 0;
static int64_t sleepers = 0;
static Value namedProcesses{};
// The servers a supervisor registered, each by its type's name and its own.
static Value registeredServers{};
static Value sharedValues{}; // what all processes see, by the name it has
static bool hasCrashed = false;
static bool hasServers = false;

// A message a server gets at a time.
struct Timer {
    int64_t number;
    int64_t time;
    Process* server;
    Value message;
    Timer* next;
};

// What `watcher` is told of the end of `watched`: a server gets `message`, and
// one that monitors it `(:DOWN, reference, :process, process, cause)`.
struct Watch {
    int64_t number;
    Process* watcher;
    Process* watched;
    bool isMonitor;
    Value message;
    Watch* next;
};

static Timer* timers = nullptr; // the soonest first
static Watch* watches = nullptr;
static int64_t timerCount = 0;
static int64_t referenceCount = 0;

static struct {
    Process* first;
    Process* last;
} ready;

// The stacks of processes that ended, each with the next one's address in it.
static char* spareStacks = nullptr;

// Keeps the registers a function must keep, goes on with the stack at `to`, and
// leaves in `from` where this one is.
__attribute__((naked)) static auto changeStack(void** from, void* to) -> void {
#if defined(__x86_64__)
    asm("pushq %rbp\n pushq %rbx\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n"
        "movq %rsp, (%rdi)\n movq %rsi, %rsp\n"
        "popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rbx\n popq %rbp\n ret");
#elif defined(__aarch64__)
    asm("sub sp, sp, #160\n"
        "stp x19, x20, [sp, #0]\n stp x21, x22, [sp, #16]\n stp x23, x24, [sp, #32]\n"
        "stp x25, x26, [sp, #48]\n stp x27, x28, [sp, #64]\n stp x29, x30, [sp, #80]\n"
        "stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n"
        "stp d14, d15, [sp, #144]\n"
        "mov x9, sp\n str x9, [x0]\n mov sp, x1\n"
        "ldp x19, x20, [sp, #0]\n ldp x21, x22, [sp, #16]\n ldp x23, x24, [sp, #32]\n"
        "ldp x25, x26, [sp, #48]\n ldp x27, x28, [sp, #64]\n ldp x29, x30, [sp, #80]\n"
        "ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n"
        "ldp d14, d15, [sp, #144]\n"
        "add sp, sp, #160\n ret");
#else
#error "Kex's native runtime needs x86-64 or ARM64."
#endif
}

extern "C" auto kex_process_message() -> Value;
extern "C" auto kex_process_take() -> Value;
extern "C" auto kex_process_reply(Value sender, Value value) -> Value;

static auto runningNumber() -> int64_t {
    return running->number;
}

static auto hasEnded(int64_t process) -> bool {
    return process >= 0 && processes[process]->hasEnded;
}

static auto monotonicNow() -> int64_t {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return int64_t{now.tv_sec} * 1000000000 + now.tv_nsec;
}

static auto makeReady(Process* process) -> void {
    if (process->isReady || process->hasEnded) {
        return;
    }
    if (process->wakeAt != kNever) {
        sleepers--;
        process->wakeAt = kNever;
    }
    process->isReady = true;
    process->next = nullptr;
    (ready.last ? ready.last->next : ready.first) = process;
    ready.last = process;
}

static auto deliver(Process* process, Value message) -> void;
static auto pairOf(Value a, Value b) -> Value;

// Makes those ready whose time has come, and says when the next one's does.
static auto wakeSleepers() -> int64_t {
    const auto now = sleepers > 0 || timers ? monotonicNow() : 0;
    while (timers && timers->time <= now) {
        auto* due = timers;
        timers = due->next;
        deliver(due->server, pairOf(atomNamed("kex_cast"), due->message));
        makeReady(due->server);
        free(due);
    }
    auto soonest = timers ? timers->time : kNever;
    for (int64_t i = 0; sleepers > 0 && i < processCount; i++) {
        auto* process = processes[i];
        if (process->hasEnded || process->wakeAt == kNever) {
            continue;
        }
        if (process->wakeAt <= now) {
            makeReady(process);
        } else if (process->wakeAt < soonest) {
            soonest = process->wakeAt;
        }
    }
    return soonest;
}

// The next process to run, once there is one.
static auto nextReady() -> Process* {
    for (;;) {
        const auto soonest = wakeSleepers();
        if (auto* process = ready.first) {
            ready.first = process->next;
            ready.last = ready.first ? ready.last : nullptr;
            process->isReady = false;
            if (!process->hasEnded) {
                return process;
            }
            continue;
        }
        if (soonest == kNever) {
            // All wait for a message, which none is there to send.
            fflush(stdout);
            if (!hasCrashed) {
                write(text("Error: deadlock: no process is runnable\n"), stderr);
            }
            exit(1);
        }
        fflush(stdout);
        const auto left = soonest - monotonicNow();
        if (left > 0) {
            const timespec span = {
                static_cast<time_t>(left / 1000000000), static_cast<long>(left % 1000000000)};
            nanosleep(&span, nullptr);
        }
    }
}

// Lets the others run until this process is ready again.
static auto runOthers() -> void {
    auto* from = running;
    auto* to = nextReady();
    if (from == to) {
        return;
    }
    from->handlers = handlers;
    from->failure = failure;
    from->calledAt = calledAt;
    from->mocks = mocks;
    running = to;
    handlers = to->handlers;
    failure = to->failure;
    calledAt = to->calledAt;
    mocks = to->mocks;
    stackStart = to->stackStart;
    stackSize = to == &firstProcess ? static_cast<int64_t>(kStackSize) : kProcessStack;
    changeStack(&from->place, to->place);
}

static auto waitUntil(int64_t time) -> void {
    running->wakeAt = time;
    sleepers += time == kNever ? 0 : 1;
    runOthers();
}

static auto giveTurn() -> void {
    makeReady(running);
    runOthers();
}

static auto processValue(const Process* process) -> Value {
    return taggedOf(atomNamed("Process"), small(process->number));
}

static auto processOf(Value value) -> Process* {
    if (!isProcess(value)) {
        fail("not a process");
    }
    return processes[numberOf(partsOf(value)[1])];
}

static auto deliver(Process* process, Value message) -> void {
    if (process->hasEnded) {
        return;
    }
    const auto cell = kex_cons(message, known.nil);
    if (process->messages == known.nil) {
        process->messages = cell;
    } else {
        partsOf(process->last)[1] = cell;
    }
    process->last = cell;
    if (process != running) {
        makeReady(process);
    }
}

static auto tripleOf(Value a, Value b, Value c) -> Value {
    const auto triple = kex_tuple(3);
    partsOf(triple)[0] = a;
    partsOf(triple)[1] = b;
    partsOf(triple)[2] = c;
    return triple;
}

static auto pairOf(Value a, Value b) -> Value {
    const auto pair = kex_tuple(2);
    partsOf(pair)[0] = a;
    partsOf(pair)[1] = b;
    return pair;
}

static auto isStopping(const Process* server) -> bool {
    return kex_apply4(
               server->hooks, atomNamed("stopping?"), server->state, known.none, server->context) ==
           known.yes;
}

static auto referenceOf(int64_t number) -> Value {
    return taggedOf(atomNamed("Reference"), small(number));
}

static auto tellDown(Process* watcher, int64_t number, const Process* process, Value cause)
    -> void {
    const auto message = kex_tuple(5);
    const auto parts = partsOf(message);
    parts[0] = atomNamed("DOWN");
    parts[1] = referenceOf(number);
    parts[2] = atomNamed("process");
    parts[3] = processValue(process);
    parts[4] = cause;
    deliver(watcher, message);
}

static auto exitMessage(const Process* process, Value cause) -> Value {
    return tripleOf(atomNamed("EXIT"), processValue(process), cause);
}

static auto removeLink(Process* process, const Process* other) -> void {
    ListWriter kept;
    for (auto rest = process->links; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        if (processOf(partsOf(rest)[0]) != other) {
            kept.add(partsOf(rest)[0]);
        }
    }
    process->links = kept.before(known.nil);
}

static auto end(Process* process, Value cause) -> void;

// What the end of a process does to one it is linked to: nothing if it ended
// normally.
static auto endLinked(Process* process, Value cause, const Process* ended) -> void {
    if (process->hasEnded) {
        return;
    }
    if (process->supervisor) {
        deliver(process, exitMessage(ended, cause));
        return;
    }
    if (isAtomNamed(cause, "normal") || (process->isServer && isStopping(process))) {
        return;
    }
    if (process != &firstProcess) {
        end(process, cause);
        return;
    }
    fflush(stdout);
    if (!hasCrashed) {
        write(text("Error: a process linked to this one ended: "), stderr);
        write(textOf(kex_kex_show(cause)), stderr);
        write(text("\n"), stderr);
    }
    exit(1);
}

// Ends a process, and tells those that wait for that. `cause` is `:normal`, or
// what ended it.
static auto end(Process* process, Value cause) -> void {
    if (process->hasEnded) {
        return;
    }
    cause = isAtomNamed(cause, "kill") ? atomNamed("killed") : cause;
    sleepers -= process->wakeAt == kNever ? 0 : 1;
    process->wakeAt = kNever;
    process->hasEnded = true;
    // Nothing takes the stack for another process before this one has left it.
    *reinterpret_cast<char**>(process->memory + kGuard) = spareStacks;
    spareStacks = process->memory;
    for (auto** at = &watches; *at;) {
        auto* watch = *at;
        if (watch->watched == process && watch->isMonitor) {
            tellDown(watch->watcher, watch->number, process, cause);
            *at = watch->next;
            free(watch);
            continue;
        }
        if (watch->watched == process) {
            deliver(watch->watcher, pairOf(atomNamed("kex_ended"), small(watch->number)));
        }
        at = &watch->next;
    }
    for (auto rest = process->links; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        auto* linked = processOf(partsOf(rest)[0]);
        removeLink(linked, process);
        endLinked(linked, cause, process);
    }
    if (process->stopper) {
        makeReady(process->stopper);
    }
    for (int64_t i = 0; hasServers && i < processCount; i++) {
        auto* other = processes[i];
        if (other->hasEnded) {
            continue;
        }
        if (other->asked == process) {
            other->asked = nullptr;
            other->reply = taggedOf(known.error, atomNamed("MessageError.ServerCrashed"));
            makeReady(other);
        }
        // A server ends with the crash of what started it, and one that has to be
        // told of its end with any end.
        if (other->isServer && other->starter == process && other->hasStarted) {
            if (isStopping(other)) {
                deliver(other, pairOf(atomNamed("kex_stop"), cause));
            } else if (!isAtomNamed(cause, "normal")) {
                end(other, cause);
            }
        }
    }
}

// The end of the running process.
[[noreturn]] static auto endProcess(Value cause) -> void {
    end(running, cause);
    runOthers();
    abort();
}

// Goes on with the others if what the running process did ended it.
static auto leaveIfEnded() -> void {
    if (running->hasEnded) {
        runOthers();
        abort();
    }
}

static auto callHook(const char* hook, Value cause) -> Value {
    return kex_apply4(running->hooks, atomNamed(hook), running->state, cause, running->context);
}

// Takes the first message there is, once there is one.
static auto nextMessage() -> Value {
    while (running->messages == known.nil) {
        waitUntil(kNever);
    }
    running->before = known.nil;
    const auto message = kex_process_message();
    kex_process_take();
    return message;
}

static auto isOutcome(Value value, const char* kind) -> bool {
    return isKind(value, Kind::Tuple, 3) && isAtomNamed(partsOf(value)[0], kind);
}

// Has the slot for `request` run, and keeps what it left as the state. A slot
// left by a failing `.try` gives that failure, and changes nothing.
static auto runSlot(Value request) -> Value {
    const auto outcome = kex_apply3(running->slots, request, running->state, running->context);
    const bool isWhole = isOutcome(outcome, "kex_slot") || isOutcome(outcome, "kex_reply") ||
                         isOutcome(outcome, "kex_async") || isOutcome(outcome, "kex_async_stop");
    return isWhole ? outcome : known.none;
}

static auto isTaggedAs(Value value, const char* tag) -> bool {
    return isKind(value, Kind::Tagged, 2) && isAtomNamed(partsOf(value)[0], tag);
}

static auto stopCause(Value cause) -> Value {
    if (isAtomNamed(cause, "normal")) {
        return atomNamed("Concluded");
    }
    if (isAtomNamed(cause, "shutdown")) {
        return atomNamed("Shutdown");
    }
    return taggedOf(atomNamed("Crashed"), taggedOf(atomNamed("Crash"), kex_kex_show(cause)));
}

// What a server does: its messages one at a time, until a slot ends it. Returns
// why it ended.
static auto serve() -> Value {
    const auto started = callHook("starting", known.none);
    if (isOutcome(started, "kex_hook")) {
        running->state = partsOf(started)[2];
    }
    running->hasStarted = true;
    makeReady(running->starter);
    for (;;) {
        const auto message = nextMessage();
        if (!isKind(message, Kind::Tuple) || !isKind(partsOf(message)[0], Kind::Atom)) {
            continue;
        }
        const auto parts = partsOf(message);
        if (isAtomNamed(parts[0], "kex_call")) {
            running->sender = parts[1];
            const auto outcome = runSlot(parts[2]);
            running->sender = known.none;
            if (outcome == known.none) {
                fail("this slot gave no reply");
            }
            const auto value = partsOf(outcome)[1];
            running->state = partsOf(outcome)[2];
            if (isOutcome(outcome, "kex_slot")) {
                kex_process_reply(parts[1], value);
            } else if (isTaggedAs(value, "Answer")) {
                kex_process_reply(parts[1], partsOf(value)[1]);
            } else if (isTaggedAs(value, "Conclude")) {
                callHook("stopping", atomNamed("Concluded"));
                kex_process_reply(parts[1], partsOf(value)[1]);
                return atomNamed("normal");
            }
            continue;
        }
        auto request = parts[1];
        if (isAtomNamed(parts[0], "kex_stop")) {
            callHook("stopping", stopCause(request));
            return request;
        }
        if (isAtomNamed(parts[0], "kex_ended")) {
            auto** at = &watches;
            while (*at && (*at)->number != numberOf(request)) {
                at = &(*at)->next;
            }
            if (!*at) {
                continue;
            }
            auto* watch = *at;
            *at = watch->next;
            request = watch->message;
            free(watch);
        } else if (!isAtomNamed(parts[0], "kex_cast")) {
            continue;
        }
        const auto outcome = runSlot(request);
        if (outcome == known.none) {
            continue;
        }
        running->state = partsOf(outcome)[2];
        if (isOutcome(outcome, "kex_async_stop") && isAtomNamed(partsOf(outcome)[1], "Done")) {
            callHook("stopping", atomNamed("Concluded"));
            return atomNamed("normal");
        }
    }
}

// Tells a server that crashed of its end, with what it had before the message
// it crashed at.
static auto stopAfterCrash(Value cause) -> void {
    Handler handler;
    kex_try_begin(&handler, 0);
    if (_setjmp(handler.place) == 0) {
        callHook("stopping", taggedOf(atomNamed("Crashed"), taggedOf(atomNamed("Crash"), cause)));
        kex_try_end(&handler);
    }
}

// What a process failed with, in words.
static auto failureInWords() -> Value {
    return isKind(failure, Kind::String) ? failure
                                         : joined(
                                               text(".try failed with no rescue handler: "),
                                               textOf(kex_kex_show(failure)), text(""), text(""));
}

static auto reportCrash(Value message) -> void {
    fflush(stdout);
    write(text("Error: "), stderr);
    write(textOf(message), stderr);
    write(text("\n"), stderr);
    hasCrashed = true;
}

extern "C" auto kex_process_link(Value value) -> Value;
extern "C" auto kex_process_unlink(Value value) -> Value;
extern "C" auto kex_supervisor_start(Value strategy, Value given) -> Value;

// Gives the process a child's start makes.
static auto startOf(Value start) -> Value {
    const auto how = partsOf(start)[1];
    if (isAtomNamed(partsOf(start)[0], "worker")) {
        return kex_apply0(how);
    }
    if (isAtomNamed(partsOf(start)[0], "server")) {
        const auto process = partsOf(kex_apply0(partsOf(how)[1]))[1];
        registeredServers = kex_map_put(registeredServers, partsOf(how)[0], process);
        return process;
    }
    const auto started = kex_supervisor_start(partsOf(how)[0], partsOf(how)[1]);
    const auto value = partsOf(started)[1];
    if (partsOf(started)[0] != known.ok) {
        fail(textOf(kex_kex_show(value)));
    }
    return value;
}

// Starts a child. Returns why it did not start, or `None`.
static auto startChild(Child* child) -> Value {
    Handler handler;
    kex_try_begin(&handler, 0);
    if (_setjmp(handler.place) != 0) {
        return failureInWords();
    }
    const auto process = startOf(child->start);
    child->process = processOf(process);
    kex_process_link(process);
    kex_try_end(&handler);
    return known.none;
}

static auto stopChild(Child* child) -> void {
    auto* process = child->process;
    child->process = nullptr;
    if (!process || process->hasEnded) {
        return;
    }
    kex_process_unlink(processValue(process));
    const auto shutdown = atomNamed("shutdown");
    if (process->supervisor) {
        deliver(process, exitMessage(running, shutdown));
    } else if (process->isServer && isStopping(process)) {
        deliver(process, pairOf(atomNamed("kex_stop"), shutdown));
    } else {
        end(process, shutdown);
        return;
    }
    process->stopper = running;
    const auto until = process->supervisor ? kNever : monotonicNow() + kShutdown;
    while (!process->hasEnded && (until == kNever || monotonicNow() < until)) {
        waitUntil(until);
    }
    end(process, atomNamed("kill"));
}

// Ends the children from `first` to before `last`, the last first.
static auto stopChildren(int64_t first, int64_t last) -> void {
    for (auto i = last; i > first; i--) {
        stopChild(&running->supervisor->children[i - 1]);
    }
}

// Starts a child that ended again, and those its end concerns. Says whether that
// was not too often.
static auto restartChild(int64_t at) -> bool {
    auto* supervisor = running->supervisor;
    for (;;) {
        auto* oldest = &supervisor->restarts[supervisor->restartCount % kRestarts];
        const auto now = monotonicNow();
        if (supervisor->restartCount++ >= kRestarts && *oldest > now - kRestartsWithin) {
            return false;
        }
        *oldest = now;
        const bool isAlone = isAtomNamed(supervisor->strategy, "only_crashed");
        const auto first = isAtomNamed(supervisor->strategy, "all") ? 0 : at;
        const auto last = isAlone ? at + 1 : supervisor->count;
        stopChildren(first, last);
        auto why = known.none;
        for (at = first; at < last; at++) {
            why = startChild(&supervisor->children[at]);
            if (why != known.none) {
                break;
            }
        }
        if (why == known.none) {
            return true;
        }
        reportCrash(why);
    }
}

// What a supervisor does: it restarts its children, until that is too often or
// what started it ends. Returns why it ended.
static auto supervise() -> Value {
    auto* supervisor = running->supervisor;
    for (int64_t i = 0; i < supervisor->count; i++) {
        const auto why = startChild(&supervisor->children[i]);
        if (why != known.none) {
            stopChildren(0, supervisor->count);
            // Its starter is given the failure, and does not end with it.
            kex_process_unlink(processValue(running->starter));
            return why;
        }
    }
    running->hasStarted = true;
    makeReady(running->starter);
    for (;;) {
        const auto message = nextMessage();
        if (!isOutcome(message, "EXIT") || !isProcess(partsOf(message)[1])) {
            continue;
        }
        const auto* ended = processOf(partsOf(message)[1]);
        int64_t at = 0;
        while (at < supervisor->count && supervisor->children[at].process != ended) {
            at++;
        }
        const bool isChild = at < supervisor->count;
        if ((!isChild && ended != running->starter) || (isChild && restartChild(at))) {
            continue;
        }
        stopChildren(0, supervisor->count);
        return isChild ? atomNamed("shutdown") : partsOf(message)[2];
    }
}

// What the running process does, all on its own stack.
[[noreturn]] static auto runProcess() -> void {
    Handler handler;
    kex_try_begin(&handler, 0);
    auto outcome = known.none;
    auto cause = atomNamed("normal");
    bool hasFailed = false;
    if (_setjmp(handler.place) == 0) {
        if (running->supervisor) {
            cause = supervise();
        } else if (running->isServer) {
            cause = serve();
        } else {
            outcome = taggedOf(known.ok, kex_apply0(running->body));
        }
        kex_try_end(&handler);
    } else {
        const auto message = failureInWords();
        cause = message;
        hasFailed = true;
        // One that does not start fails in the process that starts it.
        if (!running->isServer || running->hasStarted) {
            reportCrash(message);
        }
        outcome = taggedOf(known.error, pairOf(atomNamed("exit"), pairOf(message, known.nil)));
    }
    if (running->owner) {
        deliver(running->owner, tripleOf(atomNamed("kex_task_done"), running->task, outcome));
    }
    if ((running->isServer || running->supervisor) && !running->hasStarted) {
        running->reply = cause;
        makeReady(running->starter);
    } else if (running->isServer && hasFailed) {
        stopAfterCrash(cause);
    }
    endProcess(cause);
}

static auto newStack() -> char* {
    if (auto* spare = spareStacks) {
        spareStacks = *reinterpret_cast<char**>(spare + kGuard);
        return spare;
    }
    auto* memory = mmap(
        nullptr, static_cast<size_t>(kGuard + kProcessStack), PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (memory == MAP_FAILED || mprotect(memory, static_cast<size_t>(kGuard), PROT_NONE) != 0) {
        outOfMemory();
    }
    return static_cast<char*>(memory);
}

static auto addProcess(Process* process) -> void {
    auto* more = static_cast<Process**>(
        realloc(processes, static_cast<size_t>(processCount + 1) * sizeof(Process*)));
    if (!more) {
        outOfMemory();
    }
    processes = more;
    processes[processCount] = process;
    process->number = processCount++;
    process->messages = known.nil;
    process->last = known.nil;
    process->links = known.nil;
    process->before = known.nil;
    process->deadline = kNever;
    process->wakeAt = kNever;
    process->sender = known.none;
}

static auto newProcess() -> Process* {
    auto* process = static_cast<Process*>(calloc(1, sizeof(Process)));
    if (!process) {
        outOfMemory();
    }
    addProcess(process);
    return process;
}

static auto startProcess(Value body) -> Process* {
    auto* process = newProcess();
    process->body = body;
    process->mocks = {known.emptyMap, known.emptyMap, known.emptyMap, known.none, known.emptyMap};
    process->memory = newStack();
    // As `changeStack` leaves one that it is to go on with at `runProcess`.
    auto* top = reinterpret_cast<void**>(process->memory + kGuard + kProcessStack);
#if defined(__x86_64__)
    auto* place = top - 8;
    constexpr int kReturn = 6;
#else
    auto* place = top - 20;
    constexpr int kReturn = 11;
#endif
    for (auto* each = place; each < top; each++) {
        *each = nullptr;
    }
    place[kReturn] = reinterpret_cast<void*>(&runProcess);
    process->place = place;
    process->stackStart = process->memory + kGuard + kProcessStack;
    makeReady(process);
    return process;
}

// intrinsic value.spawn/1
extern "C" auto kex_value_spawn(Value body) -> Value {
    return processValue(startProcess(body));
}

// intrinsic process.self/0
extern "C" auto kex_process_self() -> Value {
    return processValue(running);
}

// intrinsic process.send/2
extern "C" auto kex_process_send(Value process, Value message) -> Value {
    deliver(processOf(process), message);
    return known.voidValue;
}

// intrinsic process.sendFrom/2
extern "C" auto kex_process_sendFrom(Value process, Value message) -> Value {
    return kex_process_send(process, pairOf(kex_process_self(), message));
}

// intrinsic process.alive?/1
extern "C" auto kex_process_alive_(Value process) -> Value {
    return truth(!processOf(process)->hasEnded);
}

// intrinsic process.exit/2
extern "C" auto kex_process_exit(Value value, Value reason) -> Value {
    auto* process = processOf(value);
    if (process == &firstProcess) {
        fflush(stdout);
        exit(1);
    }
    if (process->hasEnded) {
        return known.yes;
    }
    if (!isAtomNamed(reason, "kill")) {
        // A server that has to be told of its end ends by itself, or is killed.
        if (process->isServer && isStopping(process)) {
            return known.yes;
        }
        // A supervisor ends its children first, for the one that started it.
        if (process->supervisor) {
            deliver(process, exitMessage(running, reason));
            return known.yes;
        }
    }
    end(process, reason);
    leaveIfEnded();
    return known.yes;
}

static auto isLinked(const Process* process, const Process* other) -> bool {
    for (auto rest = process->links; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        if (processOf(partsOf(rest)[0]) == other) {
            return true;
        }
    }
    return false;
}

// intrinsic process.link/1
extern "C" auto kex_process_link(Value value) -> Value {
    auto* other = processOf(value);
    if (other->hasEnded) {
        endLinked(running, atomNamed("noproc"), other);
    } else if (other != running && !isLinked(running, other)) {
        running->links = kex_cons(value, running->links);
        other->links = kex_cons(processValue(running), other->links);
    }
    leaveIfEnded();
    return known.voidValue;
}

// intrinsic process.unlink/1
extern "C" auto kex_process_unlink(Value value) -> Value {
    removeLink(processOf(value), running);
    removeLink(running, processOf(value));
    return known.voidValue;
}

static auto addWatch(Process* watched, bool isMonitor, Value message) -> Watch* {
    auto* watch = static_cast<Watch*>(malloc(sizeof(Watch)));
    if (!watch) {
        outOfMemory();
    }
    *watch = {++referenceCount, running, watched, isMonitor, message, watches};
    watches = watch;
    return watch;
}

static auto removeWatch(Value number) -> void {
    for (auto** at = &watches; *at; at = &(*at)->next) {
        if ((*at)->number == numberOf(number)) {
            auto* removed = *at;
            *at = removed->next;
            free(removed);
            return;
        }
    }
}

// intrinsic process.monitor/1
extern "C" auto kex_process_monitor(Value value) -> Value {
    auto* watched = processOf(value);
    if (watched->hasEnded) {
        tellDown(running, ++referenceCount, watched, atomNamed("noproc"));
        return referenceOf(referenceCount);
    }
    return referenceOf(addWatch(watched, true, known.none)->number);
}

// intrinsic process.demonitor/1
extern "C" auto kex_process_demonitor(Value reference) -> Value {
    removeWatch(partsOf(reference)[1]);
    return known.voidValue;
}

// intrinsic process.register/2
extern "C" auto kex_process_register(Value process, Value name) -> Value {
    processOf(process);
    namedProcesses = kex_map_put(namedProcesses, name, process);
    return known.yes;
}

// intrinsic process.whereIs/1
extern "C" auto kex_process_whereIs(Value name) -> Value {
    const auto process = kex_map_getWithDefault(namedProcesses, name, known.none);
    return process == known.none || processOf(process)->hasEnded ? known.none : justOf(process);
}

// intrinsic time.timeout_ms/1
// A span as the milliseconds it takes, rounded up, or `:infinity`.
extern "C" auto kex_time_timeout_ms(Value span) -> Value {
    if (!isKind(span, Kind::Tagged, 4) || !isAtomNamed(partsOf(span)[0], "Measure")) {
        return span;
    }
    const auto nanoseconds = howMany(partsOf(span)[1]);
    return small(nanoseconds <= 0 ? 0 : (nanoseconds - 1) / 1000000 + 1);
}

static auto timeAfter(Value span) -> int64_t {
    const auto milliseconds = kex_time_timeout_ms(span);
    if (isAtomNamed(milliseconds, "infinity")) {
        return kNever;
    }
    const auto count = howMany(milliseconds);
    constexpr int64_t kLongest = int64_t{1} << 42;
    return monotonicNow() + (count < 0 ? 0 : count < kLongest ? count : kLongest) * 1000000;
}

// The messages from the one a `receive` looks at on.
static auto messagesLeft() -> Value {
    return running->before == known.nil ? running->messages : partsOf(running->before)[1];
}

// intrinsic process.expect/1
// A `receive` begins, which waits this long.
extern "C" auto kex_process_expect(Value timeout) -> Value {
    running->before = known.nil;
    running->deadline = timeAfter(timeout);
    return known.voidValue;
}

// intrinsic process.hasMessage/0
// Waits for a message to look at: false once the time is up.
extern "C" auto kex_process_hasMessage() -> Value {
    bool isLate = false;
    while (!isKind(messagesLeft(), Kind::Cell)) {
        if (isLate) {
            return known.no;
        }
        isLate = running->deadline != kNever && monotonicNow() >= running->deadline;
        // One that only asks lets the others run too, which may send it one.
        isLate ? giveTurn() : waitUntil(running->deadline);
    }
    return known.yes;
}

// intrinsic process.message/0
extern "C" auto kex_process_message() -> Value {
    return partsOf(messagesLeft())[0];
}

// intrinsic process.skip/0
extern "C" auto kex_process_skip() -> Value {
    running->before = messagesLeft();
    return known.voidValue;
}

// intrinsic process.take/0
extern "C" auto kex_process_take() -> Value {
    const auto taken = messagesLeft();
    const auto rest = partsOf(taken)[1];
    (running->before == known.nil ? running->messages : partsOf(running->before)[1]) = rest;
    if (running->last == taken) {
        running->last = running->before;
    }
    running->before = known.nil;
    return known.voidValue;
}

// intrinsic task.sleep/1
extern "C" auto kex_task_sleep(Value span) -> Value {
    const auto until = timeAfter(span);
    do {
        waitUntil(until);
    } while (until == kNever || monotonicNow() < until);
    return known.voidValue;
}

// intrinsic task.start/1
// The task: what tells its end from another's, and its process.
extern "C" auto kex_task_start(Value block) -> Value {
    auto* process = startProcess(block);
    process->owner = running;
    process->task = referenceOf(++referenceCount);
    return pairOf(process->task, processValue(process));
}

// intrinsic process.await/2
extern "C" auto kex_process_await(Value task, Value timeout) -> Value {
    const auto reference = partsOf(task)[0];
    kex_process_expect(timeout);
    while (kex_process_hasMessage() == known.yes) {
        const auto message = kex_process_message();
        if (isKind(message, Kind::Tuple, 3) && isAtomNamed(partsOf(message)[0], "kex_task_done") &&
            same(partsOf(message)[1], reference)) {
            kex_process_take();
            return partsOf(message)[2];
        }
        kex_process_skip();
    }
    return taggedOf(known.error, atomNamed("timeout"));
}

// intrinsic task.awaitAll/1
extern "C" auto kex_task_awaitAll(Value tasks) -> Value {
    ListWriter results;
    for (auto rest = tasks; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        results.add(kex_process_await(partsOf(rest)[0], atomNamed("infinity")));
    }
    return results.before(known.nil);
}

// ── Servers ─────────────────────────────────────────────────────────────────
//
// A server is a process with a state. Its mailbox holds `(:kex_call, sender,
// request)`, `(:kex_cast, request)`, `(:kex_ended, number of a watch)` and
// `(:kex_stop, cause)`, where a request is `(slot, arguments...)`.

// What a name with no server behind it is taken for.
static auto noProcess() -> Process* {
    static Process* none = nullptr;
    if (!none) {
        none = newProcess();
        none->hasEnded = true;
    }
    return none;
}

// The process of a server's handle, which has that or a name.
static auto serverOf(Value server) -> Process* {
    if (!isKind(server, Kind::Tagged, 3) || !isAtomNamed(partsOf(server)[0], "Server")) {
        fail("not a server");
    }
    const auto who = partsOf(server)[1];
    if (isProcess(who)) {
        return processOf(who);
    }
    const auto found = kex_map_getWithDefault(registeredServers, who, known.none);
    return found == known.none ? noProcess() : processOf(found);
}

// intrinsic process.serverOf/2
// A handle on the server that is registered by a name whenever it is used.
extern "C" auto kex_process_serverOf(Value type, Value name) -> Value {
    return taggedOf(atomNamed("Server"), pairOf(type, name), small(5000));
}

static auto requestOf(Value slot, Value args) -> Value {
    int64_t count = 1;
    for (auto rest = args; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        count++;
    }
    const auto request = kex_tuple(count);
    const auto parts = partsOf(request);
    parts[0] = slot;
    int64_t at = 1;
    for (auto rest = args; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        parts[at++] = partsOf(rest)[0];
    }
    return request;
}

// intrinsic value.get/1
// What a slot asks for: whose call it is at.
extern "C" auto kex_value_get(Value) -> Value {
    return running->sender;
}

// intrinsic process.serve/4
extern "C" auto kex_process_serve(Value state, Value slots, Value hooks, Value context) -> Value {
    auto* server = startProcess(known.none);
    hasServers = true;
    server->isServer = true;
    server->state = state;
    server->slots = slots;
    server->hooks = hooks;
    server->context = context;
    server->starter = running;
    while (!server->hasStarted && !server->hasEnded) {
        waitUntil(kNever);
    }
    if (!server->hasStarted) {
        fail(textOf(server->reply));
    }
    return taggedOf(atomNamed("Server"), processValue(server), small(5000));
}

// intrinsic process.server_call/4
extern "C" auto kex_process_server_call(Value server, Value slot, Value args, Value timeout)
    -> Value {
    auto* asked = serverOf(server);
    if (asked->hasEnded) {
        return taggedOf(known.error, atomNamed("MessageError.NoProcess"));
    }
    if (asked == running) {
        return taggedOf(known.error, atomNamed("MessageError.ServerCrashed"));
    }
    running->asked = asked;
    running->calls++;
    const auto sender =
        taggedOf(atomNamed("Sender"), pairOf(small(running->number), small(running->calls)));
    deliver(asked, tripleOf(atomNamed("kex_call"), sender, requestOf(slot, args)));
    const auto until = timeAfter(isAtomNamed(timeout, "default") ? partsOf(server)[2] : timeout);
    while (running->asked) {
        if (until != kNever && monotonicNow() >= until) {
            // A reply that comes after this is not its any more.
            running->asked = nullptr;
            return taggedOf(known.error, atomNamed("MessageError.Timeout"));
        }
        waitUntil(until);
    }
    return running->reply;
}

// intrinsic process.reply/2
extern "C" auto kex_process_reply(Value sender, Value value) -> Value {
    const auto call = partsOf(partsOf(sender)[1]);
    auto* process = processes[numberOf(call[0])];
    if (!process->hasEnded && process->asked && process->calls == numberOf(call[1])) {
        process->asked = nullptr;
        process->reply = taggedOf(known.ok, value);
        makeReady(process);
    }
    return known.voidValue;
}

// intrinsic process.server_cast/3
extern "C" auto kex_process_server_cast(Value server, Value slot, Value args) -> Value {
    deliver(serverOf(server), pairOf(atomNamed("kex_cast"), requestOf(slot, args)));
    return known.voidValue;
}

// intrinsic process.flatten_slot/1
// Of a slot that can refuse, a reply in one level.
extern "C" auto kex_process_flatten_slot(Value reply) -> Value {
    const auto value = partsOf(reply)[1];
    if (partsOf(reply)[0] == known.error) {
        return taggedOf(known.error, taggedOf(atomNamed("SlotError.Failed"), value));
    }
    if (partsOf(value)[0] == known.error) {
        return taggedOf(known.error, taggedOf(atomNamed("SlotError.Refused"), partsOf(value)[1]));
    }
    return value;
}

// intrinsic process.serverProcess/1
extern "C" auto kex_process_serverProcess(Value server) -> Value {
    return processValue(serverOf(server));
}

// intrinsic process.delivery/2
// A message on its way to a server.
extern "C" auto kex_process_delivery(Value server, Value message) -> Value {
    return taggedOf(atomNamed("Delivery"), pairOf(kex_process_serverProcess(server), message));
}

// intrinsic process.deliver/1
extern "C" auto kex_process_deliver(Value delivery) -> Value {
    const auto parts = partsOf(partsOf(delivery)[1]);
    deliver(processOf(parts[0]), pairOf(atomNamed("kex_cast"), parts[1]));
    return known.voidValue;
}

// intrinsic process.mockTimer/1
extern "C" auto kex_process_mockTimer(Value number) -> Value {
    return taggedOf(atomNamed("Timer"), number);
}

// intrinsic process.timerId/1
extern "C" auto kex_process_timerId(Value timer) -> Value {
    return partsOf(timer)[1];
}

// intrinsic process.sendAfter/2
extern "C" auto kex_process_sendAfter(Value milliseconds, Value delivery) -> Value {
    auto* timer = static_cast<Timer*>(malloc(sizeof(Timer)));
    if (!timer) {
        outOfMemory();
    }
    const auto parts = partsOf(partsOf(delivery)[1]);
    // Below zero, where no timer of a test's is.
    *timer = {--timerCount, timeAfter(milliseconds), processOf(parts[0]), parts[1], nullptr};
    auto** at = &timers;
    while (*at && (*at)->time <= timer->time) {
        at = &(*at)->next;
    }
    timer->next = *at;
    *at = timer;
    return kex_process_mockTimer(small(timer->number));
}

// intrinsic process.cancelTimer/1
extern "C" auto kex_process_cancelTimer(Value timer) -> Value {
    for (auto** at = &timers; *at; at = &(*at)->next) {
        if (same(small((*at)->number), partsOf(timer)[1])) {
            auto* canceled = *at;
            *at = canceled->next;
            free(canceled);
            break;
        }
    }
    return known.voidValue;
}

// intrinsic process.watch/3
// Has the server that is running get `message` at the end of a process.
extern "C" auto kex_process_watch(Value, Value process, Value message) -> Value {
    const auto* watch = addWatch(processOf(process), false, message);
    if (watch->watched->hasEnded) {
        deliver(running, pairOf(atomNamed("kex_ended"), small(watch->number)));
    }
    return taggedOf(atomNamed("Watch"), small(watch->number));
}

// intrinsic process.watchSender/3
extern "C" auto kex_process_watchSender(Value server, Value sender, Value message) -> Value {
    const auto* process = processes[numberOf(partsOf(partsOf(sender)[1])[0])];
    return kex_process_watch(server, processValue(process), message);
}

// intrinsic process.unwatch/1
extern "C" auto kex_process_unwatch(Value value) -> Value {
    removeWatch(partsOf(value)[1]);
    return known.voidValue;
}

// ── Supervisors ─────────────────────────────────────────────────────────────
//
// A supervisor is a process that is linked to its children. Its mailbox gets
// `(:EXIT, process, cause)` at the end of each, and of what started it.

static auto childrenOf(Value children) -> Value {
    return isKind(children, Kind::Closure) ? kex_apply0(children) : children;
}

static auto isStrategy(Value value) -> bool {
    return isAtomNamed(value, "only_crashed") || isAtomNamed(value, "all") ||
           isAtomNamed(value, "crashed_and_newer");
}

// intrinsic supervisor.start/2
// The children are a list, or a block that gives one.
extern "C" auto kex_supervisor_start(Value strategy, Value given) -> Value {
    if (!isStrategy(strategy)) {
        return taggedOf(
            known.error, joined(
                             text("unknown restart strategy "), textOf(kex_kex_show(strategy)),
                             text(""), text("")));
    }
    const auto children = childrenOf(given);
    auto* supervisor = static_cast<Supervisor*>(calloc(1, sizeof(Supervisor)));
    for (auto rest = children; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        supervisor ? supervisor->count++ : 0;
    }
    if (supervisor) {
        supervisor->children =
            static_cast<Child*>(calloc(static_cast<size_t>(supervisor->count + 1), sizeof(Child)));
    }
    if (!supervisor || !supervisor->children) {
        outOfMemory();
    }
    supervisor->strategy = strategy;
    auto* child = supervisor->children;
    for (auto rest = children; isKind(rest, Kind::Cell); rest = partsOf(rest)[1]) {
        *child++ = {partsOf(rest)[0], nullptr};
    }
    auto* process = startProcess(known.none);
    process->supervisor = supervisor;
    process->starter = running;
    kex_process_link(processValue(process));
    while (!process->hasStarted && !process->hasEnded) {
        waitUntil(kNever);
    }
    return process->hasStarted ? taggedOf(known.ok, processValue(process))
                               : taggedOf(known.error, process->reply);
}

// intrinsic supervisor.nested/2
extern "C" auto kex_supervisor_nested(Value strategy, Value children) -> Value {
    return pairOf(atomNamed("supervisor"), pairOf(strategy, childrenOf(children)));
}

// intrinsic supervisor.register/3
// A server as a child, which has its name again after each start.
extern "C" auto kex_supervisor_register(Value type, Value name, Value start) -> Value {
    return pairOf(atomNamed("server"), pairOf(pairOf(partsOf(type)[1], name), start));
}

// intrinsic supervisor.worker/1
extern "C" auto kex_supervisor_worker(Value start) -> Value {
    return pairOf(atomNamed("worker"), start);
}

// intrinsic shared.named/1
extern "C" auto kex_shared_named(Value name) -> Value {
    return taggedOf(atomNamed("Shared"), name);
}

// intrinsic shared.put/2
extern "C" auto kex_shared_put(Value shared, Value value) -> Value {
    sharedValues = kex_map_put(sharedValues, partsOf(shared)[1], value);
    return known.voidValue;
}

// intrinsic shared.get/1
extern "C" auto kex_shared_get(Value shared) -> Value {
    return kex_map_get(sharedValues, partsOf(shared)[1]);
}

// intrinsic shared.delete/1
extern "C" auto kex_shared_delete(Value shared) -> Value {
    sharedValues = kex_map_delete(sharedValues, partsOf(shared)[1]);
    return known.voidValue;
}

// ── A program ───────────────────────────────────────────────────────────────

// Says that a program recursed too deep, which writes below its stack.
static auto stackEnded(int, siginfo_t* fault, void*) -> void {
    const auto* at = static_cast<const char*>(fault->si_addr);
    if (at >= stackStart || stackStart - at > stackSize + (1 << 20)) {
        // Another fault, which happens again and ends the program.
        return;
    }
    const auto message = text("Error: runtime error: stack overflow: recursion too deep\n");
    // It was recursing, not printing, so what it printed can be written out.
    fflush(stdout);
    if (::write(STDERR_FILENO, message.bytes, static_cast<size_t>(message.count)) < 0) {
        _exit(2);
    }
    _exit(1);
}

static auto watchStack() -> void {
    char here = 0;
    stackStart = &here;
    rlimit limit{};
    if (getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur < kStackSize) {
        limit.rlim_cur = limit.rlim_max < kStackSize ? limit.rlim_max : kStackSize;
        setrlimit(RLIMIT_STACK, &limit);
    }
    static char own[1 << 16];
    stack_t other{};
    other.ss_sp = own;
    other.ss_size = sizeof own;
    sigaltstack(&other, nullptr);
    struct sigaction action{};
    action.sa_sigaction = stackEnded;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
}

extern "C" auto kex_start() -> void {
    watchStack();
    known.yes = atomNamed("true");
    known.no = atomNamed("false");
    known.none = atomNamed("None");
    known.voidValue = atomNamed("Kex.Unit");
    known.nil = atomNamed("[]");
    known.emptyMap = atomNamed("#{}");
    known.range = atomNamed("Range");
    known.character = atomNamed("Char");
    known.just = atomNamed("Just");
    known.ok = atomNamed("Ok");
    known.error = atomNamed("Error");
    mocks = {known.emptyMap, known.emptyMap, known.emptyMap, known.none, known.emptyMap};
    known.less = atomNamed("Less");
    known.equal = atomNamed("Equal");
    known.greater = atomNamed("Greater");
    addProcess(&firstProcess);
    firstProcess.stackStart = stackStart;
    running = &firstProcess;
    namedProcesses = known.emptyMap;
    registeredServers = known.emptyMap;
    sharedValues = known.emptyMap;
}

// What the program was started with, after its own name.
extern "C" auto kex_arguments(int count, const char* const* arguments) -> Value {
    ListWriter given;
    for (int i = 1; i < count; i++) {
        given.add(stringOf(text(arguments[i])));
    }
    return given.before(known.nil);
}

// intrinsic io.env_map/0
extern "C" auto kex_io_env_map() -> Value {
    auto map = known.emptyMap;
    for (auto* const* each = environ; *each; each++) {
        const auto entry = text(*each);
        const auto name = offsetOf(entry, text("="));
        if (name > 0) {
            map = kex_map_put(map, stringOf({entry.bytes, name}), stringOf(after(entry, name + 1)));
        }
    }
    for (auto rest = kex_map_entries(mocks.variables); isKind(rest, Kind::Cell);
         rest = partsOf(rest)[1]) {
        const auto entry = partsOf(partsOf(rest)[0]);
        map = entry[1] == known.none ? kex_map_delete(map, entry[0])
                                     : kex_map_put(map, entry[0], partsOf(entry[1])[1]);
    }
    return map;
}

// intrinsic env.get/1
extern "C" auto kex_env_get(Value name) -> Value {
    return kex_map_get(kex_io_env_map(), name);
}

// intrinsic env.getWithDefault/2
extern "C" auto kex_env_getWithDefault(Value name, Value otherwise) -> Value {
    return kex_map_getWithDefault(kex_io_env_map(), name, otherwise);
}

// intrinsic env.has?/1
extern "C" auto kex_env_has_(Value name) -> Value {
    return kex_map_has_(kex_io_env_map(), name);
}

// intrinsic env.keys/0
extern "C" auto kex_env_keys() -> Value {
    return kex_map_keys(kex_io_env_map());
}

// intrinsic env.values/0
extern "C" auto kex_env_values() -> Value {
    return kex_map_values(kex_io_env_map());
}

// intrinsic env.count/0
extern "C" auto kex_env_count() -> Value {
    return kex_map_count(kex_io_env_map());
}

// intrinsic env.entries/0
extern "C" auto kex_env_entries() -> Value {
    return kex_map_entries(kex_io_env_map());
}

// intrinsic env.set/2
// For this program and those it starts.
extern "C" auto kex_env_set(Value name, Value value) -> Value {
    const PathOf variable(name);
    const PathOf content(value);
    if (variable && content) {
        setenv(variable.text(), content.text(), 1);
    }
    return known.voidValue;
}

// intrinsic env.unset/1
extern "C" auto kex_env_unset(Value name) -> Value {
    if (const PathOf variable(name); variable) {
        unsetenv(variable.text());
    }
    return known.voidValue;
}

// intrinsic env.each/1
extern "C" auto kex_env_each(Value block) -> Value {
    return kex_list_each(kex_env_entries(), block);
}

// intrinsic io.printError/1
extern "C" auto kex_io_printError(Value value) -> Value {
    say(textOf(kex_kex_show(value)), stderr);
    say(text("\n"), stderr);
    return known.voidValue;
}

// intrinsic system.die/1
extern "C" [[noreturn]] auto kex_system_die(Value message) -> Value {
    fflush(stdout);
    write(text("fatal: "), stderr);
    write(textOf(kex_kex_show(message)), stderr);
    write(text("\n"), stderr);
    exit(1);
}

// intrinsic system.os/0
extern "C" auto kex_system_os() -> Value {
#if defined(__APPLE__)
    return atomNamed("macos");
#elif defined(__linux__)
    return atomNamed("linux");
#elif defined(__FreeBSD__)
    return atomNamed("freebsd");
#elif defined(__OpenBSD__)
    return atomNamed("openbsd");
#elif defined(__NetBSD__)
    return atomNamed("netbsd");
#else
    return atomNamed("unknown");
#endif
}

// intrinsic system.bitWidth/0
extern "C" auto kex_system_bitWidth() -> Value {
    return small(static_cast<int64_t>(sizeof(void*)) * 8);
}

// intrinsic system.stop/1
extern "C" [[noreturn]] auto kex_system_stop(Value status) -> Value {
    fflush(stdout);
    exit(static_cast<int>(howMany(status)));
}

// intrinsic system.exit/1
extern "C" [[noreturn]] auto kex_system_exit(Value status) -> Value {
    fflush(stdout);
    exit(static_cast<int>(howMany(status)));
}

extern "C" auto kex_finish() -> void {
    fflush(stdout);
}
