#include "hoist_arith_checks.hxx"
#include "../runtime_modules.hxx"
#include "../erlang_operations.hxx"

#include "../clone.hxx"
#include "../walk.hxx"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace kex::ir {

namespace {

constexpr const char* kTwinSuffix = "__checked";

using Key = std::pair<std::string, int>;

auto keyOf(const FunDef& fn) -> Key {
    return {fn.name, fn.arity};
}

auto mayOverflow(const Intrinsic& in) -> bool {
    return !in.overflowSite.empty() &&
           (in.op == Op::Add || in.op == Op::Sub || in.op == Op::Mul || in.op == Op::Div);
}

// Whether `e` holds an op that may overflow outside any block: a block keeps
// its own tries, as it may run after the function has answered.
auto overflowsOutsideBlocks(const Expr& e) -> bool {
    if (std::holds_alternative<Lambda>(e.node)) {
        return false;
    }
    if (const auto* in = std::get_if<Intrinsic>(&e.node); in && mayOverflow(*in)) {
        return true;
    }
    return anyChild(e, [](const ExprPtr& c) { return overflowsOutsideBlocks(*c); });
}

// A `rescue` or an early return: a node whose answer to a raise is not the
// function's own.
auto catchesOrLeaves(const Expr& e) -> bool {
    if (std::holds_alternative<TryCatch>(e.node) || std::holds_alternative<Return>(e.node) ||
        std::holds_alternative<TryThrow>(e.node)) {
        return true;
    }
    return anyChild(e, [](const ExprPtr& c) { return catchesOrLeaves(*c); });
}

// Erlang's functions that compute an answer from their arguments alone: no
// message, process, clock or other state, and no function value to call.
const std::set<std::string> kErlangComputing = {
    "element",
    "setelement",
    "length",
    "hd",
    "tl",
    "abs",
    "float",
    "trunc",
    "round",
    "floor",
    "ceil",
    "band",
    "bor",
    "bxor",
    "bnot",
    "bsl",
    "bsr",
    "xor",
    "max",
    "min",
    "error",
    "throw",
    "byte_size",
    "bit_size",
    "map_get",
    "map_size",
    "is_map_key",
    "integer_to_binary",
    "integer_to_list",
    "float_to_binary",
    "float_to_list",
    "binary_to_list",
    "list_to_binary",
    "iolist_to_binary",
    "atom_to_binary",
    "binary_part",
    "make_tuple",
    "append_element",
    "tuple_to_list",
    "list_to_tuple"};

// The runtime's functions that only compute, by module; an empty set takes
// every function of the module.
const std::map<std::string, std::set<std::string>> kRuntimeComputing = {
    {"math", {}},
    {runtime::kNumber, {}},
    {runtime::kMath, {}},
    {runtime::kRange, {"bounds", "step", "first", "last", "make"}},
    {runtime::kFunctions, {"patternMismatch", "located"}},
    {runtime::kValues, {"inspect_plain"}}};

auto operatorName(const std::string& name) -> bool {
    return !name.empty() && !std::isalpha(static_cast<unsigned char>(name.front()));
}

auto computingCall(const Call& call) -> bool {
    const auto [home, name] = erlangFunction(call);
    if (home == names::kErlangBifModule) {
        return operatorName(name) || name.starts_with("is_") || kErlangComputing.contains(name);
    }
    const auto module = kRuntimeComputing.find(call.module);
    return module != kRuntimeComputing.end() &&
           (module->second.empty() || module->second.contains(name));
}

// Whether `e` only computes, given the local functions known to: every call
// goes to one of them or to a computing Erlang or runtime function, and it
// calls no function value and receives no message. `local` collects the
// local functions it calls.
auto computes(const Expr& e, std::set<Key>& local) -> bool {
    if (std::holds_alternative<CallIndirect>(e.node) || std::holds_alternative<Receive>(e.node)) {
        return false;
    }
    if (const auto* call = std::get_if<Call>(&e.node)) {
        if (call->module.empty()) {
            local.insert({call->name, call->arity});
        } else if (!computingCall(*call)) {
            return false;
        }
    }
    bool all = true;
    forEachChild(e, [&](const ExprPtr& c) { all = all && (!c || computes(*c, local)); });
    return all;
}

// Calls `f` on every local call in `e`, with whether it is in tail position.
// A block's body counts as a tail: the block may be the next turn of a loop.
template <typename F>
auto forEachLocalCall(Expr& e, bool tail, F&& f) -> void {
    std::visit(
        [&](auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, Call>) {
                if (n.module.empty()) {
                    f(n, tail);
                }
                for (auto& a : n.args) {
                    forEachLocalCall(*a, false, f);
                }
            } else if constexpr (std::is_same_v<T, Let>) {
                forEachLocalCall(*n.value, false, f);
                forEachLocalCall(*n.body, tail, f);
            } else if constexpr (std::is_same_v<T, Seq>) {
                for (std::size_t i = 0; i < n.exprs.size(); ++i) {
                    forEachLocalCall(*n.exprs[i], tail && i + 1 == n.exprs.size(), f);
                }
            } else if constexpr (std::is_same_v<T, Match>) {
                for (auto& s : n.subjects) {
                    forEachLocalCall(*s, false, f);
                }
                for (auto& c : n.clauses) {
                    if (c.guard) {
                        forEachLocalCall(**c.guard, false, f);
                    }
                    forEachLocalCall(*c.body, tail, f);
                }
            } else if constexpr (std::is_same_v<T, Lambda>) {
                forEachLocalCall(*n.body, true, f);
            } else if constexpr (std::is_same_v<T, LetRec>) {
                forEachLocalCall(*n.funBody, true, f);
                forEachLocalCall(*n.contBody, tail, f);
            } else {
                // Anything else answers what its children give it, or ends:
                // a child in tail position here is counted as one, which
                // keeps more copies as they were, never fewer.
                forEachChild(e, [&](ExprPtr& c) {
                    if (c) {
                        forEachLocalCall(*c, tail, f);
                    }
                });
            }
        },
        e.node);
}

template <typename F>
auto forEachLocalCall(FunDef& fn, F&& f) -> void {
    for (auto& clause : fn.clauses) {
        if (clause.guard && *clause.guard) {
            forEachLocalCall(**clause.guard, false, f);
        }
        forEachLocalCall(*clause.body, true, f);
    }
}

// The module's functions that only compute (computes), assumed so until a
// call shows otherwise, so a recursion keeps its answer.
auto computingFunctions(const Module& module, std::map<Key, std::set<Key>>& callees)
    -> std::set<Key> {
    std::set<Key> computing;
    for (const auto& fn : module.functions) {
        bool only = true;
        auto& calls = callees[keyOf(fn)];
        for (const auto& clause : fn.clauses) {
            only = only && computes(*clause.body, calls) &&
                   (!clause.guard || !*clause.guard || computes(**clause.guard, calls));
        }
        if (only) {
            computing.insert(keyOf(fn));
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = computing.begin(); it != computing.end();) {
            const auto& calls = callees[*it];
            const bool callsOther = std::ranges::any_of(
                calls, [&](const Key& callee) { return !computing.contains(callee); });
            if (callsOther) {
                it = computing.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    return computing;
}

} // namespace

auto hoistArithChecks(Module& module) -> void {
    std::map<Key, std::size_t> index;
    for (std::size_t i = 0; i < module.functions.size(); ++i) {
        index[keyOf(module.functions[i])] = i;
    }
    std::map<Key, std::set<Key>> callees;
    const auto computing = computingFunctions(module, callees);
    // The local functions `from` may run, itself included.
    const auto reach = [&](const Key& from) {
        std::set<Key> seen{from};
        std::vector<Key> todo{from};
        while (!todo.empty()) {
            const auto at = todo.back();
            todo.pop_back();
            for (const auto& next : callees[at]) {
                if (seen.insert(next).second) {
                    todo.push_back(next);
                }
            }
        }
        return seen;
    };

    std::set<Key> hoisted;
    for (const auto& fn : module.functions) {
        if (fn.exported || fn.arithChecks != ArithChecks::PerRun ||
            !computing.contains(keyOf(fn))) {
            continue;
        }
        bool overflows = false;
        bool leaves = false;
        for (const auto& clause : fn.clauses) {
            overflows = overflows || overflowsOutsideBlocks(*clause.body);
            leaves = leaves || catchesOrLeaves(*clause.body);
        }
        if (overflows && !leaves) {
            hoisted.insert(keyOf(fn));
        }
    }
    // A tail call into a copy from a function the copy may run again: in a
    // try it would no longer be a tail call, and the stack would grow by a
    // frame on every turn.
    for (auto& fn : module.functions) {
        forEachLocalCall(fn, [&](Call& call, bool tail) {
            const Key callee{call.name, call.arity};
            if (!tail || !hoisted.contains(callee) || callee == keyOf(fn)) {
                return;
            }
            if (reach(callee).contains(keyOf(fn))) {
                hoisted.erase(callee);
            }
        });
    }
    if (hoisted.empty()) {
        return;
    }

    std::set<std::string> names;
    for (const auto& fn : module.functions) {
        names.insert(fn.name);
    }
    std::map<Key, std::string> twins;
    std::vector<FunDef> made;
    for (const auto& key : hoisted) {
        auto& fn = module.functions[index.at(key)];
        auto name = fn.name + kTwinSuffix;
        while (names.contains(name)) {
            name += "_";
        }
        names.insert(name);
        twins[key] = name;
        FunDef twin;
        twin.name = name;
        twin.arity = fn.arity;
        twin.exported = false;
        twin.isFreeFunction = fn.isFreeFunction;
        twin.declaringModule = fn.declaringModule;
        twin.arithChecks = ArithChecks::Checked;
        for (const auto& clause : fn.clauses) {
            FunClause copy;
            for (const auto& p : clause.params) {
                copy.params.push_back(clonePattern(*p));
            }
            if (clause.guard && *clause.guard) {
                copy.guard = cloneExpr(**clause.guard);
            }
            copy.body = cloneExpr(*clause.body);
            copy.result = clause.result;
            twin.clauses.push_back(std::move(copy));
        }
        // The twin's turns are its own: checked to the end.
        forEachLocalCall(twin, [&](Call& call, bool) {
            if (call.name == fn.name && call.arity == fn.arity) {
                call.name = name;
            }
        });
        fn.arithChecks = ArithChecks::Bare;
        made.push_back(std::move(twin));
    }
    for (auto& twin : made) {
        module.functions.push_back(std::move(twin));
    }
    for (auto& fn : module.functions) {
        forEachLocalCall(fn, [&](Call& call, bool) {
            const Key callee{call.name, call.arity};
            const auto twin = twins.find(callee);
            if (twin != twins.end() && callee != keyOf(fn)) {
                call.checkedTwin = twin->second;
            }
        });
    }
}

} // namespace kex::ir
