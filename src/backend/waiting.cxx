#include "waiting.hxx"

#include "../ir/walk.hxx"

#include <algorithm>
#include <deque>
#include <functional>

namespace kex::backend {

namespace {

auto keyOf(const std::string& name, std::size_t arity) -> std::string {
    return name + "/" + std::to_string(arity);
}

auto isIntrinsic(const ir::Call& call) -> bool {
    return call.module == kIntrinsic;
}

// The `name/arity` of what a call is of. The name of an intrinsic may have its
// arity already; a function's, as `to/Showable`, may have a slash of its own.
auto calledBy(const ir::Call& call) -> std::string {
    return isIntrinsic(call) && call.name.find('/') != std::string::npos
               ? call.name
               : keyOf(call.name, call.args.size());
}

// Calls `f` on `e` and all in it, the blocks too.
auto each(const ir::Expr& e, const std::function<void(const ir::Expr&)>& f) -> void {
    f(e);
    ir::forEachChild(e, [&](const ir::ExprPtr& child) {
        if (child) {
            each(*child, f);
        }
    });
}

auto eachIn(const ir::FunDef& function, const std::function<void(const ir::Expr&)>& f) -> void {
    for (const auto& clause : function.clauses) {
        if (clause.guard && *clause.guard) {
            each(**clause.guard, f);
        }
        each(*clause.body, f);
    }
}

} // namespace

Waiting::Waiting(const WholeProgram& program, const WaitingIntrinsics& intrinsics)
    : m_intrinsics(intrinsics) {
    for (const auto& function : program.functions) {
        m_functions.emplace(
            keyOf(function.name, static_cast<std::size_t>(function.arity)), &function);
        eachIn(function, [&](const ir::Expr& e) {
            const auto* call = std::get_if<ir::Call>(&e.node);
            m_any = m_any ||
                    (call && isIntrinsic(*call) && m_intrinsics.waits.contains(calledBy(*call)));
        });
    }
    if (!m_any) {
        return;
    }
    findCallers(program);
    // What waits makes its callers wait, so this goes on until nothing changes.
    do {
        m_changed = false;
        for (const auto& [key, function] : m_functions) {
            if (walk(*function, false) && m_always.insert(key).second) {
                m_changed = true;
            }
            walk(*function, true);
        }
    } while (m_changed);
    use(program);
}

auto Waiting::findCallers(const WholeProgram& program) -> void {
    for (bool more = true; more;) {
        more = false;
        for (const auto& function : program.functions) {
            const auto key = keyOf(function.name, static_cast<std::size_t>(function.arity));
            if (m_callers.contains(key)) {
                continue;
            }
            bool calls = false;
            eachIn(function, [&](const ir::Expr& e) {
                if (const auto* call = std::get_if<ir::Call>(&e.node)) {
                    const auto called = calledBy(*call);
                    calls = calls || (isIntrinsic(*call) ? m_intrinsics.blocks.contains(called) ||
                                                               m_intrinsics.keeps.contains(called)
                                                         : m_callers.contains(called));
                }
                calls = calls || std::holds_alternative<ir::CallIndirect>(e.node);
            });
            if (calls) {
                m_callers.insert(key);
                more = true;
            }
        }
    }
}

auto Waiting::note(const void* node, bool waits) -> bool {
    if (waits && m_waiting[m_inWaiting ? 1 : 0].insert(node).second) {
        m_changed = true;
    }
    return waits;
}

auto Waiting::known(const ir::Expr& e, const Names& names) const -> Known {
    if (const auto* name = std::get_if<ir::Var>(&e.node)) {
        const auto found = names.find(name->name);
        return found == names.end() ? Known{m_isKept, nullptr} : found->second;
    }
    if (const auto* block = std::get_if<ir::Lambda>(&e.node)) {
        return {waits(block, m_inWaiting), block};
    }
    if (const auto* converted = std::get_if<ir::Convert>(&e.node)) {
        return known(*converted->value, names);
    }
    if (const auto* list = std::get_if<ir::MakeList>(&e.node)) {
        return {
            std::ranges::any_of(
                list->elements, [&](const auto& element) { return known(*element, names).waits; }),
            nullptr};
    }
    return {m_isKept && !std::holds_alternative<ir::Lit>(e.node), nullptr};
}

namespace {

auto bindNames(const ir::Pattern& pattern, const std::function<void(const std::string&)>& bind)
    -> void {
    if (!pattern.name.empty()) {
        bind(pattern.name);
    }
    for (const auto& part : pattern.args) {
        bindNames(*part, bind);
    }
}

} // namespace

auto Waiting::walk(const ir::FunDef& function, bool waiting) -> bool {
    m_inWaiting = waiting;
    const auto key = keyOf(function.name, static_cast<std::size_t>(function.arity));
    bool waits = false;
    for (const auto& clause : function.clauses) {
        Names names;
        for (std::size_t i = 0; i < clause.params.size(); i++) {
            const bool mayBeGiven = m_isKept || (waiting && m_given.contains({key, i}));
            bindNames(*clause.params[i], [&](const std::string& name) {
                names[name] = {mayBeGiven, nullptr};
            });
        }
        if (clause.guard && *clause.guard) {
            waits = walk(**clause.guard, names) || waits;
        }
        waits = walk(*clause.body, std::move(names)) || waits;
    }
    return waits;
}

auto Waiting::walkMatch(const auto& match, const Names& names) -> bool {
    bool waits = false;
    for (const auto& clause : match.clauses) {
        auto inner = names;
        for (const auto& pattern : clause.patterns) {
            bindNames(
                *pattern, [&](const std::string& name) { inner[name] = {m_isKept, nullptr}; });
        }
        if (clause.guard && *clause.guard) {
            waits = walk(**clause.guard, inner) || waits;
        }
        waits = walk(*clause.body, std::move(inner)) || waits;
    }
    return waits;
}

auto Waiting::walkCall(const ir::Call& call, const Names& names) -> bool {
    std::size_t given = 0;
    for (const auto& arg : call.args) {
        given += known(*arg, names).waits ? 1 : 0;
    }
    const bool isGiven = given > 0;
    const auto called = calledBy(call);
    const bool keeps = isIntrinsic(call) && m_intrinsics.keeps.contains(called);
    if (isGiven && !keeps) {
        // A block beside it may be given it: a statement, and the blocks in it.
        for (const auto& arg : call.args) {
            const auto [waits, block] = known(*arg, names);
            if (block && given > (waits ? 1 : 0) &&
                m_fed[m_inWaiting ? 1 : 0].insert(block).second) {
                m_changed = true;
            }
        }
    }
    if (isIntrinsic(call)) {
        if (isGiven && !keeps && !m_intrinsics.blocks.contains(called)) {
            m_changed = m_changed || !m_isKept;
            m_isKept = true;
        }
        return m_intrinsics.waits.contains(called) ||
               (isGiven && m_intrinsics.blocks.contains(called));
    }
    if (m_locals.contains({call.name, call.args.size()})) {
        return false;
    }
    if (isGiven) {
        for (std::size_t i = 0; i < call.args.size(); i++) {
            if (known(*call.args[i], names).waits) {
                m_changed = m_given.insert({called, i}).second || m_changed;
            }
        }
        if (!m_callers.contains(called)) {
            m_changed = m_changed || !m_isKept;
            m_isKept = true;
        }
    }
    return m_always.contains(called) || (isGiven && m_callers.contains(called));
}

auto Waiting::walk(const ir::Expr& e, Names names) -> bool {
    if (const auto* let = std::get_if<ir::Let>(&e.node)) {
        const bool waits = walk(*let->value, names);
        names[let->name] = known(*let->value, names);
        return walk(*let->body, std::move(names)) || waits;
    }
    if (const auto* block = std::get_if<ir::Lambda>(&e.node)) {
        const bool mayBeGiven = m_isKept || m_fed[m_inWaiting ? 1 : 0].contains(block);
        for (const auto& param : block->params) {
            names[param] = {mayBeGiven, nullptr};
        }
        // Swapped, and not copied: a `LetRec` around it has its place in there.
        decltype(m_locals) outer;
        outer.swap(m_locals);
        note(block, walk(*block->body, std::move(names)));
        outer.swap(m_locals);
        return false;
    }
    if (const auto* local = std::get_if<ir::LetRec>(&e.node)) {
        const auto bound = m_locals.insert({local->name, local->params.size()});
        auto inner = names;
        for (const auto& param : local->params) {
            inner[param] = {m_isKept, nullptr};
        }
        const bool waits = walk(*local->funBody, std::move(inner));
        const bool goesOn = walk(*local->contBody, std::move(names));
        m_locals.erase(bound);
        return waits || goesOn;
    }
    bool waits = false;
    const auto inside = [&](const ir::ExprPtr& child) {
        waits = (child && walk(*child, names)) || waits;
    };
    if (const auto* match = std::get_if<ir::Match>(&e.node)) {
        std::ranges::for_each(match->subjects, inside);
        return walkMatch(*match, names) || waits;
    }
    if (const auto* trying = std::get_if<ir::TryCatch>(&e.node)) {
        inside(trying->body);
        return walkMatch(*trying, names) || waits;
    }
    ir::forEachChild(e, inside);
    if (const auto* call = std::get_if<ir::Call>(&e.node)) {
        return note(call, walkCall(*call, names)) || waits;
    }
    if (const auto* call = std::get_if<ir::CallIndirect>(&e.node)) {
        return note(call, known(*call->callee, names).waits) || waits;
    }
    const auto keep = [&](const std::vector<ir::ExprPtr>& parts) {
        for (const auto& part : parts) {
            if (!m_isKept && known(*part, names).waits) {
                m_isKept = true;
                m_changed = true;
            }
        }
    };
    if (const auto* made = std::get_if<ir::Construct>(&e.node)) {
        keep(made->args);
    } else if (const auto* tuple = std::get_if<ir::MakeTuple>(&e.node)) {
        keep(tuple->elements);
    }
    return waits;
}

// Which versions the program's `main`, and what the runtime calls, reach.
auto Waiting::use(const WholeProgram& program) -> void {
    std::deque<std::pair<std::string, bool>> pending;
    const auto reach = [&](const std::string& key, bool waiting) {
        const std::pair version{key, waiting || m_always.contains(key)};
        if (m_functions.contains(key) && m_used.insert(version).second) {
            pending.push_back(version);
        }
    };
    reach(keyOf(program.main, static_cast<std::size_t>(program.mainArity)), false);
    for (const auto& [_, shape] : program.shapes) {
        reach(keyOf(shape.show, 1), false);
        reach(keyOf(shape.compare, 2), false);
        reach(keyOf(shape.fromNumber, 2), false);
    }
    reach(keyOf(program.layouts, 0), false);
    while (!pending.empty()) {
        const auto [key, waiting] = pending.front();
        pending.pop_front();
        eachIn(*m_functions.at(key), [&, waiting = waiting](const ir::Expr& e) {
            if (const auto* call = std::get_if<ir::Call>(&e.node); call && !isIntrinsic(*call)) {
                reach(calledBy(*call), waits(call, waiting));
            }
        });
    }
}

} // namespace kex::backend
