// What the backends beside BEAM write (src/backend/, kexhq/kex#1659): the
// JavaScript and the LLVM IR of each program in tests/backend_output/, compared
// with the .mjs and .ll beside it. new_backends_cli_test runs what they write;
// this shows how the code itself changes.
//
// Only the program's own functions are kept, not the library's, and what is
// numbered counts from 0 in each of them, so that a change shows where it is
// and nowhere else. `whole.kex` is compared as it is.
//
// `make update-backend-output` writes the files anew.
#include "test.hxx"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace test;

namespace {

const std::filesystem::path kPrograms = "tests/backend_output";

auto read(const std::filesystem::path& path) -> std::string {
    std::ostringstream text;
    text << std::ifstream(path).rdbuf();
    return text.str();
}

struct Folder {
    std::filesystem::path path;
    Folder() {
        char name[] = "/tmp/kex_backend_output_XXXXXX";
        path = mkdtemp(name);
    }
    ~Folder() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

// What `flag` writes for a program into `<stem><extension>`.
auto written(const std::string& flag, const std::string& stem, const std::string& extension)
    -> std::string {
    const Folder folder;
    // From the programs' folder, so that the places in them have no path.
    const auto command = "cd " + kPrograms.string() + " && \"" + KEX_BINARY_PATH +
                         "\" --no-colors --quiet " + flag + " -o " + folder.path.string() + " " +
                         stem + ".kex 2>&1";
    std::string said;
    auto* pipe = popen(command.c_str(), "r");
    char buffer[4096];
    while (const auto count = fread(buffer, 1, sizeof buffer, pipe)) {
        said.append(buffer, count);
    }
    const int status = pclose(pipe);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::runtime_error(stem + ".kex did not compile:\n" + said);
    }
    return read(folder.path / (stem + extension));
}

// The parts of a file that an empty line separates.
auto partsOf(const std::string& text) -> std::vector<std::string> {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = std::min(text.find("\n\n", start), text.size());
        parts.push_back(text.substr(start, end - start));
        start = end + 2;
    }
    return parts;
}

// Every match of `pattern` as what `name` gives for it and its number here: the
// first different one is 0.
template <typename Name>
auto renumbered(const std::string& text, const std::regex& pattern, Name name) -> std::string {
    std::map<std::string, std::size_t> numbers;
    std::string out;
    auto last = text.cbegin();
    for (std::sregex_iterator at(text.begin(), text.end(), pattern), end; at != end; ++at) {
        const auto number = numbers.emplace((*at)[1].str(), numbers.size()).first->second;
        out.append(last, (*at)[0].first);
        out += name(*at, std::to_string(number));
        last = (*at)[0].second;
    }
    return out.append(last, text.cend());
}

// A name ends in `$` and its number. What the compiler made up has another
// before it, which counts through the library too.
auto javaScriptOf(const std::string& text, const std::string& stem) -> std::string {
    static const std::regex numbered(R"re(\$(\d+)\b)re");
    static const std::regex madeUp(R"re(((?:_ir_|outer_site_|placed_)[A-Za-z]*)\d+|_i\d+)re");
    std::string kept;
    for (const auto& part : partsOf(text)) {
        if (!part.starts_with("// kex_" + stem + ":")) {
            continue;
        }
        kept += renumbered(
                    std::regex_replace(part, madeUp, "$1"), numbered,
                    [](const auto&, const std::string& number) { return "$" + number; }) +
                "\n\n";
    }
    return kept;
}

// A block of a function is a function of its own, `@block.N`: it is kept with
// the first that names it. A constant is named by what it holds.
auto llvmOf(const std::string& text, const std::string& stem) -> std::string {
    static const std::regex constant(R"re(@constant\.(\d+) = .* ; (.*))re");
    static const std::regex constantUse(R"re(@constant\.(\d+)\b)re");
    static const std::regex bytes(R"re(@bytes\.(\d+) = .* (c".*"))re");
    static const std::regex bytesUse(R"re(@bytes\.(\d+)\b)re");
    static const std::regex block(R"re(@(block\.\d+)\b)re");
    static const std::regex value(R"re(%v(\d+)\b)re");
    static const std::regex label(R"re((?:%|^|\n)(l\d+)\b)re");
    std::map<std::string, std::string> constants;
    for (std::sregex_iterator at(text.begin(), text.end(), constant), end; at != end; ++at) {
        constants[(*at)[1]] = (*at)[2];
    }
    std::map<std::string, std::string> texts;
    for (std::sregex_iterator at(text.begin(), text.end(), bytes), end; at != end; ++at) {
        texts[(*at)[1]] = (*at)[2];
    }
    std::map<std::string, std::string> blocks;
    std::vector<std::string> waiting;
    for (const auto& part : partsOf(text)) {
        const auto name = part.find('@');
        if (!part.starts_with("define") || name == std::string::npos) {
            continue;
        }
        if (part.compare(name, 7, "@block.") == 0) {
            blocks[part.substr(name + 1, part.find('(', name) - name - 1)] = part;
        } else if (part.compare(name, 6 + stem.size() + 1, "@\"kex_" + stem + ":") == 0) {
            waiting.push_back(part);
        }
    }
    std::string kept;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < waiting.size(); i++) {
        auto part = waiting[i];
        auto next = waiting.begin() + static_cast<std::ptrdiff_t>(i) + 1;
        for (std::sregex_iterator at(part.begin(), part.end(), block), end; at != end; ++at) {
            const auto found = blocks.find((*at)[1]);
            if (found != blocks.end() && seen.insert(found->first).second) {
                next = waiting.insert(next, found->second) + 1;
            }
        }
        part =
            renumbered(part, value, [](const auto&, const auto& number) { return "%v" + number; });
        part = renumbered(part, label, [](const auto& match, const auto& number) {
            const auto whole = match[0].str();
            return whole.substr(0, whole.find('l')) + "l" + number;
        });
        part = renumbered(part, constantUse, [&](const auto& match, const auto&) {
            return "@constant(" + constants[match[1].str()] + ")";
        });
        part = renumbered(part, bytesUse, [&](const auto& match, const auto&) {
            return "@bytes(" + texts[match[1].str()] + ")";
        });
        kept += part + "\n\n";
    }
    return renumbered(
        kept, block, [](const auto&, const auto& number) { return "@block." + number; });
}

// The first line that differs, with what was expected there.
auto difference(const std::string& expected, const std::string& actual) -> std::string {
    std::istringstream first(expected);
    std::istringstream second(actual);
    std::string wanted;
    std::string got;
    for (int line = 1;; line++) {
        const bool more = static_cast<bool>(std::getline(first, wanted));
        const bool other = static_cast<bool>(std::getline(second, got));
        if (!more && !other) {
            return "";
        }
        if (more != other || wanted != got) {
            return "line " + std::to_string(line) + "\n  expected: " + (more ? wanted : "the end") +
                   "\n  written:  " + (other ? got : "the end");
        }
    }
}

auto compares(const std::string& stem, const std::string& extension, const std::string& actual)
    -> void {
    const auto file = kPrograms / (stem + extension);
    if (std::getenv("KEX_UPDATE_BACKEND_OUTPUT")) {
        std::ofstream(file) << actual;
        return;
    }
    const auto differs = difference(read(file), actual);
    if (!differs.empty()) {
        throw std::runtime_error(
            file.string() + ", " + differs +
            "\n  If that is meant, `make update-backend-output` and look at the diff.");
    }
}

} // namespace

auto main() -> int {
    std::set<std::string> stems;
    for (const auto& entry : std::filesystem::directory_iterator(kPrograms)) {
        if (entry.path().extension() == ".kex") {
            stems.insert(entry.path().stem().string());
        }
    }
    describe("What the backends write", [&]() {
        for (const auto& stem : stems) {
            it("for " + stem + ".kex, as JavaScript", [stem]() {
                const auto text = written("--emit-js", stem, ".mjs");
                compares(stem, ".mjs", stem == "whole" ? text : javaScriptOf(text, stem));
            });
            it("for " + stem + ".kex, as LLVM IR", [stem]() {
                const auto text = written("--emit-llvm", stem, ".ll");
                compares(stem, ".ll", stem == "whole" ? text : llvmOf(text, stem));
            });
        }
    });
    return runAll();
}
