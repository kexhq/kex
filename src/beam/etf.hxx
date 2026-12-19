#pragma once
// ETF (External Term Format) encoder/decoder — the subset needed for
// KexI chunk payloads. Represents Erlang terms as a C++ variant tree.
#include <cstdint>
#include <gmpxx.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace kex::beam {

struct EtfError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Throws EtfError when the stack is nearly spent (src/common/stack_guard.hxx):
// called once per level by whatever decodes a term, so a file nested past
// what the stack holds reads as the corrupt file it is.
auto ensureStackForDecoding() -> void;

struct Term;

// The atoms Erlang spells booleans with.
inline const std::string kTrueAtom = "true";
inline const std::string kFalseAtom = "false";
using TermPtr = std::shared_ptr<Term>;

struct Term {
    struct Atom {
        std::string name;
    };
    struct Int {
        int64_t value;
    };
    struct BigInt {
        mpz_class value;
    };
    struct Float {
        double value;
    };
    struct Bin {
        std::vector<uint8_t> data;
    };
    struct Tuple {
        std::vector<TermPtr> elements;
    };
    struct List {
        std::vector<TermPtr> elements;
    }; // proper list (nil tail)
    struct Map {
        std::vector<std::pair<TermPtr, TermPtr>> pairs;
    };
    struct Nil {};

    std::variant<Atom, Int, BigInt, Float, Bin, Tuple, List, Map, Nil> value;

    static auto atom(std::string name) -> TermPtr;
    // `true` / `false`, the atoms Erlang spells booleans with.
    static auto boolean(bool value) -> TermPtr;
    static auto integer(int64_t v) -> TermPtr;
    static auto integer(mpz_class v) -> TermPtr;
    static auto floating(double v) -> TermPtr;
    static auto binary(std::vector<uint8_t> data) -> TermPtr;
    static auto binary(const std::string& s) -> TermPtr;
    static auto tuple(std::vector<TermPtr> elems) -> TermPtr;
    static auto list(std::vector<TermPtr> elems) -> TermPtr;
    static auto map(std::vector<std::pair<TermPtr, TermPtr>> pairs) -> TermPtr;
    static auto nil() -> TermPtr;

    auto isAtom() const -> bool;
    auto isAtom(const std::string& name) const -> bool;
    auto asAtom() const -> const std::string&;
    auto asInt() const -> int64_t;
    auto asBigInt() const -> const mpz_class&;
    auto asFloat() const -> double;
    auto asBinary() const -> const std::vector<uint8_t>&;
    auto asBinaryStr() const -> std::string;
    auto asTuple() const -> const std::vector<TermPtr>&;
    auto asList() const -> const std::vector<TermPtr>&;

    auto mapGet(const std::string& key) const -> TermPtr;
};

auto encodeEtf(const TermPtr& term) -> std::vector<uint8_t>;
auto decodeEtf(const std::vector<uint8_t>& bytes) -> TermPtr;
auto decodeEtf(const uint8_t* data, size_t len) -> TermPtr;

// Forward-only SAX reader over ETF bytes: parses straight into the
// caller's structs with no intermediate tree. The interface cache
// (3c) reads through this; the tree codec above stays for encode and
// the KexI path. Any malformed input throws EtfError, exactly the
// exception the tree walk's callers already translate to "corrupt".
class SaxReader {
public:
    SaxReader(const uint8_t* data, size_t len);
    ~SaxReader();
    // Struct openers. Tuples carry their arity; lists their count
    // (NIL reads as an empty list with no tail to close).
    auto beginTuple() -> size_t;
    auto beginList() -> size_t;
    auto endList() -> void;
    // Scalars. readInt accepts the integer tags plus a big that fits
    // int64 (mirroring the tree decoder); anything else throws.
    auto readAtom() -> std::string;
    // An atom that must be `true` or `false`; anything else is `false`.
    auto readBool() -> bool;
    auto readInt() -> int64_t;
    auto readBinary() -> std::string;
    // Tag peeks (never consume; false past the end).
    auto nextIsTuple() const -> bool;
    auto nextIsAtom() const -> bool;

private:
    struct Cursor;
    std::unique_ptr<Cursor> m_cursor;
};

} // namespace kex::beam
