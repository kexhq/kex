// A trait one module declares, implemented in another, used back in the
// first: its functions take any implementor, though none existed when it was
// compiled. Run on BEAM, where each module is compiled apart and finds the
// implementation from the value, and in the walker.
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

const char* const PLUG = R"KEX(module Plug

trait Plugin do
  title : String
  scaled : Integer -> Integer
  foul fire : String -> Void
  let label(mark: String) -> String = "${mark}${this.title}"
  let loud -> String = this.label("!").upperCase
  foul twice(text: String) -> Void do
    this.fire(text)
    this.fire(text)
  end
end

let titleOf(p: Plugin) -> String = p.title
let bound(P is Plugin => p: P, by: Integer) -> Integer = p.scaled(by)
let loudOf(p: Plugin) -> String = p.loud
let labels(P is Plugin => ps: [P]) -> [String] = ps.map { |p| p.label("#") }
let scales(P is Plugin => ps: [P], by: Integer) -> [Integer] = ps.map { |p| p.scaled(by) }

foul fireAll(P is Plugin => ps: [P], text: String) -> Void do
  ps.each { |p| p.fire(text) }
end

foul fireTwice(p: Plugin, text: String) -> Void do
  p.twice(text)
end
)KEX";

const char* const PLUGS = R"KEX(module Plugs

using Plug

record Echo do
  prefix : String
end

make Echo, implement: Plugin do
  let title -> String = "echo"
  let scaled(by: Integer) -> Integer = by * 2
  foul fire(text: String) -> Void = IO.printLine("${@prefix}${text}")
end

type Mode = Quiet | Loud(Integer)

make Mode, implement: Plugin do
  let title(@Quiet) -> String = "quiet"
  let title(@Loud(n)) -> String = "loud ${n}"
  let scaled(by: Integer) -> Integer = by + 1
  foul fire(text: String) -> Void = IO.printLine("mode ${text}")
end

make String, implement: Plugin do
  let title -> String = this
  let scaled(by: Integer) -> Integer = this.length * by
  let label(mark: String) -> String = "own ${mark}${this}"
  foul fire(text: String) -> Void = IO.printLine("${this} ${text}")
end
)KEX";

const char* const MIDDLE = R"KEX(module Middle

using Plug
using Plugs

let through(P is Plugin => ps: [P]) -> [String] = labels(ps)
let made -> [Mode] = [Quiet, Loud(3)]
foul go(p: Plugin) -> Void = fireTwice(p, "via")
)KEX";

// Implemented where it is declared, for one built-in type.
const char* const SOLO = R"KEX(module Solo

trait Costed do
  cost : Integer
  let dear? -> Bool = this.cost > 100
end

make Integer, implement: Costed do
  let cost -> Integer = this
end

type Level = Low | High(Integer)

trait Weighed do
  weight : Integer
end

make Level, implement: Weighed do
  let weight -> Integer = 7
end

let weights(T is Weighed => xs: [T]) -> [Integer] = xs.map { |x| x.weight }
let costs(T is Costed => xs: [T]) -> [Integer] = xs.map { |x| x.cost }
let dears(T is Costed => xs: [T]) -> [Bool] = xs.map { |x| x.dear? }
)KEX";

const char* const BESIDE = R"KEX(using Solo

record Own do
  n : Integer
end

make Own, implement: Costed do
  let cost -> Integer = @n
end

make Own, implement: Weighed do
  let weight -> Integer = @n
end

main do
  IO.printLine(weights([Own { n: 2 }]))
  IO.printLine(weights([Low]))
  IO.printLine(costs([Own { n: 200 }]))
  IO.printLine(dears([Own { n: 200 }]))
  IO.printLine(costs([3]))
end
)KEX";

// A plain function and one of a `make` with one name, each in its own module (kexhq/kex#1588).
const char* const ROUTES = R"KEX(module Routes do
  let find(path: String, name: String) -> String = "route ${path} ${name}"
  let tie(head: Heads.Head, name: String) -> String = "plain"
end
)KEX";

const char* const HEADS = R"KEX(module Heads do
  record Head do
    label : String
  end

  make Head do
    let find(name: String) -> String = "head ${name}"
    let tie(name: String) -> String = "made"
  end
end
)KEX";

struct Project {
    std::filesystem::path root;

    Project() {
        char path[] = "/tmp/kex_trait_across_modules_XXXXXX";
        root = mkdtemp(path);
        write("plug.kex", PLUG);
        write("plugs.kex", PLUGS);
        write("middle.kex", MIDDLE);
        write("solo.kex", SOLO);
        write("routes.kex", ROUTES);
        write("heads.kex", HEADS);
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
        write("main.kex", program);
        const auto output = root / "output";
        const auto command = std::string(KEX_BINARY_PATH) + " " + mode +
                             " --no-colors --source-root " + root.string() + " " +
                             (root / "main.kex").string() + " > " + output.string() + " 2>&1";
        const int status = std::system(command.c_str());
        std::ifstream file(output);
        std::stringstream buffer;
        buffer << file.rdbuf();
        return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, buffer.str()};
    }
};

const char* const OWN = R"KEX(using Plug

record Own do
  n : Integer
end

make Own, implement: Plugin do
  let title -> String = "own ${@n}"
  let scaled(by: Integer) -> Integer = @n * by
  foul fire(text: String) -> Void = IO.printLine("${@n} ${text}")
end

make Integer, implement: Plugin do
  let title -> String = "integer"
  let scaled(by: Integer) -> Integer = this * by
  foul fire(text: String) -> Void = IO.printLine("${text} ${this}")
end

main do
  IO.printLine(titleOf(Own { n: 2 }))
  IO.printLine(bound(Own { n: 2 }, 5))
  IO.printLine(loudOf(Own { n: 2 }))
  IO.printLine(labels([Own { n: 2 }]))
  IO.printLine(scales([3, 4], 5))
  fireAll([Own { n: 2 }], "a")
  fireTwice(7, "b")
end
)KEX";

const char* const OWN_OUTPUT = "own 2\n10\n!OWN 2\n[\"#own 2\"]\n[15, 20]\n2 a\nb 7\nb 7\n";

const char* const ANOTHER = R"KEX(using Plug
using Plugs

main do
  IO.printLine(titleOf("text"))
  IO.printLine(labels(["text"]))
  IO.printLine(loudOf("text"))
  IO.printLine(labels([Quiet, Loud(2)]))
  IO.printLine(bound(Echo { prefix: "" }, 5))
  fireAll([Quiet, Loud(2)], "a")
  fireTwice(Echo { prefix: "> " }, "b")
end
)KEX";

const char* const ANOTHER_OUTPUT =
    "text\n[\"own #text\"]\nOWN !TEXT\n[\"#quiet\", \"#loud 2\"]\n10\nmode a\nmode a\n> b\n> b\n";

const char* const THROUGH = R"KEX(using Middle

main do
  IO.printLine(through(made))
  go("text")
end
)KEX";

const char* const THROUGH_OUTPUT = "[\"#quiet\", \"#loud 3\"]\ntext via\ntext via\n";

const char* const BEST_FIT = R"KEX(using Routes
using Heads

main do
  let head = Head { label: "h" }
  IO.printLine("${find(head, "a")} | ${head.find("a")} | ${find("/p", "a")} | ${"/p".find("a")}")
end
)KEX";

const char* const TIE = R"KEX(using Routes
using Heads

main do
  IO.printLine(Head { label: "h" }.tie("a"))
end
)KEX";

auto prints(const std::string& mode, const char* program, const std::string& expected) -> void {
    const auto [status, text] = Project().run(mode, program);
    assertTrue(status == 0, "the program failed: " + text);
    assertTrue(text == expected, "unexpected output: " + text);
}

} // namespace

int main() {
    describe("a trait's functions, called from the module declaring it", []() {
        for (const std::string mode : {"", "-R"}) {
            const auto backend = mode.empty() ? std::string(" on BEAM") : " in the walker";
            it("reach the types of the program" + backend,
               [mode]() { prints(mode, OWN, OWN_OUTPUT); });
            it("reach the types of another module" + backend,
               [mode]() { prints(mode, ANOTHER, ANOTHER_OUTPUT); });
            it("reach them through a module between the two" + backend,
               [mode]() { prints(mode, THROUGH, THROUGH_OUTPUT); });
            it("do not take one type's implementation for another's" + backend,
               [mode]() { prints(mode, BESIDE, "[2]\n[7]\n[200]\n[true]\n[3]\n"); });
        }
    });
    describe("a plain function and one of a `make`, each in its own module", []() {
        for (const std::string mode : {"", "-R"}) {
            const auto backend = mode.empty() ? std::string(" on BEAM") : " in the walker";
            it("are chosen by what fits, in either form" + backend,
               [mode]() { prints(mode, BEST_FIT, "head a | head a | route /p a | route /p a\n"); });
            it("are ambiguous where both fit as well" + backend, [mode]() {
                const auto [status, text] = Project().run(mode, TIE);
                assertTrue(status != 0, "the program ran: " + text);
                assertTrue(text.find("ambiguous") != std::string::npos, "unexpected: " + text);
            });
        }
    });
    return runAll();
}
