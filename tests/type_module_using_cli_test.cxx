// A type's receiver-less functions live in a module named after it, beside
// its record (`record Geo` and `module Geo do ... end` in `module Geo`). The
// rule the stdlib follows holds for a module of the program's own and for one
// from another source root, as Tey passes a dependency (a sibling package of
// a monorepo, too):
//
// - the full name, `Geo.Geo.of`, needs no `using`;
// - `using Geo` lets the module be left out, `Geo.of`;
// - without it, `Geo.of` is an error the check reports;
// - under it, a bare `of` is still an error.
//
// And in the walker, a module function named like the type's own
// (`text.to(Integer)` in `module Geo`, beside `make Geo`'s `to(Integer)`)
// is not the type's: it called `make Geo`'s with a String.
#include "test.hxx"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

using namespace test;

namespace {

const char* const GEO = R"KEX(module Geo

record Geo do
  x : Integer
end

make Geo do
  let to(Integer) -> Integer? = Just(@x)
end

module Geo do
  let ORIGIN = Geo { x: 0 }
  let of(x: Integer) -> Geo = Geo { x: x }
  let parse(text: String) -> Integer? = text.to(Integer)
end

record Point do
  x : Integer
  y : Integer
end

module Point do
  let of(x: Integer, y: Integer) -> Point = Point { x: x, y: y }
end

let twice(g: Geo) -> Integer = g.x * 2
)KEX";

const char* const FULL = R"KEX(main do
  IO.printLine(Geo.Geo.of(3).x)
  IO.printLine(Geo.Geo.ORIGIN.x)
  IO.printLine(Geo.Geo.parse("5"))
  IO.printLine(Geo.Geo.of(4).to(Integer))
  IO.printLine(Geo.twice(Geo.Geo.of(3)))
  IO.printLine(Geo.Point.of(1, 2).y)
end
)KEX";

const char* const USING = R"KEX(using Geo

main do
  IO.printLine(Geo.of(3).x)
  IO.printLine(Geo.ORIGIN.x)
  IO.printLine(Geo.parse("5"))
  IO.printLine(Geo.of(4).to(Integer))
  IO.printLine(twice(Geo.of(3)))
  IO.printLine(Point.of(1, 2).y)
end
)KEX";

const char* const EXPECTED = "3\n0\n5\n4\n6\n2\n";

const char* const SHORT_WITHOUT_USING = R"KEX(main do
  IO.printLine(Geo.of(3).x)
end
)KEX";

const char* const BARE_UNDER_USING = R"KEX(using Geo

main do
  IO.printLine(of(3).x)
end
)KEX";

// Where the library sits: in the app's own source root, or in a source root
// of its own, as Tey passes a dependency or a monorepo's sibling package.
enum class Layout { Local, Package };

struct Project {
    std::filesystem::path root;
    Layout layout;

    explicit Project(Layout layout) : layout(layout) {
        char path[] = "/tmp/kex_type_module_using_XXXXXX";
        root = mkdtemp(path);
        std::filesystem::create_directories(root / "app");
        std::filesystem::create_directories(root / "packages" / "geo" / "src");
        write(layout == Layout::Local ? "app/geo.kex" : "packages/geo/src/geo.kex", GEO);
    }

    ~Project() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }

    auto write(const std::string& path, const std::string& contents) -> void {
        std::ofstream file(root / path);
        file << contents;
    }

    // Runs `kex <mode>` on `program`, returning its exit status and output.
    auto run(const std::string& mode, const std::string& program) -> std::pair<int, std::string> {
        write("app/main.kex", program);
        const auto app = (root / "app").string();
        auto roots = " --source-root " + app;
        if (layout == Layout::Package) {
            roots += " --source-root " + (root / "packages" / "geo" / "src").string();
        }
        const auto output = root / "output";
        const auto command = std::string(KEX_BINARY_PATH) + " " + mode + " --no-colors" + roots +
                             " " + app + "/main.kex > " + output.string() + " 2>&1";
        const int status = std::system(command.c_str());
        std::ifstream file(output);
        std::stringstream buffer;
        buffer << file.rdbuf();
        return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, buffer.str()};
    }
};

auto runs(Layout layout, const std::string& mode, const char* program) -> void {
    Project project(layout);
    const auto [status, text] = project.run(mode, program);
    assertTrue(status == 0, "the program failed: " + text);
    assertTrue(text == EXPECTED, "unexpected output: " + text);
}

auto rejects(Layout layout, const std::string& mode, const char* program, const std::string& error)
    -> void {
    Project project(layout);
    const auto [status, text] = project.run(mode, program);
    assertTrue(status != 0, "the program was accepted: " + text);
    assertTrue(text.find(error) != std::string::npos, "not the expected error: " + text);
}

auto describeLayout(const std::string& name, Layout layout) -> void {
    describe(name, [layout]() {
        for (const std::string mode : {"", "-R"}) {
            const auto backend = mode.empty() ? std::string(" on BEAM") : " in the walker";
            it("reaches the full name without a using" + backend,
               [layout, mode]() { runs(layout, mode, FULL); });
            it("reaches the short name under a using" + backend,
               [layout, mode]() { runs(layout, mode, USING); });
            it("rejects the short name without a using" + backend, [layout, mode]() {
                rejects(layout, mode, SHORT_WITHOUT_USING, "`Geo` has no function `of`");
            });
            it("rejects a bare name under a using" + backend, [layout, mode]() {
                rejects(layout, mode, BARE_UNDER_USING, "undefined function: `of`");
            });
        }
        it("reports the short name without a using in --check", [layout]() {
            rejects(layout, "--check", SHORT_WITHOUT_USING, "`Geo` has no function `of`");
        });
    });
}

} // namespace

int main() {
    describeLayout("a type's own module in the program's source root", Layout::Local);
    describeLayout("a type's own module in a dependency's source root", Layout::Package);
    return runAll();
}
