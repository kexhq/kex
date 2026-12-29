// `kex -C` must know the project's OTHER modules.
//
// The run and compile paths merge every module a `using` or a qualified
// reference reaches before checking; the check path did not, so it built its
// checker from the prelude interface alone. A record declared in a sibling
// module was then an unknown name, which made `-C` report errors no other
// mode saw: a union declared alongside that record refused its own members,
// and an annotation naming it went unverified.
//
// Two compilation units are the whole point here, so this drives the real
// binary with `--source-root` rather than exercising a class in process —
// and it is why this case cannot be a `spec/*.kex` (docs/rodolfo-findings.md).
#include "test.hxx"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <memory>
#include <sys/wait.h>
#include <unistd.h>

using namespace test;

namespace {

struct Package {
    std::filesystem::path root;
    std::filesystem::path lib;
    std::filesystem::path main;

    ~Package() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

auto writeFile(const std::filesystem::path& path, const std::string& contents) -> void {
    std::ofstream file(path);
    file << contents;
}

// A package with its library module in `lib/` and its entry file beside it,
// so only `--source-root` can connect the two.
auto makePackage(const std::string& library, const std::string& entry) -> std::shared_ptr<Package> {
    auto package = std::make_shared<Package>();
    char tmp[] = "/tmp/kex_multi_module_XXXXXX";
    package->root = mkdtemp(tmp);
    package->lib = package->root / "lib";
    std::filesystem::create_directories(package->lib);
    writeFile(package->lib / "web.kex", library);
    package->main = package->root / "main.kex";
    writeFile(package->main, entry);
    return package;
}

struct Result {
    std::string output;
    int exitCode = -1;
};

auto runCheck(const Package& package) -> Result {
    const auto outPath = package.root / "check.out";
    std::string command = std::string(KEX_BINARY_PATH) + " -C --no-colors --source-root " +
                          package.lib.string() + " " + package.main.string() + " > " +
                          outPath.string() + " 2>&1";
    const int status = std::system(command.c_str());
    std::ifstream file(outPath);
    std::stringstream buffer;
    buffer << file.rdbuf();
    return {buffer.str(), WIFEXITED(status) ? WEXITSTATUS(status) : -1};
}

// A record directly in the module, and one nested a level deeper — Rodolfo's
// `Response.JSON` shape. Both spellings must be accepted as members of a
// union the module declares.
constexpr const char* kLibrary = R"KEX(module Web

record Safe do
  markup : String
end

module Response do
  record Redirect do
    status : Integer
    location : String
  end
end

type Reply = Web.Safe | Web.Response.Redirect
)KEX";

// The same union with a BUILTIN alongside its records. Reaching a module
// through `--source-root` forces the qualified spelling, and a union mixing a
// bare name with a qualified one satisfied neither classifier — the alias pass
// saw `String` and called it an ADT, the ADT pass saw `Web.Safe` and could not
// name a constructor for it. `Reply` was then registered nowhere and refused
// every member, which is what kept Rodolfo's handlers at `Env -> Any`: a route
// must be free to answer with a response record OR a plain string.
constexpr const char* kLibraryWithBuiltin = R"KEX(module Web

record Safe do
  markup : String
end

module Response do
  record Redirect do
    status : Integer
    location : String
  end
end

type Reply = String | Web.Safe | Web.Response.Redirect
)KEX";

} // namespace

int main() {
    describe("kex -C across compilation units", []() {
        it("accepts a union member declared in the sibling module", []() {
            auto package = makePackage(kLibrary, R"KEX(using Web

let safely(markup: String) -> Web.Reply do
  Safe { markup: markup }
end

main do
  IO.printLine("ok")
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("No errors found") != std::string::npos,
                "expected a clean check, got: " + result.output);
            assertEqual(result.exitCode, 0);
        });

        it("accepts a member nested one module deeper", []() {
            auto package = makePackage(kLibrary, R"KEX(using Web

let seeOther(location: String) -> Web.Reply do
  Response.Redirect { status: 303, location: location }
end

main do
  IO.printLine("ok")
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("No errors found") != std::string::npos,
                "expected a clean check, got: " + result.output);
            assertEqual(result.exitCode, 0);
        });

        it("still rejects a value that is not a member", []() {
            auto package = makePackage(kLibrary, R"KEX(using Web

let wrong(location: String) -> Web.Reply do
  location
end

main do
  IO.printLine("ok")
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("but body returns String") != std::string::npos,
                "expected a member mismatch, got: " + result.output);
            assertEqual(result.exitCode, 1);
        });

        it("accepts a record member of a union that also names a builtin", []() {
            auto package = makePackage(kLibraryWithBuiltin, R"KEX(using Web

let seeOther(location: String) -> Web.Reply do
  Response.Redirect { status: 303, location: location }
end

let safely(markup: String) -> Web.Reply = Safe { markup: markup }

main do
  IO.printLine("ok")
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("No errors found") != std::string::npos,
                "a builtin in the union broke its record members: " + result.output);
            assertEqual(result.exitCode, 0);
        });

        it("accepts the builtin member of that same union", []() {
            auto package = makePackage(kLibraryWithBuiltin, R"KEX(using Web

let plain(text: String) -> Web.Reply = text

main do
  IO.printLine("ok")
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("No errors found") != std::string::npos,
                "the union refused its own String: " + result.output);
            assertEqual(result.exitCode, 0);
        });

        it("still rejects a non-member of a union that names a builtin", []() {
            auto package = makePackage(kLibraryWithBuiltin, R"KEX(using Web

let wrong(status: Integer) -> Web.Reply = status

main do
  IO.printLine("ok")
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("but body returns Integer") != std::string::npos,
                "expected an Integer to be rejected, got: " + result.output);
            assertEqual(result.exitCode, 1);
        });

        it("verifies a call into the sibling module's function", []() {
            auto package = makePackage(
                R"KEX(module Web

let render(markup: String) -> String = markup
)KEX",
                R"KEX(using Web

main do
  IO.printLine(Web.render(42))
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("render") != std::string::npos,
                "expected the sibling's signature to be checked, got: " + result.output);
            assertEqual(result.exitCode, 1);
        });

        it("reports the syntax error that drops an entry file's own module", []() {
            // tool.kex is where `module Tool` belongs; the syntax error drops
            // it. The check said "module `Tool` is declared in a file whose
            // path names `Tool`... name it `module Tool`" and lost the error.
            auto package = makePackage("module Web\n", "");
            const auto entry = package->root / "tool.kex";
            writeFile(entry, R"KEX(module Tool do
  let first(pair: (Integer, Integer)) -> Integer = pair.0
end

main do
  IO.printLine(Tool.first((1, 2)))
end
)KEX");
            const auto outPath = package->root / "check.out";
            const std::string command = std::string(KEX_BINARY_PATH) + " -C --no-colors " +
                                        entry.string() + " > " + outPath.string() + " 2>&1";
            const int status = std::system(command.c_str());
            std::ifstream file(outPath);
            std::stringstream buffer;
            buffer << file.rdbuf();
            const auto output = buffer.str();
            assertTrue(
                output.find("expected function or module name after '.'") != std::string::npos,
                "the syntax error was not reported: " + output);
            assertTrue(
                output.find("name it `module Tool`") == std::string::npos,
                "told to rename `module Tool` to itself: " + output);
            assertEqual(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 1);
        });

        // A file checked on its own — what the language server does with
        // every file it opens — reaches another module only through the names
        // it writes. Each case below names a module in one way and no other,
        // and each used to be reported unknown although the whole program,
        // checked from its entry point, knew it perfectly well.
        auto shopPackage = [](const std::string& entry) {
            auto package = makePackage("module Web\n", entry);
            std::filesystem::create_directories(package->lib / "shop");
            writeFile(package->lib / "shop" / "rules.kex", R"KEX(module Shop.Rules

let LONGEST = 8

record Order do
  total : Integer
end

trait Pricing do
  price :> Integer
  let doubled = this.price * 2
end
)KEX");
            writeFile(package->lib / "shop" / "ledger.kex", R"KEX(module Shop.Ledger

capability Shop.Ledger do
  foul post(amount: Integer) -> Integer = 0
end
)KEX");
            return package;
        };

        // `"${Shop.Rules.LONGEST}"` desugars to a `show` whose receiver is the
        // whole path, constant included; shop/rules/longest.kex is no file.
        it("discovers a module named only by an interpolated constant", [&]() {
            auto package = shopPackage(R"KEX(main do
  IO.printLine("at most ${Shop.Rules.LONGEST}")
end
)KEX");
            auto result = runCheck(*package);
            assertEqual(result.output, std::string("No errors found.\n"));
            assertEqual(result.exitCode, 0);
        });

        it("discovers a module named only by a parameter's type", [&]() {
            auto package =
                shopPackage(R"KEX(let total(order: Shop.Rules.Order) -> Integer = order.total

main do
  IO.printLine("none")
end
)KEX");
            auto result = runCheck(*package);
            assertEqual(result.output, std::string("No errors found.\n"));
            assertEqual(result.exitCode, 0);
        });

        // Harmat's shape: `make StoreConnection, implement: Harmat.Connection`.
        it("discovers a module named only by an implemented capability", [&]() {
            auto package = shopPackage(R"KEX(record Book do
  size : Integer
end

make Book, implement: Shop.Ledger do
  foul post(amount: Integer) -> Integer = amount
end

main do
  IO.printLine(Book { size: 2 }.size)
end
)KEX");
            auto result = runCheck(*package);
            assertEqual(result.output, std::string("No errors found.\n"));
            assertEqual(result.exitCode, 0);
        });

        // A trait declared in a module, implemented from another file by its
        // qualified name, its default function inherited. Only top-level traits
        // were registered, so this was "Unknown trait" and "Undefined function".
        it("knows a trait another module declares", [&]() {
            auto package = shopPackage(R"KEX(record Box do
  size : Integer
end

make Box, implement: Shop.Rules.Pricing do
  let price = @size
end

main do
  IO.printLine(Box { size: 2 }.doubled)
end
)KEX");
            auto result = runCheck(*package);
            assertEqual(result.output, std::string("No errors found.\n"));
            assertEqual(result.exitCode, 0);
        });

        // Each module's alias of one spelling is its own (kexhq/kex#1453):
        // `Web`'s `Duration` became every module's, a private one included.
        // The tests run after this block is left, so they copy what they use.
        const auto countingPackage = [](const std::string& web, const std::string& entry) {
            auto package = makePackage(web, entry);
            writeFile(package->lib / "counting.kex", R"KEX(module Counting

let long(time: Duration) -> Integer = time.wholeNanoseconds
)KEX");
            return package;
        };
        const std::string callsBoth = R"KEX(using Web
using Counting

main do
  IO.printLine(long(1.second))
  IO.printLine(hello("a"))
end
)KEX";
        const auto assertClean = [](const std::shared_ptr<Package>& package) {
            auto result = runCheck(*package);
            assertEqual(result.output, std::string("No errors found.\n"));
            assertEqual(result.exitCode, 0);
        };

        it("keeps a module's alias out of the other modules", [=]() {
            assertClean(countingPackage(
                R"KEX(module Web

type Duration = String

let hello(d: Duration) -> Integer = d.length
)KEX",
                callsBoth));
        });

        it("keeps a private alias out of the other modules", [=]() {
            assertClean(countingPackage(
                R"KEX(module Web

private do
  type Duration = String
end

let hello(d: Duration) -> Integer = d.length
)KEX",
                callsBoth));
        });

        it("does not know another module's private alias", [=]() {
            auto package = makePackage(
                R"KEX(module Web

private do
  type Token = String
end

let hello(token: Token) -> Integer = token.length
)KEX",
                R"KEX(using Web

let grow(token: Token) -> Integer = 1

main do
  IO.printLine(hello("a"))
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(
                result.output.find("unknown type `Token`") != std::string::npos, result.output);
            assertTrue(result.exitCode != 0, "exit code");
        });

        it("keeps the entry file's own alias out of the modules it uses", [=]() {
            assertClean(countingPackage(
                "module Web\n",
                R"KEX(using Counting

type Duration = String

let greet(d: Duration) -> Integer = d.length

main do
  IO.printLine(long(1.second))
  IO.printLine(greet("a"))
end
)KEX"));
        });

        it("reads an alias through the module's `as:` name", [=]() {
            assertClean(makePackage(
                R"KEX(module Web

type Name = String
type Test<E> = E -> Bool

let keep(xs: [Integer], test: Test<Integer>) -> [Integer] = xs.filter(test)
)KEX",
                R"KEX(using Web, as: Site

let size(name: Site.Name) -> Integer = name.length

main do
  IO.printLine(size("abc"))
  IO.printLine(Site.keep([1, 2, 3]) { |x| x > 1 })
end
)KEX"));
        });

        // `type Tick = Tick` in a nested module crashed the checker.
        it("reads an alias named like the enclosing module's", [=]() {
            assertClean(makePackage(
                R"KEX(module Web

type Tick = String

module Inner do
  type Tick = Tick

  let size(tick: Tick) -> Integer = tick.length
end
)KEX",
                R"KEX(using Web

main do
  IO.printLine(Web.Inner.size("abc"))
end
)KEX"));
        });

        it("asks for a `using` where another module's alias is written bare", [=]() {
            auto package = makePackage(
                R"KEX(module Web

type Size = Integer

let hello -> Integer = 1
)KEX",
                R"KEX(using Web, only: [hello]

let grow(size: Size) -> Integer = size + hello

main do
  IO.printLine(grow(1))
end
)KEX");
            auto result = runCheck(*package);
            assertTrue(result.output.find("KEXET") != std::string::npos, result.output);
            assertTrue(result.output.find("`Web.Size`") != std::string::npos, result.output);
            assertTrue(result.exitCode != 0, "exit code");
        });

        it("reads a field two modules' private function is named like", [=]() {
            auto package = makePackage(
                R"KEX(module Web

record Drive do
  number : Integer
end

let sector(drive: Drive) -> Integer = drive.number
)KEX",
                R"KEX(using Screen
using Web

let shown(drive: Drive) -> Integer = show(sector(drive)) + drive.number

main do
  IO.printLine(shown(Drive { number: 1 }))
end
)KEX");
            writeFile(package->lib / "screen.kex", R"KEX(module Screen

let show(n: Integer) -> Integer = number(n)

private do
  let number(n: Integer) -> Integer = n + 1
end
)KEX");
            assertClean(package);
        });

        it("calls a type's public function beside another module's private one", [=]() {
            auto package = makePackage(
                R"KEX(module Web

record Cell do
  value : Integer
end
)KEX",
                R"KEX(using Web
using One
using Two

main do
  let cell = Cell { value: 1 }
  IO.printLine(cell.push(1, 2) + cell.first(3))
end
)KEX");
            writeFile(package->lib / "one.kex", R"KEX(module One

using Web

make Cell do
  let first(n: Integer) -> Integer = this.push(n)

  private do
    let push(n: Integer) -> Integer = @value + n
  end
end
)KEX");
            writeFile(package->lib / "two.kex", R"KEX(module Two

using Web

make Cell do
  let push(a: Integer, b: Integer) -> Integer = @value + a + b
end
)KEX");
            assertClean(package);
        });

        it("reads a trait's types in the trait's own module", [=]() {
            auto package = makePackage(
                R"KEX(module Web

type Operand = Reg(Integer) | Val(Integer)

trait Arg do
  operand :> Operand
end

make Integer, implement: Arg do
  let operand -> Operand = Val(this)
end

let code(a: Integer, b: [Operand]) -> Integer = a + b.count
let code(a: Integer, b: Integer) -> Integer = a + b
let add(x: Arg) -> Integer = code(1, [x.operand])
)KEX",
                R"KEX(using Web, only: [add]
using Ops

main do
  IO.printLine(add(3) + one.index)
end
)KEX");
            writeFile(package->lib / "ops.kex", R"KEX(module Ops

record Operand do
  index : Integer
end

let one -> Operand = Operand { index: 1 }
)KEX");
            assertClean(package);
        });

        it("keeps a module's declared function beside another's private one", [=]() {
            auto package = makePackage(
                R"KEX(module Web

condition : Integer -> (Integer -> Bool)
let condition(0) = { |f| f > 0 }
let condition(_) = { |f| f < 0 }
)KEX",
                R"KEX(using Web
using Table

let go(n: Integer) -> Bool do
  let met = condition(n)
  met(size)
end
)KEX");
            writeFile(package->lib / "table.kex", R"KEX(module Table

let size -> Integer = condition

private do
  let condition -> Integer = 4
end
)KEX");
            assertClean(package);
        });

        // The prelude's `StopCause` has a `Crashed` too, which takes a value.
        const std::string refusal = R"KEX(module Web

type Refusal = Invalid(String) | Crashed

let refuse(n: Integer) -> Integer or! Refusal = n > 0 then Ok(n) else Error(Crashed)
)KEX";
        it("matches a used module's constructor spelled like the prelude's", [=]() {
            assertClean(makePackage(refusal, R"KEX(using Web

main do
  match refuse(1) do
    Ok(_)               => IO.printLine("ok")
    Error(Invalid(why)) => IO.printLine(why)
    Error(Crashed)      => IO.printLine("crashed")
  end
end
)KEX"));
        });

        it("still counts the values of each such constructor", [=]() {
            auto package = makePackage(refusal, R"KEX(using Web

let told(cause: StopCause) -> String do
  match cause do
    Crashed(a, b) => "two"
    _             => "other"
  end
end

main do
  match refuse(1) do
    Error(Crashed(x)) => IO.printLine("one")
    _                 => IO.printLine("other")
  end
end
)KEX");
            const auto result = runCheck(*package);
            assertTrue(
                result.output.find(
                    "`Crashed` constructor takes 1 value(s), but the pattern "
                    "destructures 2") != std::string::npos,
                result.output);
            assertTrue(
                result.output.find(
                    "`Crashed` constructor takes 0 value(s), but the pattern "
                    "destructures 1") != std::string::npos,
                result.output);
        });
    });
    return runAll();
}
