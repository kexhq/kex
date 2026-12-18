// A program's own module file named like a standard-library module shadows
// the stdlib's module in that program (kexhq/kex#840): lib/parsing.kex
// declaring `module Parsing` is the program's `Parsing`, in every mode, while
// the stdlib's own code (JSON, written with the stdlib's Parsing) keeps the
// stdlib's. A file that only happens to have a stdlib module's name, without
// declaring that module (a program of its own, or a stray file in an older
// syntax), is not that module: the stdlib's is used and the file is never
// read.
//
// The cases need files beside the entry, so they drive the real binary in a
// directory of their own rather than living in spec/, where such a file would
// shadow the module for every other spec.
#include "test.hxx"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

using namespace test;

namespace {

struct Project {
    std::filesystem::path root;
    std::filesystem::path main;

    ~Project() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

auto writeFile(const std::filesystem::path& path, const std::string& contents) -> void {
    std::ofstream file(path);
    file << contents;
}

// An entry file and one more file beside it.
auto makeProject(const std::string& name, const std::string& contents, const std::string& entry)
    -> std::shared_ptr<Project> {
    auto project = std::make_shared<Project>();
    char tmp[] = "/tmp/kex_stdlib_shadow_XXXXXX";
    project->root = mkdtemp(tmp);
    writeFile(project->root / name, contents);
    project->main = project->root / "main.kex";
    writeFile(project->main, entry);
    return project;
}

struct Result {
    std::string output;
    int exitCode = -1;
};

auto run(const Project& project, const std::string& mode) -> Result {
    const auto outPath = project.root / "run.out";
    std::string command = std::string(KEX_BINARY_PATH) + " " + mode + " --no-colors " +
                          project.main.string() + " > " + outPath.string() + " 2>&1";
    const int status = std::system(command.c_str());
    std::ifstream file(outPath);
    std::stringstream buffer;
    buffer << file.rdbuf();
    return {buffer.str(), WIFEXITED(status) ? WEXITSTATUS(status) : -1};
}

auto has(const std::string& text, const std::string& part) -> bool {
    return text.find(part) != std::string::npos;
}

// An opt-in module of the program's own, beside the stdlib's JSON, which is
// written with the stdlib's Parsing.
constexpr const char* kOwnParsing = R"KEX(module Parsing

let greeting = "own parsing"
)KEX";

constexpr const char* kParsingEntry = R"KEX(using Parsing

main do
  IO.printLine(greeting)
  IO.printLine(Parsing.greeting)
  IO.printLine(JSON.parse("[1, 2]").map { |value| value.inspected }.or("bad"))
end
)KEX";

// A prelude module of the program's own, named qualified with no `using`.
constexpr const char* kOwnConsole = R"KEX(module Console

let label = "own console"
)KEX";

constexpr const char* kConsoleEntry = R"KEX(main do
  IO.printLine(Console.label)
end
)KEX";

constexpr const char* kConsoleMissEntry = R"KEX(main do
  IO.printLine(Console.enabled?.to(String))
end
)KEX";

// A program named like a stdlib module, declaring no module.
constexpr const char* kStrayProgram = R"KEX(main do
  IO.printLine("stray")
end
)KEX";

constexpr const char* kMathEntry = R"KEX(main do
  IO.printLine(Math.sqrt(16.0).to(String))
end
)KEX";

// A file in an older syntax (`->` in a match clause) whose header names
// another module than its path: not the program's `Units`, so `using
// Units.SI` is the stdlib's.
constexpr const char* kBrokenStray = R"KEX(module Units.SI

let f(x) = match x do
  1 -> 2
end
)KEX";

constexpr const char* kUnitsEntry = R"KEX(using Units.SI

main do
  IO.printLine(5.kilometer.to(String))
end
)KEX";

} // namespace

int main() {
    const auto parsing = makeProject("parsing.kex", kOwnParsing, kParsingEntry);
    const auto console = makeProject("console.kex", kOwnConsole, kConsoleEntry);
    const auto consoleMiss = makeProject("console.kex", kOwnConsole, kConsoleMissEntry);
    const auto math = makeProject("math.kex", kStrayProgram, kMathEntry);
    const auto broken = makeProject("units.kex", kBrokenStray, kUnitsEntry);
    const auto own = makeProject(
        "geometry.kex", "module Geometry\n\nlet square(n: Integer) -> Integer = n * n\n",
        "using Geometry\n\nmain do\n  IO.printLine(square(4).to(String))\nend\n");

    describe("a module file of the program's own with a stdlib module's name", [&]() {
        for (const auto* mode : {"-R", "-r"}) {
            it(std::string("shadows an opt-in module, beside the stdlib's own use of it, in ") +
                   mode,
               [&, mode]() {
                   const auto result = run(*parsing, mode);
                   assertEqual(result.exitCode, 0, result.output);
                   assertEqual(
                       result.output,
                       std::string("own parsing\nown parsing\nArray([Int(1), Int(2)])\n"),
                       result.output);
               });
            it(std::string("shadows a prelude module in ") + mode, [&, mode]() {
                const auto result = run(*console, mode);
                assertEqual(result.exitCode, 0, result.output);
                assertEqual(result.output, std::string("own console\n"), result.output);
            });
        }
        it("checks clean in -C", [&]() {
            for (const auto& project : {parsing, console}) {
                const auto result = run(*project, "-C");
                assertEqual(result.exitCode, 0, result.output);
            }
        });
        it("does not reach the stdlib's functions through the program's module", [&]() {
            const auto result = run(*consoleMiss, "-C");
            assertEqual(result.exitCode, 1, result.output);
            assertTrue(has(result.output, "enabled?"), result.output);
            assertFalse(has(result.output, "~program"), result.output);
        });
    });

    describe("a file that only has a stdlib module's name", [&]() {
        for (const auto* mode : {"-C", "-R", "-r"}) {
            it(std::string("is not the module, when it declares none, in ") + mode, [&, mode]() {
                const auto result = run(*math, mode);
                assertEqual(result.exitCode, 0, result.output);
                assertFalse(has(result.output, "stray"), result.output);
            });
            it(std::string("is not parsed when it declares another module, in ") + mode,
               [&, mode]() {
                   const auto result = run(*broken, mode);
                   assertEqual(result.exitCode, 0, result.output);
                   assertFalse(has(result.output, "expected '=>'"), result.output);
                   assertFalse(has(result.output, "kilometer"), result.output);
               });
        }
    });

    describe("a module of the program's own", [&]() {
        it("still loads when its name is not the standard library's", [&]() {
            const auto result = run(*own, "-R");
            assertEqual(result.exitCode, 0, result.output);
            assertEqual(result.output, std::string("16\n"));
        });
    });

    return runAll();
}
