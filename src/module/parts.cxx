#include "parts.hxx"

#include "../lexer/lexer.hxx"
#include "../parser/parser.hxx"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

namespace kex::module {

namespace {

// The module a file's header line declares (`module Net.Socket`), read
// without parsing: the first line that is not blank or a comment. Empty when
// the file opens with anything else, a `module X do` block included.
auto headerModuleOf(const std::filesystem::path& file) -> std::string {
    std::ifstream input(file);
    for (std::string line; std::getline(input, line);) {
        const auto start = line.find_first_not_of(" \t\r");
        if (start == std::string::npos || line[start] == '#') {
            continue;
        }
        const auto end = line.find_last_not_of(" \t\r");
        const auto text = line.substr(start, end - start + 1);
        constexpr std::string_view keyword = "module ";
        if (!text.starts_with(keyword) || text.ends_with(" do")) {
            return {};
        }
        return text.substr(keyword.size());
    }
    return {};
}

} // namespace

auto moduleParts(const std::string& moduleName, const std::string& path)
    -> std::vector<std::string> {
    auto directory = std::filesystem::path(path);
    directory.replace_extension();
    std::error_code ec;
    std::vector<std::string> parts;
    if (moduleName.empty() || !std::filesystem::is_directory(directory, ec)) {
        return parts;
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (entry.path().extension() == ".kex" && headerModuleOf(entry.path()) == moduleName) {
            parts.push_back(entry.path().string());
        }
    }
    std::sort(parts.begin(), parts.end());
    return parts;
}

auto partOwner(const std::string& moduleName, const std::string& path) -> std::string {
    auto owner = headerModuleOf(path);
    if (owner.empty() || !moduleName.starts_with(owner + ".")) {
        return {};
    }
    return owner;
}

auto partModuleNames(const std::string& moduleName, const std::string& path)
    -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& part : moduleParts(moduleName, path)) {
        std::ifstream input(part);
        std::string source(
            (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        Lexer lexer(std::move(source), part);
        Parser parser(lexer.tokenizeAll(), part);
        const auto program = parser.parseProgram();
        for (const auto& item : program.items) {
            const auto* header = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
            if (!header || !*header) {
                continue;
            }
            for (const auto& inner : (*header)->body) {
                // Qualified by the parser already: `Net.Socket.TCP`.
                if (const auto* nested = std::get_if<std::unique_ptr<ast::ModuleDef>>(&inner);
                    nested && *nested) {
                    names.push_back((*nested)->name);
                    break;
                }
            }
            break;
        }
    }
    return names;
}

} // namespace kex::module
