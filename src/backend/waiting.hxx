#pragma once
// What of a program may wait for a message or a time, for a target where
// waiting gives the thread back and goes on later. Only that compiles to
// something that can stop in the middle; the rest stays plain, and fast.
//
// A function that calls a block waits only where the block does, so it has two
// versions: one for blocks that do not wait, and one for any.
#include "whole_program.hxx"

#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace kex::backend {

// What the runtime says of its intrinsics, each `name/arity`.
struct WaitingIntrinsics {
    std::set<std::string> waits;  // whatever they are given
    std::set<std::string> blocks; // where a block they are given does
    std::set<std::string> keeps;  // never: the block they are given runs later
};

class Waiting {
public:
    Waiting(const WholeProgram& program, const WaitingIntrinsics& intrinsics);

    // Whether the program has anything that waits.
    auto any() const -> bool {
        return m_any;
    }
    // Whether the program uses this version of a function, by `name/arity`.
    auto uses(const std::string& function, bool waiting) const -> bool {
        return !m_any ? !waiting : m_used.contains({function, waiting});
    }
    // Whether this call, in such a version of its function, is of something that
    // waits, or this block waits.
    auto waits(const void* node, bool waiting) const -> bool {
        return m_waiting[waiting ? 1 : 0].contains(node);
    }

private:
    // What is known of a name: whether a block that waits may be in it, and the
    // block itself where it is one written here.
    struct Known {
        bool waits = false;
        const ir::Lambda* block = nullptr;
    };
    using Names = std::map<std::string, Known>;

    auto findCallers(const WholeProgram& program) -> void;
    auto walk(const ir::FunDef& function, bool waiting) -> bool;
    auto walk(const ir::Expr& e, Names names) -> bool;
    auto walkMatch(const auto& match, const Names& names) -> bool;
    auto walkCall(const ir::Call& call, const Names& names) -> bool;
    auto known(const ir::Expr& e, const Names& names) const -> Known;
    auto note(const void* node, bool waits) -> bool;
    auto use(const WholeProgram& program) -> void;

    const WaitingIntrinsics& m_intrinsics;
    std::unordered_map<std::string, const ir::FunDef*> m_functions;
    // Those that call a block they may have been given.
    std::set<std::string> m_callers;
    // Those that wait whatever they are given.
    std::set<std::string> m_always;
    // Those given a block that waits somewhere, and as which argument.
    std::set<std::pair<std::string, std::size_t>> m_given;
    // Blocks given such a block themselves.
    std::unordered_set<const ir::Lambda*> m_fed[2];
    // Whether a block that waits is kept in a value, so that any may be one.
    bool m_isKept = false;
    bool m_any = false;
    std::unordered_set<const void*> m_waiting[2];
    std::set<std::pair<std::string, bool>> m_used;

    // Where the walk is.
    bool m_inWaiting = false;
    bool m_changed = false;
    std::multiset<std::pair<std::string, std::size_t>> m_locals;
};

} // namespace kex::backend
