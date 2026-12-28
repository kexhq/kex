// The backends beside BEAM (src/backend/, kexhq/kex#1659): `kex --emit-js` and
// `--emit-llvm` on programs of examples/ and on what those do not reach, run
// with Node and with clang's executable. What each prints is what BEAM prints,
// written here. Without Node or clang that half is skipped, and says so.
#include "test.hxx"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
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

auto throughLlvm(const std::string& file) -> Ran {
    const Folder out;
    const auto emitted = run(kKex + "--emit-llvm -o " + out.path.string() + " " + file);
    if (emitted.status != 0) {
        return emitted;
    }
    const auto folder = out.path.string();
    const auto built =
        run("clang -O1 -Wall -Werror -Wno-override-module -I\"" KEX_GMP_INCLUDE "\" " + folder +
            "/" + stem(file) + ".ll " + folder + "/kex_runtime.c \"" KEX_GMP_LIB "\" -o " + folder +
            "/program");
    return built.status == 0 ? run(folder + "/program") : built;
}

auto prints(const std::string& file, const std::string& expected) -> void {
    if (has("node")) {
        const auto js = throughJavaScript(file);
        assertEqual(js.output, expected, "JavaScript");
        assertEqual(js.status, 0, "JavaScript");
    }
    if (has("clang")) {
        const auto native = throughLlvm(file);
        assertEqual(native.output, expected, "native");
        assertEqual(native.status, 0, "native");
    }
}

auto programPrints(const std::string& source, const std::string& expected) -> void {
    const Folder folder;
    prints(folder.write("program.kex", source), expected);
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
                    "; Compile with: clang -O2 -Wno-override-module <this file> "
                    "kex_runtime.c $(pkg-config --cflags --libs gmp)"),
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

        // As a program of BEAM ends, except that no place is named yet.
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

        it("refuse what they cannot compile, and write nothing", []() {
            refuses("main do\n  IO.printLine(1.5)\nend\n", "", "KEXEB-0041");
            refuses("main do\n  IO.printLine(\"abc\".upperCase)\nend\n", "", "upperCase");
            refuses("main do\n  let n = 1.5\n  IO.printLine(n * n)\nend\n", "", "KEXEB-0041");
            refuses("main do\n  IO.printLine(1 + \"a\")\nend\n", "", "KEXET-");
            refuses("main do\n  IO.printLine(1)\nend\n", "--no-check", "--no-check cannot be used");
        });
    });

    return runAll();
}
