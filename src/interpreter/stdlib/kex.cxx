#include "../../common/build_args.hxx"
#include "../../common/version.hxx"
#include "../../beam/beam_file.hxx"
#include "../../beam/etf.hxx"
#include "../evaluator.hxx"
#include "../../semantic/module_info.hxx"

namespace kex::interpreter {

namespace {

// Kex.hash: a structural hash over a value, so values that are equal hash
// equal (kexhq/kex#403). Map and record entries are combined
// order-independently, since neither has an order equality looks at.
auto mixHash(uint64_t seed, uint64_t value) -> uint64_t {
    return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

auto hashValue(const ValuePtr& value) -> uint64_t {
    ensureStackFor("hash");
    if (!value) {
        return 0;
    }
    std::hash<std::string> text;
    return std::visit(
        [&](const auto& node) -> uint64_t {
            using T = std::decay_t<decltype(node)>;
            const uint64_t kind = value->data.index();
            if constexpr (std::is_same_v<T, IntValue>) {
                return mixHash(kind, std::hash<int64_t>{}(node.value));
            } else if constexpr (std::is_same_v<T, BigIntValue>) {
                return mixHash(kind, text(node.value.get_str(16)));
            } else if constexpr (std::is_same_v<T, FloatValue>) {
                return mixHash(kind, std::hash<double>{}(node.value));
            } else if constexpr (std::is_same_v<T, StringValue>) {
                return mixHash(kind, text(node.value));
            } else if constexpr (std::is_same_v<T, BinaryValue>) {
                return mixHash(kind, text(std::string(node.bytes.begin(), node.bytes.end())));
            } else if constexpr (std::is_same_v<T, CharValue>) {
                return mixHash(kind, node.value);
            } else if constexpr (std::is_same_v<T, BoolValue>) {
                return mixHash(kind, node.value ? 1 : 0);
            } else if constexpr (std::is_same_v<T, AtomValue>) {
                return mixHash(kind, text(node.name));
            } else if constexpr (std::is_same_v<T, VariantValue>) {
                uint64_t seed = mixHash(kind, text(node.tag));
                for (const auto& arg : node.args) {
                    seed = mixHash(seed, hashValue(arg));
                }
                return seed;
            } else if constexpr (std::is_same_v<T, ListValue> || std::is_same_v<T, TupleValue>) {
                uint64_t seed = kind;
                for (const auto& element : node.elements) {
                    seed = mixHash(seed, hashValue(element));
                }
                return seed;
            } else if constexpr (std::is_same_v<T, MapValue>) {
                uint64_t entries = 0;
                for (const auto& [key, item] : node.entries) {
                    entries += mixHash(hashValue(key), hashValue(item));
                }
                return mixHash(kind, entries);
            } else if constexpr (std::is_same_v<T, RecordValue>) {
                uint64_t fields = 0;
                for (const auto& [name, item] : node.fields) {
                    fields += mixHash(text(name), hashValue(item));
                }
                return mixHash(mixHash(kind, text(node.typeName)), fields);
            } else {
                return mixHash(kind, text(value->toString()));
            }
        },
        value->data);
}

// An Erlang external term as a Kex value. The KexI chunk is a plain tree of
// tuples, lists, atoms, integers and binaries, so it maps across directly and
// a Kex program can walk it with ordinary pattern matching.
auto termToValue(const beam::TermPtr& term) -> ValuePtr {
    if (!term) {
        return Value::none();
    }
    return std::visit(
        [](const auto& node) -> ValuePtr {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, beam::Term::Atom>) {
                // The KexI schema uses `true`/`false` as booleans, not atoms.
                if (node.name == "true") {
                    return Value::boolean(true);
                }
                if (node.name == "false") {
                    return Value::boolean(false);
                }
                return Value::atom(node.name);
            } else if constexpr (std::is_same_v<T, beam::Term::Int>) {
                return Value::integer(node.value);
            } else if constexpr (std::is_same_v<T, beam::Term::Bin>) {
                return Value::string(std::string(node.data.begin(), node.data.end()));
            } else if constexpr (std::is_same_v<T, beam::Term::Tuple>) {
                std::vector<ValuePtr> elements;
                elements.reserve(node.elements.size());
                for (const auto& element : node.elements) {
                    elements.push_back(termToValue(element));
                }
                return Value::tuple(std::move(elements));
            } else if constexpr (std::is_same_v<T, beam::Term::List>) {
                std::vector<ValuePtr> elements;
                elements.reserve(node.elements.size());
                for (const auto& element : node.elements) {
                    elements.push_back(termToValue(element));
                }
                return Value::list(std::move(elements));
            } else if constexpr (std::is_same_v<T, beam::Term::Map>) {
                MapValue map;
                for (const auto& [key, value] : node.pairs) {
                    map.entries.push_back({termToValue(key), termToValue(value)});
                }
                auto out = std::make_shared<Value>();
                out->data = std::move(map);
                return out;
            } else {
                return Value::list({});
            }
        },
        term->value);
}

} // namespace

auto Evaluator::registerKexBuiltins() -> void {
    auto makeVariant = [](const std::string& tag) -> ValuePtr {
        auto v = std::make_shared<Value>();
        v->data = VariantValue{tag, "", {}};
        return v;
    };

    // Kex.backend is source-owned. These implementations
    // are reachable only through the private Kex.Intrinsic.Kex boundary.
    // inspect(value) -> String — the pretty-printed representation, exposed as
    // an intrinsic (not only as a public native) so the prelude can declare it
    // once and BOTH backends resolve the same name. Previously `.inspect` was
    // interpreter-only and failed with "Undefined function: inspect" on BEAM.
    defineIntrinsic("Kex.inspect", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("()");
        }
        auto rendered = args[0]->inspect();
        if (args.size() > 1) {
            const auto* colors = std::get_if<BoolValue>(&args[1]->data);
            if (colors && !colors->value) {
                std::string plain;
                for (std::size_t i = 0; i < rendered.size();) {
                    if (rendered[i] == '\x1b' && i + 1 < rendered.size() &&
                        rendered[i + 1] == '[') {
                        i += 2;
                        while (i < rendered.size() && rendered[i] != 'm') {
                            ++i;
                        }
                        if (i < rendered.size()) {
                            ++i;
                        }
                    } else {
                        plain.push_back(rendered[i++]);
                    }
                }
                rendered = std::move(plain);
            }
        }
        return Value::string(std::move(rendered));
    });

    defineIntrinsic("Kex.show", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        return Value::string(args[0]->toString());
    });

    // Generic runtime category reflection used by libraries that operate on
    // Any values. This deliberately reports language-level categories rather
    // than library-specific tags; consumers such as JSON remain source-owned.
    defineIntrinsic("Kex.kind", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::atom("none");
        }
        const auto& data = args[0]->data;
        if (auto* variant = std::get_if<VariantValue>(&data)) {
            return Value::atom(variant->tag == "None" ? "none" : "variant");
        }
        if (std::holds_alternative<BoolValue>(data)) {
            return Value::atom("bool");
        }
        if (std::holds_alternative<IntValue>(data) || std::holds_alternative<BigIntValue>(data)) {
            return Value::atom("integer");
        }
        if (std::holds_alternative<FloatValue>(data)) {
            return Value::atom("float");
        }
        if (std::holds_alternative<StringValue>(data)) {
            return Value::atom("string");
        }
        if (std::holds_alternative<ListValue>(data)) {
            return Value::atom("list");
        }
        if (std::holds_alternative<MapValue>(data)) {
            return Value::atom("map");
        }
        if (std::holds_alternative<CharValue>(data)) {
            return Value::atom("char");
        }
        if (std::holds_alternative<AtomValue>(data)) {
            return Value::atom("atom");
        }
        if (std::holds_alternative<TupleValue>(data)) {
            return Value::atom("tuple");
        }
        if (std::holds_alternative<RecordValue>(data)) {
            return Value::atom("record");
        }
        if (std::holds_alternative<UnitValue>(data)) {
            return Value::atom("void");
        }
        return Value::atom("other");
    });

    // A non-negative Integer below 2^32, like `erlang:phash2/2` on BEAM.
    defineIntrinsic("Kex.hash", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto hash = args.empty() ? 0 : hashValue(args[0]);
        return Value::integer(static_cast<int64_t>((hash ^ (hash >> 32)) & 0xffffffffULL));
    });

    // Kex.Code (kexhq/kex#399): loading compiled modules is a BEAM matter.
    defineIntrinsic("Code.load", [](std::vector<ValuePtr>) -> ValuePtr {
        return Value::error(
            Value::string(
                "Kex.load needs the BEAM backend; the interpreter cannot load compiled modules"));
    });
    defineIntrinsic(
        "Code.loaded?", [](std::vector<ValuePtr>) -> ValuePtr { return Value::boolean(false); });
    defineIntrinsic("Code.call", [](std::vector<ValuePtr>) -> ValuePtr {
        return Value::error(
            Value::string(
                "Kex.LoadedModule.call needs the BEAM backend; the "
                "interpreter cannot call compiled modules"));
    });

    defineIntrinsic("Kex.backend", [makeVariant](std::vector<ValuePtr>) -> ValuePtr {
        return makeVariant("Interpreter");
    });

    // The BEAM's JSON fast path (kex_intrinsic_json.erl). The interpreter has
    // none, so each answers None and json.kex runs its own parser/encoder.
    for (const char* name :
         {"Json.decode", "Json.decodeCommented", "Json.locateError", "Json.encode"}) {
        defineIntrinsic(name, [](std::vector<ValuePtr>) -> ValuePtr { return Value::none(); });
    }

    // Mirrors kex_intrinsic_kex:version/0 — see src/common/version.hxx for
    // why both sides read from one place.
    defineIntrinsic("Kex.version", [](std::vector<ValuePtr>) -> ValuePtr {
        auto revision = *kGitRevision ? Value::variant("Just", "", {Value::string(kGitRevision)})
                                      : Value::variant("None", "", {});
        return Value::tuple(
            {Value::integer(kVersionMajor), Value::integer(kVersionMinor),
             Value::integer(kVersionPatch), revision});
    });

    // The release channel, "" for a stable build. Separate from version/0
    // rather than a fifth tuple element: the tuple is a published shape
    // (`Kex.VERSION.tuple`), and widening it would break every
    // destructuring of it.
    defineIntrinsic("Kex.versionPreRelease", [](std::vector<ValuePtr>) -> ValuePtr {
        return Value::string(kVersionPreRelease);
    });

    // The build's settings (`--define KEY=VALUE`), which compile-time code
    // reads as `Kex.BUILD_ARGS` (kexhq/kex#1059). The checker refuses a read
    // anywhere else; BEAM, which only runs a program, answers none.
    defineIntrinsic("Kex.buildArgs", [](std::vector<ValuePtr>) -> ValuePtr {
        std::vector<std::pair<ValuePtr, ValuePtr>> entries;
        for (const auto& [key, value] : kex::buildArgs()) {
            entries.emplace_back(Value::string(key), Value::string(value));
        }
        auto map = std::make_shared<Value>();
        map->data = MapValue{std::move(entries)};
        return map;
    });

    // Kex.Intrinsic.Interface.read — the KexI chunk of a compiled module,
    // decoded. Reading a BEAM chunk and decoding an Erlang external term are
    // both things the compiler already does natively, so this works on the
    // tree walker as well as on BEAM; a Kex program needed
    // `BEAM.beam_lib.chunks` plus `BEAM.erlang.binary_to_term` for it.
    defineIntrinsic("Interface.read", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto* path = std::get_if<StringValue>(&args[0]->data);
        if (!path) {
            return Value::none();
        }
        try {
            auto beam = beam::readBeamFile(path->value);
            const auto* chunk = beam.findChunk("KexI");
            if (!chunk) {
                return Value::none();
            }
            return Value::just(termToValue(beam::decodeEtf(chunk->data)));
        } catch (const std::exception&) {
            // A missing file, a non-BEAM file, or a chunk this build cannot
            // decode all mean the same thing to the caller: no interface here.
            return Value::none();
        }
    });
}

auto Evaluator::markUnavailable(const std::string& name, std::string reason) -> void {
    m_unavailableIntrinsics[name] = std::move(reason);
}

auto Evaluator::backendTable() const -> semantic::BackendTable {
    semantic::BackendTable table;
    table.backend = names::kInterpreterBackend;
    table.spokenName = std::string(names::kWalkerSpokenName);
    for (const auto& name : m_intrinsicEnv->names()) {
        table.intrinsics[name];
    }
    for (const auto& [name, reason] : m_unavailableIntrinsics) {
        table.unavailable[name] = reason;
    }
    return table;
}

auto Evaluator::walkerBackendTable() -> const semantic::BackendTable& {
    static const semantic::BackendTable table = [] {
        const Evaluator walker{IntrinsicsOnly{}};
        return walker.backendTable();
    }();
    return table;
}

auto Evaluator::moduleInfoValue(const semantic::ModuleInfo& info) const -> ValuePtr {
    const auto& table = walkerBackendTable();
    std::vector<ValuePtr> functions;
    std::vector<ValuePtr> unsupported;
    std::optional<std::string> whyNot;
    for (const auto& function : info.functions) {
        auto value = Value::record(
            names::kFunctionInfoRecord, {{"name", Value::string(function.name)},
                                         {"arity", Value::integer(function.arity)},
                                         {"signature", Value::string(function.signature)}});
        functions.push_back(value);
        const auto verdict = semantic::judgeReached(table, function.intrinsics);
        if (verdict.availability == semantic::Availability::Unsupported) {
            unsupported.push_back(value);
            if (!whyNot) {
                whyNot = verdict.reason;
            }
        }
    }
    // What the module needs whatever is called (BEAM interop, for
    // `BEAM.module`): unsupported here, every function is.
    const auto needed = semantic::judgeReached(table, info.reached);
    if (needed.availability == semantic::Availability::Unsupported) {
        whyNot = needed.reason;
    }
    const bool supported =
        unsupported.empty() && needed.availability != semantic::Availability::Unsupported;
    return Value::record(
        names::kModuleRecord,
        {{"name", Value::string(info.name)},
         {"functions", Value::list(std::move(functions))},
         {"supported?", Value::boolean(supported)},
         {"whyNot", whyNot ? Value::just(Value::string(*whyNot)) : Value::none()},
         {"unsupported", Value::list(std::move(unsupported))}});
}

auto Evaluator::moduleSupports(const ValuePtr& info, const std::string& name) -> ValuePtr {
    const auto* record = info ? std::get_if<RecordValue>(&info->data) : nullptr;
    if (!record) {
        return Value::boolean(false);
    }
    // A module unsupported as a whole (`BEAM.module` on the walker) lists no
    // function in `unsupported`, yet none of them runs.
    if (const auto whole = record->fields.find("supported?");
        whole != record->fields.end() && whole->second &&
        std::holds_alternative<BoolValue>(whole->second->data) &&
        !std::get<BoolValue>(whole->second->data).value) {
        const auto listed = record->fields.find("unsupported");
        const auto* functions = listed != record->fields.end() && listed->second
                                    ? std::get_if<ListValue>(&listed->second->data)
                                    : nullptr;
        if (functions && functions->elements.empty()) {
            return Value::boolean(false);
        }
    }
    const auto field = record->fields.find("unsupported");
    const auto* list = field != record->fields.end() && field->second
                           ? std::get_if<ListValue>(&field->second->data)
                           : nullptr;
    if (!list) {
        return Value::boolean(false);
    }
    for (const auto& element : list->elements) {
        const auto* function = element ? std::get_if<RecordValue>(&element->data) : nullptr;
        if (!function) {
            continue;
        }
        const auto functionName = function->fields.find("name");
        if (functionName != function->fields.end() && functionName->second &&
            functionName->second->toString() == name) {
            return Value::boolean(false);
        }
    }
    return Value::boolean(true);
}

} // namespace kex::interpreter
