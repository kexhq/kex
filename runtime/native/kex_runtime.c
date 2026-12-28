// The runtime of the programs `kex --emit-llvm` writes. Compile it with them:
//
//   clang -O2 -Wno-override-module fact.ll kex_runtime.c $(pkg-config --cflags --libs gmp) -o fact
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
// Nothing is freed yet: reference counting comes with the backend's next steps
// (kexhq/kex#1656).
//
// A line `// intrinsic name/arity` says that the function below it answers
// that intrinsic; the compiler reads them, and refuses a program that needs
// another.
#include <gmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int64_t Value;

typedef enum { INTEGER, STRING, ATOM, TAGGED, TUPLE, CONS, CLOSURE } Kind;

typedef struct {
    Kind kind;
    int64_t count; // of the parts, or of the bytes
    union {
        Value parts[1];
        char bytes[1];
        mpz_t big;
    };
} Object;

static Value TRUE_ATOM, FALSE_ATOM, NONE, UNIT, NIL, EMPTY_MAP;

// ── Failures ────────────────────────────────────────────────────────────────

_Noreturn static void fail(const char* message) {
    fflush(stdout);
    fprintf(stderr, "Error: %s\n", message);
    exit(1);
}

_Noreturn void kex_no_clause(void) {
    fail("no matching clause");
}

// ── Objects ─────────────────────────────────────────────────────────────────

static Object* new_object(Kind kind, int64_t count, size_t size) {
    Object* object = malloc(offsetof(Object, parts) + size);
    if (!object) {
        fail("out of memory");
    }
    object->kind = kind;
    object->count = count;
    return object;
}

static int is_small(Value value) {
    return value & 1;
}

static Object* object_of(Value value) {
    return (Object*)value;
}

static int is_kind(Value value, Kind kind) {
    return !is_small(value) && object_of(value)->kind == kind;
}

static Value truth(int holds) {
    return holds ? TRUE_ATOM : FALSE_ATOM;
}

static Value with_parts(Kind kind, int64_t count) {
    return (Value)new_object(kind, count, (size_t)count * sizeof(Value));
}

Value kex_tagged(int64_t count) {
    return with_parts(TAGGED, count);
}

Value kex_tuple(int64_t count) {
    return with_parts(TUPLE, count);
}

Value kex_closure(int64_t count) {
    return with_parts(CLOSURE, count);
}

Value kex_cons(Value head, Value tail) {
    const Value cell = with_parts(CONS, 2);
    object_of(cell)->parts[0] = head;
    object_of(cell)->parts[1] = tail;
    return cell;
}

void kex_set_part(Value value, int64_t index, Value part) {
    object_of(value)->parts[index] = part;
}

Value kex_part(Value value, int64_t index) {
    return object_of(value)->parts[index];
}

void* kex_code(Value closure, int64_t arity) {
    if (!is_kind(closure, CLOSURE)) {
        fail("not a function");
    }
    if (object_of(closure)->parts[1] != arity) {
        fail("a function called with another number of arguments");
    }
    return (void*)object_of(closure)->parts[0];
}

Value kex_is_tagged(Value value, Value tag, int64_t fields) {
    return truth(
        is_kind(value, TAGGED) && object_of(value)->count == fields + 1 &&
        object_of(value)->parts[0] == tag);
}

Value kex_is_tuple(Value value, int64_t count) {
    return truth(is_kind(value, TUPLE) && object_of(value)->count == count);
}

Value kex_is_cons(Value value) {
    return truth(is_kind(value, CONS));
}

// ── Text ────────────────────────────────────────────────────────────────────

Value kex_string(const char* bytes, int64_t count) {
    Object* string = new_object(STRING, count, (size_t)count);
    memcpy(string->bytes, bytes, (size_t)count);
    return (Value)string;
}

// The atoms there are, each once.
static Value* atoms;
static size_t atom_count;

Value kex_atom(const char* name, int64_t count) {
    for (size_t i = 0; i < atom_count; i++) {
        const Object* atom = object_of(atoms[i]);
        if (atom->count == count && memcmp(atom->bytes, name, (size_t)count) == 0) {
            return atoms[i];
        }
    }
    atoms = realloc(atoms, (atom_count + 1) * sizeof(Value));
    if (!atoms) {
        fail("out of memory");
    }
    const Value atom = kex_string(name, count);
    object_of(atom)->kind = ATOM;
    atoms[atom_count++] = atom;
    return atom;
}

static Value atom_named(const char* name) {
    return kex_atom(name, (int64_t)strlen(name));
}

// ── Integers ────────────────────────────────────────────────────────────────

#define SMALL_MAX (INT64_MAX >> 1)
#define SMALL_MIN (INT64_MIN >> 1)

static Value small(int64_t number) {
    return (Value)((uint64_t)number * 2 + 1);
}

static int64_t number_of(Value value) {
    return value >> 1;
}

static int fits(int64_t number) {
    return number >= SMALL_MIN && number <= SMALL_MAX;
}

// `number`, taken over: small again when it fits, so that equal Integers are
// kept alike.
static Value normal(mpz_t number) {
    if (mpz_fits_slong_p(number) && fits(mpz_get_si(number))) {
        const Value result = small(mpz_get_si(number));
        mpz_clear(number);
        return result;
    }
    Object* object = new_object(INTEGER, 0, sizeof(mpz_t));
    object->big[0] = number[0];
    return (Value)object;
}

static int is_integer(Value value) {
    return is_small(value) || is_kind(value, INTEGER);
}

// `value` as GMP's, to be cleared.
static void big_of(mpz_t out, Value value) {
    if (is_small(value)) {
        mpz_init_set_si(out, number_of(value));
    } else if (is_kind(value, INTEGER)) {
        mpz_init_set(out, object_of(value)->big);
    } else {
        fail("only Integers can be calculated with yet");
    }
}

static Value big_operation(
    void (*operation)(mpz_t, const mpz_t, const mpz_t), Value a, Value b) {
    mpz_t left, right, result;
    big_of(left, a);
    big_of(right, b);
    mpz_init(result);
    operation(result, left, right);
    mpz_clear(left);
    mpz_clear(right);
    return normal(result);
}

Value kex_integer(const char* digits, int64_t count) {
    char* text = strndup(digits, (size_t)count);
    mpz_t number;
    mpz_init_set_str(number, text, 10);
    free(text);
    return normal(number);
}

Value kex_add(Value a, Value b) {
    int64_t sum;
    if (is_small(a) && is_small(b) && !__builtin_add_overflow(a - 1, b, &sum)) {
        return sum;
    }
    return big_operation(mpz_add, a, b);
}

Value kex_sub(Value a, Value b) {
    int64_t difference;
    if (is_small(a) && is_small(b) && !__builtin_sub_overflow(a, b - 1, &difference)) {
        return difference;
    }
    return big_operation(mpz_sub, a, b);
}

Value kex_mul(Value a, Value b) {
    int64_t product;
    if (is_small(a) && is_small(b) &&
        !__builtin_mul_overflow(number_of(a), number_of(b), &product) && fits(product)) {
        return small(product);
    }
    return big_operation(mpz_mul, a, b);
}

Value kex_neg(Value a) {
    return kex_sub(small(0), a);
}

// Both round toward zero, as Kex's `/` and `%` do.
Value kex_quot(Value a, Value b) {
    if (b == small(0)) {
        fail("division by zero");
    }
    if (is_small(a) && is_small(b) && fits(number_of(a) / number_of(b))) {
        return small(number_of(a) / number_of(b));
    }
    return big_operation(mpz_tdiv_q, a, b);
}

Value kex_rem(Value a, Value b) {
    if (b == small(0)) {
        fail("division by zero");
    }
    if (is_small(a) && is_small(b)) {
        return small(number_of(a) % number_of(b));
    }
    return big_operation(mpz_tdiv_r, a, b);
}

// ── Comparing ───────────────────────────────────────────────────────────────

static int equal(Value a, Value b) {
    for (;;) {
        if (a == b) {
            return 1;
        }
        if (is_small(a) || is_small(b) || object_of(a)->kind != object_of(b)->kind ||
            object_of(a)->count != object_of(b)->count) {
            return 0;
        }
        const Object* left = object_of(a);
        const Object* right = object_of(b);
        switch (left->kind) {
            case INTEGER: return mpz_cmp(left->big, right->big) == 0;
            case STRING: return memcmp(left->bytes, right->bytes, (size_t)left->count) == 0;
            case TAGGED:
            case TUPLE:
                for (int64_t i = 0; i < left->count; i++) {
                    if (!equal(left->parts[i], right->parts[i])) {
                        return 0;
                    }
                }
                return 1;
            case CONS:
                if (!equal(left->parts[0], right->parts[0])) {
                    return 0;
                }
                a = left->parts[1];
                b = right->parts[1];
                continue;
            default: return 0;
        }
    }
}

Value kex_equal(Value a, Value b) {
    return truth(equal(a, b));
}

Value kex_unequal(Value a, Value b) {
    return truth(!equal(a, b));
}

static int compare(Value a, Value b) {
    if (is_small(a) && is_small(b)) {
        return (a > b) - (a < b);
    }
    if (!is_integer(a) || !is_integer(b)) {
        fail("only Integers can be ordered yet");
    }
    mpz_t left, right;
    big_of(left, a);
    big_of(right, b);
    const int order = mpz_cmp(left, right);
    mpz_clear(left);
    mpz_clear(right);
    return order;
}

Value kex_less(Value a, Value b) {
    return truth(compare(a, b) < 0);
}

Value kex_greater(Value a, Value b) {
    return truth(compare(a, b) > 0);
}

Value kex_at_most(Value a, Value b) {
    return truth(compare(a, b) <= 0);
}

Value kex_at_least(Value a, Value b) {
    return truth(compare(a, b) >= 0);
}

Value kex_not(Value a) {
    return truth(a == FALSE_ATOM);
}

// intrinsic type.integer/1
Value kex_type_integer(Value value) {
    return truth(is_integer(value));
}

// intrinsic type.number/1
Value kex_type_number(Value value) {
    return truth(is_integer(value)); // there are no Floats yet
}

// intrinsic type.float/1
Value kex_type_float(Value value) {
    (void)value;
    return FALSE_ATOM;
}

// intrinsic type.binary/1
Value kex_type_binary(Value value) {
    return truth(is_kind(value, STRING));
}

// intrinsic type.boolean/1
Value kex_type_boolean(Value value) {
    return truth(value == TRUE_ATOM || value == FALSE_ATOM);
}

// intrinsic type.atom/1
Value kex_type_atom(Value value) {
    return truth(is_kind(value, ATOM) && value != NIL && value != EMPTY_MAP);
}

// intrinsic type.list/1
Value kex_type_list(Value value) {
    return truth(value == NIL || is_kind(value, CONS));
}

// intrinsic type.tuple/1
Value kex_type_tuple(Value value) {
    return truth(is_kind(value, TUPLE) || is_kind(value, TAGGED));
}

// intrinsic type.map/1
Value kex_type_map(Value value) {
    return truth(value == EMPTY_MAP);
}

// intrinsic value.is_record/3
// Whether it has the tag, and as many parts with it.
Value kex_value_is_record(Value value, Value tag, Value size) {
    return truth(is_kind(value, TAGGED) && kex_part(value, 0) == tag &&
                 small(object_of(value)->count) == size);
}

// intrinsic value.tuple_size/1
Value kex_value_tuple_size(Value value) {
    return small(object_of(value)->count);
}

// intrinsic number.equal/2
Value kex_number_equal(Value a, Value b) {
    return kex_equal(a, b);
}

// ── Showing ─────────────────────────────────────────────────────────────────

// intrinsic kex.show/1
Value kex_kex_show(Value value) {
    if (is_kind(value, STRING)) {
        return value;
    }
    if (is_integer(value)) {
        mpz_t number;
        big_of(number, value);
        char* digits = mpz_get_str(NULL, 10, number);
        const Value text = kex_string(digits, (int64_t)strlen(digits));
        free(digits);
        mpz_clear(number);
        return text;
    }
    if (value == UNIT) {
        return kex_string("()", 2);
    }
    if (value == NONE) {
        return kex_string("", 0);
    }
    if (value == TRUE_ATOM || value == FALSE_ATOM) {
        return kex_string(object_of(value)->bytes, object_of(value)->count);
    }
    fail("a value of this type cannot be shown yet");
}

// intrinsic prelude.showValue/1
Value kex_prelude_showValue(Value value) {
    return kex_kex_show(value);
}

// intrinsic integer.text/1
Value kex_integer_text(Value value) {
    return kex_kex_show(value);
}

// The Strings in the tuple `strings`, one after the other.
Value kex_join(Value strings) {
    const Object* parts = object_of(strings);
    int64_t count = 0;
    for (int64_t i = 0; i < parts->count; i++) {
        count += object_of(parts->parts[i])->count;
    }
    Object* joined = new_object(STRING, count, (size_t)count);
    char* at = joined->bytes;
    for (int64_t i = 0; i < parts->count; i++) {
        const Object* part = object_of(parts->parts[i]);
        memcpy(at, part->bytes, (size_t)part->count);
        at += part->count;
    }
    return (Value)joined;
}

// intrinsic value.error/1
Value kex_value_error(Value message) {
    const Object* text = object_of(kex_kex_show(message));
    char* bytes = strndup(text->bytes, (size_t)text->count);
    fail(bytes);
}

// intrinsic kex.kind/1
// What sort of value it is, as an atom.
Value kex_kex_kind(Value value) {
    if (is_integer(value)) {
        return atom_named("integer");
    }
    if (value == TRUE_ATOM || value == FALSE_ATOM) {
        return atom_named("bool");
    }
    if (value == NONE) {
        return atom_named("none");
    }
    if (value == UNIT) {
        return atom_named("other");
    }
    if (value == NIL) {
        return atom_named("list");
    }
    if (value == EMPTY_MAP) {
        return atom_named("map");
    }
    switch (object_of(value)->kind) {
        case STRING: return atom_named("string");
        case CONS: return atom_named("list");
        case ATOM: return atom_named("atom");
        case TUPLE: return atom_named("tuple");
        case TAGGED:
            return atom_named(kex_part(value, 0) == atom_named("Range") ? "other" : "tuple");
        default: return atom_named("other");
    }
}

// ── Ranges ──────────────────────────────────────────────────────────────────

// intrinsic range.make/2
Value kex_range_make(Value first, Value last) {
    const Value range = kex_tagged(3);
    kex_set_part(range, 0, atom_named("Range"));
    kex_set_part(range, 1, first);
    kex_set_part(range, 2, last);
    return range;
}

// intrinsic range.bounds/1
Value kex_range_bounds(Value range) {
    const Value bounds = kex_tuple(2);
    kex_set_part(bounds, 0, kex_part(range, 1));
    kex_set_part(bounds, 1, kex_part(range, 2));
    return bounds;
}

// intrinsic range.step/1
Value kex_range_step(Value range) {
    return object_of(range)->count == 4 ? kex_part(range, 3) : small(1);
}

// intrinsic range.items/1
Value kex_range_items(Value range) {
    const Value first = kex_part(range, 1);
    const Value last = kex_part(range, 2);
    const Value step = kex_range_step(range);
    if (!is_integer(first) || !is_integer(last)) {
        fail("only a range of Integers can be walked yet");
    }
    const int up = compare(step, small(0)) > 0;
    Value items = NIL;
    Value* rest = &items;
    for (Value at = first; up ? compare(at, last) <= 0 : compare(at, last) >= 0;
         at = kex_add(at, step)) {
        *rest = kex_cons(at, NIL);
        rest = &object_of(*rest)->parts[1];
    }
    return items;
}

// ── For any type ────────────────────────────────────────────────────────────
//
// Library functions that find the one for the type of their argument, and so
// reach every type there is. These serve the types there are here, and fail for
// the rest.

// Whether its type may say itself what is equal.
static int own_equality(Value value) {
    if (is_kind(value, ATOM) && value != NONE && value != UNIT) {
        const char first = object_of(value)->bytes[0];
        return first >= 'A' && first <= 'Z';
    }
    return is_kind(value, TAGGED) || is_kind(value, TUPLE) || is_kind(value, CONS);
}

// intrinsic prelude.==/2
Value kex_prelude___(Value a, Value b) {
    if (own_equality(a) || own_equality(b)) {
        fail("values of this type cannot be compared yet");
    }
    return kex_equal(a, b);
}

// intrinsic number.eq/2
Value kex_number_eq(Value a, Value b) {
    return kex_prelude___(a, b);
}

static int is_range(Value value) {
    return is_kind(value, TAGGED) && kex_part(value, 0) == atom_named("Range");
}

// intrinsic prelude.items/1
Value kex_prelude_items(Value value) {
    if (!is_range(value)) {
        fail("the items of a value of this type cannot be listed yet");
    }
    return kex_range_items(value);
}

// intrinsic prelude.to/Showable/3
Value kex_prelude_to_Showable(Value value, Value type, Value shows) {
    (void)shows;
    if (!is_integer(value) || !is_kind(type, TAGGED) ||
        !equal(kex_part(type, 1), kex_string("String", 6))) {
        fail("a value of this type cannot be converted yet");
    }
    const Value just = kex_tagged(2);
    kex_set_part(just, 0, atom_named("Just"));
    kex_set_part(just, 1, kex_kex_show(value));
    return just;
}

// intrinsic io.inspect_plain/1
Value kex_io_inspect_plain(Value value) {
    if (is_kind(value, STRING)) {
        fail("a String cannot be shown as written yet");
    }
    return kex_kex_show(value);
}

// intrinsic fun.patternMismatch/2
Value kex_fun_patternMismatch(Value where, Value value) {
    const char* got = "runtime error: pattern mismatch — got ";
    const Value message = kex_tuple(3);
    kex_set_part(message, 0, where);
    kex_set_part(message, 1, kex_string(got, (int64_t)strlen(got)));
    kex_set_part(message, 2, kex_io_inspect_plain(value));
    return kex_value_error(kex_join(message));
}

// ── Output ──────────────────────────────────────────────────────────────────

// intrinsic io.print/1
Value kex_io_print(Value value) {
    const Object* text = object_of(kex_kex_show(value));
    fwrite(text->bytes, 1, (size_t)text->count, stdout);
    return UNIT;
}

// intrinsic io.printLine/1
Value kex_io_printLine(Value value) {
    kex_io_print(value);
    putchar('\n');
    return UNIT;
}

// ── A program ───────────────────────────────────────────────────────────────

void kex_start(void) {
    TRUE_ATOM = atom_named("true");
    FALSE_ATOM = atom_named("false");
    NONE = atom_named("None");
    UNIT = atom_named("Kex.Unit");
    NIL = atom_named("[]");
    EMPTY_MAP = atom_named("#{}");
}

void kex_finish(void) {
    fflush(stdout);
}
