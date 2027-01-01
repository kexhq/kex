#include "shadowing.hxx"

#include "../ast/ast.hxx"
#include "../ast/walk.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/name_case.hxx"
#include "../common/well_known.hxx"
#include "discovery.hxx"
#include "resolver.hxx"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace kex::module {

namespace {

auto lastSegment(const std::string& path) -> std::string {
    const auto dot = path.rfind('.');
    return dot == std::string::npos ? path : path.substr(dot + 1);
}

auto stdlibRoots() -> std::vector<std::string> {
    std::vector<std::string> roots;
    for (const auto& root : kex::standardLibraryRootCandidates()) {
        roots.push_back(root.string());
    }
    return roots;
}

auto underRoot(const std::string& path, const std::string& root) -> bool {
    std::error_code ec;
    const auto relative = std::filesystem::weakly_canonical(path, ec).lexically_relative(
        std::filesystem::weakly_canonical(root, ec));
    return !ec && !relative.empty() && *relative.begin() != "..";
}

auto inStandardLibrary(const std::string& path) -> bool {
    for (const auto& root : stdlibRoots()) {
        if (underRoot(path, root)) {
            return true;
        }
    }
    return false;
}

// Whether a declaration comes from a stdlib file merged into a program (a
// walker or test run whose roots include the stdlib's): the stdlib's own,
// never the program's.
auto fromStandardLibrary(const SourceLocation& location) -> bool {
    static std::mutex mutex;
    static std::unordered_map<std::string, bool> known;
    const std::string file(location.file);
    if (file.empty()) {
        return false;
    }
    std::lock_guard lock(mutex);
    if (const auto found = known.find(file); found != known.end()) {
        return found->second;
    }
    return known.emplace(file, inStandardLibrary(file)).first->second;
}

// Whether `file` declares a module named `name` inside another: a line
// `module Name` or `capability Name`, indented or not.
auto declaresNested(const std::string& file, const std::string& name) -> bool {
    std::ifstream input(file);
    std::string line;
    while (std::getline(input, line)) {
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos) {
            continue;
        }
        for (const std::string keyword : {"module ", "capability "}) {
            if (line.compare(start, keyword.size(), keyword) != 0) {
                continue;
            }
            const auto rest = line.substr(start + keyword.size());
            const auto declared = rest.substr(0, rest.find_first_of(" \t\r"));
            if (declared == name || lastSegment(declared) == lastSegment(name)) {
                return true;
            }
        }
    }
    return false;
}

// The full paths of the modules `program` declares, a nested one under its
// parent's.
auto declaredPaths(const ast::Program& program) -> std::unordered_set<std::string> {
    std::unordered_set<std::string> paths;
    auto collect = [&](auto& self, const ast::ModuleDef& module,
                       const std::string& parent) -> void {
        const auto path = ast::nestedModulePath(parent, module.name);
        paths.insert(path);
        for (const auto& item : module.body) {
            if (const auto* nested = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                nested && *nested) {
                self(self, **nested, path);
            }
        }
    };
    for (const auto& item : program.items) {
        if (const auto* module = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
            module && *module && !fromStandardLibrary((*module)->location)) {
            collect(collect, **module, "");
        }
    }
    return paths;
}

class Shadowing {
public:
    Shadowing(const ast::Program& program, const std::vector<std::string>& roots)
        : m_declared(declaredPaths(program)) {
        for (const auto& root : roots) {
            if (!inStandardLibrary(root)) {
                m_roots.push_back(root);
            }
        }
    }

    // `path` with the program's module it lies in marked, or `path` itself.
    // `qualifierOnly` for a name whose last segment is not a module (a type,
    // a function): `Console.Style`, never a bare `List`.
    auto renamed(const std::string& path, bool qualifierOnly) -> std::string {
        const auto root = shadowRoot(path);
        if (!root || (qualifierOnly && root->size() == path.size())) {
            return path;
        }
        return *root + names::kShadowMark + path.substr(root->size());
    }

    // The shortest prefix of `path` (whole segments) the program has a
    // module of its own for, under a standard-library module's name.
    auto shadowRoot(const std::string& path) -> std::optional<std::string> {
        if (path.empty() || names::isShadowMarked(path)) {
            return std::nullopt;
        }
        for (std::size_t end = 0; end != std::string::npos;) {
            end = path.find('.', end + 1);
            const auto prefix = path.substr(0, end);
            if (shadows(prefix)) {
                return prefix;
            }
        }
        return std::nullopt;
    }

private:
    auto shadows(const std::string& path) -> bool {
        if (const auto found = m_shadows.find(path); found != m_shadows.end()) {
            return found->second;
        }
        const auto root = path.substr(0, path.find('.'));
        const bool result = root != names::kRuntimeRoot && root != names::kForeignRoot &&
                            kex::startsUppercase(path) && isStandardLibraryModule(path) &&
                            (m_declared.contains(path) || programFileDeclares(path));
        m_shadows.emplace(path, result);
        return result;
    }

    // A file of the program's own for `path` whose header declares it.
    auto programFileDeclares(const std::string& path) const -> bool {
        if (m_roots.empty()) {
            return false;
        }
        const auto found = Resolver(m_roots).resolve(path + names::kShadowMark);
        if (!found || found->enclosing) {
            return false;
        }
        return headerDeclares(found->path, path);
    }

    // Whether the file starts with the header `module <path>`: the file is
    // that module. A `module <path> do` block is not a header (a program
    // that declares the module inline is a program, not the module).
    static auto headerDeclares(const std::string& file, const std::string& path) -> bool {
        const auto header = moduleHeaderOf(file);
        if (!header || header->name != path) {
            return false;
        }
        std::ifstream input(file);
        std::string line;
        for (int number = 1; std::getline(input, line); ++number) {
            if (number != header->line) {
                continue;
            }
            const auto rest = line.substr(line.find(path) + path.size());
            const auto next = rest.find_first_not_of(" \t\r");
            return next == std::string::npos || rest[next] == '#';
        }
        return false;
    }

    std::unordered_set<std::string> m_declared;
    std::vector<std::string> m_roots;
    std::unordered_map<std::string, bool> m_shadows;
};

// Rewrites every place a file names a module.
class Renamer {
public:
    explicit Renamer(Shadowing& shadowing) : m_shadowing(shadowing) {}

    auto program(ast::Program& program) -> void {
        for (auto& item : program.items) {
            if (const auto* module = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                module && *module && fromStandardLibrary((*module)->location)) {
                continue;
            }
            std::visit([&](auto& node) { topLevel(node); }, item);
        }
    }

private:
    auto dotted(std::string& name, bool qualifierOnly) -> void {
        name = m_shadowing.renamed(name, qualifierOnly);
    }

    auto typeName(ast::TypeName& name, bool qualifierOnly) -> void {
        const auto written = name.dotted();
        const auto renamed = m_shadowing.renamed(written, qualifierOnly);
        if (renamed != written) {
            name.parts.clear();
            std::stringstream parts(renamed);
            for (std::string part; std::getline(parts, part, '.');) {
                name.parts.push_back(part);
            }
        }
    }

    auto bounds(std::vector<std::pair<std::string, ast::TypeName>>& bounds) -> void {
        for (auto& [_, trait] : bounds) {
            typeName(trait, true);
        }
    }

    auto type(ast::TypeExprPtr& node) -> void {
        if (!node) {
            return;
        }
        std::visit(
            [&](auto& kind) {
                using T = std::decay_t<decltype(kind)>;
                if constexpr (std::is_same_v<T, ast::TypeName>) {
                    typeName(kind, true);
                } else if constexpr (std::is_same_v<T, ast::GenericType>) {
                    typeName(kind.name, true);
                    for (auto& arg : kind.args) {
                        type(arg);
                    }
                } else if constexpr (std::is_same_v<T, ast::FunctionType>) {
                    type(kind.param);
                    type(kind.result);
                } else if constexpr (std::is_same_v<T, ast::TupleType>) {
                    for (auto& element : kind.elements) {
                        type(element);
                    }
                } else if constexpr (std::is_same_v<T, ast::ListType>) {
                    type(kind.element);
                } else if constexpr (std::is_same_v<T, ast::MapType>) {
                    type(kind.key);
                    type(kind.value);
                } else if constexpr (
                    std::is_same_v<T, ast::UnionType> || std::is_same_v<T, ast::IntersectionType>) {
                    type(kind.left);
                    type(kind.right);
                } else if constexpr (std::is_same_v<T, ast::RecordType>) {
                    for (auto& [_, field] : kind.fields) {
                        type(field);
                    }
                } else if constexpr (std::is_same_v<T, ast::OptionalType>) {
                    type(kind.inner);
                } else if constexpr (std::is_same_v<T, ast::BlockType>) {
                    type(kind.inner);
                    for (auto& param : kind.params) {
                        type(param);
                    }
                } else if constexpr (std::is_same_v<T, ast::TypeQuery>) {
                    expr(kind.argument);
                } else if constexpr (std::is_same_v<T, ast::TypeSplice>) {
                    expr(kind.expr);
                }
            },
            node->kind);
    }

    auto type(std::optional<ast::TypeExprPtr>& node) -> void {
        if (node) {
            type(*node);
        }
    }

    auto pattern(ast::PatternPtr& node) -> void {
        if (!node) {
            return;
        }
        std::visit(
            [&](auto& kind) {
                using T = std::decay_t<decltype(kind)>;
                if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                    dotted(kind.module, false);
                    dotted(kind.name, true);
                    expr(kind.value);
                    for (auto& arg : kind.args) {
                        pattern(arg);
                    }
                } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                    dotted(kind.typeName, true);
                    for (auto& field : kind.fields) {
                        if (field.pattern) {
                            pattern(*field.pattern);
                        }
                    }
                } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                    pattern(kind.inner);
                } else if constexpr (
                    std::is_same_v<T, ast::ListPattern> || std::is_same_v<T, ast::TuplePattern>) {
                    for (auto& element : kind.elements) {
                        pattern(element);
                    }
                    if constexpr (std::is_same_v<T, ast::ListPattern>) {
                        if (kind.rest) {
                            pattern(*kind.rest);
                        }
                    }
                } else if constexpr (std::is_same_v<T, ast::RangePattern>) {
                    pattern(kind.start);
                    pattern(kind.end);
                } else if constexpr (std::is_same_v<T, ast::TypePattern>) {
                    type(kind.type);
                }
            },
            node->kind);
    }

    auto clauses(std::vector<ast::MatchClause>& list) -> void {
        for (auto& clause : list) {
            for (auto& each : clause.patterns) {
                pattern(each);
            }
        }
    }

    auto rescue(std::optional<ast::RescueBlock>& block) -> void {
        if (block) {
            clauses(block->clauses);
        }
    }

    // A receiver spelling a module path (`Console` of `Console.label`,
    // `Data.Set` of `Data.Set.from`) whose whole path is the program's
    // module: its last segment takes the mark.
    auto receiver(ast::Expr& node) -> void {
        const auto path = ast::writtenModulePath(node);
        if (!path) {
            return;
        }
        const auto root = m_shadowing.shadowRoot(*path);
        if (!root || root->size() != path->size()) {
            return;
        }
        if (auto* upper = std::get_if<ast::UpperIdentifier>(&node.kind)) {
            upper->name += names::kShadowMark;
        } else if (auto* segment = std::get_if<ast::DotCall>(&node.kind)) {
            segment->name += names::kShadowMark;
        }
    }

    auto expr(ast::ExprPtr& node) -> void {
        if (!node) {
            return;
        }
        std::visit(
            [&](auto& kind) {
                using T = std::decay_t<decltype(kind)>;
                if constexpr (std::is_same_v<T, ast::DotCall>) {
                    if (kind.receiver) {
                        receiver(*kind.receiver);
                    }
                    type(kind.targetType);
                } else if constexpr (std::is_same_v<T, ast::FunctionCall>) {
                    dotted(kind.name, true);
                    type(kind.targetType);
                } else if constexpr (std::is_same_v<T, ast::TaggedLiteral>) {
                    dotted(kind.tag, true);
                } else if constexpr (std::is_same_v<T, ast::RecordConstruction>) {
                    dotted(kind.typeName, true);
                } else if constexpr (std::is_same_v<T, ast::CurryExpr>) {
                    dotted(kind.module, false);
                    dotted(kind.name, true);
                } else if constexpr (std::is_same_v<T, ast::UsingExpr>) {
                    typeName(kind.module, false);
                } else if constexpr (std::is_same_v<T, ast::WithExpr>) {
                    typeName(kind.capability, false);
                } else if constexpr (
                    std::is_same_v<T, ast::LetExpr> || std::is_same_v<T, ast::VarExpr>) {
                    pattern(kind.pattern);
                    type(kind.type);
                } else if constexpr (std::is_same_v<T, ast::IfExpr>) {
                    pattern(kind.letPattern);
                } else if constexpr (
                    std::is_same_v<T, ast::MatchExpr> || std::is_same_v<T, ast::ReceiveExpr>) {
                    clauses(kind.clauses);
                } else if constexpr (std::is_same_v<T, ast::Lambda>) {
                    for (auto& param : kind.params) {
                        type(param.type);
                    }
                    type(kind.returnAnnotation);
                    rescue(kind.rescue);
                } else if constexpr (std::is_same_v<T, ast::TryingExpr>) {
                    clauses(kind.rescue.clauses);
                } else if constexpr (std::is_same_v<T, ast::GeneratedDecl>) {
                    std::visit(
                        [&](auto& declaration) {
                            if (declaration) {
                                topLevel(*declaration);
                            }
                        },
                        kind.function);
                }
            },
            node->kind);
        ast::forEachChild(*node, [&](ast::ExprPtr& child) { expr(child); });
    }

    auto body(std::vector<ast::ExprPtr>& list) -> void {
        for (auto& each : list) {
            expr(each);
        }
    }

    auto params(std::vector<ast::Param>& list) -> void {
        for (auto& param : list) {
            if (param.pattern) {
                pattern(*param.pattern);
            }
            type(param.type);
            if (param.defaultValue) {
                expr(*param.defaultValue);
            }
        }
    }

    auto topLevel(ast::FunctionDef& node) -> void {
        for (auto& clause : node.clauses) {
            params(clause.params);
            bounds(clause.typeParamBounds);
            body(clause.body);
            type(clause.returnAnnotation);
            rescue(clause.rescue);
        }
    }

    auto topLevel(ast::TypeAnnotation& node) -> void {
        type(node.type);
        bounds(node.typeParamBounds);
    }

    auto topLevel(ast::TypeDef& node) -> void {
        for (auto& parent : node.parents) {
            typeName(parent, true);
        }
        if (node.variants) {
            for (auto& variant : *node.variants) {
                type(variant);
            }
        }
        if (node.abstractFunctions) {
            for (auto& function : *node.abstractFunctions) {
                type(function.type);
            }
        }
    }

    auto topLevel(ast::RecordDef& node) -> void {
        for (auto& field : node.fields) {
            type(field.type);
            if (field.defaultValue) {
                expr(*field.defaultValue);
            }
        }
    }

    auto topLevel(ast::TraitDef& node) -> void {
        for (auto& item : node.body) {
            std::visit(
                [&](auto& member) {
                    if (member) {
                        topLevel(*member);
                    }
                },
                item);
        }
    }

    auto topLevel(ast::VisibilityBlock& node) -> void {
        for (auto& item : node.items) {
            std::visit(
                [&](auto& member) {
                    if (member) {
                        topLevel(*member);
                    }
                },
                item);
        }
    }

    auto topLevel(ast::MakeDef& node) -> void {
        type(node.target);
        for (auto& trait : node.implements) {
            dotted(trait, true);
        }
        for (auto& args : node.implementArgs) {
            for (auto& arg : args) {
                type(arg);
            }
        }
        bounds(node.typeParamBounds);
        for (auto& item : node.body) {
            std::visit(
                [&](auto& member) {
                    using T = std::decay_t<decltype(member)>;
                    if constexpr (std::is_same_v<T, ast::ExprPtr>) {
                        expr(member);
                    } else if (member) {
                        topLevel(*member);
                    }
                },
                item);
        }
    }

    auto topLevel(ast::CompiledBlock& node) -> void {
        for (auto& item : node.items) {
            std::visit(
                [&](auto& member) {
                    using T = std::decay_t<decltype(member)>;
                    if constexpr (std::is_same_v<T, ast::ExprPtr>) {
                        expr(member);
                    } else if (member) {
                        topLevel(*member);
                    }
                },
                item);
        }
    }

    auto topLevel(ast::UsingBlock& node) -> void {
        typeName(node.module, false);
        body(node.body);
    }

    auto topLevel(ast::ExportDecl& node) -> void {
        const auto written = node.module.parts.empty() ? "" : node.module.parts.back();
        typeName(node.module, false);
        // Re-exported under the name the program wrote (`MathKit.Prelude`),
        // not the marked one.
        if (!node.alias && !node.module.parts.empty() && node.module.parts.back() != written) {
            node.alias = written;
        }
    }

    auto topLevel(ast::MainBlock& node) -> void {
        params(node.params);
        body(node.body);
        rescue(node.rescue);
    }

    auto topLevel(ast::Pragma&) -> void {}

    auto topLevel(ast::ModuleDef& node) -> void {
        module(node, "", "");
    }

    // `parent` as written and as renamed: a nested module written by its
    // own name stays relative to its (renamed) parent.
    auto module(ast::ModuleDef& node, const std::string& parent, const std::string& renamedParent)
        -> void {
        const auto path = ast::nestedModulePath(parent, node.name);
        const auto renamedPath = m_shadowing.renamed(path, false);
        const bool relative = !parent.empty() && !node.name.starts_with(parent + ".");
        if (relative && renamedPath.starts_with(renamedParent + ".")) {
            node.name = renamedPath.substr(renamedParent.size() + 1);
        } else {
            node.name = renamedPath;
        }
        for (auto& item : node.body) {
            std::visit(
                [&](auto& member) {
                    using T = std::decay_t<decltype(member)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (member) {
                            module(*member, path, renamedPath);
                        }
                    } else if (member) {
                        topLevel(*member);
                    }
                },
                item);
        }
    }

    template <typename Node>
    auto topLevel(std::unique_ptr<Node>& node) -> void {
        if (node) {
            topLevel(*node);
        }
    }

    Shadowing& m_shadowing;
};

} // namespace

auto isStandardLibraryModule(const std::string& path) -> bool {
    static std::mutex mutex;
    static std::unordered_map<std::string, bool> known;
    {
        std::lock_guard lock(mutex);
        if (const auto found = known.find(path); found != known.end()) {
            return found->second;
        }
    }
    bool result = false;
    if (const auto found = Resolver(stdlibRoots()).resolve(path)) {
        // The file must declare it: prelude.kex, the manifest, is no module.
        result = declaresNested(found->path, found->enclosing ? lastSegment(path) : path);
    }
    std::lock_guard lock(mutex);
    known.emplace(path, result);
    return result;
}

auto shadowStandardLibraryModules(
    ast::Program& program, const std::string& sourcePath, const std::vector<std::string>& roots)
    -> void {
    if (!sourcePath.empty() && inStandardLibrary(sourcePath)) {
        return;
    }
    Shadowing shadowing(program, roots);
    Renamer(shadowing).program(program);
}

} // namespace kex::module
