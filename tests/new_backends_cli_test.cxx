// The backends beside BEAM (src/backend/, kexhq/kex#1659): `kex --emit-js` and
// `--emit-llvm` on programs of examples/ and on what those do not reach, run
// with Node and with clang's executable. What each prints is what BEAM prints,
// written here. Without Node or clang that half is skipped, and says so.
#include "../src/backend/backend.hxx"
#include "test.hxx"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

using namespace test;

namespace {

struct Ran {
    int status;
    std::string output;
};

// `command`'s status and what it wrote, errors among it.
auto run(const std::string& command) -> Ran {
    std::string output;
    auto* pipe = popen((command + " 2>&1").c_str(), "r");
    char buffer[4096];
    while (const auto count = fread(buffer, 1, sizeof buffer, pipe)) {
        output.append(buffer, count);
    }
    const int status = pclose(pipe);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, output};
}

struct Folder {
    std::filesystem::path path;
    Folder() {
        char name[] = "/tmp/kex_new_backends_XXXXXX";
        path = mkdtemp(name);
    }
    ~Folder() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    auto write(const std::string& name, const std::string& text) const -> std::string {
        std::ofstream(path / name) << text;
        return (path / name).string();
    }
};

const std::string kKex = std::string("\"") + KEX_BINARY_PATH + "\" --no-color ";

auto has(const std::string& program) -> bool {
    static const auto check = [](const std::string& name) {
        const bool found = run(name + " --version").status == 0;
        if (!found) {
            std::printf("SKIPPED: no `%s` to run what the backend emits\n", name.c_str());
        }
        return found;
    };
    static const bool node = check("node");
    static const bool clang = check("clang");
    return program == "node" ? node : clang;
}

auto stem(const std::string& file) -> std::string {
    return std::filesystem::path(file).stem().string();
}

auto throughJavaScript(const std::string& file) -> Ran {
    const Folder out;
    const auto emitted = run(kKex + "--emit-js -o " + out.path.string() + " " + file);
    if (emitted.status != 0) {
        return emitted;
    }
    return run("node " + (out.path / (stem(file) + ".mjs")).string());
}

const std::string kClang =
    "clang -O1 -std=c++20 -fno-exceptions -Wall -Wextra -Werror -Wno-override-module ";

struct Runtime {
    Ran ran;
    std::string object;
};

// Whether the program has regular expressions, whose runtime needs PCRE2.
auto usesPcre2(const std::string& source) -> bool {
    std::ifstream file(source);
    std::string first;
    std::getline(file, first);
    return first + "\n" == kex::backend::kUsesPcre2;
}

// The native runtime, compiled once with and once without regular expressions:
// each program is given one of the two.
auto compiledRuntime(const std::string& source) -> Runtime {
    static const Folder folder;
    static std::map<bool, Runtime> runtimes;
    const bool pcre2 = usesPcre2(source);
    auto found = runtimes.find(pcre2);
    if (found == runtimes.end()) {
        const auto object =
            (folder.path / (pcre2 ? "kex_runtime_pcre2.o" : "kex_runtime.o")).string();
        found =
            runtimes
                .emplace(
                    pcre2,
                    Runtime{
                        run(kClang + "-I\"" KEX_GMP_INCLUDE "\" -I\"" KEX_PCRE2_INCLUDE "\" -c " +
                            source + " -o " + object),
                        object})
                .first;
    }
    return found->second;
}

auto throughLlvm(const std::string& file) -> Ran {
    const Folder out;
    const auto emitted = run(kKex + "--emit-llvm -o " + out.path.string() + " " + file);
    if (emitted.status != 0) {
        return emitted;
    }
    const auto folder = out.path.string();
    const auto runtime = compiledRuntime(folder + "/kex_runtime.cxx");
    if (runtime.ran.status != 0) {
        return runtime.ran;
    }
    const auto built =
        run(kClang + folder + "/" + stem(file) + ".ll " + runtime.object + " \"" KEX_GMP_LIB "\"" +
            (usesPcre2(folder + "/kex_runtime.cxx")
                 ? " \"" KEX_PCRE2_LIB "\" -Wl,-rpath," +
                       std::filesystem::path(KEX_PCRE2_LIB).parent_path().string()
                 : "") +
            " -lm -o " + folder + "/program");
    return built.status == 0 ? run(folder + "/program") : built;
}

auto prints(const std::string& file, const std::string& expected, int status = 0) -> void {
    if (has("node")) {
        const auto js = throughJavaScript(file);
        assertEqual(js.output, expected, "JavaScript");
        assertEqual(js.status, status, "JavaScript");
    }
    if (has("clang")) {
        const auto native = throughLlvm(file);
        assertEqual(native.output, expected, "native");
        assertEqual(native.status, status, "native");
    }
}

auto programPrints(const std::string& source, const std::string& expected) -> void {
    const Folder folder;
    prints(folder.write("program.kex", source), expected);
}

// What a program that fails prints, with `FILE` for its own name.
auto programFails(const std::string& source, std::string expected) -> void {
    const Folder folder;
    const auto file = folder.write("program.kex", source);
    for (auto at = expected.find("FILE"); at != std::string::npos; at = expected.find("FILE")) {
        expected.replace(at, 4, file);
    }
    prints(file, expected, 1);
}

// `backend`'s runtime defines `both` and `alone`, and nothing else.
auto defines(
    kex::backend::Kind backend, std::set<std::string> both, const std::set<std::string>& alone)
    -> void {
    both.insert(alone.begin(), alone.end());
    const auto& runtime = kex::backend::backendFor(backend);
    std::string wrong;
    for (const auto& name : both) {
        wrong += runtime.intrinsics().contains(name) ? "" : "\n  lacks " + name;
    }
    for (const auto& name : runtime.intrinsics()) {
        wrong += both.contains(name) ? "" : "\n  has, though the test does not say so, " + name;
    }
    assertTrue(wrong.empty(), runtime.name() + ":" + wrong);
}

auto refuses(const std::string& source, const std::string& flags, const std::string& message)
    -> void {
    const Folder folder;
    const auto file = folder.write("program.kex", source);
    for (const std::string mode : {"--emit-js", "--emit-llvm"}) {
        const auto ran =
            run(kKex + mode + " " + flags + " -o " + folder.path.string() + " " + file);
        assertTrue(ran.status != 0, mode + " accepted it");
        assertTrue(ran.output.find(message) != std::string::npos, ran.output);
        assertFalse(std::filesystem::exists(folder.path / "program.mjs"), "wrote a file");
        assertFalse(std::filesystem::exists(folder.path / "program.ll"), "wrote a file");
    }
}

} // namespace

int main() {
    describe("the JavaScript and native backends", []() {
        it("print what examples/hello.kex, fact.kex and fizzbuzz.kex do", []() {
            prints("examples/hello.kex", "Hello, world!\n");
            prints("examples/fact.kex", "24\n");
            std::string fizzbuzz;
            for (int n = 1; n <= 100; n++) {
                const std::string word =
                    std::string(n % 3 == 0 ? "Fizz" : "") + (n % 5 == 0 ? "Buzz" : "");
                fizzbuzz += (word.empty() ? std::to_string(n) : word) + "\n";
            }
            prints("examples/fizzbuzz.kex", fizzbuzz);
        });

        it("print what examples/fib.kex, loop_counter.kex and mandelbrot.kex do", []() {
            prints("examples/fib.kex", "fib(30) = 832040\n");
            prints(
                "examples/loop_counter.kex", "0\n"
                                             "1\n"
                                             "2\n"
                                             "3\n"
                                             "4\n"
                                             "5\n"
                                             "6\n"
                                             "7\n"
                                             "8\n"
                                             "9\n"
                                             "sum of odds below 10: 25\n"
                                             "(0,0) (0,1) (0,2) \n"
                                             "(1,0) (1,1) (1,2) \n"
                                             "(2,0) (2,1) (2,2) \n"
                                             "t-minus 3\n"
                                             "t-minus 2\n"
                                             "t-minus 1\n");
            prints(
                "examples/mandelbrot.kex",
                ".............:::::::::::---------------------------------:::::::::::::::::::::\n"
                "...........::::::::---------------------======+# #++=====-----::::::::::::::::\n"
                "..........::::::--------------------=======+++** * :.*+=====-----:::::::::::::\n"
                "........:::::--------------------========++++*# .%*=%#*++=====------::::::::::\n"
                ".......:::--------------------========+++***#%-@@@@@@-#*+++++===-------:::::::\n"
                "......:::------------------=======+++#% %%%  .-.@@@@ :  %#***%*+==------::::::\n"
                ".....::-----------------====++++++**#.+@@%@@@@@@@@@@@@@@-#:#*+ %+==-------::::\n"
                ".....:--------------==+++++++++****%-:#@@@@@@@@@@@@@@@@@@@@@@#%*++==-------:::\n"
                "....:--------=====+*#+%##########%%:#@@@@@@@@@@@@@@@@@@@@@@@@@: .+===-------::\n"
                "....---========++++*# -##-=. ::  .-*@@@@@@@@@@@@@@@@@@@@@@@@@@..#*===--------:\n"
                "...--=======+++++*##%:+=@@@@@@@@-*-@@@@@@@@@@@@@@@@@@@@@@@@@@@:.#+====--------\n"
                "...=======****##%.-=+ @@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@ #*+====--------\n"
                "...@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@-- #*++====--------\n"
                "...=======****##%.-=+ @@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@ #*+====--------\n"
                "...--=======+++++*##%:+=@@@@@@@@-*-@@@@@@@@@@@@@@@@@@@@@@@@@@@:.#+====--------\n"
                "....---========++++*# -##-=. ::  .-*@@@@@@@@@@@@@@@@@@@@@@@@@@..#*===--------:\n"
                "....:--------=====+*#+%##########%%:#@@@@@@@@@@@@@@@@@@@@@@@@@: .+===-------::\n"
                ".....:--------------==+++++++++****%-:#@@@@@@@@@@@@@@@@@@@@@@#%*++==-------:::\n"
                ".....::-----------------====++++++**#.+@@%@@@@@@@@@@@@@@-#:#*+ %+==-------::::\n"
                "......:::------------------=======+++#% %%%  .-.@@@@ :  %#***%*+==------::::::\n"
                ".......:::--------------------========+++***#%-@@@@@@-#*+++++===-------:::::::\n"
                "........:::::--------------------========++++*# .%*=%#*++=====------::::::::::\n"
                "..........::::::--------------------=======+++** * :.*+=====-----:::::::::::::\n"
                "...........::::::::---------------------======+# #++=====-----::::::::::::::::\n"
                ".............:::::::::::---------------------------------:::::::::::::::::::::\n");
        });

        // `throughLlvm` gives clang GMP's place itself, so it cannot notice.
        it("say how to compile what --emit-llvm writes", []() {
            const Folder out;
            const auto emitted =
                run(kKex + "--emit-llvm -o " + out.path.string() + " examples/fact.kex");
            assertEqual(emitted.status, 0, emitted.output);
            std::ifstream file(out.path / "fact.ll");
            std::string firstLine;
            std::getline(file, firstLine);
            assertEqual(
                firstLine,
                std::string(
                    "; Compile with: clang -O2 -std=c++20 -fno-exceptions -Wno-override-module "
                    "<this file> "
                    "kex_runtime.cxx $(pkg-config --cflags --libs gmp) -lm"),
                "the first line of fact.ll");
        });

        it("keep Integers exact, however large", []() {
            programPrints(
                R"KEX(factorial : Integer -> Integer
let factorial(0) = 1
let factorial(n) = n * factorial(n - 1)

let below(n: Integer) -> Integer = n - 1

main do
  IO.printLine(factorial(25))
  # Large, and small again.
  IO.printLine(factorial(1000) / factorial(998))
  IO.printLine(factorial(25) - factorial(25) + 1)
  # Where a JavaScript number, and 63 bits, stop being enough.
  IO.printLine(9007199254740991 + below(3))
  IO.printLine(4611686018427387903 + below(2))
  IO.printLine(-4611686018427387904 - below(2))
  IO.printLine(factorial(21) == factorial(20) * 21)
  IO.printLine(factorial(25) > factorial(24))
end
)KEX",
                "15511210043330985984000000\n999000\n1\n9007199254740993\n4611686018427387904\n"
                "-4611686018427387905\ntrue\ntrue\n");
        });

        it("divide toward zero, with the sign of the dividend left over", []() {
            programPrints(
                R"KEX(let show(a: Integer, b: Integer) -> String = "${a / b} ${a % b}"

main do
  IO.printLine(show(7, 2))
  IO.printLine(show(-7, 2))
  IO.printLine(show(7, -2))
  IO.printLine(show(-7, -2))
  IO.printLine(show(-4, 2))
end
)KEX",
                "3 1\n-3 -1\n-3 1\n3 -1\n-2 0\n");
        });

        it("print text beyond ASCII", []() {
            programPrints(
                R"KEX(let greet(name: String) -> String = "Szia, ${name}! ～ 😀 \"\\\""

main do
  IO.printLine(greet("Ákos"))
end
)KEX",
                "Szia, Ákos! ～ 😀 \"\\\"\n");
        });

        it("call themselves last any number of times", []() {
            programPrints(
                R"KEX(let count(n: Integer, sum: Integer) -> Integer do
  return sum if n == 0

  count(n - 1, sum + n)
end

main do
  IO.printLine(count(1000000, 0))
end
)KEX",
                "500000500000\n");
        });

        it("take blocks, guards, variants and records", []() {
            programPrints(
                R"KEX(type Shape = Circle(Integer) | Square(Integer, Integer)

record Point do
  x : Integer
  y : Integer
end

area : Shape -> Integer
let area(Circle(r)) = 3 * r * r
let area(Square(a, b)) = a * b

let size(n: Integer) -> String do
  match n do
    0 => "none"
    x when x > 100 && x < 200 => "hundreds"
    x when x < 0 || x > 1000 => "far"
    _ => "some"
  end
end

let twice(x: Integer, f: Integer -> Integer) -> Integer = f(f(x))

main do
  let k = 10
  let p = Point { x: 1, y: 2 }
  IO.printLine(twice(5) { |x| x * k })
  IO.printLine(area(Circle(2)) + area(Square(2, 3)) + p.x + p.y)
  [0, 150, 2000, 50].each { |n| IO.printLine(size(n)) }
  (1..2).each do |i|
    (1..2).each do |j|
      IO.printLine("${i} ${j} ${i * j + k}")
    end
  end
  IO.printLine(None)
  IO.printLine(())
  IO.printLine(true)
end
)KEX",
                "500\n21\nnone\nhundreds\nfar\nsome\n1 1 11\n1 2 12\n2 1 12\n2 2 14\n\n()\ntrue\n");
        });

        it("tell values apart by their type, and take them apart", []() {
            programPrints(
                R"KEX(type Shape = Circle(Integer) | Square(Integer, Integer) | Empty

record Point do
  x : Integer
  y : Integer
end

record Named do
  name : String
  x : Integer
end

let kind(n: Integer) -> String = "Integer"
let kind(s: String) -> String = "String"
let kind(b: Bool) -> String = "Bool"
let kind(p: Point) -> String = "Point"
let kind(n: Named) -> String = "Named"
let kind(s: Shape) -> String = "Shape"
let kind(xs: [Integer]) -> String = "List"
let kind(f: Integer -> Integer) -> String = "Function"

let swap(pair: (Integer, String)) -> (String, Integer) do
  let (a, b) = pair
  (b, a)
end

main do
  IO.printLine(kind(1))
  IO.printLine(kind("a"))
  IO.printLine(kind(true))
  IO.printLine(kind(Point { x: 1, y: 2 }))
  IO.printLine(kind(Named { name: "n", x: 7 }))
  IO.printLine(kind(Circle(1)))
  IO.printLine(kind(Square(1, 2)))
  IO.printLine(kind(Empty))
  IO.printLine(kind([1]))
  IO.printLine(kind([]))
  IO.printLine(kind { |x| x + 1 })
  let (word, number) = swap((3, "three"))
  IO.printLine("${word} ${number}")
  let moved = Point { x: 1, y: 5 }
  IO.printLine(moved.x + moved.y)
  IO.printLine(Named { name: "n", x: 7 }.x)
end
)KEX",
                "Integer\nString\nBool\nPoint\nNamed\nShape\nShape\n"
                "Shape\nList\nList\nFunction\nthree 3\n6\n7\n");
        });

        it("pass values between names that have a type and names that do not", []() {
            programPrints(
                R"KEX(record Point do
  x : Integer
  name : String
end

let same(v) = v

let word(yes: Bool) -> String do
  return "yes" if yes

  "no"
end

let climb(xs: [Integer]) -> Integer do
  match xs do
    [x | _] when x > 1 => x + 1
    [x | rest] => climb(rest) + x
    _ => 0
  end
end

let renamed(p: Point) -> Point do
  let name = same(p.name)
  Point { x: same(p.x) + 1, name: "${name}!" }
end

main do
  let p = renamed(same(Point { x: 1, name: "a" }))
  IO.printLine(p.name)
  IO.printLine(p.x + same(2))
  IO.printLine(climb([1, 1, 5]))
  let add = { |a: Integer, b: Integer| a + b }
  IO.printLine(add(same(3), p.x))
  IO.printLine(word(same(true) && p.x == 2))
end
)KEX",
                "a!\n4\n8\n5\nyes\n");
        });

        it("print what examples that show records, lists and tuples do", []() {
            for (const std::string name :
                 {"point", "record", "closures", "curry", "blocks", "traits", "optional",
                  "binary_tree", "qsort"}) {
                const auto file = "examples/" + name + ".kex";
                const auto expected = run(kKex + "-R " + file);
                assertEqual(expected.status, 0, expected.output);
                prints(file, expected.output);
            }
        });

        it("show records, constructors and what is in them", []() {
            programPrints(
                R"KEX(module Signals do
  type Light = On | Dim(Integer)

  record Lamp do
    light : Light
  end

  record Badge do
    text : String
  end

  make Badge, implement: Showable do
    let showValue -> String = "badge ${@text}"
  end
end

using Signals

record Point do
  x : Float
  y : Float
end

record Marker do
end

record Named do
  name : String
end

make Named, implement: Showable do
  let showValue -> String = "<${@name}>"
end

type Shape = Circle(Point, Integer) | Empty

make Shape, implement: Showable do
  let showValue -> String do
    match this do
      Empty => "nothing"
      Circle(_, r) => "circle of ${r}"
    end
  end
end

let text(v) = "${v}"

main do
  let named = Named { name: "n" }
  IO.printLine(Point { x: 1.0, y: -2.5 })
  IO.printLine(Marker {})
  IO.printLine(named)
  IO.printLine(text(named))
  IO.printLine([named])
  IO.printLine(text(Just(named)))
  IO.printLine(Circle(Point { x: 0.0, y: 0.0 }, 3))
  IO.printLine([Circle(Point { x: 0.0, y: 0.0 }, 3), Empty])
  IO.printLine([On, Dim(3)])
  IO.printLine(On)
  IO.printLine(Lamp { light: Dim(-1) })
  IO.printLine(text(Badge { text: "b" }))
  IO.printLine([Badge { text: "b" }])
  IO.printLine((1, "a\n\"b\" \\ \${x} \t é", :off, [:"two words", :a@b], None, ()))
  IO.printLine([Just("x"), None])
  IO.printLine([Ok(1), Error("no")])
  IO.printLine(Ok("fine"))
  IO.printLine([1..3, (1..10).by(2)])
  IO.printLine([[1, 2], []])
  IO.printLine(:off)
  IO.printLine({ |x: Integer| x + 1 })
  IO.printLine([12345678901234567890, -7])
  IO.printLine([1.5, 1.0e20])
  IO.printLine([named, named].join)
end
)KEX",
                R"KEX(Point { x: 1.0, y: -2.5 }
Marker {}
<n>
<n>
[Named { name: "n" }]
<n>
circle of 3
[Circle(Point { x: 0.0, y: 0.0 }, 3), Empty]
[On, Dim(3)]
On
Signals.Lamp { light: Dim(-1) }
badge b
[Signals.Badge { text: "b" }]
(1, "a\n\"b\" \\ \${x} \t é", :off, [:"two words", :a@b], None, ())
[Just("x"), None]
[Ok(1), Error("no")]
fine
[1..3, (1..10).by(2)]
[[1, 2], []]
:off
<function>
[12345678901234567890, -7]
[1.5, 1.0e20]
Named { name: "n" }Named { name: "n" }
)KEX");
        });

        it("compare records, constructors, lists and tuples by what they hold", []() {
            programPrints(
                R"KEX(record Pair do
  x : Number
end
type Sort = A(Integer) | B
record Keyed do
  id : Integer
  note : String
end
make Keyed do
  let ==(other: Keyed) -> Bool = @id == other.id
end
record Version do
  major : Integer
  note : String
end
make Version, implement: Comparable do
  let compare(other: Version) -> Ordering = @major.compare(other.major)
end
type Size = Small | Large(Integer) | Medium
type Tree = Empty | Node(Integer, Tree, Tree)

let same(a, b) = a == b
let version(major: Integer, note: String) = Version { major: major, note: note }
main do
  IO.printLine(Pair { x: 1 } == Pair { x: 1.0 })
  IO.printLine([1, 2] == [1, 2])
  IO.printLine(A(1) == A(2))
  IO.printLine(B == B)
  IO.printLine((1, "a") == (1, "a"))
  IO.printLine(Keyed { id: 1, note: "a" } == Keyed { id: 1, note: "b" })
  IO.printLine([Keyed { id: 1, note: "a" }] == [Keyed { id: 1, note: "b" }])
  IO.printLine(same(Keyed { id: 1, note: "a" }, Keyed { id: 1, note: "b" }))
  IO.printLine(Just(Keyed { id: 1, note: "a" }) == Just(Keyed { id: 1, note: "b" }))
  IO.printLine(Keyed { id: 1, note: "a" } != Keyed { id: 1, note: "b" })
  IO.printLine(version(1, "a") == version(1, "b"))
  IO.printLine([version(1, "a")] == [version(1, "b")])
  IO.printLine((1, Just(version(1, "a"))) == (1, Just(version(2, "a"))))
  IO.printLine([version(2, "x"), version(10, "y"), version(10, "z"), version(3, "w")].max)
  IO.printLine([version(2, "x"), version(2, "y")].min)
  IO.printLine([3, 10, 2.5].max)
  IO.printLine(["b", "～", "😀", "a"].max)
  IO.printLine([(2, "a"), (1, "z")].max)
  IO.printLine([[1, 2], [1], [1, 1, 5]].max)
  IO.printLine(Node(1, Empty, Empty) == Node(1, Empty, Empty))
  IO.printLine([1, 2, 3].find { |x| x > 1 })
  IO.printLine([(1, "a"), (2, "b")].find { |n, _| n == 2 })
  IO.printLine([1].find { |x| x > 1 } == None)
  IO.printLine("a" < "b")
  IO.printLine({ |x: Integer| x } == { |x: Integer| x })
  IO.printLine("a" == "a")
  IO.printLine([] == [1])
  IO.printLine(version(2, "a") < version(10, "a"))
  IO.printLine("b".compare("a"))
  IO.printLine(1.compare(1.0))
end
)KEX",
                "true\n"
                "true\n"
                "false\n"
                "true\n"
                "true\n"
                "true\n"
                "false\n"
                "true\n"
                "false\n"
                "false\n"
                "true\n"
                "true\n"
                "false\n"
                "Version { major: 10, note: \"y\" }\n"
                "Version { major: 2, note: \"x\" }\n"
                "10\n"
                "😀\n"
                "(2, \"a\")\n"
                "[1, 2]\n"
                "true\n"
                "2\n"
                "(2, \"b\")\n"
                "true\n"
                "true\n"
                "false\n"
                "true\n"
                "false\n"
                "true\n"
                "Greater\n"
                "Equal\n");
        });

        it("give what a value shows as with to(String)", []() {
            programPrints(
                R"KEX(record Dot do
  x : Integer
end
type Light = On | Dim(Integer)
main do
  IO.printLine([1, 2].to(String).or("none"))
  IO.printLine((1, "a").to(String).or("none"))
  IO.printLine(Dot { x: 1 }.to(String).or("none"))
  IO.printLine(Dim(2).to(String).or("none"))
  IO.printLine((1..3).to(String).or("none"))
  IO.printLine(Just(1).to(String).or("none"))
  IO.printLine(:abc.to(String).or("none"))
  IO.printLine(1.compare(2).to(String).or("none"))
end
)KEX",
                "[1, 2]\n"
                "(1, \"a\")\n"
                "Dot { x: 1 }\n"
                "Dim(2)\n"
                "1..3\n"
                "1\n"
                "abc\n"
                "Less\n");
        });

        it("show a value and its type with IO.inspect", []() {
            programPrints(
                R"KEX(module Signals do
  type Light = On | Dim(Integer)
  record Lamp do
    light : Light
  end
end
using Signals

record Marker do
end

main do
  IO.inspect(1)
  IO.inspect("a")
  IO.inspect([1, 2.5, "x", 3])
  IO.inspect([None, Just(1)])
  IO.inspect([])
  IO.inspect(Just("a"))
  IO.inspect(Lamp { light: On })
  IO.inspect(On)
  IO.inspect([Dim(1), On])
  IO.inspect((1, "a"))
  IO.inspect(1..3)
  IO.inspect(:off)
  IO.inspect(true)
  IO.inspect(None)
  IO.inspect([Ok(1), Error("e")])
end
)KEX",
                "1 : Integer\n"
                "\"a\" : String\n"
                "[1, 2.5, \"x\", 3] : [Integer | Float | String]\n"
                "[None, Just(1)] : [Optional<Integer>]\n"
                "[] : [?]\n"
                "Just(\"a\") : Optional<String>\n"
                "Signals.Lamp { light: On } : Signals.Lamp\n"
                "On : Light\n"
                "[Dim(1), On] : [Light]\n"
                "(1, \"a\") : Tuple\n"
                "1..3 : Range\n"
                ":off : Atom\n"
                "true : Bool\n"
                "None : Optional\n"
                "[Ok(1), Error(\"e\")] : [Result<Integer, ?>]\n");
        });

        it("have the library's functions on lists, Strings and numbers", []() {
            programPrints(
                R"KEX(record Account do
  owner : String
  total : Integer
end
main do
  let xs = [3, 1, 2]
  IO.printLine(xs.sum)
  IO.printLine([1, 2.5].sum)
  IO.printLine(xs.push(9))
  IO.printLine(xs.join("-"))
  IO.printLine(["a", "é"].join)
  IO.printLine(xs.drop(1))
  IO.printLine(xs.take(2))
  IO.printLine(xs.drop(-1))
  IO.printLine(xs.drop(100000000000000000000000))
  IO.printLine((1..5).drop(2))
  IO.printLine(["aa", "b", "cc"].maxBy { |s| s.count })
  IO.printLine(["aa", "b", "c"].minBy { |s| s.count })
  IO.printLine([(1, "a"), (2, "b")].maxBy { |n, _| n })
  IO.printLine(xs.partition { |x| x > 1 })
  IO.printLine(xs.first)
  IO.printLine(xs.last)
  IO.printLine(xs.reverse)
  IO.printLine(xs.map { |x| x * x })
  IO.printLine([(1, 2), (3, 4)].map { |a, b| a + b })
  IO.printLine(xs.reduce("") { |text, x| text + "${x}" })
  IO.printLine(xs.all? { |x| x > 0 })
  IO.printLine(xs.any? { |x| x > 5 })
  IO.printLine("añ😀b".count)
  IO.printLine("añ😀b".take(3))
  IO.printLine("añ😀b".drop(2))
  IO.printLine("añ😀b".take(-1) + "|")
  IO.printLine("banana".contains?("nan"))
  IO.printLine("banana".contains?(""))
  IO.printLine("banana".startsWith?("ban"))
  IO.printLine("banana".endsWith?("nab"))
  IO.printLine("banana".replace("an", "é"))
  IO.printLine("ñb".replace("", "-"))
  IO.printLine("[" + " \t\u{3000}a b\u{a0}\n".trim + "]")
  IO.printLine("[" + " a ".trimStart + "][" + " a ".trimEnd + "]")
  IO.printLine("Hello, World 1".upperCase)
  IO.printLine("Hello, World 1".lowerCase)
  IO.printLine(-7.modulo(3))
  IO.printLine(7.modulo(-3))
  IO.printLine(2 ^ 100)
  IO.printLine(-3 ^ 3)
  IO.printLine(1.5 ^ 2)
  IO.printLine(2.0 ^ -1)
  IO.printLine(Math.sqrt(2.0))
  IO.printLine(Math.sqrt(16))
  IO.printLine(Math.sin(1.0))
  IO.printLine(Math.cos(1.0))
  var account = Account { owner: "ann", total: 1 }
  account.total = account.total + 41
  IO.printLine(account)
end
)KEX",
                "6\n"
                "3.5\n"
                "[3, 1, 2, 9]\n"
                "3-1-2\n"
                "aé\n"
                "[1, 2]\n"
                "[3, 1]\n"
                "[3, 1, 2]\n"
                "[]\n"
                "[3, 4, 5]\n"
                "aa\n"
                "b\n"
                "(2, \"b\")\n"
                "([3, 2], [1])\n"
                "3\n"
                "2\n"
                "[2, 1, 3]\n"
                "[9, 1, 4]\n"
                "[3, 7]\n"
                "312\n"
                "true\n"
                "false\n"
                "4\n"
                "añ😀\n"
                "😀b\n"
                "|\n"
                "true\n"
                "true\n"
                "true\n"
                "false\n"
                "bééa\n"
                "-ñ-b-\n"
                "[a b]\n"
                "[a ][ a]\n"
                "HELLO, WORLD 1\n"
                "hello, world 1\n"
                "2\n"
                "-2\n"
                "1267650600228229401496703205376\n"
                "-27\n"
                "2.25\n"
                "0.5\n"
                "1.4142135623730951\n"
                "4.0\n"
                "0.8414709848078965\n"
                "0.5403023058681398\n"
                "Account { owner: \"ann\", total: 42 }\n");
        });

        it("take Strings apart into characters, and put them together", []() {
            programPrints(
                R"KEX(let word([a, 'b' | _]) = "${a} then b"
let word(['x', y]) = "x and ${y}"
let word([only]) = "one: ${only}"
let word(_) = "other"
word : String -> String
record Mark do
  sign : Char
end
main do
  IO.printLine(word("éb!"))
  IO.printLine(word("x😀"))
  IO.printLine(word("q"))
  IO.printLine(word("qqq"))
  IO.printLine(word(""))
  IO.printLine(Mark { sign: '\e' })
  IO.printLine(Just('a'))
  IO.printLine(('a', 1))
  IO.printLine('a'..'e')
  IO.printLine(('a'..'e').items)
  IO.printLine(('a'..'i').by(3).items)
  IO.printLine('c'.in?('a'..'e'))
  IO.printLine('z'.in?('a'..'e'))
  IO.printLine((1..10).by(3).contains?(7))
  IO.printLine((1..10).by(3).contains?(8))
  IO.printLine((1.0..2.0).contains?(1.5))
  IO.printLine((10.downTo(1)).contains?(10))
  IO.printLine("  a bc\td ".split)
  IO.printLine("a\r\nb\n\nc\n".lines)
  IO.printLine("".lines)
  IO.printLine("".split(","))
  IO.printLine("a,b,,".split(","))
  IO.printLine("añ😀b".split("", limit: 2))
  IO.printLine("a,,b,c".split(",", limit: 2, trim: true))
  IO.printLine("añ😀b".indexOf('😀'))
  IO.printLine("añ😀b".indexOf("b"))
  IO.printLine("añ😀b".indexOf("zz"))
  IO.printLine("hello world".filter(~alpha?))
  IO.printLine("hello".reverse)
  IO.printLine("hello".first)
  IO.printLine("hello".last)
  IO.printLine("hello".get(-2))
  IO.printLine("hello".slice(1, 3))
  IO.printLine("hello".mapChars { |c| c.upperCase })
  IO.printLine(String.fromCodepoint(233))
  IO.printLine(String.fromCodepoint(55296))
  IO.printLine("x".chars.map(~codepoint))
  IO.printLine([1, 2, 3, 4].filter { |x| x > 2 })
  IO.printLine([1, 2, 3, 4].reject { |x| x > 2 })
  IO.printLine([1, 2.0].indexOf(2))
  IO.printLine('Z'.upper?)
  IO.printLine('Z'.lower?)
  IO.printLine('Z'.lowerCase)
  IO.printLine('a' + 'b')
  IO.printLine("é" + 'b' + "c")
  IO.printLine("'\"")
  IO.printLine(["'\""])
  IO.printLine("b".chars.max)
  IO.printLine('a' >= 'b')
  let r = match 'q' do
    'a'..'m' => "first half"
    'n'..'z' => "second half"
    _ => "none"
  end
  IO.printLine(r)
end
)KEX",
                "é then b\n"
                "x and 😀\n"
                "one: q\n"
                "other\n"
                "other\n"
                "Mark { sign: '\\e' }\n"
                "a\n"
                "('a', 1)\n"
                "'a'..'e'\n"
                "['a', 'b', 'c', 'd', 'e']\n"
                "['a', 'd', 'g']\n"
                "true\n"
                "false\n"
                "true\n"
                "false\n"
                "true\n"
                "true\n"
                "[\"a\", \"bc\", \"d\"]\n"
                "[\"a\", \"b\", \"\", \"c\"]\n"
                "[]\n"
                "[\"\"]\n"
                "[\"a\", \"b\", \"\", \"\"]\n"
                "[\"a\", \"ñ😀b\"]\n"
                "[\"a\", \",b,c\"]\n"
                "2\n"
                "3\n"
                "\n"
                "helloworld\n"
                "olleh\n"
                "h\n"
                "o\n"
                "l\n"
                "ell\n"
                "HELLO\n"
                "é\n"
                "\n"
                "[120]\n"
                "[3, 4]\n"
                "[1, 2]\n"
                "1\n"
                "true\n"
                "false\n"
                "z\n"
                "ab\n"
                "ébc\n"
                "'\"\n"
                "[\"'\\\"\"]\n"
                "b\n"
                "false\n"
                "second half\n");
        });

        it("compare, show and match characters", []() {
            programPrints(
                R"KEX(let kind(c: Char) -> String do
  return match c do
    'a' => "first"
    '\n' => "newline"
    _ => "other"
  end
end
ends : String -> String
let ends([first | rest]) = "${first}|${rest}"
let ends("") = "empty"
main do
  let c = 'a'
  IO.printLine(c)
  IO.printLine("${c}${'é'}")
  IO.printLine([c, '\n', '\'', '"', '😀'])
  IO.printLine(c == 'a')
  IO.printLine('a' < 'b')
  IO.printLine(['b', 'a', 'é'].max)
  IO.printLine('b'.compare('a'))
  IO.printLine(kind('a') + kind('\n') + kind('z'))
  IO.printLine("aé😀".chars)
  IO.printLine("aé😀".chars.join)
  IO.printLine("aé😀".chars.reverse.join("-"))
  IO.printLine("aé".at(1))
  IO.printLine("aé".at(2))
  IO.printLine("aé".at(-1))
  IO.printLine('1'.digit?)
  IO.printLine('x'.digit?)
  IO.printLine('x'.alpha?)
  IO.printLine(' '.space?)
  IO.printLine('a'.codepoint)
  IO.printLine('a'.to(String))
  IO.printLine('a'.to(Integer))
  IO.printLine("a,b,,c".split(","))
  IO.printLine("a,b,,c".split(",", limit: 2))
  IO.printLine("a,b,,c".split(",", trim: true))
  IO.printLine("ab".split(""))
  IO.printLine("banana".indexOf("nan"))
  IO.printLine("a" + 'b')
  IO.printLine(ends("héy"))
  IO.printLine(ends(""))
end
)KEX",
                "a\n"
                "aé\n"
                "['a', '\\n', '\\'', '\"', '😀']\n"
                "true\n"
                "true\n"
                "é\n"
                "Greater\n"
                "firstnewlineother\n"
                "['a', 'é', '😀']\n"
                "aé😀\n"
                "😀-é-a\n"
                "é\n"
                "\n"
                "é\n"
                "true\n"
                "false\n"
                "true\n"
                "true\n"
                "97\n"
                "a\n"
                "97\n"
                "[\"a\", \"b\", \"\", \"c\"]\n"
                "[\"a\", \"b,,c\"]\n"
                "[\"a\", \"b\", \"c\"]\n"
                "[\"a\", \"b\"]\n"
                "2\n"
                "ab\n"
                "h|éy\n"
                "empty\n");
        });

        it("tell what a range or a list contains", []() {
            programPrints(
                R"KEX(main do
  IO.printLine((1..3).contains?(2.5))
  IO.printLine((1..3).contains?(2.0))
  IO.printLine((1..5).by(2).contains?(3.0))
  IO.printLine([1, 2].contains?(2.0))
  IO.printLine(["a"].contains?("a"))
  IO.printLine(['a'].contains?('b'))
  IO.printLine("abc".contains?("bc"))
  IO.printLine(2.in?(1..5))
  IO.printLine((1.5..2.5).contains?(2))
end
)KEX",
                "true\n"
                "true\n"
                "false\n"
                "true\n"
                "true\n"
                "false\n"
                "true\n"
                "true\n"
                "true\n");
        });

        it("keep maps in the order of their keys", []() {
            programPrints(
                R"KEX(record Point do
  x : Integer
  y : Integer
end
type Light = On | Off | Dim(Integer)
main do
  let scores = { bob: 72, alice: 95, carol: 88 }
  IO.printLine(scores)
  IO.printLine(scores.count)
  IO.printLine(scores.keys)
  IO.printLine(scores.values)
  IO.printLine(scores.entries)
  IO.printLine(scores.get(:bob))
  IO.printLine(scores.get(:dave))
  IO.printLine(scores.get(:dave, 1))
  IO.printLine(scores.has?(:bob))
  IO.printLine(scores.put(:dave, 1).put(:bob, 2))
  IO.printLine(scores.delete(:bob).delete(:zed))
  IO.printLine(scores)
  IO.printLine(scores.mapValues { |v| v + 1 })
  IO.printLine({ "b": 1, "a": 2 }.mapKeys { |k| k.upperCase })
  IO.printLine(scores.map { |k, v| "${k}${v}" })
  IO.printLine(scores.filter { |_, v| v > 80 })
  IO.printLine(scores.reject { |_, v| v > 80 })
  IO.printLine(scores.merge({ bob: 1, eve: 2 }))
  IO.printLine(scores.any? { |_, v| v > 90 })
  IO.printLine(scores.all? { |_, v| v > 90 })
  IO.printLine(scores.count { |_, v| v > 80 })
  IO.printLine(scores.find { |_, v| v > 80 })
  IO.printLine(scores.update(:bob) { |v| v * 2 })
  scores.each { |k, v| IO.printLine("${k}=${v}") }
  IO.printLine(scores == { alice: 95, bob: 72, carol: 88 })
  IO.printLine(scores == { alice: 95, bob: 72, carol: 89 })
  let numbers = Map.from([(2.0, "two"), (1, "one"), (2, "TWO"), (0.5, "half")])
  IO.printLine(numbers)
  IO.printLine(numbers.get(2))
  IO.printLine(numbers.get(1.0))
  let points = Map.from([(Point { x: 1, y: 2 }, "p"), (Point { x: 0, y: 9 }, "q")])
  IO.printLine(points)
  IO.printLine(points.get(Point { x: 1, y: 2 }))
  IO.printLine(Map.from([(On, 1), (Dim(2), 2), (Off, 3), (Dim(1), 4)]))
  IO.printLine(Map.from([([2], 1), ([], 2), ([1, 5], 3)]))
  IO.printLine(Map.from([('b', 1), ('a', 2)]))
  IO.printLine(Map.from([((1, "b"), 1), ((1, "a"), 2)]))
  IO.printLine(Map.from([(true, 1), (false, 2)]))
  IO.printLine(Map.from([(Just(1), 1), (None, 2)]))
  let empty = Map.from([("a", 1)]).delete("a")
  IO.printLine(empty)
  IO.printLine(empty.empty?)
  IO.printLine(empty == {})
  let many = (1..1000).items.reduce({}) { |m, i| m.put((i * 7919).modulo(1009), i) }
  IO.printLine(many.count)
  IO.printLine(many.keys.sum)
  IO.printLine(many.keys == many.keys.sort)
  IO.printLine((1..990).items.reduce(many) { |m, i| m.delete(i) }.keys)
  IO.printLine({ nested: { "a b": [1] } })
  IO.printLine([3, 1, 2].sort)
  IO.printLine(["b", "a"].sort)
  IO.printLine([3, 1, 3, 1.0].uniq)
  IO.printLine([1, 2, 3].count { |x| x > 1 })
  IO.printLine([1, 2, 3].zip(["a", "b"]))
  IO.printLine([[1], [2, 3]].flatten)
  IO.printLine([1, 2].get(5, 0))
  [1, 2].each { |x| IO.printLine(x) }
  IO.printLine((1..4).reverse.items)
  IO.printLine((1..10).by(4).reverse)
  var counts = { "a": 1 }
  counts.put!("b", 2)
  IO.printLine(counts)
end
)KEX",
                "{ alice: 95, bob: 72, carol: 88 }\n"
                "3\n"
                "[:alice, :bob, :carol]\n"
                "[95, 72, 88]\n"
                "[(:alice, 95), (:bob, 72), (:carol, 88)]\n"
                "72\n"
                "\n"
                "1\n"
                "true\n"
                "{ alice: 95, bob: 2, carol: 88, dave: 1 }\n"
                "{ alice: 95, carol: 88 }\n"
                "{ alice: 95, bob: 72, carol: 88 }\n"
                "{ alice: 96, bob: 73, carol: 89 }\n"
                "{ \"A\": 2, \"B\": 1 }\n"
                "[\":alice95\", \":bob72\", \":carol88\"]\n"
                "{ alice: 95, carol: 88 }\n"
                "{ bob: 72 }\n"
                "{ alice: 95, bob: 1, carol: 88, eve: 2 }\n"
                "true\n"
                "false\n"
                "2\n"
                "(:alice, 95)\n"
                "{ alice: 95, bob: 144, carol: 88 }\n"
                ":alice=95\n"
                ":bob=72\n"
                ":carol=88\n"
                "true\n"
                "false\n"
                "{ 0.5: \"half\", 1: \"one\", 2.0: \"TWO\" }\n"
                "TWO\n"
                "one\n"
                "{ Point { x: 0, y: 9 }: \"q\", Point { x: 1, y: 2 }: \"p\" }\n"
                "p\n"
                "{ Off: 3, On: 1, Dim(1): 4, Dim(2): 2 }\n"
                "{ []: 2, [1, 5]: 3, [2]: 1 }\n"
                "{ 'a': 2, 'b': 1 }\n"
                "{ (1, \"a\"): 2, (1, \"b\"): 1 }\n"
                "{ false: 2, true: 1 }\n"
                "{ None: 2, Just(1): 1 }\n"
                "{}\n"
                "true\n"
                "true\n"
                "1000\n"
                "505046\n"
                "true\n"
                "[991, 992, 993, 994, 995, 996, 997, 998, 999, 1000, 1001, 1002, 1003, 1004, 1005, "
                "1006, 1007, 1008]\n"
                "{ nested: { \"a b\": [1] } }\n"
                "[1, 2, 3]\n"
                "[\"a\", \"b\"]\n"
                "[3, 1]\n"
                "2\n"
                "[(1, \"a\"), (2, \"b\")]\n"
                "[1, 2, 3]\n"
                "0\n"
                "1\n"
                "2\n"
                "[4, 3, 2, 1]\n"
                "(9..1).by(-4)\n"
                "{ \"a\": 1, \"b\": 2 }\n");
        });

        it("call function values with more or fewer arguments", []() {
            programPrints(
                R"KEX(let three(a: Integer, b: Integer, c: Integer) -> Integer = a * 100 + b * 10 + c
let zero -> Integer = 7
let again -> Integer = zero
let twice(f: Integer -> Integer) -> Integer = f(1) + f(2)
main do
  IO.printLine(again)
  let one = ~three(1)
  IO.printLine(one(2, 3))
  let two = ~three(1, 2)
  IO.printLine(two(3))
  IO.printLine(twice(~three(4, 5)))
  IO.printLine([(1, 2), (3, 4)].map { |a, b| a * b })
  IO.printLine([(1, 2, 3)].map { |a, b, c| a + b + c })
  IO.printLine(Just((1, 2)).map { |a, b| a + b })
  3.times { IO.print(".") }
  IO.printLine("")
  let add = { |a: Integer| { |b: Integer| a + b } }
  IO.printLine(add(1)(2))
end
)KEX",
                "7\n"
                "123\n"
                "123\n"
                "903\n"
                "[2, 12]\n"
                "[6]\n"
                "3\n"
                "...\n"
                "3\n");
        });

        it("call the functions of a stand-in for a capability", []() {
            programPrints(
                R"KEX(capability Lamp do
  foul shine(level: Integer) -> String = "real ${level}"
  foul name -> String = "the lamp"
end

record Fake do end

record Counting do
  prefix: String
  step: Integer
end

make Fake, implement: Lamp do
  foul shine(level: Integer) -> String = "fake ${level}"
  foul name -> String = "a fake"
end

make Counting, implement: Lamp do
  foul shine(level: Integer) -> String = "${@prefix} ${level + @step}"
  foul name -> String = @prefix
end

record Canned do
  prefix: String
end

make Canned, implement: IO do
  foul printLine(msg) = ()
  foul printLine = ()
  foul print(msg) = ()
  foul print = ()
  foul printError(msg) = ()
  foul printError = ()
  foul readLine = Ok(Just(@prefix))
  foul prompt(text, completions) = Ok(Just(@prefix))
  foul readChar = Ok(Just("c"))
end

foul describe(level: Integer) -> String = "${Lamp.name}: ${Lamp.shine(level)}"

foul chatty -> Void do
  IO.printLine("suppressed")
  IO.printError("suppressed too")
end

main do
  IO.printLine(describe(1))
  with Lamp = Fake {} do
    IO.printLine(describe(2))
    with Lamp = Counting { prefix: "counted", step: 10 } do
      IO.printLine(describe(3))
    end
    IO.printLine(describe(4))
  end
  IO.printLine(describe(5))
  with IO = Canned { prefix: "line" } do
    chatty
    IO.printLine("nor this")
  end
  IO.printLine("after")
end
)KEX",
                "the lamp: real 1\n"
                "a fake: fake 2\n"
                "counted: counted 13\n"
                "a fake: fake 4\n"
                "the lamp: real 5\n"
                "after\n");
        });

        it("find the function of a type that a trait asks for", []() {
            programPrints(
                R"KEX(trait Titled do
  title : String
end

record Book do
  name: String
end

record Hook do
  title: String -> String
end

make Book, implement: Titled do
  let title = "book ${@name}"
end

make Integer, implement: Titled do
  let title = "number ${this}"
end

let shown(items: [Titled]) -> [String] = items.map(&.title)
let one(item: Titled) -> String = item.title

main do
  IO.printLine(shown([Book { name: "a" }, Book { name: "b" }]))
  IO.printLine(one(Book { name: "c" }))
  IO.printLine(one(4))
  IO.printLine([1, 2].map(&.title))
  let hook = Hook { title: { |x| "hooked ${x}" } }
  IO.printLine(hook.title("d"))
end
)KEX",
                "[\"book a\", \"book b\"]\n"
                "book c\n"
                "number 4\n"
                "[\"number 1\", \"number 2\"]\n"
                "hooked d\n");
        });

        it("read numbers and convert between types", []() {
            programPrints(
                R"KEX(main do
  IO.printLine("12".to(Integer))
  IO.printLine(["+7", "-7", "+-7", "", "-", "1 000", "12a", "٣"].map { |t| t.to(Integer) })
  IO.printLine("123456789012345678901234567890".to(Integer))
  IO.printLine(["1.5", "+2.25", "-0.0", "1e3", "1.", ".5", "1e999", "2E-3", "abc", "7"].map { |t| t.to(Float) })
  IO.printLine(["ff", "-FF", "g", ""].map { |t| t.to(Integer, radix: 16) })
  IO.printLine(255.to(String, radix: 2))
  IO.printLine((-255).to(String, radix: 16))
  IO.printLine("7".to(Integer, radix: 40))
  IO.printLine(Integer.parse("1x"))
  IO.printLine(Integer.parse("  5"))
  IO.printLine(Integer.parse("42"))
  IO.printLine(Integer.parse(""))
  IO.printLine(Float.parse("3.25"))
  IO.printLine(Float.parse("3.25kg"))
  IO.printLine(3.99.to(Integer))
  IO.printLine(3.to(Float))
  IO.printLine([200, 256, -1].map { |n| n.to(Byte) })
  IO.printLine([-128, 127, 128].map { |n| n.to(Int8) })
  IO.printLine((1..3).to(List))
  IO.printLine((1, "a").to(List))
  IO.printLine(:ok.to(String))
  IO.printLine(true.to(String))
  IO.printLine(["a", "b"].to([String]))
  IO.printLine([1, 2].to([String]))
end
)KEX",
                "12\n"
                "[Just(7), Just(-7), None, None, None, None, None, None]\n"
                "123456789012345678901234567890\n"
                "[Just(1.5), Just(2.25), Just(-0.0), Just(1000.0), None, None, None, Just(0.002), "
                "None, Just(7.0)]\n"
                "[Just(255), Just(-255), None, None]\n"
                "11111111\n"
                "-ff\n"
                "\n"
                "Error(Trailing(1, \"x\"))\n"
                "Error(NoDigits(0))\n"
                "42\n"
                "Error(NoDigits(0))\n"
                "3.25\n"
                "Error(Trailing(3.25, \"kg\"))\n"
                "3\n"
                "3.0\n"
                "[Just(200), None, None]\n"
                "[Just(-128), Just(127), None]\n"
                "[1, 2, 3]\n"
                "[1, \"a\"]\n"
                "ok\n"
                "true\n"
                "[\"a\", \"b\"]\n"
                "\n");
        });

        it("tell the type of a value, and keep what a block reassigns", []() {
            programPrints(
                R"KEX(module Shapes do
  type Kind = Round | Flat(Integer)

  record Box do
    side: Integer
  end
end

record Empty do end

main do
  let kinds: [Any] = [1, 1.5, "a", 'c', true, (), [1, 2], [], [1, "a"], {"a": 1}, {}, Just(1), None, Ok("x"), Error(2), (1, "b"), 1..3, Shapes.Round, Shapes.Flat(2), Shapes.Box { side: 1 }, Empty {}, :ok]
  kinds.each do |value|
    let shown = Type.of(value)
    IO.printLine("${shown.name} ${shown.args.map(&.name)}")
  end
  var seen = 0
  let doubled = [1, 2, 3].map do |x|
    seen += x
    x * 2
  end
  IO.printLine("${doubled} ${seen}")
  var text = ""
  var count = 0
  {"a": 1, "b": 2}.map { |k, v| (k, v + 1) }.each do |k, v|
    text += "${k}${v} "
    count += 1
  end
  IO.printLine("${text}${count}")
  var evens = 0
  let found = [5, 6, 7, 8].filter do |x|
    evens += 1 if x.even?
    x.even?
  end
  IO.printLine("${found} ${evens}")
  IO.printLine(Math.pow(2, 10))
  IO.printLine(Math.hypot(3, 4))
  IO.printLine(Math.hypot(1.0e200, 1.0e200))
  # Mathematics libraries differ in the last digit.
  [
    Math.pow(2, 0.5), Math.exp(1), Math.log(10),
    Math.log(8, 2), Math.log2(8), Math.log10(1000),
    Math.log(10 ^ 400), Math.log10(10 ^ 400), Math.cbrt(27),
    Math.asin(1), Math.acos(0.5), Math.atan(1),
    Math.atan2(1, -1), Math.tan(1), Math.sinh(1),
    Math.cosh(1), Math.tanh(1)
  ].each { |n| IO.printLine(n.to(String, Number.format`#0.000000000`).or("")) }
end
)KEX",
                "Integer []\n"
                "Float []\n"
                "String []\n"
                "Char []\n"
                "Bool []\n"
                "Void []\n"
                "List [\"Integer\"]\n"
                "List [\"?\"]\n"
                "List [\"Any\"]\n"
                "Map [\"String\", \"Integer\"]\n"
                "Map []\n"
                "Optional [\"Integer\"]\n"
                "Optional [\"?\"]\n"
                "Result [\"String\", \"?\"]\n"
                "Result [\"?\", \"Integer\"]\n"
                "Tuple [\"Integer\", \"String\"]\n"
                "Range []\n"
                "Shapes.Kind []\n"
                "Shapes.Kind []\n"
                "Shapes.Box []\n"
                "Empty []\n"
                "Atom []\n"
                "[2, 4, 6] 6\n"
                "a2 b3 2\n"
                "[6, 8] 2\n"
                "1024.0\n"
                "5.0\n"
                "1.414213562373095e200\n"
                "1.414213562\n"
                "2.718281828\n"
                "2.302585093\n"
                "3.000000000\n"
                "3.000000000\n"
                "3.000000000\n"
                "921.034037198\n"
                "400.000000000\n"
                "3.000000000\n"
                "1.570796327\n"
                "1.047197551\n"
                "0.785398163\n"
                "2.356194490\n"
                "1.557407725\n"
                "1.175201194\n"
                "1.543080635\n"
                "0.761594156\n");
        });

        it("write a number by a pattern", []() {
            programPrints(
                R"KEX(main do
  [0.5, 1.5, 2.5, 0.125, 1.005, 1.115, 2.675, -0.004, -1.25, 1.0e22, 99.995, 0.0].each do |n|
    IO.printLine([n.to(String, Number.format`#.00`), n.to(String, Number.format`#0`), n.to(String, Number.format`#0.0`), n.to(String, Number.format`#,##0.###`)])
  end
end
)KEX",
                "[Just(\"0.50\"), Just(\"1\"), Just(\"0.5\"), Just(\"0.5\")]\n"
                "[Just(\"1.50\"), Just(\"2\"), Just(\"1.5\"), Just(\"1.5\")]\n"
                "[Just(\"2.50\"), Just(\"3\"), Just(\"2.5\"), Just(\"2.5\")]\n"
                "[Just(\"0.13\"), Just(\"0\"), Just(\"0.1\"), Just(\"0.125\")]\n"
                "[Just(\"1.00\"), Just(\"1\"), Just(\"1.0\"), Just(\"1.005\")]\n"
                "[Just(\"1.11\"), Just(\"1\"), Just(\"1.1\"), Just(\"1.115\")]\n"
                "[Just(\"2.67\"), Just(\"3\"), Just(\"2.7\"), Just(\"2.675\")]\n"
                "[Just(\"0.00\"), Just(\"0\"), Just(\"0.0\"), Just(\"-0.004\")]\n"
                "[Just(\"-1.25\"), Just(\"-1\"), Just(\"-1.3\"), Just(\"-1.25\")]\n"
                "[Just(\"10000000000000000000000.00\"), Just(\"10000000000000000000000\"), "
                "Just(\"10000000000000000000000.0\"), Just(\"10,000,000,000,000,000,000,000\")]\n"
                "[Just(\"100.00\"), Just(\"100\"), Just(\"100.0\"), Just(\"99.995\")]\n"
                "[Just(\"0.00\"), Just(\"0\"), Just(\"0.0\"), Just(\"0\")]\n");
        });

        it("take bytes apart and put them together", []() {
            programPrints(
                R"KEX(main do
  let data = Binary.fromBytes([104, 195, 169, 0, 255])
  IO.printLine(data)
  IO.printLine([data.length, data.count])
  IO.printLine(data.bytes)
  IO.printLine(data.hex)
  IO.printLine(data.base64)
  IO.printLine([data.at(0), data.at(-1), data.at(9)])
  IO.printLine((data + data).take(6).hex)
  IO.printLine(data.drop(3).hex)
  IO.printLine([data.take(-1).length, data.drop(-1).length, data.take(99).length])
  IO.printLine([Binary.fromHex("00ff10"), Binary.fromHex("0"), Binary.fromHex("0G"), Binary.fromHex("AB")])
  ["", "aA==", "aGk=", "aGkh", "aGl=", "a", "aG k", "/+8="].each do |text|
    IO.printLine(Binary.fromBase64(text).map { |found| found.hex })
  end
  IO.printLine(data == Binary.fromBytes([104, 195, 169, 0, 255]))
  IO.printLine("héllo €😀".byteSize)
  IO.printLine("héllo €😀".bytes)
  IO.printLine("héllo".removePrefix("hé"))
  IO.printLine("banana😀".removeSuffix("😀"))
  IO.printLine(["bb", "a", "ccc", "d"].sortBy { |text| text.count })
  IO.printLine([3, 1, 2].sortBy { |n| -n })
  IO.printLine(Console.RED.count + Console.colorize("x", Console.BOLD).count)
  let before = Time.monotonicNanos
  IO.printLine(Time.monotonicNanos >= before)
  IO.printLine(Date.today.year > 2024)
end
)KEX",
                "#Binary<5 bytes>\n"
                "[5, 5]\n"
                "[104, 195, 169, 0, 255]\n"
                "68c3a900ff\n"
                "aMOpAP8=\n"
                "[Just(104), Just(255), None]\n"
                "68c3a900ff68\n"
                "00ff\n"
                "[0, 5, 5]\n"
                "[Just(#Binary<3 bytes>), None, None, None]\n"
                "\n"
                "68\n"
                "6869\n"
                "686921\n"
                "\n"
                "\n"
                "\n"
                "ffef\n"
                "true\n"
                "14\n"
                "[104, 195, 169, 108, 108, 111, 32, 226, 130, 172, 240, 159, 152, 128]\n"
                "llo\n"
                "banana\n"
                "[\"a\", \"d\", \"bb\", \"ccc\"]\n"
                "[3, 2, 1]\n"
                "1\n"
                "true\n"
                "true\n");
        });

        it("take `.try`, `trying` and `rescue`", []() {
            programFails(
                R"KEX(type Problem = Empty | Bad(Integer)

let half(n: Integer) -> Result<Integer, Problem> = n % 2 == 0 then Ok(n / 2) else Error(Bad(n))

let quarter(n: Integer) -> Result<Integer, Problem> do
  let once = half(n).try
  Ok(half(once).try)
end

let firstOf(list: [Integer]) -> Integer? do
  let first = list.first.try
  Just(first * 10)
end

let named(n: Integer) -> String do
  let result = half(n).try
  "half is ${result}"
rescue
  Bad(odd) => "odd ${odd}"
  Empty => "empty"
end

let early(n: Integer) -> Integer do
  trying do
    return n * 100 if n > 5
    half(n).try
  rescue |problem|
    0 - 1
  end
end

let deep(n: Integer) -> Integer do
  trying do
    if n == 0
      half(1).try
    else
      deep(n - 1)
    end
  rescue |problem|
    n
  end
end

let divide(a: Integer, b: Integer) -> Integer = a / b

main do
  IO.printLine([quarter(8), quarter(6), quarter(5)])
  IO.printLine([firstOf([4]), firstOf([])])
  IO.printLine([named(4), named(7)])
  IO.printLine([early(4), early(3), early(9)])
  IO.printLine(deep(3))
  let caught = trying do
    "half ${divide(1, 0)}"
  rescue |problem|
    "caught ${problem}"
  end
  IO.printLine(caught)
  let nested = trying do
    trying do
      half(3).try
    rescue
      Empty => 0
    end
  rescue |outer|
    IO.printLine("outer ${outer}")
    7
  end
  IO.printLine(nested)
  [1, 2, 3].each do |n|
    trying do
      IO.printLine(half(n).try)
    rescue |problem|
      IO.printLine("each ${problem}")
    end
  end
  var i = 0
  var bad = 0
  while i < 4 do
    i = i + 1
    trying do
      IO.printLine(half(i).try)
    rescue |problem|
      bad = bad + 1
    end
  end
  IO.printLine(bad)
  IO.printLine([2, 3].map { |n| Ok(half(n).try) })
  half(1).try
  IO.printLine("not reached")
end
)KEX",
                "[Ok(2), Error(Bad(3)), Error(Bad(5))]\n"
                "[Just(40), None]\n"
                "[\"half is 2\", \"odd 7\"]\n"
                "[2, -1, 900]\n"
                "0\n"
                "caught FILE:44:53: runtime "
                "error: division by zero\n"
                "outer Bad(3)\n"
                "7\n"
                "each Bad(1)\n"
                "1\n"
                "each Bad(3)\n"
                "1\n"
                "2\n"
                "2\n"
                "[Ok(1), Error(Bad(3))]\n"
                "Error: .try failed with no rescue handler: Bad(1)\n");
        });

        it("run tests, and say which fail", []() {
            programFails(
                R"KEX(describe "outer" do
  before(:all) { IO.printLine("once") }
  before { IO.printLine("before") }
  after { IO.printLine("after") }
  after(:all) { IO.printLine("last") }

  it "passes" do
    assert(1 + 1 == 2)
  end

  describe "inner" do
    before { IO.printLine("before inner") }
    after { IO.printLine("after inner") }

    it "fails" do
      assert(1 == 2)
    end

    it "says why" do
      assert(false, "because")
    end

    it "divides" do
      IO.printLine(1 / [].count)
    end

    it "leaves by try" do
      "x".to(Integer).try
    end
  end
  skip("later", "not yet")
end
)KEX",
                "outer\n"
                "once\n"
                "before\n"
                "after\n"
                "  ✓ passes\n"
                "  inner\n"
                "before\n"
                "before inner\n"
                "after inner\n"
                "after\n"
                "    ✗ fails: assertion failed\n"
                "before\n"
                "before inner\n"
                "after inner\n"
                "after\n"
                "    ✗ says why: assertion failed: because\n"
                "before\n"
                "before inner\n"
                "after inner\n"
                "after\n"
                "    ✗ divides: FILE:24:24: runtime error: division by zero\n"
                "before\n"
                "before inner\n"
                "after inner\n"
                "after\n"
                "    ✓ leaves by try\n"
                "  ? later (not yet)\n"
                "last\n"
                "\n"
                "2 passed, 3 failed, 1 skipped\n");
        });

        it("name the call a library function failed at", []() {
            programFails(
                R"KEX(let root(x: Float) -> Float = Math.sqrt(x)

main do
  let caught = trying do
    [1.0, 0.0 - 4.0].map { |x| root(x) }
  rescue |problem|
    IO.printLine(problem)
    []
  end
  IO.printLine(caught)
  IO.printLine(Math.log(0.0))
end
)KEX",
                "FILE:1:40: runtime error: Math.sqrt: undefined result (NaN)\n"
                "[]\n"
                "Error: FILE:11:24: runtime error: Math.log: result overflowed (-Infinity)\n");
        });

        it("say that a program recurses too deep", []() {
            programFails(
                R"KEX(let down(n: Integer) -> Integer = n == 0 then 0 else 1 + down(n - 1)

main do
  IO.printLine(down(1000))
  IO.printLine(down(1000000000))
end
)KEX",
                "1000\n"
                "Error: runtime error: stack overflow: recursion too deep\n");
        });

        it("compare and show Rationals and Complex numbers beside plain ones", []() {
            programPrints(
                R"KEX(let one?(x: Rational | Integer) -> Bool = x == 1
let ones?(xs: [Rational | Integer]) -> Bool = xs == [1, 2]

main do
  let whole = Rational.of(2, 2)
  let half = 2.pow(-1)
  IO.printLine(whole == 1)
  IO.printLine([whole, 1].uniq)
  IO.printLine([1, whole, 1.0].uniq)
  IO.printLine([half, 0.5].uniq)
  IO.printLine([1, 1.0].uniq)
  IO.printLine([whole, 2].contains?(1))
  IO.printLine([whole, 2].indexOf(2))
  IO.printLine([3, whole].indexOf(1))
  IO.printLine([whole, 1, 3].count { |x| x == 1 })
  IO.printLine([whole, 2].difference([1]))
  IO.printLine([whole, 2].intersect([1, 3]))
  IO.printLine([whole, 2].union([1, 3]))
  IO.printLine([one?(whole), one?(half), one?(1), one?(2)])
  IO.printLine([ones?([whole, 2]), ones?([half, 2])])
  IO.printLine([half != 0.5, whole != 2])
end
)KEX",
                "true\n"
                "[(1/1)]\n"
                "[1]\n"
                "[(1/2)]\n"
                "[1]\n"
                "true\n"
                "1\n"
                "1\n"
                "2\n"
                "[2]\n"
                "[(1/1)]\n"
                "[(1/1), 2, 3]\n"
                "[true, false, true, false]\n"
                "[true, false]\n"
                "[false, true]\n");
        });

        it("write a Float with the fewest digits that say it", []() {
            programPrints(
                R"KEX(let twice(x: Float) -> Float = x * 2.0

main do
  [
    1.0, 0.1, 100.0, 0.5, 123456.789, 3.0e-5, 0.0001, 1.0e15, 1.0e16, 1.5e16, 123456789012345680.0,
    1.7976931348623157e308, 5.0e-324, 2.2250738585072014e-308, 9007199254740992.0, 1.0e22, 1.0e23
  ].each { |x| IO.printLine(x) }
  IO.printLine(0.1 + 0.2)
  IO.printLine(1.0 / 3.0)
  IO.printLine(-0.0)
  IO.printLine(twice(-0.0))
  IO.printLine("${twice(1.5)} and ${twice(2.25)}")
  IO.printLine([1.5, 2.0].join)
end
)KEX",
                "1.0\n"
                "0.1\n"
                "100.0\n"
                "0.5\n"
                "123456.789\n"
                "3.0e-5\n"
                "0.0001\n"
                "1000000000000000.0\n"
                "1.0e16\n"
                "1.5e16\n"
                "1.2345678901234568e17\n"
                "1.7976931348623157e308\n"
                "5.0e-324\n"
                "2.2250738585072014e-308\n"
                "9007199254740992.0\n"
                "1.0e22\n"
                "1.0e23\n"
                "0.30000000000000004\n"
                "0.3333333333333333\n"
                "-0.0\n"
                "-0.0\n"
                "3.0 and 4.5\n"
                "1.52.0\n");
        });

        it("calculate with Floats, and with Integers beside them", []() {
            programPrints(
                R"KEX(record Point do
  x : Float
  y : Float
end

let length2(p: Point) -> Float = p.x * p.x + p.y * p.y
let same(v) = v
let which(n: Number) -> String = n == 1 then "one" else "other"
let sign(x: Float) -> String do
  match x do
    0.0 => "zero"
    1.0 => "one"
    x when x < 0.0 => "below"
    _ => "above"
  end
end
let half(n: Integer) -> Float = n / 2.0
let least(a: Float, b: Float) -> Float = a < b then a else b
let sum(xs: [Float], total: Float) -> Float do
  match xs do
    [] => total
    [x | rest] => sum(rest, total + x)
  end
end

main do
  let big = 9007199254740993
  let float = 9007199254740992.0
  IO.printLine(1 == 1.0)
  IO.printLine(0.0 == -0.0)
  IO.printLine(big == float)
  IO.printLine(big > float)
  IO.printLine(1.5 < 2)
  IO.printLine(100000000000000000000000 > 1.0e22)
  IO.printLine(which(1))
  IO.printLine(which(1.0))
  IO.printLine(which(1.5))
  IO.printLine("${sign(0.0)} ${sign(-0.0)} ${sign(1.0)} ${sign(-3.5)} ${sign(7.25)}")
  IO.printLine(length2(Point { x: 1.5, y: 2.0 }))
  IO.printLine(half(7) + 1)
  IO.printLine(3 * 0.5 - 2)
  IO.printLine(7 / 2.0)
  IO.printLine(-half(3))
  IO.printLine(least(2.5, same(1.25)))
  IO.printLine(sum([0.5, 1.5, 2.25], 0.0))
  [2.7.floor, 2.7.ceil, 2.5.round, -2.5.round, -2.7.floor, -2.7.toInteger].each do |n|
    IO.printLine(n)
  end
  IO.printLine(1.0e20.toInteger)
  IO.printLine(-2.5.abs)
  IO.printLine(2.7.to(Integer).or(0))
  IO.printLine(3.to(Float).or(0.0))
  IO.printLine(2.5.to(String).or("none"))
  let scale = 1.5
  (1..3).each { |i| IO.printLine(i * scale) }
  let f = { |x: Float| x * scale }
  IO.printLine(f(2.0))
end
)KEX",
                "true\n"
                "true\n"
                "false\n"
                "true\n"
                "true\n"
                "true\n"
                "one\n"
                "one\n"
                "other\n"
                "zero zero one below above\n"
                "6.25\n"
                "4.5\n"
                "-0.5\n"
                "3.5\n"
                "-1.5\n"
                "1.25\n"
                "4.25\n"
                "2\n3\n3\n-3\n-3\n-2\n"
                "100000000000000000000\n"
                "2.5\n"
                "2\n"
                "3.0\n"
                "2.5\n"
                "1.5\n"
                "3.0\n"
                "4.5\n"
                "3.0\n");
        });

        it("go through loops, and leave them from anywhere", []() {
            programPrints(
                R"KEX(let find(limit: Integer) -> Integer do
  loop do |i|
    return i * 100 if i * i > limit
    next if i < 2
    break if i > 50
  end
  -1
end

let root(x: Float) -> Float do
  var guess = x
  loop do |i|
    guess = (guess + x / guess) / 2.0
    break if i == 20
  end
  guess
end

main do
  IO.printLine(find(30))
  IO.printLine(find(3000))
  IO.printLine(root(2.0))
  var blocks: [Integer -> Integer] = []
  loop do |i|
    blocks = blocks + [{ |x: Integer| x + i * 10 }]
    break if i == 2
  end
  blocks.each { |b| IO.printLine(b(1)) }
  var n = 0
  loop do
    n = n + 1
    break if n == 1000000
  end
  IO.printLine(n)
end
)KEX",
                "600\n"
                "-1\n"
                "1.414213562373095\n"
                "1\n"
                "11\n"
                "21\n"
                "1000000\n");
        });

        it("fail where a Float has no value, at the place BEAM names", []() {
            const auto fails = [](const std::string& source, const std::string& message) {
                const Folder folder;
                const auto file = folder.write("program.kex", source);
                for (const auto& [tool, through] :
                     {std::pair{"node", &throughJavaScript}, std::pair{"clang", &throughLlvm}}) {
                    if (has(tool)) {
                        const auto ran = through(file);
                        assertEqual(ran.status, 1, tool);
                        assertTrue(
                            ran.output.find("Error: " + file + message + "\n") != std::string::npos,
                            ran.output);
                    }
                }
            };
            fails(
                "let f(x: Float) -> Float = x * 1.0e300\n"
                "main do\n  IO.printLine(f(-1.0e300))\nend\n",
                ":1:32: runtime error: Float multiplication: result overflowed (-Infinity)");
            fails(
                "let f(x: Float) -> Float = 1.0 / x\nmain do\n  IO.printLine(f(0.0))\nend\n",
                ":1:34: runtime error: division by zero");
            fails(
                "let f(x: Float) -> Float = x ^ 3\nmain do\n  IO.printLine(f(1.0e200))\nend\n",
                ":1:32: runtime error: exponentiation: result overflowed (Infinity)");
            fails(
                "let f(n: Integer) -> Float = 2.5 / n\nmain do\n  IO.printLine(f(0))\nend\n",
                ":1:36: runtime error: division by zero");
            fails(
                "let f(n: Integer) -> Integer = n == 0 then 1 else n * f(n - 1)\n"
                "let g(n: Integer) -> Float = n * 1.5\n"
                "main do\n  IO.printLine(g(f(200)))\nend\n",
                ":2:34: runtime error: Float multiplication: result overflowed (Infinity)");
        });

        // As a program of BEAM ends.
        it("fail with the message on standard error", []() {
            const Folder folder;
            const auto file = folder.write(
                "program.kex", "let half(n: Integer) -> Integer = 1 / n\n\n"
                               "main do\n  IO.printLine(1)\n  IO.printLine(half(0))\nend\n");
            for (const auto& [tool, through] :
                 {std::pair{"node", &throughJavaScript}, std::pair{"clang", &throughLlvm}}) {
                if (has(tool)) {
                    const auto ran = through(file);
                    assertEqual(ran.status, 1, tool);
                    assertTrue(ran.output.starts_with("1\n"), ran.output);
                    assertTrue(
                        ran.output.find("division by zero") != std::string::npos, ran.output);
                }
            }
        });

        // An intrinsic one of them lacks is a program it refuses and the other
        // takes: it goes into a list of its own here, with the reason.
        it("have the intrinsics listed here", []() {
            const std::set<std::string> both{
                "atom.from/1",
                "atom.name/1",
                "binary.at/2",
                "binary.base64/1",
                "binary.bytes/1",
                "binary.concat/2",
                "binary.drop/2",
                "binary.fromBase64/1",
                "binary.fromBytes/1",
                "binary.fromHex/1",
                "binary.hex/1",
                "binary.length/1",
                "binary.render/1",
                "binary.take/2",
                "bits.and/2",
                "bits.clear/2",
                "bits.count/1",
                "bits.not/1",
                "bits.or/2",
                "bits.set/2",
                "bits.shiftLeft/2",
                "bits.shiftRight/2",
                "bits.test?/2",
                "bits.toggle/2",
                "bits.width/1",
                "bits.xor/2",
                "char.codepoint/1",
                "char.is_alpha/1",
                "char.is_digit/1",
                "char.is_letter/1",
                "char.is_lower/1",
                "char.is_space/1",
                "char.is_upper/1",
                "console.Blink/0",
                "console.Blue/0",
                "console.Bold/0",
                "console.Clear/0",
                "console.ClearLine/0",
                "console.Cyan/0",
                "console.Dim/0",
                "console.Gray/0",
                "console.Green/0",
                "console.Hidden/0",
                "console.Home/0",
                "console.Italic/0",
                "console.Magenta/0",
                "console.Purple/0",
                "console.Red/0",
                "console.Reset/0",
                "console.Reverse/0",
                "console.Strikethrough/0",
                "console.Underline/0",
                "console.White/0",
                "console.Yellow/0",
                "console.colorize/2",
                "console.enabled?/0",
                "digest.sha256/1",
                "env.count/0",
                "env.each/1",
                "env.entries/0",
                "env.get/1",
                "env.getWithDefault/2",
                "env.has?/1",
                "env.keys/0",
                "env.mockClear/0",
                "env.mockSet/2",
                "env.mockUnset/1",
                "env.mockVars/1",
                "env.values/0",
                "feed.collect/1",
                "feed.drop/2",
                "feed.each/2",
                "feed.elements/1",
                "feed.empty/0",
                "feed.filter/2",
                "feed.map/2",
                "feed.pull/1",
                "feed.spent?/1",
                "feed.take/2",
                "feed.toStream/1",
                "float.formatFixed/2",
                "float.fromDigits/1",
                "float.scaleUnit/3",
                "fun.applyIndexed/3",
                "fun.applyItem/2",
                "fun.convertTo/2",
                "fun.convertTo/3",
                "fun.patternMismatch/2",
                "fun.threadState/3",
                "fun.threadStates/3",
                "integer.fromDigits/2",
                "integer.modulo/2",
                "integer.text/1",
                "io.call_field_or_fail/5",
                "io.env_map/0",
                "io.inspectRendered/2",
                "io.inspect_plain/1",
                "io.ioMockClear/0",
                "io.ioMockOutput/0",
                "io.ioMockStart/0",
                "io.ioMockStop/0",
                "io.print/1",
                "io.printError/1",
                "io.printLine/1",
                "io.value_type_name/1",
                "json.decode/1",
                "json.decodeCommented/1",
                "json.encode/1",
                "json.locateError/2",
                "kex.hash/1",
                "kex.inspect/2",
                "kex.kind/1",
                "kex.show/1",
                "list.all?/2",
                "list.any?/2",
                "list.at/2",
                "list.count/2",
                "list.drop/2",
                "list.each/2",
                "list.fillRest/2",
                "list.filledRest/1",
                "list.filter/2",
                "list.find/2",
                "list.first/1",
                "list.flatMap/2",
                "list.flatten/1",
                "list.foldLeft/3",
                "list.get/2",
                "list.get/3",
                "list.indexOf/2",
                "list.join/1",
                "list.join/2",
                "list.last/1",
                "list.length/1",
                "list.map/2",
                "list.max/1",
                "list.maxBy/2",
                "list.member/2",
                "list.min/1",
                "list.minBy/2",
                "list.partition/2",
                "list.product/1",
                "list.push/2",
                "list.reject/2",
                "list.reverse/1",
                "list.sort/1",
                "list.sort/2",
                "list.sortKeyed/1",
                "list.sum/1",
                "list.take/2",
                "list.uniq/1",
                "list.zip/2",
                "lists.all/2",
                "lists.append/2",
                "lists.reverseOnto/2",
                "map.count/1",
                "map.delete/2",
                "map.entries/1",
                "map.fromEntries/1",
                "map.get/2",
                "map.getWithDefault/3",
                "map.has?/2",
                "map.keys/1",
                "map.merge/2",
                "map.put/3",
                "map.values/1",
                "maps.from/1",
                "maps.get/2",
                "maps.getOr/3",
                "maps.has/2",
                "maps.put/3",
                "math.abs/1",
                "math.acos/1",
                "math.asin/1",
                "math.atan/1",
                "math.atan2/2",
                "math.cbrt/1",
                "math.cos/1",
                "math.cosh/1",
                "math.exp/1",
                "math.floor/1",
                "math.hypot/2",
                "math.log/1",
                "math.log/2",
                "math.log10/1",
                "math.log2/1",
                "math.pow/2",
                "math.sin/1",
                "math.sinh/1",
                "math.sqrt/1",
                "math.tan/1",
                "math.tanh/1",
                "number.abs/1",
                "number.add/2",
                "number.ceil/1",
                "number.divide/3",
                "number.eq/2",
                "number.floor/1",
                "number.gt/3",
                "number.gte/3",
                "number.lt/3",
                "number.lte/3",
                "number.mul/3",
                "number.neq/2",
                "number.pow/3",
                "number.round/1",
                "number.sqrt/1",
                "number.sub/3",
                "number.toInteger/1",
                "prelude.==/2",
                "prelude.compare/2",
                "prelude.inspectValue/2",
                "prelude.showValue/1",
                "process.alive?/1",
                "process.await/2",
                "process.cancelTimer/1",
                "process.deliver/1",
                "process.delivery/2",
                "process.demonitor/1",
                "process.exit/2",
                "process.expect/1",
                "process.flatten_slot/1",
                "process.hasMessage/0",
                "process.link/1",
                "process.message/0",
                "process.mockTimer/1",
                "process.monitor/1",
                "process.register/2",
                "process.reply/2",
                "process.self/0",
                "process.send/2",
                "process.sendAfter/2",
                "process.sendFrom/2",
                "process.serve/4",
                "process.serverOf/2",
                "process.serverProcess/1",
                "process.server_call/4",
                "process.server_cast/3",
                "process.skip/0",
                "process.take/0",
                "process.timerId/1",
                "process.unlink/1",
                "process.unwatch/1",
                "process.watch/3",
                "process.watchSender/3",
                "process.whereIs/1",
                "random.secureBytes/1",
                "range.bounds/1",
                "range.by/2",
                "range.first/1",
                "range.items/1",
                "range.last/1",
                "range.make/2",
                "range.member/2",
                "range.reverse/1",
                "range.step/1",
                "regex.compile/1",
                "regex.matches/2",
                "regex.matches?/2",
                "regex.quote/1",
                "regex.replace/3",
                "regex.replace/4",
                "regex.scan/2",
                "regex.split/3",
                "regex.tag/2",
                "regex.validate/1",
                "retry.randomUnit/0",
                "return.leave/2",
                "return.scope/1",
                "shared.delete/1",
                "shared.get/1",
                "shared.named/1",
                "shared.put/2",
                "stream.drop/2",
                "stream.each/2",
                "stream.empty/0",
                "stream.filter/2",
                "stream.generate/2",
                "stream.map/2",
                "stream.take/2",
                "stream.toFeed/1",
                "string.at/2",
                "string.byteSize/1",
                "string.byteSlice/3",
                "string.bytes/1",
                "string.charAtByte/2",
                "string.chars/1",
                "string.contains?/2",
                "string.count/1",
                "string.drop/2",
                "string.endsWith?/2",
                "string.find/2",
                "string.fromBytes/1",
                "string.fromChars/1",
                "string.fromCodepoint/1",
                "string.graphemeCount/1",
                "string.graphemes/1",
                "string.lines/1",
                "string.lowerCase/1",
                "string.replace/3",
                "string.split/1",
                "string.split/4",
                "string.startsWith?/2",
                "string.take/2",
                "string.trim/1",
                "string.trimEnd/1",
                "string.trimStart/1",
                "string.upperCase/1",
                "supervisor.nested/2",
                "supervisor.register/3",
                "supervisor.start/2",
                "supervisor.worker/1",
                "system.die/1",
                "system.exit/1",
                "system.stop/1",
                "task.awaitAll/1",
                "task.sleep/1",
                "task.start/1",
                "test.after/1",
                "test.after/2",
                "test.assert_at/2",
                "test.assert_at/3",
                "test.before/1",
                "test.before/2",
                "test.describe/3",
                "test.it/3",
                "test.maybe_print_summary/0",
                "test.require_mocks_allowed/1",
                "test.skip/3",
                "time.localOffset/1",
                "time.monotonicNanos/0",
                "time.nowNanos/0",
                "time.timeout_ms/1",
                "tuple.items/1",
                "type.construct/2",
                "type.constructVariant/3",
                "type.constructorLayoutsOf/1",
                "type.constructorsOf/1",
                "type.fieldLayoutsOf/1",
                "type.fieldsOf/1",
                "type.ofValue/1",
                "type.recordField/2",
                "type.recordValues/1",
                "type.updateRecord/3",
                "value.elements/1",
                "value.enter/1",
                "value.fail/1",
                "value.kept/1",
                "value.leave/2",
                "value.spawn/1",
            };
            const std::set<std::string> onlyJavaScript{};
            // A page has no files.
            const std::set<std::string> onlyNative{
                "digest.fileSha256/1",
                "directory.create/1",
                "directory.createPrivate/1",
                "directory.current/0",
                "directory.delete/1",
                "directory.deleteAll/1",
                "directory.directories/1",
                "directory.directory?/1",
                "directory.exists?/1",
                "directory.file?/1",
                "directory.files/1",
                "directory.home/0",
                "directory.list/1",
                "directory.temporary/0",
                "env.set/2",
                "env.unset/1",
                "file.append/2",
                "file.canonical/1",
                "file.changeMode/2",
                "file.copy/2",
                "file.delete/1",
                "file.directory?/1",
                "file.exists?/1",
                "file.feed/1",
                "file.file?/1",
                "file.info/1",
                "file.open/2",
                "file.read/1",
                "file.readBytes/1",
                "file.rename/2",
                "file.size/1",
                "file.symlink?/1",
                "file.write/2",
                "file.writeBytes/2",
                "filehandle.close/1",
                "filehandle.eof?/1",
                "filehandle.feed/1",
                "filehandle.getChunk/2",
                "filehandle.print/2",
                "filehandle.printLine/2",
                "filehandle.put/2",
                "filehandle.read/1",
                "filehandle.readBytes/1",
                "filehandle.readChar/1",
                "filehandle.readLine/1",
                "filehandle.reset/1",
                "filehandle.seek/2",
                "fs.clear/0",
                "fs.directory/1",
                "fs.file/2",
                "fs.files/1",
                "fs.onRead/1",
                "io.ioMockInput/1",
                "io.prompt/2",
                "io.stderr/0",
                "io.stdin/0",
                "io.stdout/0",
                "system.bitWidth/0",
                "system.os/0",
            };
            defines(kex::backend::Kind::JavaScript, both, onlyJavaScript);
            defines(kex::backend::Kind::Native, both, onlyNative);
        });

        it("build an executable, or run it, with --platform native", []() {
            if (!has("clang")) {
                return;
            }
            const Folder out;
            const auto file = out.write("say.kex", "main do\n  IO.printLine([1, 2])\nend\n");
            const auto built = run(kKex + "-c -P native -o " + out.path.string() + " " + file);
            assertEqual(built.status, 0, built.output);
            const auto ran = run((out.path / "say").string());
            assertEqual(ran.output, std::string("[1, 2]\n"), "the executable");
            assertFalse(std::filesystem::exists(out.path / "say.ll"), "left the LLVM IR");
            for (const std::string flags : {"-r -P native", "--platform native"}) {
                const auto direct = run(kKex + flags + " " + file);
                assertEqual(direct.output, std::string("[1, 2]\n"), flags);
                assertEqual(direct.status, 0, flags);
            }
            const auto failing = out.write("fail.kex", "main do\n  IO.printLine(1 / 0)\nend\n");
            assertEqual(run(kKex + "-r -P native " + failing).status, 1, "a failure's status");
            const auto without =
                run("KEX_CLANG=/nowhere/clang " + kKex + "-c -P native -o " + out.path.string() +
                    " " + file);
            assertEqual(without.status, 1, "without clang");
            assertTrue(without.output.find("KEX_CLANG") != std::string::npos, without.output);
        });

        it("compile the native runtime once for all programs", []() {
            if (!has("clang")) {
                return;
            }
            const Folder out;
            const auto cache = out.path / "cache";
            const auto entries = [&] {
                std::vector<std::filesystem::path> found;
                for (const auto& entry :
                     std::filesystem::directory_iterator(cache / "native-runtime")) {
                    found.push_back(entry.path());
                }
                return found;
            };
            const auto builds = [&](const std::string& name, const std::string& setting) {
                const auto file =
                    out.write(name + ".kex", "main do\n  IO.printLine(\"" + name + "\")\nend\n");
                const auto built =
                    run("KEX_CACHE=" + setting + " " + kKex + "-q -c -P native -o " +
                        out.path.string() + " " + file);
                assertEqual(built.status, 0, built.output);
                assertEqual(run((out.path / name).string()).output, name + "\n", name);
            };
            builds("first", cache.string());
            const auto kept = entries();
            assertEqual(kept.size(), std::size_t{1}, "after the first");
            const auto written = std::filesystem::last_write_time(kept.front());
            builds("second", cache.string());
            assertTrue(entries() == kept, "the second made another");
            assertTrue(std::filesystem::last_write_time(kept.front()) == written, "compiled again");
            builds("third", "off");
        });

        it("read and write files, natively", []() {
            if (!has("clang")) {
                return;
            }
            const Folder out;
            const auto folder = out.path.string();
            const auto file = out.write("files.kex", R"KEX(using FS

main(args) do
  let place = args.first.or("")
  let path = place + "/file.txt"
  IO.printLine(File.write(path, "héllo\nworld\n"))
  IO.printLine(File.append(path, "end"))
  IO.printLine(File.read(path))
  IO.printLine(File.readLines(path))
  IO.printLine(File.size(path))
  IO.printLine([File.exists?(path), File.file?(place), File.directory?(place)])
  IO.printLine(File.copy(path, path + ".2"))
  IO.printLine(File.rename(path + ".2", path + ".3"))
  IO.printLine(File.delete(path + ".3"))
  IO.printLine(File.delete(path + ".3"))
  IO.printLine(File.delete(place))
  IO.printLine(File.read("/nowhere/at/all"))
  IO.printLine(File.read(place))
  IO.printLine(File.write("/nowhere/at/all", "x"))
  IO.printLine(File.writeBytes(path, Binary.fromBytes([97, 255, 98])))
  IO.printLine(File.read(path))
  IO.printLine(File.readBytes(path).map { |bytes| bytes.hex })
  match File.read("/nowhere") do
    Error(ReadFailed(where, NotFound)) => IO.printLine("no " + where)
    other => IO.printLine(other)
  end
  IO.printLine(File.delete(path))
end
)KEX");
            const auto ran = run(kKex + "-P native " + file + " " + folder);
            const std::string expected =
                std::string() + "()\n" + "()\n" + "héllo\n" + "world\n" + "end\n" +
                "[\"héllo\", \"world\", \"end\"]\n" + "16\n" + "[true, false, true]\n" + "()\n" +
                "()\n" + "()\n" + "Error(DeleteFailed(\"" + folder + "/file.txt.3\", NotFound))\n" +
                "Error(DeleteFailed(\"" + folder + "\", IsDirectory))\n" +
                "Error(ReadFailed(\"/nowhere/at/all\", NotFound))\n" + "Error(ReadFailed(\"" +
                folder + "\", IsDirectory))\n" +
                "Error(WriteFailed(\"/nowhere/at/all\", NotFound))\n" + "()\n" +
                "Error(InvalidUtf8(\"" + folder + "/file.txt\", 1))\n" + "61ff62\n" +
                "no /nowhere\n" + "()\n";
            assertEqual(ran.output, expected, "native");
            const auto browser = run(kKex + "--emit-js -o " + folder + " " + file);
            assertTrue(browser.status != 0, "--emit-js accepted it");
            assertTrue(browser.output.find("file.read/1") != std::string::npos, browser.output);
        });

        it("write styles and find the time zone as the environment says", []() {
            const Folder out;
            const auto folder = out.path.string();
            const auto file = out.write("styled.kex", R"KEX(main do
  IO.printLine(Console.colorize("red", Console.RED))
  # A zone without a summer time.
  IO.printLine(Time.Clock.now().iso.endsWith?("+05:30"))
end
)KEX");
            const std::string setting = "NO_COLOR= FORCE_COLOR= TZ=Asia/Kolkata ";
            const auto writes = [&](const std::string& command, const std::string& backend) {
                const std::string zone = "true\n";
                assertEqual(
                    run(setting + "KEX_COLORS=1 " + command).output, "\x1b[31mred\x1b[0m\n" + zone,
                    backend);
                assertEqual(
                    run(setting + "KEX_COLORS=0 " + command).output, "red\n" + zone, backend);
                assertEqual(
                    run(setting + "KEX_COLORS= " + command).output, "red\n" + zone, backend);
            };
            if (has("node")) {
                assertEqual(run(kKex + "-c -P browser -o " + folder + " " + file).status, 0, "");
                writes("node " + folder + "/styled.mjs", "JavaScript");
            }
            if (has("clang")) {
                assertEqual(run(kKex + "-c -P native -o " + folder + " " + file).status, 0, "");
                writes(folder + "/styled", "native");
            }
        });

        it("say why they die on standard error", []() {
            const Folder folder;
            const auto file = folder.write(
                "program.kex", "main do\n  IO.printLine(1)\n  die(\"no more\")\nend\n");
            for (const auto& [tool, through] :
                 {std::pair{"node", &throughJavaScript}, std::pair{"clang", &throughLlvm}}) {
                if (has(tool)) {
                    const auto ran = through(file);
                    assertEqual(ran.status, 1, tool);
                    assertEqual(ran.output, std::string("1\nfatal: no more\n"), tool);
                }
            }
        });

        it("let a program use Mock only with --allow-mocks", []() {
            const Folder out;
            const auto folder = out.path.string();
            const auto file = out.write("mocked.kex", R"KEX(main do
  IO.printLine("before")
  Mock.ENV.set("KEX_MOCKED", "yes")
  IO.printLine(ENV.get("KEX_MOCKED", "no"))
  Mock.IO.start()
  IO.printLine("kept")
  let kept = Mock.IO.output()
  Mock.IO.stop()
  IO.printLine("took ${kept.count}")
end
)KEX");
            const auto refused = [](const Ran& ran, const std::string& what) {
                assertEqual(ran.status, 1, what);
                assertTrue(ran.output.starts_with("before\n"), what + ": " + ran.output);
                assertTrue(
                    ran.output.find("Mock.ENV.set is test-only") != std::string::npos,
                    what + ": " + ran.output);
            };
            const std::string expected = "before\nyes\ntook 5\n";
            if (has("node")) {
                const auto emits = kKex + "-c -P browser -o " + folder + " ";
                assertEqual(run(emits + file).status, 0, "");
                refused(run("node " + folder + "/mocked.mjs"), "JavaScript");
                assertEqual(run(emits + "--allow-mocks " + file).status, 0, "");
                assertEqual(run("node " + folder + "/mocked.mjs").output, expected, "JavaScript");
            }
            if (has("clang")) {
                refused(run(kKex + "-P native " + file), "native");
                assertEqual(
                    run(kKex + "-P native --allow-mocks " + file).output, expected, "native");
            }
        });

        it("give main its arguments and the environment", []() {
            const Folder out;
            const auto folder = out.path.string();
            const auto file = out.write("given.kex", R"KEX(main(args, env) do
  IO.printLine(args)
  IO.printLine(env.get("KEX_GIVEN"))
  IO.printLine(ENV.get("KEX_GIVEN", "unset"))
  IO.printLine(ENV.has?("KEX_NOT_GIVEN"))
  IO.printLine(ENV.keys.contains?("KEX_GIVEN"))
  ENV.each { |name, value| IO.printLine(value) if name == "KEX_GIVEN" }
  IO.printError("leaving")
  System.exit(3)
  IO.printLine("not reached")
end
)KEX");
            const std::string expected =
                "[\"a\", \"b é\"]\nyes=no\nyes=no\nfalse\ntrue\nyes=no\nleaving\n";
            const std::string setting = "KEX_GIVEN=yes=no ";
            const std::string arguments = " a \"b é\"";
            if (has("node")) {
                assertEqual(run(kKex + "-c -P browser -o " + folder + " " + file).status, 0, "");
                const auto ran = run(setting + "node " + folder + "/given.mjs" + arguments);
                assertEqual(ran.output, expected, "JavaScript");
                assertEqual(ran.status, 3, "JavaScript");
            }
            if (has("clang")) {
                const auto ran = run(setting + kKex + "-P native " + file + arguments);
                assertEqual(ran.output, expected, "native");
                assertEqual(ran.status, 3, "native");
            }
        });

        it("match, take apart and replace by regular expressions", []() {
            const Folder out;
            prints(
                out.write("regex.kex", R"KEX(using Regex

main do
  let text = "éa 12-34, 5-678 end"
  let pair = regex`(?<low>\d+)-(\d+)`
  IO.printLine(text.matches?(pair))
  IO.printLine(text.scan(pair).map { |m| "${m.offset}:${m.get(:low, "?")}/${m.get(2, "?")}" })
  IO.printLine(text.replace(pair, "<>"))
  IO.printLine(Regex.replaceFirst(text, pair) { |m| m.get(2, "") })
  IO.printLine("a1b22c".split(regex`\d+`))
  IO.printLine("a, b,,c".split(regex`\s*,\s*`, trim: true))
  IO.printLine("abc".split(regex`(b)`, 2))
  IO.printLine("ac".matches(regex`(a)(b)?(x*)c`).map { |m| [m.get(1), m.get(2), m.get(3)] })
  IO.printLine("٤٢ straße".scan(regex`\w+`).map(&.get(0, "")))
  IO.printLine("a\nb\n".scan(regex`(?m)^.$`).count)
  IO.printLine("a\nb\n".matches?(regex`b$`))
  IO.printLine("😀😀".scan(regex`\B`).map(&.offset))
  let dot = "a.c"
  IO.printLine("abc a.c".replace(regex$`${dot}`, "!"))
  match regex("é(b") do
    Ok(_)    => IO.printLine("no mistake")
    Error(e) => IO.printLine("${e.position}: ${e.message}")
  end
end
)KEX"),
                "true\n[\"3:12/34\", \"10:5/678\"]\néa <>, <> end\néa 34, 5-678 end\n"
                "[\"a\", \"b\", \"c\"]\n[\"a\", \"b\", \"c\"]\n[\"a\", \"b\", \"c\"]\n"
                "[Just(\"a\"), None, Just(\"\")]\n[\"٤٢\", \"straße\"]\n2\ntrue\n[0, 1, 2]\n"
                "abc !\n3: missing closing parenthesis\n");
        });

        it("say so where a browser has no such regular expression", []() {
            if (!has("node")) {
                return;
            }
            const Folder out;
            const auto file = out.write("only.kex", R"KEX(using Regex

main do
  ["(?>a+)b", "a++", "(?:a*)*", "((a)|b)+", "(a)?\\1", "a(?i)b"].each do |pattern|
    match regex(pattern) do
      Ok(_)    => IO.printLine("made")
      Error(e) => IO.printLine(e.message)
    end
  end
end
)KEX");
            const auto folder = out.path.string();
            assertEqual(run(kKex + "-c -P browser -o " + folder + " " + file).status, 0, "");
            assertEqual(
                run("node " + folder + "/only.mjs").output,
                std::string(
                    "this kind of group cannot be used in a browser\n"
                    "a quantifier that gives nothing back cannot be used in a browser\n"
                    "a repeated part that may be empty cannot be used in a browser\n"
                    "a repeated part with a group that not each round sets cannot be used "
                    "in a browser\n"
                    "a reference to a group that may be unset cannot be used in a browser\n"
                    "ignoring case in a part of a pattern cannot be used in a browser\n"),
                "JavaScript");
        });

        it("open files and read the standard input on native", []() {
            if (!has("clang")) {
                return;
            }
            const Folder out;
            const auto path = (out.path / "lines.txt").string();
            const auto file = out.write("handles.kex", R"KEX(main(args) do
  let path = args.first.or("")
  let opened = FS.File.open(path, FS.Write) do |out|
    IO.printLine(out.write("één\r\n"))
    out.writeLine(12)
    out.print("end")
  end
  IO.printLine(opened)
  match FS.File.open(path, FS.ReadWrite) do
    Ok(both) => do
      IO.printLine([both.readChar, both.readLine])
      IO.printLine(both.eof?)
      IO.printLine(both.write("AB"))
      IO.printLine([both.readLine, both.readLine])
      IO.printLine([both.eof?, both.seek(1).ok?, both.reset.ok?])
      IO.printLine(both.read)
      both.close
      IO.printLine(both.readLine)
      IO.printLine(both.write("x"))
    end
    Error(e) => IO.printLine(e)
  end
  IO.printLine(FS.File.open("${path}/none", FS.Read).ok?)
  IO.printLine(IO.readLine)
  IO.printLine(IO.readChar)
  IO.printLine(IO.prompt("> "))
  IO.printLine(IO.in.read)
  IO.printLine(IO.readLine)
  IO.out.printLine("done")
end
)KEX");
            const auto folder = out.path.string();
            const auto built = run(kKex + "-c -P native -o " + folder + " " + file);
            assertEqual(built.status, 0, built.output);
            const auto ran = run(
                "printf 'one\\r\\n\\303\\251a\\ntwo\\nthree\\n' | " + folder + "/handles " + path);
            assertEqual(
                ran.output,
                std::string(
                    "()\n()\n[Ok(Just(\"é\")), Ok(Just(\"én\"))]\nfalse\n()\n"
                    "[Ok(Just(\"\")), Ok(Just(\"end\"))]\n[true, true, true]\n"
                    "één\r\nAB\nend\nError(ReadFailed)\nError(WriteFailed(\"closed\"))\n"
                    "false\none\né\n> a\ntwo\nthree\n\n\ndone\n"),
                "native");
        });

        it("make, list and delete folders on native", []() {
            if (!has("clang")) {
                return;
            }
            const Folder out;
            const auto file = out.write("folders.kex", R"KEX(main(args) do
  let root = args.first.or("")
  let at = { |name| FS.Path.join(root, name) }
  IO.printLine(FS.Directory.create(at("a/b")))
  IO.printLine(FS.Directory.create(at("a/b")))
  IO.printLine(FS.File.write(at("B.txt"), "hello"))
  IO.printLine(FS.Directory.create(at("B.txt/c")).ok?)
  IO.printLine(FS.Directory.list(root))
  IO.printLine([FS.Directory.files(root), FS.Directory.directories(root)])
  IO.printLine(FS.Directory.list(at("none")).ok?)
  IO.printLine(FS.Directory.delete(at("a")).ok?)
  IO.printLine(FS.Directory.deleteAll(at("B.txt")).ok?)
  IO.printLine(FS.File.info(at("B.txt")).map { |i| [i.kind, i.size].join(" ") })
  IO.printLine(FS.File.canonical(at("a/../B.txt")) == FS.File.canonical(at("B.txt")))
  IO.printLine(FS.Directory.deleteAll(root))
  IO.printLine(FS.Directory.exists?(root))
end
)KEX");
            const auto folder = out.path.string();
            const auto built = run(kKex + "-c -P native -o " + folder + " " + file);
            assertEqual(built.status, 0, built.output);
            assertEqual(
                run(folder + "/folders " + folder + "/made").output,
                std::string(
                    "()\n()\n()\nfalse\n[\"B.txt\", \"a\"]\n"
                    "[Ok([\"B.txt\"]), Ok([\"a\"])]\nfalse\nfalse\nfalse\n:file 5\ntrue\n"
                    "()\nfalse\n"),
                "native");
        });

        it("run processes that wait, end, fail and are killed", []() {
            const Folder out;
            const auto sourcePrints = [&](const std::string& source, const std::string& expected,
                                          int status) {
                prints(out.write("processes.kex", source), expected, status);
            };
            sourcePrints(
                R"KEX(foul pass(onward: Process<Integer>) -> Void do
  receive do
    n => onward.send(n + 1)
  end
end

let sum(n: Integer) -> Integer = n == 0 then 0 else n + sum(n - 1)

main do
  let me = Process.self
  var nearest = me
  5000.times do
    let onward = nearest
    nearest = spawn do
      pass(onward)
    end
  end
  nearest.send(0)
  receive do
    n => IO.printLine(n)
  end

  let deep = Task.start { sum(2_000) }
  IO.printLine(deep.await.or(0))

  let stuck = spawn do
    receive do
      :never => IO.printLine("not reached")
    end
  end
  Process.register(stuck, :stuck)
  IO.printLine([stuck.alive?, Process.whereIs(:stuck).set?])
  stuck.kill(:enough)
  stuck.send(:never)
  Task.sleep(50)
  IO.printLine([stuck.alive?, Process.whereIs(:stuck).set?])
end
)KEX",
                "5000\n2001000\n[true, true]\n[false, false]\n", 0);
            sourcePrints(
                R"KEX(main do
  let me = Process.self
  me.send(:b)
  me.send(:a)
  me.send(:b)
  receive do
    :a => IO.printLine("a")
  end
  receive do
    :b => IO.printLine("b")
  end
  receive do
    left => IO.printLine(left)
  after timeout: 0
    IO.printLine("nothing")
  end
  receive do
    left => IO.printLine(left)
  after timeout: 1
    IO.printLine("nothing")
  end
end
)KEX",
                "a\nb\n:b\nnothing\n", 0);
            sourcePrints(
                R"KEX(main do
  let zero = [0].first.or(1)
  let failing = Task.start { 10 / zero }
  IO.printLine(failing.await.ok?)
  IO.printLine("went on")
  receive do
    n => IO.printLine(n)
  end
end
)KEX",
                "Error: " + (out.path / "processes.kex").string() +
                    ":3:35: runtime error: division by zero\nfalse\nwent on\n",
                1);
            sourcePrints(
                "main do\n  receive do\n    n => IO.printLine(n)\n  end\nend\n",
                "Error: deadlock: no process is runnable\n", 1);
        });

        it("run servers that crash, are killed and do not start", []() {
            const Folder out;
            const auto path = out.write("servers.kex", R"KEX(record Box do
  items : [Integer]
end

serving Box do
  foul starting do
    new.items = [10 / @items.first.or(1)]
  end

  slot divide(by: Integer) -> Integer = 10 / by

  async slot add(n: Integer) do
    new.items = [n | @items]
  end

  slot all -> [Integer] = @items

  foul stopping(cause: StopCause) do
    match cause do
      Concluded => IO.printLine("concluded ${@items}")
      Shutdown => IO.printLine("shut down ${@items}")
      Crashed(_) => IO.printLine("crashed ${@items}")
    end
  end
end

record Plain do
  n : Integer
end

serving Plain do
  slot value -> Integer = @n
end

main do
  let box = Process.spawn(Box { items: [] })
  box.add(1)
  IO.printLine(box.all)
  IO.printLine(box.divide(0))
  IO.printLine(box.all)

  let plain = Process.spawn(Plain { n: 3 })
  IO.printLine(plain.value)
  plain.process.kill(:enough)
  Task.sleep(50)
  IO.printLine([plain.value.ok?, plain.alive?])

  let other = Process.spawn(Box { items: [5] })
  other.process.kill(:shutdown)
  IO.printLine(other.all)
  let started = Process.spawn(Box { items: [0] })
  IO.printLine(started.all)
end
)KEX");
            prints(
                path,
                "[1, 10]\nError: " + path +
                    ":10:46: runtime error: division by zero\ncrashed [1, 10]\n"
                    "Error(ServerCrashed)\nError(NoProcess)\n3\n[false, false]\n[2]\nError: " +
                    path + ":7:23: runtime error: division by zero\n",
                1);
        });

        it("run blocks that wait, wherever they are given", []() {
            const Folder out;
            prints(
                out.write("blocks.kex", R"KEX(record Counter do
  n : Integer = 0
end

serving Counter do
  slot advance -> Integer do
    new.n = @n + 1
    new.n
  end
end

record Holder do
  work : Integer -> Integer
end

foul tick(counter: Server<Counter>, n: Integer) -> Integer = n * 10 + counter.advance.or(0)

let twice(f: Integer -> Integer, n: Integer) -> Integer = f(f(n))

main do
  let counter = Process.spawn(Counter {})
  IO.printLine([1, 2, 3].map { |n| tick(counter, n) })
  IO.printLine([1, 2, 3].filter { |n| tick(counter, n) % 2 == 0 })
  IO.printLine([1, 2, 3].find { |n| tick(counter, n) > 15 })
  IO.printLine([1, 2, 3].reduce(0) { |sum, n| sum + tick(counter, n) })
  IO.printLine([3, 1, 2].sortBy { |n| tick(counter, n) })
  IO.printLine({ a: 1, b: 2 }.map { |k, v| (k, tick(counter, v)) })
  IO.printLine([twice({ |n| tick(counter, n) }, 1), twice({ |n| n + 1 }, 1)])
  var total = 0
  [1, 2].each do |a|
    [3, 4].each do |b|
      total = total + tick(counter, a * b)
    end
  end
  IO.printLine(total)
  let holder = Holder { work: { |n| tick(counter, n) } }
  IO.printLine([holder.work(5), counter.advance.or(0)])
  IO.printLine([1, 2].map(holder.work))
end
)KEX"),
                "[11, 22, 33]\n"
                "[1, 3]\n"
                "1\n"
                "87\n"
                "[1, 2, 3]\n"
                "[(:a, 24), (:b, 35)]\n"
                "[277, 3]\n"
                "288\n"
                "[72, 23]\n"
                "[34, 45]\n",
                0);
        });

        it("give a slot a block that waits", []() {
            const Folder out;
            prints(
                out.write("given.kex", R"KEX(record Counter do
  n : Integer = 0
end

serving Counter do
  slot advance -> Integer do
    new.n = @n + 1
    new.n
  end
end

record Teller do
  n : Integer = 10
end

serving Teller do
  slot using(work: Integer -> Integer) -> Integer = work(@n)
end

main do
  let counter = Process.spawn(Counter {})
  let teller = Process.spawn(Teller {})
  IO.printLine(teller.using { |n| n + counter.advance.or(0) })
  IO.printLine(teller.using { |n| n + 1 })
end
)KEX"),
                "11\n11\n", 0);
        });

        it("end what is linked, and tell who monitors", []() {
            const Folder out;
            const std::string waiting = R"KEX(foul waiting -> Process<Atom> do
  spawn do
    receive do
      :go => IO.printLine("going")
    end
  end
end

)KEX";
            prints(
                out.write("links.kex", waiting + R"KEX(main do
  let inner = waiting()
  let middle = spawn do
    inner.link
    receive do
      :never => IO.printLine("not reached")
    end
  end
  let free = spawn do
    inner.link
    inner.unlink
    receive do
      :never => IO.printLine("not reached")
    end
  end
  Task.sleep(50)
  let gone = inner.monitor
  let kept = inner.monitor
  gone.demonitor
  inner.kill(:enough)
  receive do
    (:DOWN, reference, _, process, why) => IO.printLine([reference == kept, process == inner, why == :enough])
  end
  IO.printLine([inner.alive?, middle.alive?, free.alive?])
  let late = inner.monitor
  receive do
    (:DOWN, reference, _, _, why) => IO.printLine("${reference == late} ${why}")
  end

  let quiet = waiting()
  quiet.link
  quiet.send(:go)
  Task.sleep(50)
  IO.printLine(quiet.alive?)
  let last = waiting()
  last.link
  last.kill(:enough)
  Task.sleep(50)
  IO.printLine("not reached")
end
)KEX"),
                "[true, true, true]\n[false, false, true]\ntrue :noproc\ngoing\nfalse\n"
                "Error: a process linked to this one ended: :enough\n",
                1);
        });

        it("restart what a supervisor keeps going", []() {
            const Folder out;
            const std::string named = R"KEX(foul start(name: Atom) -> Process<Atom> do
  IO.printLine("start ${name}")
  let process = spawn do
    receive do
      :never => IO.printLine("not reached")
    end
  end
  Process.register(process, name)
  process
end

foul crash(name: Atom) do
  IO.printLine("crash ${name}")
  match Process.whereIs(name) do
    Just(process) => process.kill(:crashed)
    None => IO.printLine("nobody is ${name}")
  end
  Task.sleep(50)
end

)KEX";
            prints(
                out.write("supervisors.kex", named + R"KEX(main do
  using Supervisor, only: [worker, supervisor]
  let started = Supervisor.start(restart: :only_crashed) do
    worker { start(:solo) }
    supervisor(restart: :crashed_and_newer) do
      worker { start(:first) }
      worker { start(:second) }
    end
    supervisor(restart: :all, [worker { start(:left) }, worker { start(:right) }])
  end
  IO.printLine(started.ok?)
  crash(:solo)
  crash(:second)
  crash(:first)
  crash(:right)
end
)KEX"),
                "start :solo\nstart :first\nstart :second\nstart :left\nstart :right\ntrue\n"
                "crash :solo\nstart :solo\ncrash :second\nstart :second\n"
                "crash :first\nstart :first\nstart :second\ncrash :right\nstart :left\nstart "
                ":right\n",
                0);
            prints(
                out.write("failing.kex", named + R"KEX(foul failing(n: Integer) -> Process<Atom> do
  IO.printLine(10 / n)
  start(:never)
end

main do
  let started = Supervisor.start(restart: :all) do
    Supervisor.worker { start(:one) }
    Supervisor.worker { failing(0) }
  end
  IO.printLine(started.ok?)
  IO.printLine(Process.whereIs(:one).set?)
  let other = Supervisor.start(restart: :only_crashed, [Supervisor.worker { start(:two) }])
  IO.printLine(other.ok?)
  11.times do
    crash(:two)
  end
  IO.printLine("not reached")
end
)KEX"),
                "start :one\nfalse\nfalse\nstart :two\ntrue\n" +
                    []() {
                        std::string all;
                        for (int i = 0; i < 10; i++) {
                            all += "crash :two\nstart :two\n";
                        }
                        return all;
                    }() +
                    "crash :two\nError: a process linked to this one ended: :shutdown\n",
                1);
        });

        it("find a registered server, also after its restart", []() {
            const Folder out;
            const auto path = out.write("registered.kex", R"KEX(record Counter do
  n : Integer = 0
end

serving Counter do
  slot advance -> Integer do
    new.n = @n + 1
    new.n
  end
  slot crash -> Integer = 10 / (@n - @n)
end

record Book do
  pages : Integer = 3
end

serving Book do
  slot pages -> Integer = @pages

  foul stopping(cause: StopCause) do
    IO.printLine("book: ${cause}")
  end
end

main do
  let started = Supervisor.start(restart: :all) do
    Supervisor.register(Book)
    Supervisor.register(Counter)
    Supervisor.register(Counter, as: :spare)
    Supervisor.register(Counter, key: "north")
  end
  IO.printLine(started.ok?)
  let counter = Server.of(Counter)
  IO.printLine([counter.advance, counter.advance, Server.of(Counter, as: :spare).advance])
  IO.printLine(Server.of(Counter, key: "north").advance)
  IO.printLine(Server.of(Counter, key: "west").advance)
  IO.printLine(Server.of(Counter, as: :missing).alive?)
  IO.printLine(counter.crash)
  Task.sleep(50)
  IO.printLine([counter.alive?, Server.of(Book).alive?])
  IO.printLine(counter.advance)
end
)KEX");
            prints(
                path,
                "true\n[Ok(1), Ok(2), Ok(1)]\n1\nError(NoProcess)\nfalse\nError: " + path +
                    ":10:32: runtime error: division by zero\nError(ServerCrashed)\n"
                    "book: Shutdown\n[true, true]\n1\n",
                0);
        });

        it("ask how types are declared, make values by name and use JSON", []() {
            programPrints(
                R"KEX(module Shapes do
  type Shape = Circle(Float) | Box(Integer, Integer) | Dot
end

record Point do
  x : Integer
  y : Integer = 2 + 3
  label : String? = None
end

record Path do
  points : [Point]
  named : {String: Integer}
end

let shown(result: Result<Any, String>) -> String do
  match result do
    Ok(value) => "made ${value.inspected}"
    Error(message) => message
  end
end

main do
  let point = Point { x: 1 }
  let pointType = Type.of(point)
  IO.printLine(pointType.fieldNames)
  pointType.fields.each do |field|
    IO.printLine("${field.name} ${field.valueType} ${field.optional?} ${field.default?}")
  end
  IO.printLine(Type.fieldValues(point))
  IO.printLine(shown(pointType.construct({ "x": 4 })))
  IO.printLine(shown(pointType.construct({ "x": 4, "label": "a" })))
  IO.printLine(shown(pointType.construct({ "x": "4" })))
  IO.printLine(shown(pointType.construct({ "y": 4 })))
  IO.printLine(shown(pointType.construct({ "x": 4, "z": 1 })))
  let path = Type.of(Path { points: [point], named: { "a": 1 } })
  IO.printLine(shown(path.construct({ "points": [point, 2], "named": {} })))
  IO.printLine(shown(path.construct({ "points": [point], "named": { "b": 2 } })))

  let shape = Type.of(Shapes.Dot)
  IO.printLine(shape.constructorNames)
  IO.printLine(shown(shape.variant("Circle", [1.5])))
  IO.printLine(shown(shape.variant("Dot")))
  IO.printLine(shown(shape.variant("Box", [1])))
  IO.printLine(shown(shape.variant("Box", [1, "2"])))
  IO.printLine(shown(shape.variant("Ring", [])))

  let text = JSON.stringify({ "point": point, "list": [1, 2.5, None, true], "text": "a\"b\n" })
  IO.printLine(text)
  IO.printLine(JSON.parse(text))
  IO.printLine(JSON.parse("[1, 2"))
end
)KEX",
                R"OUT(["x", "y", "label"]
x Integer false false
y Integer false true
label String? true true
[1, 5, None]
made Point { x: 4, y: 5, label: None }
made Point { x: 4, y: 5, label: Just("a") }
field "x" of Point expects Integer, got String
missing field "x" for Point
unknown field "z" for Point
field "points" of Path expects List<Point>, got List<Any>
made Path { points: [Point { x: 1, y: 5, label: None }], named: { "b": 2 } }
["Circle", "Box", "Dot"]
made Circle(1.5)
made Dot
Box takes 2 argument(s), got 1
Box expects Integer, got String
Shapes.Shape has no constructor Ring
{"list":[1,2.5,null,true],"point":{"x":1,"y":5,"label":null},"text":"a\"b\n"}
{ "list": [1, 2.5, Null, true], "point": { "label": Null, "x": 1, "y": 5 }, "text": "a\"b\n" }
Error(UnexpectedEnd(5))
)OUT");
        });
        it("leave a function from a block, whichever call it is of", []() {
            programPrints(
                R"KEX(# A `return` in a block, where more than one call could be meant.
let depthFirst(tree: [[Integer]], depth: Integer) -> Integer do
  tree.each do |row|
    row.each do |n|
      return depthFirst(tree.drop(1), depth + 1) * 10 + depth if n == 0
      return n if n > 5
    end
  end
  -1
end

# The same function, entered again from its own block: each leaves its own call.
let again(n: Integer) -> Integer do
  [1, 2].each do |i|
    let inner = n > 0 then again(n - 1) else 0
    return inner + i * 10 if i == 2
  end
  0
end

# It leaves a `rescue` and a `.try` on the way, and both work after it.
let parsed(texts: [String]) -> Result<Integer, String> do
  texts.each { |text| return Ok(0) if text == "stop" }
  let first = texts.first.to(Result, "nothing").try
  let n = first.to(Integer).to(Result, "no number: ${first}").try
  texts.each { |_| return Ok(n) if n > 10 }
  let last = texts.last.to(Result, "nothing").try
  Error("none to ${last}")
end

let guarded(n: Integer) -> String do
  let text = trying do
    [n].each do |x|
      return "left" if x == 1
      Error("bad ${x + 7 / (x - 2)}") if x == 2
    end
    "through"
  rescue
    _ => "rescued"
  end
  "after: ${text}"
end

let average(numbers: [Float]) -> Float do
  numbers.each { |n| return 0.5 if n < 0.0 }
  numbers.sum / 2.0
end

# The call is over when the block runs.
let kept(limit: Integer) -> (Integer -> String) do
  let block = do |n|
    [n].each { |x| return "over" if x > limit }
    "under"
  end
  return block
end

# A process runs the block: no call of its own to leave.
foul elsewhere(n: Integer) -> Integer do
  let task = Task.start do
    return n * 2 if n > 1
    n
  end
  let result = task.await
  IO.printLine("still here")
  result.or(-1)
end

# It waits in the block, in a function that a block leaves.
foul waited(items: [Integer]) -> Integer do
  items.each do |item|
    let doubled = Task.start { item * 2 }.await.or(0)
    return doubled if doubled > 3
  end
  0
end

main do
  IO.printLine(depthFirst([[1, 0], [2, 9]], 1))
  IO.printLine(again(3))
  IO.printLine([parsed(["1", "20"]), parsed(["1", "x"]), parsed(["stop", "x"]), parsed([])])
  IO.printLine([guarded(1), guarded(2), guarded(3), guarded(1)])
  IO.printLine([average([1.0, 2.0]), average([1.0, -2.0])])
  IO.printLine([4, 1].map(kept(3)))
  IO.printLine(elsewhere(4))
  IO.printLine(elsewhere(1))
  IO.printLine(waited([1, 2, 3]))
  IO.printLine(waited([1]))
  let many = (1..20000).map { |n| parsed(["${n}"]).or(0) }
  IO.printLine(many.sum)
end
)KEX",
                R"OUT(91
80
[Error("none to 20"), Error("none to x"), Ok(0), Error("nothing")]
["left", "after: rescued", "after: through", "left"]
[1.5, 0.5]
["under", "under"]
still here
8
still here
1
4
0
200009945
)OUT");
        });
        it("call a loop from a block", []() {
            programPrints(
                R"KEX(# Loops that call themselves from a block, or in the middle.
type Tree = Integer | [Tree]
type Nested = String | [Nested] | {String: Nested}

let kind(value: Any, name: String) -> String do
  let label = "${name}:"
  match value do
    t: Tree => "${label} tree"
    n: Nested => "${label} nested"
    _ => "${label} other"
  end
end

let both(a: Any, b: Any) -> Bool = match (a, b) do
  (x: Tree, y: Tree) => true
  _ => false
end

main do
  let deep = (1..3000).reduce([1]) { |inner, _| [[1, 2].count, 3].count > 1 then inner else [0] }
  IO.printLine([kind(1, "a"), kind([1, [2, [3]]], "b"), kind(["a", ["b"]], "c"), kind([1, ["a"]], "d")])
  IO.printLine([kind({ "x": ["y", { "z": "w" }] }, "e"), kind({ "x": 1 }, "f"), kind([], "g"), kind(deep, "h")])
  IO.printLine([both(1, [2]), both([1], ["a"])])
end
)KEX",
                R"OUT(["a: tree", "b: tree", "c: nested", "d: other"]
["e: nested", "f: other", "g: tree", "h: tree"]
[true, false]
)OUT");
        });
        it("say which backend they are", []() {
            const auto program = std::string(
                "main do\n"
                "  IO.printLine(Kex.BACKEND)\n"
                "  IO.printLine([Kex.BACKEND.interpreted?, Kex.BACKEND.compiled?, "
                "Kex.BACKEND.beam?])\n"
                "  let place = match Kex.BACKEND do\n"
                "    Kex.JavaScript => \"a page\"\n"
                "    Kex.Native => \"a program\"\n"
                "    _ => \"elsewhere\"\n"
                "  end\n"
                "  IO.printLine(place)\n"
                "  IO.printLine([1, 2].map { |n| n + 1 })\n"
                "end\n");
            const Folder folder;
            const auto file = folder.write("program.kex", program);
            assertEqual(
                run(kKex + "-q " + file).output,
                std::string("Beam\n[false, true, true]\nelsewhere\n[2, 3]\n"), "BEAM");
            if (has("node")) {
                assertEqual(
                    throughJavaScript(file).output,
                    std::string("JavaScript\n[false, true, false]\na page\n[2, 3]\n"),
                    "JavaScript");
            }
            if (has("clang")) {
                assertEqual(
                    throughLlvm(file).output,
                    std::string("Native\n[false, true, false]\na program\n[2, 3]\n"), "native");
            }
        });
        it("make texts from bytes, digests and random numbers", []() {
            programPrints(
                R"KEX(# Texts from bytes, what a reader sees as one character, digests and chance.
using Digest
using Random

let accent() -> String = String.fromCodepoint(0x301).or("")

main do
  IO.printLine([String.fromBytes([104, 195, 169]), String.fromBytes([]), String.fromBytes([240, 159, 152, 128])])
  let inputs: [[Byte]] = [
    [104, 255, 105], [195], [104, 195], [195, 40], [224, 159, 128], [224, 160, 128], [237, 160, 128],
    [237, 159, 191], [240, 143, 128, 128], [244, 143, 191, 191], [244, 144, 128, 128], [245, 128, 128, 128],
    [226, 130], [65, 226, 130, 65], [192, 128], [128], [65],
  ]
  inputs.each do |bytes|
    match String.fromBytes(bytes) do
      Ok(text) => IO.printLine(text.chars.map(&.codepoint))
      Error(e) => IO.printLine(e.message)
    end
  end

  let text = "e${accent()}a\r\nb👋🏽🇭🇺👨‍👩‍👧"
  IO.printLine([text.graphemeCount, "".graphemeCount, "abc".graphemeCount])
  IO.printLine(text.graphemes.map { |each| each.count })

  [0, 1, 55, 56, 63, 64, 65, 119, 120, 1000].each { |n| IO.printLine(Digest.sha256("x".repeat(n))) }
  IO.printLine(Digest.sha256("é😀") == Digest.sha256(Binary.fromBytes("é😀".bytes)))

  let units = (1..200).map { |_| Random.float }
  IO.printLine([units.all? { |u| u >= 0.0 && u < 1.0 }, units.first != units.last])
  IO.printLine(Kex.hash([1, "a"]) == Kex.hash([1, "a"]))
  IO.printLine(Kex.VERSION.number.contains?("."))
end
)KEX",
                R"OUT([Ok("hé"), Ok(""), Ok("😀")]
the input is not valid UTF-8 at byte 1
the input is not valid UTF-8 at byte 0
the input is not valid UTF-8 at byte 1
the input is not valid UTF-8 at byte 0
the input is not valid UTF-8 at byte 0
[2048]
the input is not valid UTF-8 at byte 0
[55295]
the input is not valid UTF-8 at byte 0
[1114111]
the input is not valid UTF-8 at byte 0
the input is not valid UTF-8 at byte 0
the input is not valid UTF-8 at byte 0
the input is not valid UTF-8 at byte 1
the input is not valid UTF-8 at byte 0
the input is not valid UTF-8 at byte 0
[65]
[7, 0, 3]
[2, 1, 2, 1, 2, 2, 5]
e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881
d5e285683cd4efc02d021a5c62014694958901005d6f71e89e0989fac77e4072
04c26261370ee7541549d16dee320c723e3fd14671e66a099afe0a377c16888e
75220b47218278e656f2013bb8f0c455a25eaf01e86c64924e9d48d89776d6f2
7ce100971f64e7001e8fe5a51973ecdfe1ced42befe7ee8d5fd6219506b5393c
9537c5fdf120482f7d58d25e9ed583f52c02b4e304ea814db1633ad565aed7e9
000b48d4edf0fa7bee3c6236ecd2785baa5db4eeb8bb54341b029e0d9fa5fb0c
13f05a0b594787f5ecd315edc96141bd3243203d1b7d4f0836f37308b276ba98
44f8354494a5ba03ba1792a8d3e9c534c47a9181980fde7a3f44b06ef2ae7c7f
true
[true, true]
true
true
)OUT");
        });
        it("read and write JSON, and say what is wrong with it", []() {
            programPrints(
                R"KEX(using JSON

record Point do
  x : Integer
  label : String? = None
end

type Light = Red | Dimmed(Integer)

foul read(text: String) -> Void do
  match JSON.parse(text) do
    Ok(value) => IO.printLine(JSON.stringify(value))
    Error(e) => IO.printLine("${text}: ${e.message}")
  end
end

foul readCommented(text: String) -> Void do
  match JSON.parse(text, options: { allowComments: true }) do
    Ok(value) => IO.printLine(JSON.stringify(value))
    Error(e) => IO.printLine(e.message)
  end
end

let nested(depth: Integer) -> String = "${"[".repeat(depth)}1${"]".repeat(depth)}"

main do
  [
    " [1, -2, 0, -0, 1.0, 1.50, -0.0, 1e2, 1E-2, 12.5e+3] ",
    "[123456789012345678, 1234567890123456789, -123456789012345678901234567890, 9007199254740993]",
    "{\"b\": 1, \"a\": {\"x\": [true, false, null]}, \"b\": 2, \"\": {}, \"c\": []}",
    "\"plain\"", "\"a\\\"b\\\\c\\/d\\b\\f\\n\\r\\t\\u0041\\u00e9\\u0001é\\ud83d\\ude00 😀\"",
    "null", "true", " \n\t 7 \r\n", "{ \"a\" : [ 1 , 2 ] , \"b\" : { } }",
    "", "   ", "[1, 2", "[1 2]", "[1,]", "[,1]", "{\"a\" 1}", "{\"a\":}", "{a: 1}", "{\"a\": 1,}", "{\"a\": 1",
    "tru", "nulls", "fals]", "01", "-", "1.", ".5", "1e", "1e+", "+1", "1e400", "-01", "[1] 2", "1 2",
    "\"open", "\"bad \\x\"", "\"\\u12\"", "\"\\u12g4\"", "\"\\ud800\"", "\"\\udc00\"", "\"\\ud800\\u0041\"", "\"\\", "\"tab\there\"", "\"line\nhere\"",
    "// no\n1", "/* no */ 1", "]", "}", "[\"a\", 'b']", "NaN", "[1}", "{\"a\": 1]", "{1: 2}", "{\"a\":: 1}",
  ].each { |text| read(text) }

  ["// a\n1", "/* b */ [1, /* c */ 2] // end", "{ /* k */ \"a\" /* l */ : /**/ 1 }", "[1, // one\n 2]",
   "\"// text\"", "1 /* open", "1 / 2", "//", "/* only */", "[1 /", "/", "1 /*/"].each { |text| readCommented(text) }

  IO.printLine(JSON.stringify(Point { x: 1 }))
  IO.printLine(JSON.stringify([Point { x: 1, label: Just("a\"b") }, Point { x: -3 }]))
  IO.printLine(JSON.stringify({ name: "Ada", "two words": 1.0, last: [None, Just(2), Just(None)] }))
  IO.printLine(JSON.stringify(Map.from([(1, "one"), (2, "two")])))
  IO.printLine(JSON.stringify([:"two words", :plain]))
  IO.printLine(JSON.stringify((1, "a", 'c')))
  IO.printLine(JSON.stringify([Red]))
  IO.printLine(JSON.stringify(Dimmed(2)))
  IO.printLine(JSON.stringify([JSON.Null, None, true]))
  IO.printLine(JSON.stringify([1.0e20, 1.5e-7, 123456789.125, 100000000000000000000]))
  IO.printLine(JSON.stringify([Ok(1), Ok("a")]))
  IO.printLine(JSON.stringify([1..3]))
  IO.printLine(JSON.stringify(Binary.fromBytes([1, 2])))
  IO.printLine(JSON.stringify([Type.of(1).name, "\u{2028}\u{0}\u{1f}"]))
  IO.printLine(JSON.stringify({}))

  [999, 1000, 1001, 2000].each do |depth|
    match JSON.parse(nested(depth)) do
      Ok(value) => IO.printLine(JSON.stringify(value).length)
      Error(e) => IO.printLine(e.message)
    end
  end
end
)KEX",
                R"OUT([1,-2,0,0,1.0,1.5,-0.0,100.0,0.01,12500.0]
[123456789012345678,1234567890123456789,-123456789012345678901234567890,9007199254740993]
{"":{},"a":{"x":[true,false,null]},"b":2,"c":[]}
"plain"
"a\"b\\c/d\b\f\n\r\tAé\u0001é😀 😀"
null
true
7
{"a":[1,2],"b":{}}
: unexpected end of input at 0
   : unexpected end of input at 3
[1, 2: unexpected end of input at 5
[1 2]: unexpected character 2 at 3
[1,]: unexpected character ] at 3
[,1]: unexpected character , at 1
{"a" 1}: unexpected character expected : at 5
{"a":}: unexpected character } at 5
{a: 1}: unexpected character expected object key at 1
{"a": 1,}: unexpected character } at 8
{"a": 1: unexpected end of input at 7
tru: expected true at 0
nulls: unexpected text after the value at 4
fals]: expected false at 0
01: invalid number 01 at 0
-: invalid number - at 0
1.: invalid number 1. at 0
.5: unexpected character . at 0
1e: invalid number 1e at 0
1e+: invalid number 1e+ at 0
+1: unexpected character + at 0
1e400: invalid number 1e400 at 0
-01: invalid number -01 at 0
[1] 2: unexpected text after the value at 4
1 2: unexpected text after the value at 2
"open: unexpected end of input at 5
"bad \x": invalid escape \x at 5
"\u12": invalid \u escape at 1: "
"\u12g4": invalid \u escape at 1: g
"\ud800": invalid \u escape at 1: missing low surrogate
"\udc00": invalid \u escape at 1: unexpected low surrogate
"\ud800\u0041": invalid \u escape at 7: invalid low surrogate
"\: unexpected end of input at 2
"tab	here": unexpected character 	 at 4
"line
here": unexpected character 
 at 5
// no
1: unexpected character / at 0
/* no */ 1: unexpected character / at 0
]: unexpected character ] at 0
}: unexpected character } at 0
["a", 'b']: unexpected character ' at 6
NaN: unexpected character N at 0
[1}: unexpected character } at 2
{"a": 1]: unexpected character ] at 7
{1: 2}: unexpected character expected object key at 1
{"a":: 1}: unexpected character : at 5
1
[1,2]
{"a":1}
[1,2]
"// text"
unterminated comment at 2
unexpected text after the value at 2
unexpected end of input at 2
unexpected end of input at 10
unexpected character / at 3
unexpected character / at 0
unterminated comment at 2
{"x":1,"label":null}
[{"x":1,"label":"a\"b"},{"x":-3,"label":null}]
{"last":[null,2,null],"name":"Ada","two words":1.0}
{"1":"one","2":"two"}
["two words","plain"]
[1,"a","c"]
["Red"]
null
[null,null,true]
[1.0e20,1.5e-7,123456789.125,100000000000000000000]
[null,null]
[null]
null
["Integer"," \u0000\u001f"]
{}
1999
2001
2003
4001
)OUT");
        });
        it("build and read lists far longer than a browser's stack is deep", []() {
            programPrints(
                R"KEX(# Lists far longer than a browser's stack is deep.
squares : [Integer] -> [Integer]
let squares([]) = []
let squares([x | rest]) = [x * x | squares(rest)]

twice : [Integer] -> [Integer]
let twice([]) = []
let twice([x | rest]) = [x, -x | twice(rest)]

evens : [Integer] -> [Integer]
let evens([]) = []
let evens([x | rest]) = x.even? then [x | evens(rest)] else evens(rest)

ending : [Integer] -> [Integer]
let ending([]) = [0].map { |x| x - 1 }
let ending([x | rest]) = [x | ending(rest)]

foul later(x: Integer) -> Integer do
  Task.sleep(0) if x % 50000 == 0
  x + 1
end

main do
  let long = (1..200000).items
  IO.printLine([long.map { |x| x + 1 }.sum, squares(long).count, twice(long).sum, evens(long).count])
  IO.printLine(ending(long).last)
  IO.printLine(long.filter { |x| x % 3 == 0 }.map { |x| "${x}" }.join("").count)
  IO.printLine(long.map { |x| later(x) }.sum)
  IO.printLine(long.zip(long).count)
  IO.printLine((1..200000).map { |x| "a${x % 7}" }.join("\n").lines.map { |line| line.split("a") }.count)
  IO.printLine(JSON.parse(JSON.stringify(long)).map { |parsed| parsed == long })
  IO.printLine([twice([1, 2]), squares([]), evens([1])])
end
)KEX",
                R"OUT([20000300000, 200000, 0, 100000]
-1
362961
20000300000
200000
200000
true
[[1, -1, 2, -2], [], []]
)OUT");
        });
        it("calculate with bits, sort by a block and find atoms", []() {
            programPrints(
                R"KEX(foul tick(counter: Process.Shared<Integer>, a: Integer, b: Integer) -> Ordering do
  Task.sleep(0)
  counter.put(counter.get.or(0) + 1)
  (a % 10).compare(b % 10)
end

main do
  using Bits
  let big = 2 ^ 70
  IO.printLine([and(12, 10), or(12, 10), xor(12, 10), not(5), not(-1)])
  IO.printLine([and(-1, big), or(big, 1), xor(-big, big), and(-12, 255)])
  IO.printLine([shiftLeft(3, 70), shiftRight(big, 69), shiftRight(-5, 1), shiftRight(-5, 100), shiftLeft(-1, 3)])
  IO.printLine([test?(5, 0), test?(5, 1), test?(-1, 200), test?(big, 70)])
  IO.printLine([set(0, 65), clear(big + 1, 70), toggle(5, 0), clear(-1, 0)])
  IO.printLine([count(0), count(255), count(big - 1), width(0), width(255), width(big)])
  IO.printLine([31, 12, 21, 42, 11, 2].sort { |a, b| (a % 10).compare(b % 10) })
  IO.printLine([3, 1, 2].sort { |a, b| b.compare(a) })
  let counter = Process.Shared.named("asked")
  IO.printLine([31, 12, 21, 42, 11, 2].sort { |a, b| tick(counter, a, b) })
  IO.printLine(counter.get.or(0) > 5)
  IO.printLine([2, 3, 2 ^ 40, 2 ^ 40].product)
  IO.printLine([(1..9).first, (1..9).last, (1..9).by(3).last])
  IO.printLine([("rea" + "dy").to(Atom), ("no such " + "atom").to(Atom)])
  IO.printLine(:ready)
end
)KEX",
                "[8, 14, 6, -6, 0]\n"
                "[1180591620717411303424, 1180591620717411303425, -2361183241434822606848, 244]\n"
                "[3541774862152233910272, 2, -3, -1, -8]\n"
                "[true, false, true, true]\n"
                "[36893488147419103232, 1, 4, -2]\n"
                "[0, 8, 70, 0, 8, 71]\n"
                "[31, 21, 11, 12, 42, 2]\n"
                "[3, 2, 1]\n"
                "[31, 21, 11, 12, 42, 2]\n"
                "true\n"
                "7253554917687775048237056\n"
                "[Just(1), Just(9), Just(7)]\n"
                "[Just(:ready), None]\n"
                ":ready\n");
        });

        it("say what is wrong with a --platform", []() {
            const Folder out;
            const auto file = out.write("say.kex", "main do\n  IO.printLine(1)\nend\n");
            const auto says = [&](const std::string& flags, const std::string& message) {
                const auto ran = run(kKex + flags + " " + file);
                assertEqual(ran.status, 2, flags + ": " + ran.output);
                assertTrue(ran.output.find(message) != std::string::npos, ran.output);
            };
            says("-c -P windows", "no platform is called `windows`");
            says("-R -P native", "interpreter");
            says("-C -P native", "use it with -c or -r");
            says("-r -P browser", "compile it with -c");
            const auto module = run(kKex + "-c -P browser -o " + out.path.string() + " " + file);
            assertEqual(module.status, 0, module.output);
            assertTrue(std::filesystem::exists(out.path / "say.mjs"), "no say.mjs");
            assertEqual(run(kKex + "-P beam " + file).output, std::string("1\n"), "-P beam");
        });

        it("refuse what they cannot compile, and write nothing", []() {
            refuses("main do\n  IO.printLine(BEAM.lists.reverse([1]))\nend\n", "", "KEXEB-0041");
            refuses("main do\n  IO.printLine(BEAM.lists.usort([1]))\nend\n", "", "lists.usort");
            refuses("main do\n  IO.printLine(1 + \"a\")\nend\n", "", "KEXET-");
            refuses("main do\n  IO.printLine(1)\nend\n", "--no-check", "--no-check cannot be used");
        });
    });

    return runAll();
}
