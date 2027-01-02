#include "backend.hxx"
#include "block_returns.hxx"
#include "conversions.hxx"
#include "emitting.hxx"
#include "inner_loops.hxx"
#include "list_loops.hxx"

#include "../common/mangle.hxx"
#include "../common/version.hxx"
#include "../common/well_known.hxx"
#include "../ir/clone.hxx"
#include "../ir/primitives.hxx"
#include "../ir/runtime_modules.hxx"
#include "../ir/lower_internal.hxx"
#include "../ir/lower.hxx"
#include "../ir/module_passes.hxx"
#include "../ir/walk.hxx"

#include <algorithm>
#include <cctype>
#include <deque>
#include <map>
#include <optional>
#include <ranges>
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

// Tags of the library's types, with how many fields.
using Tags = std::vector<std::pair<std::string, int>>;

const Tags kFileReasons = {{"FS.NotFound", 0}, {"FS.PermissionDenied", 0}, {"FS.IsDirectory", 0},
                           {"FS.Exists", 0},   {"FS.NotEmpty", 0},         {"FS.Other", 1}};

auto withReasons(Tags tags) -> Tags {
    tags.insert(tags.end(), kFileReasons.begin(), kFileReasons.end());
    return tags;
}

const Tags kHandle = {{"FileHandle", 2}};
const Tags kFeed = {{"Feed", 1}};
const Tags kProcess = {{"Process", 1}};
const Tags kStream = {{"Stream", 1}};
const Tags kReadErrors = {{"ReadFailed", 0}, {"InvalidUtf8", 1}};

// Those that read how the types are declared (`Gatherer::layouts`).
const std::set<std::string> kReadLayouts = {"type.fieldsOf",       "type.fieldLayoutsOf",
                                            "type.constructorsOf", "type.constructorLayoutsOf",
                                            "type.construct",      "type.constructVariant"};

// What an intrinsic makes of the library's, which no code of the program does.
const std::map<std::string, Tags> kMadeBy = {
    {"type.ofValue", {{"Type", 3}}},
    {"string.fromBytes", kReadErrors},
    {"random.secureBytes", {{"Binary", 1}}},
    {"json.decode", {{"JSON.Null", 0}}},
    {"json.decodeCommented", {{"JSON.Null", 0}}},
    {"binary.fromBytes", {{"Binary", 1}}},
    {"binary.fromHex", {{"Binary", 1}}},
    {"binary.fromBase64", {{"Binary", 1}}},
    {"regex.compile", {{"Regex.Regex", 1}, {"Regex.RegexError", 3}}},
    {"regex.tag", {{"Regex.Regex", 1}}},
    {"regex.validate", {{"Regex.Regex", 1}}},
    {"regex.matches", {{"Regex.Match", 2}}},
    {"regex.scan", {{"Regex.Match", 2}}},
    {"regex.replace", {{"Regex.Match", 2}}},
    {"file.read", withReasons({{"FS.ReadFailed", 2}, {"FS.InvalidUtf8", 2}})},
    {"file.readBytes", withReasons({{"Binary", 1}, {"FS.ReadFailed", 2}})},
    {"file.write", withReasons({{"FS.WriteFailed", 2}})},
    {"file.writeBytes", withReasons({{"FS.WriteFailed", 2}})},
    {"file.open", withReasons({{"FileHandle", 2}, {"FS.OpenFailed", 2}})},
    {"io.stdin", kHandle},
    {"io.stdout", kHandle},
    {"io.stderr", kHandle},
    {"io.prompt", kReadErrors},
    {"filehandle.readLine", kReadErrors},
    {"filehandle.readChar", kReadErrors},
    {"filehandle.read", kReadErrors},
    {"filehandle.readBytes", {{"Binary", 1}, {"ReadFailed", 0}}},
    {"filehandle.getChunk", {{"Binary", 1}, {"ReadFailed", 0}}},
    {"filehandle.put", {{"WriteFailed", 1}}},
    {"filehandle.seek", {{"ReadFailed", 0}}},
    {"filehandle.reset", {{"ReadFailed", 0}}},
    {"feed.empty", kFeed},
    {"feed.elements", kFeed},
    {"feed.map", kFeed},
    {"feed.filter", kFeed},
    {"feed.drop", kFeed},
    {"feed.toStream", kStream},
    {"stream.empty", kStream},
    {"stream.generate", kStream},
    {"stream.map", kStream},
    {"stream.filter", kStream},
    {"stream.drop", kStream},
    {"stream.toFeed", kFeed},
    {"filehandle.feed", kFeed},
    {"file.feed", withReasons({{"Feed", 1}})},
    {"file.info", kFileReasons},
    {"process.await", {{"timeout", 0}, {"exit", 0}}},
    {"process.self", kProcess},
    {"process.serve",
     {{"Server", 2},
      {"Process", 1},
      {"Concluded", 0},
      {"Shutdown", 0},
      {"Crashed", 1},
      {"Crash", 1}}},
    {"process.server_call",
     {{"Sender", 1},
      {"MessageError.Timeout", 0},
      {"MessageError.NoProcess", 0},
      {"MessageError.ServerCrashed", 0}}},
    {"process.flatten_slot", {{"SlotError.Refused", 1}, {"SlotError.Failed", 1}}},
    {"process.delivery", {{"Delivery", 1}}},
    {"process.sendAfter", {{"Timer", 1}}},
    {"process.mockTimer", {{"Timer", 1}}},
    {"process.watch", {{"Watch", 1}}},
    {"process.watchSender", {{"Watch", 1}}},
    {"process.monitor", {{"Reference", 1}, {"Process", 1}}},
    {"process.serverOf", {{"Server", 2}}},
    {"supervisor.start", kProcess},
    {"shared.named", {{"Shared", 1}}},
    {"value.spawn", kProcess},
    {"task.start", {{"Process", 1}, {"Reference", 1}}},
    {"file.canonical", withReasons({{"FS.ReadFailed", 2}})},
    {"directory.create", kFileReasons},
    {"directory.createPrivate", kFileReasons},
    {"directory.delete", kFileReasons},
    {"directory.deleteAll", kFileReasons},
    {"directory.list", kFileReasons},
    {"directory.files", kFileReasons},
    {"directory.directories", kFileReasons},
    {"file.append", kFileReasons},
    {"file.size", kFileReasons},
    {"file.delete", kFileReasons},
    {"file.copy", kFileReasons},
    {"file.rename", kFileReasons},
    {"file.changeMode", kFileReasons},
};

// The tags of the values the runtimes make on their own, with how many fields.
const std::set<std::pair<std::string, int>> kMadeAnyway = {
    {"true", 0},  {"false", 0},   {ir::litUnitName, 0}, {"None", 0}, {"Less", 0},
    {"Equal", 0}, {"Greater", 0}, {"Just", 1},          {"Ok", 1},   {"Error", 1},
    {"Char", 1},  {"Range", 2},   {"Range", 3},         {"atom", 0}, {"bool", 0},
    {"char", 0},  {"float", 0},   {"integer", 0},       {"list", 0}, {"map", 0},
    {"none", 0},  {"other", 0},   {"string", 0},        {"tuple", 0}};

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

// Whether `module` is one that each backend's runtime defines, not Kex code.
auto isOfRuntime(const std::string& module) -> bool {
    return ir::runtime::categoryOf(module) || module == ir::runtime::kValues ||
           module == ir::runtime::kTests || module == ir::primitives::kModule ||
           module == ir::primitives::kMapModule || module == ir::primitives::kListModule;
}

// What the runtimes file the functions of `module` under.
auto shownModule(const std::string& module) -> std::string {
    if (const auto category = ir::runtime::categoryOf(module)) {
        return *category;
    }
    static const std::map<std::string, std::string> others = {
        {ir::primitives::kMapModule, "maps"},
        {ir::primitives::kListModule, "lists"},
        {ir::runtime::kValues, "io"},
        {ir::runtime::kTests, "test"}};
    if (const auto found = others.find(module); found != others.end()) {
        return found->second;
    }
    std::string_view shown = module;
    for (const std::string_view prefix : {"kex_", "Kex."}) {
        if (shown.starts_with(prefix)) {
            shown.remove_prefix(prefix.size());
            break;
        }
    }
    return std::string(shown);
}

// The name a runtime call has as an intrinsic: `bounds` of the category `range`
// is `range.bounds`, `kex_prelude:showValue` is `prelude.showValue`.
auto intrinsicName(const std::string& module, const std::string& name) -> std::string {
    return shownModule(module) + "." + name;
}

// The runtime's function `name` of processes, called with `args`.
auto processCall(const std::string& name, std::vector<ExprPtr> args = {}) -> ExprPtr {
    Call call;
    call.module = ir::runtime::kProcess;
    call.name = name;
    call.arity = static_cast<int>(args.size());
    call.args = std::move(args);
    return expr(std::move(call));
}

auto sequence(ExprPtr first, ExprPtr second) -> ExprPtr {
    ir::Seq seq;
    seq.exprs.push_back(std::move(first));
    seq.exprs.push_back(std::move(second));
    return expr(std::move(seq));
}

// A `receive` as a loop, called `name`, over the messages that are there. It
// takes out the first that a clause matches, and passes over the others, which
// stay for the next `receive`. `hasMessage` waits for one, and is false once the
// time is up.
auto mailboxLoop(ir::Receive receive, const std::string& name) -> ExprPtr {
    ir::Match message;
    message.subjects.push_back(processCall("message"));
    for (auto& clause : receive.clauses) {
        ir::MatchClause taken;
        auto pattern = std::move(clause.pattern);
        if (receive.senderVar) {
            auto sender = std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Var});
            sender->name = *receive.senderVar;
            auto pair = std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Tuple});
            pair->args.push_back(std::move(sender));
            pair->args.push_back(std::move(pattern));
            pattern = std::move(pair);
        }
        taken.patterns.push_back(std::move(pattern));
        taken.guard = std::move(clause.guard);
        taken.body = sequence(processCall("take"), std::move(clause.body));
        message.clauses.push_back(std::move(taken));
    }
    ir::MatchClause passed;
    passed.patterns.push_back(std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Wild}));
    passed.body = sequence(processCall("skip"), expr(Call{"", name, 0, {}, true}));
    message.clauses.push_back(std::move(passed));

    ir::Match waited;
    waited.subjects.push_back(processCall("hasMessage"));
    ir::MatchClause found;
    found.patterns.push_back(ir::atomPattern("true"));
    found.body = expr(std::move(message));
    waited.clauses.push_back(std::move(found));
    ir::MatchClause late;
    late.patterns.push_back(std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Wild}));
    late.body =
        receive.afterBody ? std::move(*receive.afterBody) : ir::lit(ir::LitKind::None, "none");
    waited.clauses.push_back(std::move(late));

    std::vector<ExprPtr> timeout;
    timeout.push_back(
        receive.timeout ? std::move(*receive.timeout) : ir::lit(ir::LitKind::Atom, "infinity"));
    return sequence(
        processCall("expect", std::move(timeout)),
        expr(ir::LetRec{name, {}, expr(std::move(waited)), expr(Call{"", name, 0, {}, true})}));
}

class Gatherer {
public:
    Gatherer(const std::vector<ir::Module>& modules, const Library& library, const Backend& backend)
        : m_library(library),
          m_target(backend.name()),
          m_backend(backend.constructor()),
          m_intrinsics(backend.intrinsics()) {
        for (const auto& module : modules) {
            for (const auto& function : module.functions) {
                m_own[{module.name, function.name, function.arity}] = &function;
            }
            for (const auto& [owner, hooks] : module.servingHooks) {
                m_hooks[owner].insert(hooks.begin(), hooks.end());
            }
            for (const auto& shape : module.shapes) {
                declare(shape, true);
            }
        }
        for (const auto& shape : library.shapes) {
            declare(shape, false);
        }
    }

    auto run(const std::string& entry, int mainArity) -> WholeProgram {
        WholeProgram program;
        program.main = reach(entry, "main", mainArity);
        program.mainArity = mainArity;
        do {
            gatherReached(program);
        } while (choose() || release() || describeTypes());
        if (m_readsLayouts) {
            program.functions.push_back(layouts());
            program.layouts = program.functions.back().name;
        }
        dropHeld();
        for (auto& [_, choice] : m_choices) {
            program.functions.push_back(std::move(choice.function));
        }
        if (!m_missing.empty()) {
            std::string all;
            for (const auto& missing : m_missing) {
                all += (all.empty() ? "" : ", ") + missing;
            }
            unsupported(all, m_target);
        }
        program.shapes = std::move(m_made);
        program.splitsGraphemes = m_splitsGraphemes;
        buildListsInLoops(program.functions);
        writeBlockReturns(program.functions);
        liftInnerLoops(program.functions);
        convertTypes(program.functions);
        if (convertTypes(program.functions) != 0) {
            throw std::logic_error("the types of the program's values do not agree");
        }
        return program;
    }

private:
    // Describes the types the program may ask about that are not described yet:
    // its own, and the library's that it makes values of or names, which those of
    // a described type's fields are. Whether there were any.
    auto describeTypes() -> bool {
        if (!m_readsLayouts) {
            return false;
        }
        if (std::exchange(m_makesByName, false)) {
            // Only what makes values asks for the defaults.
            m_describesDefaults = true;
            m_described.clear();
            m_layouts.clear();
        }
        bool more = false;
        m_picksByType = true;
        for (const auto& [owner, type] : m_types) {
            const bool isMet = type.isOwn || m_texts.contains(owner) ||
                               m_texts.contains(type.shapes.front()->type) ||
                               std::ranges::any_of(type.shapes, [&](const auto* shape) {
                                   return m_seen.contains({shape->tag, shape->arity});
                               });
            if (!isMet || !m_described.insert(owner).second) {
                continue;
            }
            auto layout = layoutOf(owner, type.shapes);
            neutralize(layout);
            m_layouts.push_back(std::move(layout));
            for (const auto* shape : type.shapes) {
                // By its name, any of them may be made.
                if (m_describesDefaults) {
                    made(shape->tag, shape->arity);
                }
            }
            more = true;
        }
        m_picksByType = false;
        return more;
    }

    // `("record", "Point", [("x", type, optional, hasDefault, { default })])`, and for a
    // type with constructors `("sum", "Shape", [("Circle", [type], "Shapes.Circle")])`.
    auto layoutOf(const std::string& owner, const std::vector<const ir::ValueShape*>& shapes) const
        -> ExprPtr {
        if (shapes.front()->fields) {
            return tuple(text("record"), text(owner), list(fieldsOf(*shapes.front())));
        }
        std::vector<ExprPtr> constructors;
        for (const auto* shape : shapes) {
            std::vector<ExprPtr> types;
            for (const auto& type : shape->types) {
                types.push_back(ir::typeLiteral(type));
            }
            constructors.push_back(
                tuple(text(shape->shown), list(std::move(types)), text(shape->tag)));
        }
        return tuple(text("sum"), text(owner), list(std::move(constructors)));
    }

    // Gives the runtime every type described.
    auto layouts() -> ir::FunDef {
        ir::FunDef function;
        function.name = "types:layouts";
        ir::FunClause clause;
        clause.body = list(std::move(m_layouts));
        function.clauses.push_back(std::move(clause));
        return function;
    }

    auto fieldsOf(const ir::ValueShape& shape) const -> std::vector<ExprPtr> {
        std::vector<ExprPtr> fields;
        for (std::size_t i = 0; i < shape.fields->size(); i++) {
            const auto& name = (*shape.fields)[i];
            auto given = ir::lit(ir::LitKind::None, "none");
            if (shape.defaulted[i] && m_describesDefaults) {
                std::vector<ExprPtr> args;
                args.push_back(ir::lit(ir::LitKind::Atom, shape.tag));
                args.push_back(ir::lit(ir::LitKind::Atom, name));
                ir::Lambda lambda;
                lambda.body = expr(
                    Call{shape.defaultsModule, names::kRecordDefaultFunction, 2, std::move(args)});
                lambda.ownReturnScope = true;
                given = expr(std::move(lambda));
            }
            const auto& type = shape.types[i];
            fields.push_back(tuple(
                text(name), ir::typeLiteral(type), ir::litBool(type.name == names::kOptionalType),
                ir::litBool(shape.defaulted[i]), std::move(given)));
        }
        return fields;
    }

    static auto text(const std::string& written) -> ExprPtr {
        return ir::lit(ir::LitKind::String, written);
    }

    static auto list(std::vector<ExprPtr> items) -> ExprPtr {
        return expr(ir::MakeList{std::move(items), std::nullopt});
    }

    static auto tuple(auto... items) -> ExprPtr {
        std::vector<ExprPtr> parts;
        (parts.push_back(std::move(items)), ...);
        return expr(ir::MakeTuple{std::move(parts)});
    }

    // The functions reached so far, and what they reach.
    auto gatherReached(WholeProgram& program) -> void {
        while (const auto next = nextFunction()) {
            const auto& [module, function] = *next;
            auto copy = cloneFunction(*function);
            copy.name = module + ":" + function->name;
            m_module = module;
            m_fromLibrary = !m_own.contains({module, function->name, function->arity});
            m_picksByType = function->isCollisionDispatcher && m_fromLibrary;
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
    }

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
        } else if (const auto* found = m_library.function(module, name, arity)) {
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
    // what its type's own `showValue`, `compare` and `fromNumber` reach.
    auto made(const std::string& tag, int arity) -> void {
        m_seen.emplace(tag, arity);
        const auto found = m_shapes.find({tag, arity});
        if (found == m_shapes.end() || m_made.contains(found->first)) {
            return;
        }
        const auto& shape = *found->second.shape;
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
        kept.fromNumber = own(names::kFromNumberFunction, 2);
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

    // A shape a type of the program's declares, or one of the library's.
    struct Declared {
        const ir::ValueShape* shape;
        bool isOwn;
    };

    struct DeclaredType {
        bool isOwn;
        // A record's one, or one for each constructor in order.
        std::vector<const ir::ValueShape*> shapes;
    };

    auto declare(const ir::ValueShape& shape, bool isOwn) -> void {
        m_shapes.try_emplace({shape.tag, shape.arity}, Declared{&shape, isOwn});
        // The program's own come first. Nobody can name a value of the runtime's.
        if (shape.shown.empty()) {
            return;
        }
        auto& type = m_types.try_emplace(shape.owner, DeclaredType{isOwn, {}}).first->second;
        if (type.isOwn == isOwn && std::ranges::none_of(type.shapes, [&](const auto* each) {
                return each->tag == shape.tag && each->arity == shape.arity;
            })) {
            type.shapes.push_back(&shape);
        }
    }

    // What a call names that BEAM finds a function for when the program runs.
    struct Lookup {
        std::string name;
        // The types of its parameters, where a type has several of the name.
        std::string overload;
        // How many arguments it is given, the value it is a function of first.
        int arity = 0;
        // Whether a field of the value may hold it. A foul one then may take a
        // context after its arguments, and the last parameters of the choice are
        // the call's place and that context.
        bool orField = false;
        auto operator<=>(const Lookup&) const = default;
    };

    // A function that makes such a call: every type is known here, so it chooses
    // between those that have the function.
    struct Choice {
        ir::FunDef function;
        std::set<std::pair<std::string, int>> considered;
    };

    // The call for `args`: the value, the function's name, a list of the other
    // arguments and, of `orField`, the place and the context.
    auto chosen(Call call, const std::string& overload, bool orField) -> ExprPtr {
        auto* list = std::get_if<ir::MakeList>(&call.args[2]->node);
        const auto* name = std::get_if<ir::Lit>(&call.args[1]->node);
        if (!name || !list || list->rest) {
            return failure("a function whose name is worked out");
        }
        Lookup lookup{name->text, overload, static_cast<int>(list->elements.size()) + 1, orField};
        std::vector<ExprPtr> args;
        args.push_back(std::move(call.args[0]));
        std::ranges::move(list->elements, std::back_inserter(args));
        if (orField) {
            args.push_back(std::move(call.args[3]));
            args.push_back(std::move(call.args[4]));
        }
        const auto count = static_cast<int>(args.size());
        const auto [found, added] = m_choices.try_emplace(std::move(lookup));
        auto& function = found->second.function;
        if (added) {
            function = choiceFor(found->first, count);
        }
        return expr(Call{"", function.name, count, std::move(args), call.tail});
    }

    // One that has no type to choose yet.
    auto choiceFor(const Lookup& lookup, int count) -> ir::FunDef {
        ir::FunDef function;
        function.name = "choose:" + lookup.name + (lookup.orField ? ":field" : "") +
                        (lookup.overload.empty() ? "" : ":" + lookup.overload);
        function.arity = count;
        ir::FunClause clause;
        for (int i = 0; i < count; i++) {
            auto param = std::make_unique<ir::Pattern>();
            param->kind = ir::PatKind::Var;
            param->name = argument(i);
            clause.params.push_back(std::move(param));
        }
        ir::MatchClause otherwise;
        otherwise.patterns.push_back(std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Wild}));
        if (lookup.orField) {
            std::vector<ExprPtr> rest;
            for (int i = 1; i < lookup.arity; i++) {
                rest.push_back(ir::var(argument(i)));
            }
            std::vector<ExprPtr> args;
            args.push_back(ir::var(argument(0)));
            args.push_back(ir::lit(ir::LitKind::String, lookup.name));
            args.push_back(expr(ir::MakeList{std::move(rest), std::nullopt}));
            args.push_back(ir::var(argument(lookup.arity)));
            args.push_back(ir::var(argument(lookup.arity + 1)));
            otherwise.body = intrinsic("io.call_field_or_fail", std::move(args), {});
        } else {
            otherwise.body = failure("this stand-in for a capability");
        }
        ir::Match match;
        match.subjects.push_back(ir::var(argument(0)));
        match.clauses.push_back(std::move(otherwise));
        clause.body = expr(std::move(match));
        function.clauses.push_back(std::move(clause));
        return function;
    }

    static auto argument(int index) -> std::string {
        return "arg" + std::to_string(index);
    }

    // Has each choice consider the types of the values made so far. Whether
    // that may have reached another function.
    auto choose() -> bool {
        bool more = false;
        m_onlyPerType = false;
        for (auto& [lookup, choice] : m_choices) {
            for (const auto& [key, _] : m_made) {
                if (!choice.considered.insert(key).second) {
                    continue;
                }
                const auto& declared = m_shapes.at(key);
                // One of the library's may be made where the program never looks.
                m_picksByType = !declared.isOwn;
                if (auto body = implementation(lookup, *declared.shape)) {
                    ir::MatchClause clause;
                    clause.patterns.push_back(
                        key.second == 0 ? ir::atomPattern(key.first)
                                        : ir::constructorPattern(key.first, key.second));
                    clause.body = std::move(body);
                    auto& match = std::get<ir::Match>(choice.function.clauses.front().body->node);
                    match.clauses.insert(match.clauses.end() - 1, std::move(clause));
                    more = true;
                }
            }
        }
        m_picksByType = false;
        return more;
    }

    // The call of the shape's own function, or null for a type without one.
    auto implementation(const Lookup& lookup, const ir::ValueShape& shape) -> ExprPtr {
        const auto function = shape.functions.find(lookup.name);
        if (function == shape.functions.end()) {
            return nullptr;
        }
        std::string full;
        if (!lookup.overload.empty()) {
            full = reachOwn(
                {ir::detail::mangleReceiverSignature(lookup.name, {shape.owner, lookup.overload}),
                 function->second.modules},
                lookup.arity);
        }
        if (full.empty()) {
            full = reachOwn(function->second, lookup.arity);
        }
        const bool takesContext = full.empty() && lookup.orField;
        if (takesContext) {
            full = reachOwn(function->second, lookup.arity + 1);
        }
        if (full.empty()) {
            return nullptr;
        }
        std::vector<ExprPtr> args;
        for (int i = 0; i < lookup.arity; i++) {
            args.push_back(ir::var(argument(i)));
        }
        if (takesContext) {
            args.push_back(ir::var(argument(lookup.arity + 1)));
        }
        const auto count = static_cast<int>(args.size());
        return expr(Call{"", std::move(full), count, std::move(args), true});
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
        return intrinsic("value.fail", std::move(message), {});
    }

    // The toolchain's own version: what compiles the program knows it.
    auto version() -> ExprPtr {
        ir::MakeTuple parts;
        for (const auto part : {kVersionMajor, kVersionMinor, kVersionPatch}) {
            parts.elements.push_back(ir::lit(ir::LitKind::Int, std::to_string(part)));
        }
        if (*kGitRevision) {
            ir::Construct revision;
            revision.tag = "Just";
            revision.args.push_back(ir::lit(ir::LitKind::String, kGitRevision));
            parts.elements.push_back(expr(std::move(revision)));
        } else {
            parts.elements.push_back(ir::lit(ir::LitKind::None, "none"));
        }
        return expr(std::move(parts));
    }

    auto intrinsic(const std::string& name, std::vector<ExprPtr> args, const std::string& site)
        -> ExprPtr {
        const auto arity = static_cast<int>(args.size());
        m_readsLayouts = m_readsLayouts || kReadLayouts.contains(name);
        m_makesByName =
            m_makesByName ||
            (!m_describesDefaults && (name == "type.construct" || name == "type.constructVariant"));
        if (name == "kex.backend") {
            auto tag = mangle::constructorTag(names::kBackendType, m_backend);
            made(tag, 0);
            return ir::lit(ir::LitKind::Atom, std::move(tag));
        }
        if (name == "kex.version" || name == "kex.versionPreRelease") {
            return name == "kex.version" ? version()
                                         : ir::lit(ir::LitKind::String, kVersionPreRelease);
        }
        m_splitsGraphemes =
            m_splitsGraphemes || name == "string.graphemes" || name == "string.graphemeCount";
        if (!has(name, arity)) {
            const auto spelled = "`" + name + "/" + std::to_string(arity) + "`";
            if (mayNeverRun()) {
                return failure(spelled);
            }
            // Reported together, by `run`.
            m_missing.insert(spelled + (site.empty() ? "" : " (" + site + ")"));
        }
        if (const auto makes = kMadeBy.find(name); makes != kMadeBy.end()) {
            for (const auto& [tag, fields] : makes->second) {
                made(tag, fields);
            }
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
        // A module written in Kex has all its functions here, so this one is
        // nowhere: lowering calls it for a value of a type it does not expect.
        // BEAM fails too, where such a call is run.
        const bool isKex = module == names::kPreludeModule ||
                           (module.starts_with(names::kStdlibModulePrefix) && !isOfRuntime(module));
        if (isKex && !has(shown, arity)) {
            std::vector<ExprPtr> message;
            message.push_back(
                ir::lit(ir::LitKind::String, site + "runtime error: undefined function: " + name));
            return intrinsic("value.fail", std::move(message), {});
        }
        return intrinsic(shown, std::move(args), site);
    }

    auto neutralize(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (auto* receive = std::get_if<ir::Receive>(&e->node)) {
            e = mailboxLoop(std::move(*receive), "receive:" + std::to_string(m_receives++));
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
        if (auto* test = std::get_if<ir::Intrinsic>(&e->node);
            test && test->op == ir::Op::IsTagged) {
            // The tag it asks for is not a value.
            neutralize(test->args[0]);
            return;
        }
        if (auto* match = std::get_if<ir::Match>(&e->node); match && m_fromLibrary) {
            for (auto& subject : match->subjects) {
                neutralize(subject);
            }
            for (std::size_t i = 0; i < match->clauses.size(); i++) {
                if (possible(match->clauses[i])) {
                    neutralize(match->clauses[i]);
                } else {
                    m_held.push_back({match, i, m_module, m_picksByType, m_onlyPerType, m_locals});
                }
            }
            return;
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
            m_texts.insert(*tag);
        } else if (const auto* literal = std::get_if<ir::Lit>(&e->node);
                   literal && literal->kind == ir::LitKind::String) {
            m_texts.insert(literal->text);
        }
        auto* call = std::get_if<Call>(&e->node);
        if (!call || (call->module.empty() && m_locals.contains({call->name, call->args.size()}))) {
            return;
        }
        if (call->module == ir::primitives::kModule) {
            e = operation(std::move(*call));
            return;
        }
        if (call->module == ir::runtime::kValues && call->name == "dispatch_function") {
            const auto* overload =
                call->args.size() == 4 ? std::get_if<ir::Lit>(&call->args[3]->node) : nullptr;
            e = chosen(std::move(*call), overload ? overload->text : "", false);
            return;
        }
        if (call->module == ir::runtime::kValues && call->name == "call_field_or_fail" &&
            call->args.size() == 5) {
            e = chosen(std::move(*call), "", true);
            return;
        }
        if (call->module == "code" && call->name == "ensure_loaded") {
            // Everything is there from the start.
            e = ir::lit(ir::LitKind::None, "none");
            return;
        }
        if (call->module == ir::runtime::kProcess && call->name == "spawnServing" &&
            call->args.size() == 4) {
            e = serving(std::move(*call));
            return;
        }
        const auto module = call->module.empty() ? m_module : call->module;
        const auto site = std::move(call->faultSite);
        e = resolved(module, call->name, std::move(call->args), call->tail && site.empty(), site);
        if (!site.empty()) {
            e = placed(std::move(e), site);
        }
    }

    // A call the program wrote at `site` that leads into the library: a failure
    // from there that names no place is given this one, as on BEAM.
    auto placed(ExprPtr call, const std::string& site) -> ExprPtr {
        const auto number = std::to_string(m_sites++);
        const auto outer = "outer site:" + number;
        const auto result = "placed:" + number;
        std::vector<ExprPtr> entered;
        entered.push_back(ir::lit(ir::LitKind::String, site));
        std::vector<ExprPtr> left;
        left.push_back(ir::var(outer));
        left.push_back(ir::var(result));
        return expr(
            ir::Let{
                outer,
                intrinsic("value.enter", std::move(entered), {}),
                expr(
                    ir::Let{
                        result,
                        std::move(call),
                        intrinsic("value.leave", std::move(left), {}),
                        {}}),
                {}});
    }

    auto neutralize(ir::MatchClause& clause) -> void {
        if (clause.guard) {
            neutralize(*clause.guard);
        }
        neutralize(clause.body);
    }

    // A clause of the library's for a value the program has not been seen to
    // make: `+` has one for each type there is, with all that it reaches. It is
    // gathered once such a value is made, and else left out.
    struct Held {
        ir::Match* match;
        std::size_t clause;
        // Where it is.
        std::string module;
        bool picksByType;
        bool onlyPerType;
        std::multiset<std::pair<std::string, std::size_t>> locals;
    };

    // Gathers the clauses held back that can match by now. Whether there were any.
    auto release() -> bool {
        auto held = std::exchange(m_held, {});
        bool any = false;
        for (auto& each : held) {
            auto& clause = each.match->clauses[each.clause];
            if (!possible(clause)) {
                m_held.push_back(std::move(each));
                continue;
            }
            m_fromLibrary = true;
            m_module = each.module;
            m_picksByType = each.picksByType;
            m_onlyPerType = each.onlyPerType;
            m_locals = std::move(each.locals);
            neutralize(clause);
            any = true;
        }
        m_locals.clear();
        m_picksByType = false;
        m_onlyPerType = false;
        return any;
    }

    auto dropHeld() -> void {
        std::map<ir::Match*, std::set<std::size_t>> dropped;
        for (const auto& held : m_held) {
            dropped[held.match].insert(held.clause);
        }
        for (const auto& [match, clauses] : dropped) {
            for (const auto clause : clauses | std::views::reverse) {
                match->clauses.erase(match->clauses.begin() + static_cast<std::ptrdiff_t>(clause));
            }
            if (match->clauses.empty()) {
                ir::MatchClause none;
                for (std::size_t i = 0; i < match->subjects.size(); i++) {
                    none.patterns.push_back(
                        std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Wild}));
                }
                none.body = failure("this value here");
                match->clauses.push_back(std::move(none));
            }
        }
    }

    // Whether the program may make a value with this tag and so many fields.
    auto makes(const std::string& tag, int fields) const -> bool {
        return kMadeAnyway.contains({tag, fields}) || m_seen.contains({tag, fields});
    }

    // The same for any number of them, but not none.
    auto makesWithFields(const std::string& tag) const -> bool {
        const auto hasFields = [&](const auto& made) {
            return made.first == tag && made.second > 0;
        };
        return std::ranges::any_of(kMadeAnyway, hasFields) ||
               std::ranges::any_of(m_seen, hasFields);
    }

    auto possible(const ir::MatchClause& clause) const -> bool {
        return std::ranges::all_of(
                   clause.patterns, [&](const auto& pattern) { return possible(*pattern); }) &&
               (!clause.guard || possible(*clause.guard));
    }

    auto possible(const ir::Pattern& pattern) const -> bool {
        if (pattern.kind == ir::PatKind::Lit && pattern.litKind == ir::LitKind::Atom &&
            !makes(pattern.litText, 0)) {
            return false;
        }
        if (pattern.kind == ir::PatKind::Construct &&
            !makes(pattern.tag, static_cast<int>(pattern.args.size()))) {
            return false;
        }
        return std::ranges::all_of(pattern.args, [&](const auto& part) { return possible(*part); });
    }

    // Whether a guard may hold: false only where it asks for a value that is
    // not made.
    auto possible(const ExprPtr& guard) const -> bool {
        if (const auto* match = std::get_if<ir::Match>(&guard->node)) {
            const bool holds = possible(match->subjects.front());
            return std::ranges::any_of(match->clauses, [&](const ir::MatchClause& clause) {
                const auto& asked = *clause.patterns.front();
                const bool ifHolds = asked.kind == ir::PatKind::Lit &&
                                     asked.litKind == ir::LitKind::Bool && asked.litBool;
                return (holds || !ifHolds) && possible(clause) && possible(clause.body);
            });
        }
        if (const auto* literal = std::get_if<ir::Lit>(&guard->node)) {
            return literal->kind != ir::LitKind::Bool || literal->boolValue;
        }
        const auto* test = std::get_if<ir::Intrinsic>(&guard->node);
        if (!test) {
            return true;
        }
        switch (test->op) {
            case ir::Op::And:
            case ir::Op::Both: return possible(test->args[0]) && possible(test->args[1]);
            case ir::Op::Or:
            case ir::Op::Either: return possible(test->args[0]) || possible(test->args[1]);
            case ir::Op::IsTagged: {
                const auto [tag, fields] = shapeOf(*test, m_target);
                return makes(tag, fields);
            }
            case ir::Op::Eq: {
                const auto* tag = atomText(test->args[1]);
                if (!tag) {
                    return true;
                }
                // The first part of a value with fields is its tag.
                const auto* field = std::get_if<ir::FieldGet>(&test->args[0]->node);
                if (field && field->position == 1) {
                    return makesWithFields(*tag);
                }
                return field || makes(*tag, 0);
            }
            default: return true;
        }
    }

    // A primitive, as the intrinsic the runtimes have for it.
    auto operation(Call call) -> ExprPtr {
        if (call.name == ir::primitives::kIntegerText) {
            return intrinsic("integer.text", std::move(call.args), call.faultSite);
        }
        static const std::map<std::string, std::string> kBits = {
            {ir::primitives::kBitAnd, "bits.and"},
            {ir::primitives::kBitOr, "bits.or"},
            {ir::primitives::kBitXor, "bits.xor"},
            {ir::primitives::kBitNot, "bits.not"},
            {ir::primitives::kShiftLeft, "bits.shiftLeft"},
            {ir::primitives::kShiftRight, "bits.shiftRight"}};
        if (const auto bits = kBits.find(call.name); bits != kBits.end()) {
            return intrinsic(bits->second, std::move(call.args), call.faultSite);
        }
        if (call.name == ir::primitives::kSelf) {
            return intrinsic("process.self", {}, {});
        }
        // The message of a failure, put together of its parts.
        if (call.name == ir::primitives::kJoined) {
            if (auto* parts = std::get_if<ir::MakeList>(&call.args[0]->node);
                parts && !parts->rest) {
                return expr(ir::Intrinsic{ir::Op::Join, std::move(parts->elements), {}});
            }
        }
        if (call.name == ir::primitives::kFunctionNamed) {
            const auto* module = atomText(call.args[0]);
            const auto* name = atomText(call.args[1]);
            const auto* count = std::get_if<ir::Lit>(&call.args[2]->node);
            if (module && name && count && count->kind == ir::LitKind::Int) {
                return reference(*module, *name, std::stoi(count->text), call.faultSite);
            }
        }
        return intrinsic("value." + call.name, std::move(call.args), call.faultSite);
    }

    auto defines(const std::string& module, const std::string& name, int arity) const -> bool {
        return m_own.contains({module, name, arity}) || m_library.function(module, name, arity);
    }

    // `module:name(args, context)`, without the context where the function takes
    // none, or null where there is no such function.
    auto withContext(
        const std::string& module, const std::string& name, const std::vector<std::string>& args)
        -> ExprPtr {
        auto count = static_cast<int>(args.size());
        const bool isPlain = defines(module, name, count);
        if (!isPlain && !defines(module, name, ++count)) {
            return nullptr;
        }
        std::vector<ExprPtr> given;
        for (const auto& arg : args) {
            given.push_back(ir::var(arg));
        }
        if (!isPlain) {
            given.push_back(ir::var("context"));
        }
        return resolved(module, name, std::move(given), true, {});
    }

    // A server started with a state, the module of its slots, their names and a
    // context. BEAM finds a slot by its name as a message comes; here the runtime
    // is given a function that chooses one, and another for the hooks.
    auto serving(Call call) -> ExprPtr {
        const auto* module = atomText(call.args[1]);
        const auto* slots = std::get_if<ir::MakeList>(&call.args[2]->node);
        if (!module || !slots) {
            return failure("a server whose module is worked out");
        }
        std::vector<ExprPtr> args;
        args.push_back(std::move(call.args[0]));
        args.push_back(slotChoice(*module, *slots));
        args.push_back(hookChoice(*module));
        args.push_back(std::move(call.args[3]));
        return intrinsic("process.serve", std::move(args), call.faultSite);
    }

    // What a slot gives for the message `(name, arguments...)`.
    auto slotChoice(const std::string& module, const ir::MakeList& slots) -> ExprPtr {
        // More than any function takes.
        constexpr int kMostParameters = 32;
        ir::Match match;
        match.subjects.push_back(ir::var("message"));
        for (const auto& slot : slots.elements) {
            const auto* name = atomText(slot);
            for (int count = 0; name && count < kMostParameters; count++) {
                auto message = std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Tuple});
                message->args.push_back(ir::atomPattern(*name));
                std::vector<std::string> args = {"state"};
                for (int i = 0; i < count; i++) {
                    args.push_back(argument(i));
                    auto given = std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Var});
                    given->name = args.back();
                    message->args.push_back(std::move(given));
                }
                if (auto body = withContext(module, *name, args)) {
                    match.clauses.push_back(clauseOf(std::move(message), std::move(body)));
                }
            }
        }
        match.clauses.push_back(clauseOf(wild(), failure("this message to a server")));
        return choosing({"message", "state", "context"}, std::move(match));
    }

    // What the hook `starting` or `stopping` of the state's type gives, or `None`
    // without one. For `stopping?`, whether it has that one.
    auto hookChoice(const std::string& module) -> ExprPtr {
        ir::Match match;
        match.subjects.push_back(ir::var("hook"));
        match.subjects.push_back(ir::var("state"));
        const auto add = [&](const std::string& hook, const auto& shape, ExprPtr body) {
            ir::MatchClause clause;
            clause.patterns.push_back(ir::atomPattern(hook));
            clause.patterns.push_back(ir::constructorPattern(shape.first, shape.second));
            clause.body = std::move(body);
            match.clauses.push_back(std::move(clause));
        };
        for (const auto& [type, hooks] : m_hooks[module]) {
            for (const auto& [shape, _] : m_shapes) {
                if (shape.first != type) {
                    continue;
                }
                for (const auto& [hook, args] :
                     std::vector<std::pair<std::string, std::vector<std::string>>>{
                         {"starting", {"state"}},
                         {"stopping", {"state"}},
                         {"stopping", {"state", "cause"}}}) {
                    if (!hooks.contains(hook + "/" + std::to_string(args.size() - 1))) {
                        continue;
                    }
                    auto body = withContext(module, hook + "/" + type, args);
                    if (!body) {
                        body = withContext(module, hook, args);
                    }
                    if (!body) {
                        continue;
                    }
                    add(hook, shape, std::move(body));
                    if (hook == "stopping") {
                        add("stopping?", shape, ir::lit(ir::LitKind::Atom, "true"));
                    }
                }
            }
        }
        ir::MatchClause none;
        none.patterns.push_back(wild());
        none.patterns.push_back(wild());
        none.body = ir::lit(ir::LitKind::None, "none");
        match.clauses.push_back(std::move(none));
        return choosing({"hook", "state", "cause", "context"}, std::move(match));
    }

    static auto wild() -> ir::PatternPtr {
        return std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Wild});
    }

    static auto clauseOf(ir::PatternPtr pattern, ExprPtr body) -> ir::MatchClause {
        ir::MatchClause clause;
        clause.patterns.push_back(std::move(pattern));
        clause.body = std::move(body);
        return clause;
    }

    static auto choosing(std::vector<std::string> params, ir::Match match) -> ExprPtr {
        ir::Lambda lambda;
        lambda.params = std::move(params);
        lambda.body = expr(std::move(match));
        lambda.ownReturnScope = true;
        return expr(std::move(lambda));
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
        lambda.body =
            resolved(ir::runtime::fromErlangModule(module), name, std::move(args), true, site);
        lambda.ownReturnScope = true;
        return expr(std::move(lambda));
    }

    const Library& m_library;
    std::string m_target;
    std::string m_backend;
    const std::set<std::string>& m_intrinsics;
    std::map<Key, const ir::FunDef*> m_own;
    std::set<Key> m_reached;
    // The hooks of serving types, as ir::Module::servingHooks.
    std::map<std::string, std::map<std::string, std::set<std::string>>> m_hooks;
    // The shapes of the types there are, and those of the program's values.
    std::map<std::pair<std::string, int>, Declared> m_shapes;
    // By the type's full name.
    std::map<std::string, DeclaredType> m_types;
    // Whether the program asks how types are declared, those described for it so
    // far, and with what.
    bool m_readsLayouts = false;
    bool m_splitsGraphemes = false;
    std::set<std::string> m_described;
    std::vector<ExprPtr> m_layouts;
    // Whether something new makes values of a type by its name, and whether the
    // types are described for that.
    bool m_makesByName = false;
    bool m_describesDefaults = false;
    // The texts written in what is gathered, names of types among them.
    std::set<std::string> m_texts;
    std::map<Lookup, Choice> m_choices;
    std::map<std::pair<std::string, int>, ProgramShape> m_made;
    std::set<std::string> m_missing;
    // How many calls into the library have been given their place.
    int m_sites = 0;
    int m_receives = 0;
    // The tags of the values made, with how many fields.
    std::set<std::pair<std::string, int>> m_seen;
    std::vector<Held> m_held;
    // Whether what is being gathered is the library's.
    bool m_fromLibrary = false;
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

auto intrinsicsIn(std::string_view runtimeSource, const std::string& marker)
    -> std::set<std::string> {
    const auto start = "// " + marker + " ";
    std::set<std::string> found;
    std::istringstream lines{std::string(runtimeSource)};
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with(start)) {
            found.insert(line.substr(start.size()));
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

auto gather(const std::vector<ir::Module>& modules, const Library& library, const Backend& backend)
    -> WholeProgram {
    if (modules.empty() || !modules.front().hasMain) {
        unsupported("a program without `main`", backend.name());
    }
    return Gatherer(modules, library, backend).run(modules.front().name, modules.front().mainArity);
}

} // namespace kex::backend
