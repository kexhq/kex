#pragma once
// Lowering IR as bytes (ETF terms), for IR that must outlive the process that
// lowered it: the standard library's functions a caller may copy with its
// block in place (passes/specialize.hxx) or inline (passes/simplify.hxx). The
// bytes are read back by the same toolchain that wrote them; any other format
// throws.
//
// A compile uses a handful of a table's functions, often none, so a table
// keeps each function encoded apart and decodes one the first time it is
// looked up: reading a table decodes none of them.
#include "ir.hxx"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace kex::ir {

auto encodeFunctionTable(const std::vector<FunDef>& functions) -> std::vector<uint8_t>;

class FunctionTable {
public:
    FunctionTable() = default;
    // The table `encodeFunctionTable` wrote; throws on another format.
    explicit FunctionTable(const std::vector<uint8_t>& bytes);

    // `name/arity`, decoded now if this is its first lookup, or null. The
    // function lives as long as the table.
    auto find(const std::string& name, int arity) -> const FunDef*;

private:
    using Key = std::pair<std::string, int>;
    std::map<Key, std::vector<uint8_t>> m_encoded;
    std::map<Key, FunDef> m_decoded;
};

// Tables by the module that defines their functions.
using ForeignFunctions = std::map<std::string, FunctionTable>;

// Where a pass looks up another module's functions: `load` runs the first
// time one is looked up, not when it is set, so a compile that looks up none
// reads nothing. Safe to use from several threads.
class ForeignFunctionSource {
public:
    auto set(std::function<ForeignFunctions()> load) -> void;
    // `module:name/arity`, or null; also null when `load` threw (an older
    // runtime, a broken file), which only loses what the table would give.
    auto find(const std::string& module, const std::string& name, int arity) -> const FunDef*;

private:
    std::mutex m_mutex;
    bool m_loaded = false;
    std::function<ForeignFunctions()> m_load;
    ForeignFunctions m_tables;
};

} // namespace kex::ir
