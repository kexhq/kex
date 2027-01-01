#include "backend.hxx"
#include "conversions.hxx"
#include "emitting.hxx"

#include "../common/well_known.hxx"
#include "../ir/clone.hxx"
#include "../ir/lower_internal.hxx"
#include "../ir/lower.hxx"
#include "../ir/module_passes.hxx"
#include "../ir/walk.hxx"

#include <algorithm>
#include <cctype>
#include <deque>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace kex::backend {

namespace {

using ir::Call;
using ir::Expr;
using ir::ExprPtr;

auto expr(auto node) -> ExprPtr {
    auto out = std::make_unique<Expr>();
    out->node = std::move(node);
    return out;
}

// Where BEAM looks functions up by their names.
constexpr std::string_view kRuntimeIo = "kex_io";

auto cloneFunction(const ir::FunDef& function) -> ir::FunDef {
    ir::FunDef copy;
    copy.name = function.name;
    copy.arity = function.arity;
    copy.isCollisionDispatcher = function.isCollisionDispatcher;
    for (const auto& clause : function.clauses) {
        ir::FunClause cloned;
        for (const auto& param : clause.params) {
            cloned.params.push_back(ir::clonePattern(*param));
        }
        if (clause.guard && *clause.guard) {
            cloned.guard = ir::cloneExpr(**clause.guard);
        }
        if (clause.test && *clause.test) {
            cloned.test = ir::cloneExpr(**clause.test);
        }
        cloned.body = ir::cloneExpr(*clause.body);
        cloned.result = clause.result;
        copy.clauses.push_back(std::move(cloned));
    }
    return copy;
}

auto atomText(const ExprPtr& e) -> const std::string* {
    const auto* literal = e ? std::get_if<ir::Lit>(&e->node) : nullptr;
    return literal && literal->kind == ir::LitKind::Atom ? &literal->text : nullptr;
}

// The name a runtime call has as an intrinsic: `kex_intrinsic_range:bounds`
// is `range.bounds`, `kex_prelude:showValue` is `prelude.showValue`.
auto intrinsicName(const std::string& module, const std::string& name) -> std::string {
    std::string_view shown = module;
    for (const std::string_view prefix : {"kex_intrinsic_", "kex_", "Kex."}) {
        if (shown.starts_with(prefix)) {
            shown.remove_prefix(prefix.size());
            break;
        }
    }
    return std::string(shown) + "." + name;
}

class Gatherer {
public:
    Gatherer(
        const std::vector<ir::Module>& modules,
        const LibraryFunctions& library,
        const Backend& backend)
        : m_library(library), m_target(backend.name()), m_intrinsics(backend.intrinsics()) {
        for (const auto& module : modules) {
            for (const auto& function : module.functions) {
                m_own[{module.name, function.name, function.arity}] = &function;
            }
            for (const auto& shape : module.shapes) {
                m_shapes.try_emplace({shape.tag, shape.arity}, &shape);
            }
        }
    }

    auto run(const std::string& entry, int mainArity) -> WholeProgram {
        WholeProgram program;
        program.main = reach(entry, "main", mainArity);
        program.mainArity = mainArity;
        while (const auto next = nextFunction()) {
            const auto& [module, function] = *next;
            auto copy = cloneFunction(*function);
            copy.name = module + ":" + function->name;
            m_module = module;
            m_picksByType = function->isCollisionDispatcher &&
                            !m_own.contains({module, function->name, function->arity});
            for (auto& clause : copy.clauses) {
                if (clause.test) {
                    unsupported("a clause's test", m_target);
                }
                if (clause.guard && *clause.guard) {
                    neutralize(*clause.guard);
                }
                neutralize(clause.body);
            }
            program.functions.push_back(std::move(copy));
        }
        if (!m_missing.empty()) {
            std::string all;
            for (const auto& missing : m_missing) {
                all += (all.empty() ? "" : ", ") + missing;
            }
            unsupported(all, m_target);
        }
        program.shapes = std::move(m_made);
        convertTypes(program.functions);
        if (convertTypes(program.functions) != 0) {
            throw std::logic_error("the types of the program's values do not agree");
        }
        return program;
    }

private:
    struct Key {
        std::string module;
        std::string name;
        int arity;
        auto operator<=>(const Key&) const = default;
    };

    using Function = std::pair<std::string, const ir::FunDef*>;

    // The next one to gather: those only some type's values reach come last.
    auto nextFunction() -> std::optional<Function> {
        while (m_pending.empty() && !m_perType.empty()) {
            m_onlyPerType = true;
            const auto [key, function] = m_perType.front();
            m_perType.pop_front();
            if (m_reached.insert(key).second) {
                return Function{key.module, function};
            }
        }
        if (m_pending.empty()) {
            return std::nullopt;
        }
        auto next = m_pending.front();
        m_pending.pop_front();
        return next;
    }

    // Whether what is being gathered may never run: a library function that picks one
    // by the type of a value reaches that of every type there is, `put` of a
    // file too where the program has only maps. What the backend lacks for it
    // ends the program where it is called, and does not refuse it.
    auto mayNeverRun() const -> bool {
        return m_onlyPerType || m_picksByType;
    }

    // The full name of a function of the program or the library, which is
    // gathered too, or empty.
    auto reach(const std::string& module, const std::string& name, int arity) -> std::string {
        const auto full = module + ":" + name;
        const Key key{module, name, arity};
        if (m_reached.contains(key)) {
            return full;
        }
        const ir::FunDef* function = nullptr;
        if (const auto own = m_own.find(key); own != m_own.end()) {
            function = own->second;
        } else if (const auto* found = m_library(module, name, arity)) {
            auto& alone = m_libraryPrepared[key];
            function = alone ? alone : alone = prepared(module, *found);
        }
        if (!function) {
            return {};
        }
        if (mayNeverRun()) {
            m_perType.emplace_back(key, function);
        } else {
            m_reached.insert(key);
            m_pending.emplace_back(module, function);
        }
        return full;
    }

    // A value the program makes: how it shows is part of the program, and so is
    // what its type's own `showValue` and `compare` reach.
    auto made(const std::string& tag, int arity) -> void {
        const auto found = m_shapes.find({tag, arity});
        if (found == m_shapes.end() || m_made.contains(found->first)) {
            return;
        }
        const auto& shape = *found->second;
        auto& kept = m_made[found->first];
        kept.shape = &shape;
        // Whatever makes it, it is there to be shown and compared.
        const bool picksByType = std::exchange(m_picksByType, false);
        const auto own = [&](const std::string& name, int arity) -> std::string {
            const auto function = shape.functions.find(name);
            return function == shape.functions.end() ? std::string{}
                                                     : reachOwn(function->second, arity);
        };
        kept.show = own(names::kShowValueFunction, 1);
        kept.compare = own(names::kCompareFunction, 2);
        m_picksByType = picksByType;
    }

    // `reach`, for a function of a type's own, in the first module that has it.
    auto reachOwn(const ir::ValueShape::Function& function, int arity) -> std::string {
        for (const auto& module : function.modules) {
            if (auto full = reach(module, function.name, arity); !full.empty()) {
                return full;
            }
        }
        return {};
    }

    // A call of the function called `args[1]` of whatever type the value
    // `args[0]` is of, with the list `args[2]` of the other arguments. BEAM looks
    // it up by its name when the program runs. Here every type is known, so it is
    // a choice between those that have such a function, and `otherwise` for a
    // value of any other. `overload` spells the types of the parameters where the
    // type has several of the name, and `context` is what a foul one may take
    // after the arguments.
    auto
    picked(const Call& call, const std::string& overload, const ExprPtr& context, ExprPtr otherwise)
        -> ExprPtr {
        const auto& value = call.args[0];
        const auto* name = std::get_if<ir::Lit>(&call.args[1]->node);
        const auto* list = std::get_if<ir::MakeList>(&call.args[2]->node);
        if (!name || !list || list->rest) {
            return otherwise;
        }
        const auto arity = static_cast<int>(list->elements.size()) + 1;
        // What the program's own types need is refused as any other of its code.
        const bool picksByType = std::exchange(m_picksByType, false);
        ir::Match match;
        match.subjects.push_back(ir::cloneExpr(*value));
        for (const auto& [_, shape] : m_shapes) {
            const auto function = shape->functions.find(name->text);
            if (function == shape->functions.end()) {
                continue;
            }
            std::string full;
            if (!overload.empty()) {
                full = reachOwn(
                    {ir::detail::mangleReceiverSignature(name->text, {shape->owner, overload}),
                     function->second.modules},
                    arity);
            }
            if (full.empty()) {
                full = reachOwn(function->second, arity);
            }
            const bool takesContext = full.empty() && context;
            if (takesContext) {
                full = reachOwn(function->second, arity + 1);
            }
            if (full.empty()) {
                continue;
            }
            std::vector<ExprPtr> args;
            args.push_back(ir::cloneExpr(*value));
            for (const auto& each : list->elements) {
                args.push_back(ir::cloneExpr(*each));
            }
            if (takesContext) {
                args.push_back(ir::cloneExpr(*context));
            }
            const auto count = static_cast<int>(args.size());
            ir::MatchClause clause;
            // A value without fields is an atom.
            clause.patterns.push_back(
                shape->arity == 0 ? ir::atomPattern(shape->tag)
                                  : ir::constructorPattern(shape->tag, shape->arity));
            clause.body = expr(Call{"", std::move(full), count, std::move(args), call.tail});
            match.clauses.push_back(std::move(clause));
        }
        m_picksByType = picksByType;
        if (match.clauses.empty()) {
            return otherwise;
        }
        ir::MatchClause rest;
        rest.patterns.push_back(std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Wild}));
        rest.body = std::move(otherwise);
        match.clauses.push_back(std::move(rest));
        return expr(std::move(match));
    }

    // A library function as recorded has had no pass run over it.
    auto prepared(const std::string& module, const ir::FunDef& function) -> const ir::FunDef* {
        auto& alone = m_prepared.emplace_back();
        alone.name = module;
        alone.functions.push_back(cloneFunction(function));
        ir::ModuleAnalysisManager analyses;
        ir::ClauseTestsPass().run(alone, analyses);
        return &alone.functions.front();
    }

    auto has(const std::string& intrinsic, int arity) const -> bool {
        return m_intrinsics.contains(intrinsic + "/" + std::to_string(arity));
    }

    // Ends the program for what the backend lacks.
    auto failure(const std::string& what) -> ExprPtr {
        std::vector<ExprPtr> message;
        message.push_back(
            ir::lit(
                ir::LitKind::String,
                "the " + m_target + " backend does not support " + what + " yet"));
        return intrinsic("value.error", std::move(message), {});
    }

    auto intrinsic(const std::string& name, std::vector<ExprPtr> args, const std::string& site)
        -> ExprPtr {
        const auto arity = static_cast<int>(args.size());
        if (!has(name, arity)) {
            const auto spelled = "`" + name + "/" + std::to_string(arity) + "`";
            if (mayNeverRun()) {
                return failure(spelled);
            }
            // Reported together, by `run`.
            m_missing.insert(spelled + (site.empty() ? "" : " (" + site + ")"));
        }
        Call call;
        call.module = kIntrinsic;
        // `list.join/1` and `list.join/2`: neither language has both by one name.
        // `prelude.to/Showable/3` is another function than `prelude.to/2`.
        const bool shared =
            std::ranges::count_if(m_intrinsics, [&](const std::string& each) {
                return each.starts_with(name + "/") && each.rfind('/') == name.size();
            }) > 1;
        call.name = shared ? name + "/" + std::to_string(arity) : name;
        call.arity = arity;
        call.args = std::move(args);
        return expr(std::move(call));
    }

    // A call of `module:name`, wherever its code is: the program's own,
    // what the runtime defines for itself, else the library's IR; else the runtime's intrinsics lack it.
    auto resolved(
        const std::string& module,
        const std::string& name,
        std::vector<ExprPtr> args,
        bool tail,
        const std::string& site) -> ExprPtr {
        const auto arity = static_cast<int>(args.size());
        const auto shown = intrinsicName(module, name);
        // The program's own first: its file may be called `range.kex`.
        if (m_own.contains({module, name, arity}) || !has(shown, arity)) {
            if (auto full = reach(module, name, arity); !full.empty()) {
                return expr(Call{"", std::move(full), arity, std::move(args), tail});
            }
        }
        return intrinsic(shown, std::move(args), site);
    }

    auto neutralize(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (mayNeverRun()) {
            const auto lacking = std::visit(
                [](const auto& node) -> std::string {
                    if constexpr (Unsupported<std::decay_t<decltype(node)>>) {
                        return described(node);
                    } else {
                        return {};
                    }
                },
                e->node);
            if (!lacking.empty()) {
                e = failure(lacking);
                return;
            }
        }
        // A local function's name is called where it is bound.
        const auto* local = std::get_if<ir::LetRec>(&e->node);
        const auto bound =
            local ? m_locals.insert({local->name, local->params.size()}) : m_locals.end();
        ir::forEachChild(*e, [&](ExprPtr& child) { neutralize(child); });
        if (local) {
            m_locals.erase(bound);
        }
        if (const auto* value = std::get_if<ir::Construct>(&e->node)) {
            made(value->tag, static_cast<int>(value->args.size()));
        } else if (const auto* tag = atomText(e)) {
            made(*tag, 0);
        }
        auto* call = std::get_if<Call>(&e->node);
        if (!call || (call->module.empty() && m_locals.contains({call->name, call->args.size()}))) {
            return;
        }
        // The summary of a spec's results: there are none, since every other
        // part of a spec is refused.
        if (call->module == "kex_test" && call->name == "maybe_print_summary") {
            e = ir::litUnit();
            return;
        }
        if (call->module == names::kErlangBifModule) {
            e = operation(std::move(*call));
            return;
        }
        if (call->module == kRuntimeIo && call->name == "dispatch_function") {
            const auto* overload =
                call->args.size() == 4 ? std::get_if<ir::Lit>(&call->args[3]->node) : nullptr;
            e = picked(
                *call, overload ? overload->text : "", nullptr,
                failure("this stand-in for a capability"));
            return;
        }
        if (call->module == kRuntimeIo && call->name == "call_field_or_fail" &&
            call->args.size() == 5) {
            std::vector<ExprPtr> args;
            for (const auto& each : call->args) {
                args.push_back(ir::cloneExpr(*each));
            }
            e = picked(
                *call, "", call->args[4],
                resolved(call->module, call->name, std::move(args), call->tail, call->faultSite));
            return;
        }
        const auto module = call->module.empty() ? m_module : call->module;
        e = resolved(module, call->name, std::move(call->args), call->tail, call->faultSite);
    }

    // What an Erlang function lowering chose means, for those that are not yet
    // operations of the IR.
    auto operation(Call call) -> ExprPtr {
        const auto arity = call.args.size();
        if (call.name == "integer_to_binary" && arity == 1) {
            return intrinsic("integer.text", std::move(call.args), call.faultSite);
        }
        // The message of a failure, put together of its parts.
        if (call.name == "iolist_to_binary" && arity == 1) {
            if (auto* parts = std::get_if<ir::MakeList>(&call.args[0]->node);
                parts && !parts->rest) {
                return expr(ir::Intrinsic{ir::Op::Join, std::move(parts->elements), {}});
            }
        }
        if (call.name == "make_fun" && arity == 3) {
            const auto* module = atomText(call.args[0]);
            const auto* name = atomText(call.args[1]);
            const auto* count = std::get_if<ir::Lit>(&call.args[2]->node);
            if (module && name && count && count->kind == ir::LitKind::Int) {
                return reference(*module, *name, std::stoi(count->text), call.faultSite);
            }
        }
        return intrinsic("value." + call.name, std::move(call.args), call.faultSite);
    }

    // A named function as a value.
    auto reference(
        const std::string& module, const std::string& name, int arity, const std::string& site)
        -> ExprPtr {
        ir::Lambda lambda;
        std::vector<ExprPtr> args;
        for (int i = 0; i < arity; i++) {
            lambda.params.push_back("arg" + std::to_string(i));
            args.push_back(ir::var(lambda.params.back()));
        }
        lambda.body = resolved(module, name, std::move(args), true, site);
        lambda.ownReturnScope = true;
        return expr(std::move(lambda));
    }

    const LibraryFunctions& m_library;
    std::string m_target;
    const std::set<std::string>& m_intrinsics;
    std::map<Key, const ir::FunDef*> m_own;
    std::set<Key> m_reached;
    // The shapes of the types the program declares, and those of its values.
    std::map<std::pair<std::string, int>, const ir::ValueShape*> m_shapes;
    std::map<std::pair<std::string, int>, ProgramShape> m_made;
    std::set<std::string> m_missing;
    std::deque<Function> m_pending;
    // Those that only a value of some type reaches.
    std::deque<std::pair<Key, const ir::FunDef*>> m_perType;
    bool m_onlyPerType = false;
    // Whether the function being gathered is one of the library that picks one by
    // the type of a value.
    bool m_picksByType = false;
    std::map<Key, const ir::FunDef*> m_libraryPrepared;
    std::deque<ir::Module> m_prepared;
    std::string m_module;
    // The local functions in scope, with how many arguments each takes.
    std::multiset<std::pair<std::string, std::size_t>> m_locals;
};

} // namespace

auto intrinsicsIn(std::string_view runtimeSource) -> std::set<std::string> {
    constexpr std::string_view marker = "// intrinsic ";
    std::set<std::string> found;
    std::istringstream lines{std::string(runtimeSource)};
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with(marker)) {
            found.insert(line.substr(marker.size()));
        }
    }
    return found;
}

auto intrinsicIdentifier(const std::string& name) -> std::string {
    std::string out;
    for (const char c : name) {
        out += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
    }
    return out;
}

auto shapeOf(const ir::Intrinsic& test, const std::string& target) -> Shape {
    const auto* tag = std::get_if<ir::Lit>(&test.args[1]->node);
    const auto* size = std::get_if<ir::Lit>(&test.args[2]->node);
    if (!tag || tag->kind != ir::LitKind::Atom || !size || size->kind != ir::LitKind::Int) {
        unsupported("a test for a record that is not written out", target);
    }
    return {tag->text, std::stoi(size->text) - 1};
}

auto unsupported(const std::string& what, const std::string& target) -> void {
    throw ir::LowerError(diag::Code::UnsupportedByBackend, {{"what", what}, {"backend", target}});
}

auto gather(
    const std::vector<ir::Module>& modules, const LibraryFunctions& library, const Backend& backend)
    -> WholeProgram {
    if (modules.empty() || !modules.front().hasMain) {
        unsupported("a program without `main`", backend.name());
    }
    return Gatherer(modules, library, backend).run(modules.front().name, modules.front().mainArity);
}

} // namespace kex::backend
