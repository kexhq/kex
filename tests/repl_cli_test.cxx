// Runs the *actual* `kex` binary as a subprocess and feeds it stdin like a
// real terminal session would. tests/repl_test.cxx's ReplSession calls
// Evaluator::execute() directly and only ever renders with Value::toRepr(),
// so it never exercises main.cxx's REPL loop (prompt handling, multi-line
// continuation, :set/:unset, or colorValue()) — that gap is exactly how the
// colorValue() positional-ADT-record bug (Ok(x) printing as "Ok { 0: x }"
// instead of "Ok(x)") shipped unnoticed. This suite pipes input into the
// real binary and asserts on its real stdout.
#include "test.hxx"
#include "../src/common/prelude_loader.hxx"
#include "../src/common/version.hxx"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <vector>
#include <csignal>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

using namespace test;

namespace {

auto stripAnsi(const std::string& s) -> std::string {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
            // CSI sequence: ESC [ <params> <intermediate>* <final>. The final
            // byte is in 0x40–0x7E (@–~) — e.g. 'm' for color, 'H' for cursor
            // home, 'J' for screen clear. Stop at the first such byte rather
            // than scanning only for 'm', which would swallow everything to
            // EOF when a /clear's ED sequence preceded any later color code.
            size_t j = i + 2;
            while (j < s.size() && !((unsigned char)s[j] >= 0x40 && (unsigned char)s[j] <= 0x7e)) {
                j++;
            }
            i = (j < s.size()) ? j + 1 : j;
        } else {
            out += s[i];
            i++;
        }
    }
    return out;
}

auto runCommand(const std::string& command) -> std::string {
    std::string result;
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe) {
        std::array<char, 4096> buf;
        size_t n;
        while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0) {
            result.append(buf.data(), n);
        }
        pclose(pipe);
    }
    return stripAnsi(result);
}

auto runRepl(const std::string& input) -> std::string {
    char tmpPath[] = "/tmp/kex_repl_cli_test_XXXXXX";
    int fd = mkstemp(tmpPath);
    {
        std::ofstream f(tmpPath);
        f << input;
    }
    close(fd);

    std::string cmd = std::string(KEX_BINARY_PATH) + " -i --no-colors < " + tmpPath + " 2>&1";
    std::string result;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe) {
        std::array<char, 4096> buf;
        size_t n;
        while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0) {
            result.append(buf.data(), n);
        }
        pclose(pipe);
    }
    std::remove(tmpPath);
    return stripAnsi(result);
}

auto runBeamRepl(const std::string& input) -> std::string {
    char tmpPath[] = "/tmp/kex_beam_repl_cli_test_XXXXXX";
    int fd = mkstemp(tmpPath);
    {
        std::ofstream f(tmpPath);
        f << input;
    }
    close(fd);

    std::string cmd = std::string(KEX_BINARY_PATH) + " --no-colors < " + tmpPath + " 2>&1";
    std::string result;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe) {
        std::array<char, 4096> buf;
        size_t n;
        while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0) {
            result.append(buf.data(), n);
        }
        pclose(pipe);
    }
    std::remove(tmpPath);
    return stripAnsi(result);
}

auto runWalkerFile(const std::string& source, bool noCheck = false) -> std::string {
    char sourcePath[] = "/tmp/kex_walker_cli_test_XXXXXX.kex";
    int fd = mkstemps(sourcePath, 4);
    assertTrue(fd >= 0, "mkstemps should create a Kex source file");
    {
        std::ofstream f(sourcePath);
        f << source;
    }
    close(fd);

    std::string cmd = std::string(KEX_BINARY_PATH) + " --run-walker " +
                      (noCheck ? "--no-check " : "") + "--no-colors " + sourcePath + " 2>&1";
    std::string result;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe) {
        std::array<char, 4096> buf;
        size_t n;
        while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0) {
            result.append(buf.data(), n);
        }
        pclose(pipe);
    }
    std::remove(sourcePath);
    return stripAnsi(result);
}

// `it` bodies run AFTER their `describe` lambda returns, so anything they use
// has to outlive it — a `[&]` capture of a local here dangles, and silently
// wrote a truncated source file rather than crashing.
// File scope, not a `describe` local: `it` bodies run after their `describe`
// lambda returns, and a captured local dangles. That mistake made this very
// test pass vacuously — it asserted on the output of a program that was never
// written.
constexpr const char* kRecordSpreadProbe = "record One do\n"
                                           "  a : Int = 1\n"
                                           "end\n"
                                           "\n"
                                           "main do\n"
                                           "  [One {}].each do |x, y|\n"
                                           "    IO.printLine(\"spread: ${x} ${y}\")\n"
                                           "  end\n"
                                           "end\n";

constexpr const char* kCollapseBuilder = "module Boxes do\n"
                                         "  record Box do\n"
                                         "    total : Int = 0\n"
                                         "  end\n"
                                         "  compiled do\n"
                                         "    let of(n: Int) -> Box do\n"
                                         "      Box { total: n }\n"
                                         "    end\n"
                                         "    make Box do\n"
                                         "      let scaled(by: Int) -> Int do\n"
                                         "        @total * by\n"
                                         "      end\n"
                                         "    end\n"
                                         "  end\n"
                                         "end\n";

auto collapseReportFor(const std::string& source) -> std::string {
    char sourcePath[] = "/tmp/kex_collapse_cli_test_XXXXXX.kex";
    int fd = mkstemps(sourcePath, 4);
    assertTrue(fd >= 0, "mkstemps should create a Kex source file");
    {
        std::ofstream f(sourcePath);
        f << source;
    }
    close(fd);
    auto out = runCommand(
        std::string(KEX_BINARY_PATH) + " --collapse-report --no-colors " + sourcePath + " 2>&1");
    std::remove(sourcePath);
    return out;
}

// A transcript with the REPLs' prompts taken out, so the two REPLs' answers
// compare equal.
auto withoutPrompts(std::string text) -> std::string {
    for (const std::string prompt : {"kex(beam)> ", "kex> "}) {
        for (auto at = text.find(prompt); at != std::string::npos; at = text.find(prompt, at)) {
            text.erase(at, prompt.size());
        }
    }
    return text;
}

auto runBeamFile(const std::string& source, const std::string& argument, bool noCheck = false)
    -> std::string {
    char sourcePath[] = "/tmp/kex_beam_cli_test_XXXXXX.kex";
    int fd = mkstemps(sourcePath, 4);
    assertTrue(fd >= 0, "mkstemps should create a Kex source file");
    {
        std::ofstream f(sourcePath);
        f << source;
    }
    close(fd);

    std::string cmd = std::string(KEX_BINARY_PATH) + " --run " + (noCheck ? "--no-check " : "") +
                      sourcePath + " " + argument + " 2>&1";
    std::string result;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe) {
        std::array<char, 4096> buf;
        size_t n;
        while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0) {
            result.append(buf.data(), n);
        }
        pclose(pipe);
    }
    std::remove(sourcePath);
    return stripAnsi(result);
}

// The REPL on a terminal in `directory`, with `flag` when there is one: each
// of `steps` is keys typed, and what the terminal must show for them before the
// next. The text of the first that is not shown within half a minute, or ""
// when all are.
auto unansweredKeys(
    const std::string& directory,
    const char* flag,
    const std::vector<std::pair<std::string, std::string>>& steps) -> std::string {
    int master = -1;
    const pid_t pid = forkpty(&master, nullptr, nullptr, nullptr);
    if (pid == 0) {
        setenv("TERM", "xterm", 1);
        if (chdir(directory.c_str()) == 0) {
            execl(KEX_BINARY_PATH, "kex", "--no-colors", flag, static_cast<char*>(nullptr));
        }
        _exit(127);
    }
    std::string missing;
    for (const auto& [keys, expected] : steps) {
        (void)!write(master, keys.data(), keys.size());
        std::string output;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (stripAnsi(output).find(expected) == std::string::npos) {
            pollfd ready{master, POLLIN, 0};
            std::array<char, 4096> buf;
            ssize_t n = 0;
            if (poll(&ready, 1, 100) > 0) {
                n = read(master, buf.data(), buf.size());
                if (n > 0) {
                    output.append(buf.data(), static_cast<size_t>(n));
                    std::erase(output, '\a'); // readline rings before it completes
                }
            }
            if (n < 0 || std::chrono::steady_clock::now() > deadline) {
                missing = expected + " in: " + stripAnsi(output);
                break;
            }
        }
        if (!missing.empty()) {
            break;
        }
    }
    kill(pid, SIGKILL);
    close(master);
    waitpid(pid, nullptr, 0);
    return missing;
}

#ifdef __linux__
// The REPL on a terminal, each of `pastes` pasted at its prompt: a paste
// reaches it whole, as one input (bracketed paste), where a pipe gives it one
// line at a time. `args` are the REPL's flags (`-i` for the walker).
auto runReplPasted(const std::string& args, const std::vector<std::string>& pastes) -> std::string {
    int master = -1;
    const pid_t pid = forkpty(&master, nullptr, nullptr, nullptr);
    if (pid == 0) {
        setenv("TERM", "xterm", 1);
        const std::string command = std::string(KEX_BINARY_PATH) + " --no-colors " + args;
        execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    std::string output;
    // Reads until the `count`th prompt has been shown, or a minute passes.
    const auto awaitPrompt = [&](size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (std::chrono::steady_clock::now() < deadline) {
            size_t prompts = 0;
            for (auto at = output.find("> "); at != std::string::npos;
                 at = output.find("> ", at + 2)) {
                if (at >= 3 && (output.compare(at - 3, 3, "kex") == 0 ||
                                output.compare(at - 3, 3, "am)") == 0)) {
                    prompts++;
                }
            }
            if (prompts >= count) {
                return;
            }
            pollfd ready{master, POLLIN, 0};
            if (poll(&ready, 1, 100) > 0) {
                std::array<char, 4096> buf;
                const auto n = read(master, buf.data(), buf.size());
                if (n <= 0) {
                    return;
                }
                output.append(buf.data(), static_cast<size_t>(n));
            }
        }
    };
    const auto send = [&](const std::string& text) {
        (void)!write(master, text.data(), text.size());
    };
    for (size_t i = 0; i < pastes.size(); i++) {
        awaitPrompt(i + 1);
        std::string paste = pastes[i];
        std::replace(paste.begin(), paste.end(), '\n', '\r');
        send("\x1b[200~" + paste + "\x1b[201~\r");
    }
    awaitPrompt(pastes.size() + 1);
    send("\x04");
    awaitPrompt(pastes.size() + 2);
    close(master);
    waitpid(pid, nullptr, 0);
    return stripAnsi(output);
}
#endif

} // namespace

int main() {
    describe("metamorphic file and REPL execution", []() {
        it("preserves output when statements are entered separately", []() {
            const std::array<std::string, 2> bodies = {
                "var value = 7\nvalue += 1\nIO.printLine(value)\n",
                "let twice(value: Integer) = value * 2\n"
                "IO.printLine(twice(7))\n",
            };
            for (const auto& body : bodies) {
                const auto file = "main do\n" + body + "end\n";
                const auto walker = runWalkerFile(file);
                const auto beam = runBeamFile(file, "");
                assertEqual(beam, walker, "file backends disagree");
                assertTrue(
                    runRepl(body).find("\n" + walker) != std::string::npos,
                    "walker REPL differs from file: " + body);
                assertTrue(
                    runBeamRepl(body).find("\n" + beam) != std::string::npos,
                    "BEAM REPL differs from file: " + body);
            }
        });
    });

    describe("the algebra traits in a file and the REPL", []() {
        // kexhq/kex#1651.
        it("takes `;` around and between statements", []() {
            const std::string body = "3 ;\n"
                                     "4 ; ; ;\n"
                                     "; 5\n"
                                     "6 ; # six\n"
                                     "let a = 7 ; let b = a + 1 ; b + 1\n"
                                     "[10].map { |x| let y = x; y + 1 } ;\n";
            for (const auto& out : {runRepl(body), runBeamRepl(body)}) {
                for (const auto* answer : {"3", "4", "5", "6", "9", "[11]"}) {
                    assertTrue(
                        out.find(std::string("=> ") + answer + " : ") != std::string::npos,
                        std::string("no answer ") + answer + " in: " + out);
                }
                assertTrue(out.find("Error") == std::string::npos, "an error in: " + out);
            }
        });
        // Applicable's `mapWith`, Validation, traverse, Monad's `wrap` and `into`,
        // `is?`, and a trait parameter's typed default: the same answers
        // entered statement by statement as run as a file, on both backends.
        // `Kex.FunctionInfo` is built by the runtime (`X.module`), so no
        // input's module declares it; only the prelude does. Shown before
        // anything had loaded the prelude, its record was kept as undeclared
        // and printed as a raw tuple, `(:"Kex.FunctionInfo", "register", ...)`.
        it("shows a record the runtime builds as a record first", []() {
            const auto out = runBeamRepl("Supervisor.module.functions.first\n");
            assertTrue(
                out.find("Just(Kex.FunctionInfo { name: \"register\"") != std::string::npos, out);
            assertTrue(out.find("(:\"Kex.FunctionInfo\"") == std::string::npos, out);
        });

        it("answers as a file does", []() {
            const std::array<std::string, 6> bodies = {
                "IO.printLine([1, 2].mapWith([10, 20]) { |a, b| a + b }.inspected)\n",
                "IO.printLine(Validation.Valid(1).mapWith(Validation.Invalid([\"b\"])) { |a, b| a "
                "+ b "
                "}.inspected)\n",
                "IO.printLine(Algebra.traverse([\"1\", \"2\"]) { |s| s.to(Integer) }.inspected)\n",
                "IO.printLine(\"${3.is?(Discrete)} ${Optional.wrap(1).inspected}\")\n",
                "IO.printLine(\"hey\".find { |c| c == 'e' }.inspected)\n",
                "IO.printLine([1, 2].into { |x| [x, x * 10] }.inspected)\n",
            };
            for (const auto& body : bodies) {
                const auto file = "main do\n" + body + "end\n";
                const auto walker = runWalkerFile(file);
                const auto beam = runBeamFile(file, "");
                assertEqual(beam, walker, "file backends disagree: " + body);
                assertTrue(
                    runRepl(body).find("\n" + walker) != std::string::npos,
                    "walker REPL differs from file: " + body);
                assertTrue(
                    runBeamRepl(body).find("\n" + beam) != std::string::npos,
                    "BEAM REPL differs from file: " + body);
            }
        });
    });

    describe("CLI — qualified source-module discovery", []() {
        it("loads qualified-only dependencies transitively for BEAM", []() {
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_qualified_deps_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            const auto modules = src / "chain";
            fs::create_directories(modules);

            std::ofstream(modules / "leaf.kex") << "module Chain.Leaf\n"
                                                   "let value() -> Integer = 42\n";
            std::ofstream(modules / "middle.kex")
                << "module Chain.Middle\n"
                   "let value() -> Integer = Chain.Leaf.value()\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "main do\n"
                                    "  IO.printLine(Chain.Middle.value())\n"
                                    "end\n";

            const auto output = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            const auto directOut = root / "direct-out";
            fs::create_directories(directOut);
            const auto directOutput = runCommand(
                std::string(KEX_BINARY_PATH) + " --compile --no-colors " + "--source-root " +
                src.string() + " -o " + directOut.string() + " " +
                (modules / "middle.kex").string() + " 2>&1");
            const bool emittedLeaf = fs::exists(directOut / "Kex.Chain.Leaf.beam");
            fs::remove_all(root);
            assertEqual(output, std::string("42\n"));
            assertTrue(directOutput.find("Finished") != std::string::npos, directOutput);
            assertTrue(emittedLeaf, "explicit source root should discover sibling module");
        });

        it("discovers a module whose call is chained or interpolated", []() {
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_chained_deps_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            const auto modules = src / "app";
            fs::create_directories(modules);

            // Nothing `using`s App.Helper: the qualified calls below are the
            // only thing that can make it load. A lowercase segment used to
            // be taken for part of the module path (`App.Helper.hint`).
            std::ofstream(modules / "helper.kex") << "module App.Helper\n"
                                                     "let hint -> String = \"hi\"\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "main do\n"
                                    "  IO.printLine(\"say ${App.Helper.hint}\")\n"
                                    "  IO.printLine(App.Helper.hint.count)\n"
                                    "end\n";

            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            fs::remove_all(root);
            assertEqual(beam, std::string("say hi\n2\n"));
            assertEqual(walker, std::string("say hi\n2\n"));
        });

        it("inherits the defaults of a trait another module declares", []() {
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_module_trait_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            fs::create_directories(src / "shop");

            // Only top-level traits were registered, so a trait in a module
            // was unknown to the checker, and implementing it by its
            // qualified name inherited no defaults on either backend.
            std::ofstream(src / "shop" / "rules.kex") << "module Shop.Rules\n"
                                                         "trait Pricing do\n"
                                                         "  price :> Integer\n"
                                                         "  let doubled = this.price * 2\n"
                                                         "end\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "record Box do\n"
                                    "  size : Integer\n"
                                    "end\n"
                                    "make Box, implement: Shop.Rules.Pricing do\n"
                                    "  let price = @size\n"
                                    "end\n"
                                    "main do\n"
                                    "  IO.printLine(Box { size: 2 }.doubled)\n"
                                    "end\n";

            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            fs::remove_all(root);
            assertEqual(beam, std::string("4\n"));
            assertEqual(walker, std::string("4\n"));
        });

        it("lowers named imported-record parameter patterns", []() {
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_imported_record_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            const auto pair = src / "pair";
            fs::create_directories(pair);
            std::ofstream(pair / "types.kex") << "module Pair.Types\n"
                                                 "record Dependency do\n"
                                                 "  name : String\n"
                                                 "end\n";
            std::ofstream(pair / "use.kex")
                << "module Pair.Use\n"
                   "using Pair.Types, only: [Dependency]\n"
                   "let dependencyName(Dependency { name }) -> String = name\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "using Pair.Types, only: [Dependency]\n"
                                    "using Pair.Use, only: [dependencyName]\n"
                                    "main do\n"
                                    "  IO.printLine(dependencyName(Dependency { name: \"ok\" }))\n"
                                    "end\n";

            const auto output = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            fs::remove_all(root);
            assertEqual(output, std::string("ok\n"));
        });

        it("keeps same-named records in sibling modules distinct", []() {
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_record_identity_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            const auto records = src / "records";
            fs::create_directories(records);
            std::ofstream(records / "manifest.kex")
                << "module Records.Manifest\n"
                   "record Dependency do\n"
                   "  name : String\n"
                   "end\n"
                   "let create(name: String) -> Dependency = Dependency { name: name }\n"
                   "let label(dep: Dependency) -> String = dep.name\n";
            std::ofstream(records / "lockfile.kex")
                << "module Records.Lockfile\n"
                   "record Dependency do\n"
                   "  git : String\n"
                   "  commit : String\n"
                   "end\n"
                   "let create(git: String, commit: String) -> Dependency = "
                   "Dependency { git: git, commit: commit }\n"
                   "let label(dep: Dependency) -> String = "
                   "\"${dep.git}@${dep.commit}\"\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry)
                << "main do\n"
                   "  IO.printLine(Records.Manifest.label(Records.Manifest.create(\"manifest\")))\n"
                   "  IO.printLine(Records.Lockfile.label(Records.Lockfile.create(\"repo\", "
                   "\"abc\")))\n"
                   "end\n";

            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            fs::remove_all(root);
            const std::string expected = "manifest\nrepo@abc\n";
            assertEqual(walker, expected);
            assertEqual(beam, expected);
        });

        it("reaches a parameterless binding declared in `private do`", []() {
            // A module member is stored under `Module::name`. A public one
            // answered the bare name only because `using` had copied it into
            // the importer's scope, so a private binding was invisible to
            // every function in its own module — including its `make` blocks,
            // and regardless of declaration order.
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_private_binding_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            fs::create_directories(src);
            std::ofstream(src / "router.kex") << "module Router\n"
                                                 "record Conf do\n"
                                                 "  name : String\n"
                                                 "end\n"
                                                 "make Conf do\n"
                                                 "  let described = \"${@name}:${defaultPort}\"\n"
                                                 "end\n"
                                                 "private do\n"
                                                 "  let defaultPort = 3000\n"
                                                 "end\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "using Router\n"
                                    "main do\n"
                                    "  IO.printLine(Router.Conf { name: \"api\" }.described)\n"
                                    "end\n";

            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            fs::remove_all(root);
            assertEqual(walker, std::string("api:3000\n"));
            assertEqual(beam, std::string("api:3000\n"));
        });

        it("evaluates a record's field defaults in its declaring module", []() {
            // The default is written against the names the DECLARING module
            // has in scope. Evaluating it where the record is constructed
            // meant a library had to fully qualify every default, and got a
            // runtime `Undefined function` if it did not.
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_field_default_scope_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            fs::create_directories(src);
            std::ofstream(src / "lib.kex") << "module Lib\n"
                                              "using Net.HTTP, only: [Headers]\n"
                                              "module Response do\n"
                                              "  record JSON do\n"
                                              "    status : Integer = 200\n"
                                              "    body : String\n"
                                              "    headers : Headers = Headers.empty\n"
                                              "  end\n"
                                              "end\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "using Lib\n"
                                    "main do\n"
                                    "  let r = Lib.Response.JSON { body: \"{}\" }\n"
                                    "  IO.printLine(\"${r.status} ${r.headers.entries.count}\")\n"
                                    "end\n";

            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            fs::remove_all(root);
            assertEqual(walker, std::string("200 0\n"));
            assertEqual(beam, std::string("200 0\n"));
        });

        it("captures a module's own helper, not an application's", []() {
            // `~rendered` inside a library resolved to the bare global name,
            // so an application that merely happened to define `rendered`
            // took over the library's `private do` escaping helper. Nothing
            // warned; the only symptom was that escaping stopped happening.
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_private_capture_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            fs::create_directories(src);
            std::ofstream(src / "lib.kex")
                << "module Lib\n"
                   "render : [String] -> String\n"
                   "let render(values) = values.map(~rendered).join(\",\")\n"
                   "private do\n"
                   "  rendered : String -> String\n"
                   "  let rendered(value) = \"[escaped ${value}]\"\n"
                   "end\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "using Lib\n"
                                    "let rendered(value: String) -> String = value\n"
                                    "main do\n"
                                    "  IO.printLine(Lib.render([\"<script>\"]))\n"
                                    "end\n";

            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            fs::remove_all(root);
            assertEqual(walker, std::string("[escaped <script>]\n"));
            assertEqual(beam, std::string("[escaped <script>]\n"));
        });

        it("passes named arguments to an imported make-function", []() {
            // Lowering places named arguments by the target's parameter
            // names, and a make-function reached from another compilation unit
            // arrived with none: `IR lower: named args to imported function
            // with unknown params: launchOn`. Annotated or not, both forms.
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_named_make_function_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto src = root / "src";
            fs::create_directories(src);
            std::ofstream(src / "lib.kex")
                << "module Lib\n"
                   "record Router do\n"
                   "  name : String\n"
                   "end\n"
                   "make Router do\n"
                   "  start :> Integer -> String\n"
                   "  let start(port) = \"${@name} on ${port}\"\n"
                   "  let launchOn(port, host) = \"${@name} ${host}:${port}\"\n"
                   "end\n";
            const auto entry = src / "main.kex";
            std::ofstream(entry) << "using Lib\n"
                                    "main do\n"
                                    "  let r = Lib.Router { name: \"api\" }\n"
                                    "  IO.printLine(r.start(port: 4000))\n"
                                    "  IO.printLine(r.launchOn(host: \"0.0.0.0\", port: 4000))\n"
                                    "  IO.printLine(r.launchOn(4000, host: \"local\"))\n"
                                    "end\n";

            const auto walker = runCommand(
                std::string(KEX_BINARY_PATH) + " --run-walker --no-colors " + entry.string() +
                " 2>&1");
            const auto beam = runCommand(
                std::string(KEX_BINARY_PATH) + " --run --no-colors " + entry.string() + " 2>&1");
            fs::remove_all(root);
            const std::string expected = "api on 4000\napi 0.0.0.0:4000\napi local:4000\n";
            assertEqual(walker, expected);
            assertEqual(beam, expected);
        });
    });

    describe("CLI — installed stdlib discovery", []() {
        it("loads interpreter and BEAM stdlib from executable-relative share directories", []() {
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_installed_cli_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto binDir = root / "bin";
            const auto stdlibDir = root / "share/kex/stdlib";
            const auto runtimeDir = root / "share/kex/runtime";
            fs::create_directories(binDir);
            fs::create_directories(stdlibDir);
            fs::create_directories(runtimeDir);
            fs::copy_file(KEX_BINARY_PATH, binDir / "kex");
            for (const auto& source : fs::recursive_directory_iterator("src/stdlib")) {
                if (source.is_regular_file() && source.path().extension() == ".kex") {
                    const auto relative = fs::relative(source.path(), "src/stdlib");
                    fs::create_directories((stdlibDir / relative).parent_path());
                    fs::copy_file(source.path(), stdlibDir / relative);
                }
            }
            const auto buildRuntime = fs::path(KEX_BINARY_PATH).parent_path() / "runtime/beam";
            for (const auto& artifact : fs::directory_iterator(buildRuntime)) {
                if (artifact.path().extension() == ".beam") {
                    fs::copy_file(artifact.path(), runtimeDir / artifact.path().filename());
                }
            }

            const auto program = root / "installed.kex";
            std::ofstream(program) << "main do\n"
                                      "  IO.printLine(Stream.from(1) { |n| n + 1 }.take(2))\n"
                                      "end\n";

            const auto interpreterOutput = runCommand(
                "env -u KEX_STDLIB_DIR " + (binDir / "kex").string() + " --no-check --no-colors " +
                program.string() + " 2>&1");
            const auto beamOutput = runCommand(
                "env -u KEX_STDLIB_DIR -u KEX_RUNTIME_DIR " + (binDir / "kex").string() +
                " --run --no-check --no-colors " + program.string() + " 2>&1");
            fs::remove_all(root);
            assertEqual(interpreterOutput, std::string("[1, 2]\n"));
            assertEqual(beamOutput, std::string("[1, 2]\n"));
        });

        it("says a stale prebuilt stdlib is stale when a REPL starts", []() {
            // The REPLs load the prebuilt standard library outside the file
            // path's handler: one older than its sources crashed them with
            // "This is a bug in the Kex compiler" instead of saying to rebuild.
            namespace fs = std::filesystem;
            char rootTemplate[] = "/tmp/kex_stale_repl_test_XXXXXX";
            const auto root = fs::path(mkdtemp(rootTemplate));
            const auto binDir = root / "bin";
            const auto stdlibDir = root / "share/kex/stdlib";
            const auto runtimeDir = root / "share/kex/runtime";
            fs::create_directories(binDir);
            fs::create_directories(runtimeDir);
            fs::copy_file(KEX_BINARY_PATH, binDir / "kex");
            fs::copy("src/stdlib", stdlibDir, fs::copy_options::recursive);
            const auto buildRuntime = fs::path(KEX_BINARY_PATH).parent_path() / "runtime/beam";
            for (const auto& artifact : fs::directory_iterator(buildRuntime)) {
                if (artifact.path().extension() == ".beam") {
                    fs::copy_file(artifact.path(), runtimeDir / artifact.path().filename());
                }
            }
            // A prelude source edited after the runtime was built from it.
            std::ofstream(stdlibDir / "list.kex", std::ios::app) << "\n# edited\n";

            const auto kex = "env -u KEX_STDLIB_DIR -u KEX_RUNTIME_DIR " +
                             (binDir / "kex").string() + " --no-colors";
            const auto beamRepl = runCommand("echo '1 + 1' | " + kex + " 2>&1");
            const auto walkerRepl = runCommand("echo '1 + 1' | " + kex + " -i 2>&1");
            fs::remove_all(root);
            for (const auto& out : {beamRepl, walkerRepl}) {
                assertTrue(
                    out.find("the prebuilt standard library does not match its sources") !=
                        std::string::npos,
                    out);
                assertTrue(out.find("This is a bug") == std::string::npos, out);
            }
        });
    });

    describe("CLI — function on the wrong receiver", []() {
        it("names the function and the receiver when it cannot be checked", []() {
            // The checker rejects this outright (spec/error_function_on_wrong_
            // receiver.kex). With `--no-check` it reaches the runtime, where
            // BEAM used to fall off the end of the generated dispatcher and
            // raise a bare `if_clause` — no function, no receiver, no location.
            const std::string source = "main do\n"
                                       "  let due = Date.of(2026, 2, 22)\n"
                                       "  IO.printLine(due.iso)\n"
                                       "end\n";
            const std::string walker = runWalkerFile(source, /*noCheck=*/true);
            const std::string beam = runBeamFile(source, "", /*noCheck=*/true);
            for (const auto& out : {walker, beam}) {
                assertTrue(
                    out.find("undefined function: iso for Result<Date.Date, ?>") !=
                        std::string::npos,
                    out);
                assertTrue(out.find("if_clause") == std::string::npos, out);
            }
        });
    });

    describe("CLI — mutable captured if/elif", []() {
        it("threads the selected elif branch through a closure on BEAM", []() {
            const std::string source = "main do\n"
                                       "  var selected = \"none\"\n"
                                       "  [\"branch\"].each do |line|\n"
                                       "    if line == \"tag\"\n"
                                       "      selected = \"tag\"\n"
                                       "    elif line == \"branch\"\n"
                                       "      selected = \"branch\"\n"
                                       "    else\n"
                                       "      selected = \"other\"\n"
                                       "    end\n"
                                       "  end\n"
                                       "  IO.printLine(selected)\n"
                                       "end\n";
            assertEqual(runWalkerFile(source), std::string("branch\n"));
            assertEqual(runBeamFile(source, ""), std::string("branch\n"));
        });
    });

    describe("CLI — undefined name errors", []() {
        it("names the namespace a missing function was looked for in", []() {
            // The bare `Undefined function: thing` did not say WHERE the
            // name was looked for. BEAM already qualified it; the walker now
            // agrees. (`Maths.sqrt` would be the nicer example, but the
            // walker still resolves an unknown namespace to a global of the
            // same name — see the note in the PR.)
            const std::string source = "main do\n"
                                       "  IO.printLine(Missing.thing(1))\n"
                                       "end\n";
            const std::string walker = runWalkerFile(source, /*noCheck=*/true);
            const std::string beam = runBeamFile(source, "", /*noCheck=*/true);
            for (const auto& out : {walker, beam}) {
                assertTrue(out.find("undefined function: Missing.thing") != std::string::npos, out);
            }
        });
    });

    describe("REPL CLI — Basic Output", []() {
        it("prints value and type for an expression", []() {
            auto out = runRepl("1 + 2\n");
            assertTrue(out.find("=> 3 : Int") != std::string::npos, out);
        });

        it("prints persisted let bindings", []() {
            auto out = runRepl("let x = 5\nx + 3\n");
            assertTrue(out.find("=> 8 : Int") != std::string::npos, out);
        });

        // An input is checked as the statements that run, so the walker reads
        // the checker's decisions for them as it does for a file: a
        // `Process.Shared` is an erased String at run time, and without them
        // `site.put` went to String ("Undefined function: put for String").
        // A definition is checked as it is defined; its body runs on those
        // decisions when a later input calls it.
        it("runs a definition's body on the checker's decisions", []() {
            auto out = runRepl(
                "foul stash(text: String) -> String do\n"
                "  let site : Process.Shared<String> = Process.Shared.named(\"repl.def\")\n"
                "  site.put(text)\n"
                "  site.get.or(\"\")\n"
                "end\n"
                "stash(\"kept\")\n");
            assertTrue(out.find("=> \"kept\" : String") != std::string::npos, out);
            assertTrue(out.find("undefined function") == std::string::npos, out);
        });

        it("runs an input on the checker's decisions", []() {
            auto out = runRepl(
                "let site : Process.Shared<String> = Process.Shared.named(\"repl.site\")\n"
                "site.put(\"hi\")\n"
                "site.get\n");
            assertTrue(out.find("=> Just(\"hi\") : String?") != std::string::npos, out);
            assertTrue(out.find("undefined function") == std::string::npos, out);
        });

        // `->` declares a function, as in a file: named bare it is called, and
        // a binding of the bare name holds the result, not the function.
        it("calls a function with no parameters named bare", []() {
            const std::string input = "let nice -> String = \"nice\"\n"
                                      "nice\n"
                                      "let x = nice\n"
                                      "x\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("<function>") == std::string::npos, out);
                assertTrue(out.find("=> \"nice\" : String") != std::string::npos, out);
            }
        });

        it("persists var bindings, reassignment, and ! mutation", []() {
            const std::string input = "var s = \"hello\"\n"
                                      "s.replace!(\"lo\", \"a\")\n"
                                      "s\n"
                                      "var n = 1\n"
                                      "n = n + 5\n"
                                      "n\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("undefined identifier: s") == std::string::npos, out);
                assertTrue(out.find("unimplemented expr node") == std::string::npos, out);
                assertTrue(out.find("=> \"hela\" : String") != std::string::npos, out);
                assertTrue(out.find("=> 6 : Int") != std::string::npos, out);
            }
        });

        it("calls an opt-in stdlib module's functions on a value bound earlier", []() {
            // The BEAM REPL merged a standard library module's source into
            // the session, which gave `Stream` a second type no value of the
            // prelude's matched: `naturals.take(3)` failed with "undefined
            // function: take for Stream".
            const std::string input = "let naturals = Stream.from(0) { |n| n + 1 }\n"
                                      "naturals.take(3)\n"
                                      "using Data.Set\n"
                                      "Set.from([1, 2, 2]).count\n"
                                      "using Regex\n"
                                      "\"ab\".matches?(re`a`)\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("rror") == std::string::npos, out);
                assertTrue(out.find("=> [0, 1, 2]") != std::string::npos, out);
                assertTrue(out.find("=> 2 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> true : Bool") != std::string::npos, out);
            }
        });

        it("prints nothing for a comment-only or blank line", []() {
            // A lone comment was wrapped as an expression: on BEAM it ate the
            // wrapper's closing line ("unexpected token: end"), and the
            // walker printed `=> None : Optional`.
            const std::string input = "# hello\n"
                                      "   # indented\n"
                                      "\n"
                                      "  \n"
                                      "1 + 2 # trailing\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("unexpected token") == std::string::npos, out);
                assertTrue(out.find("=> None") == std::string::npos, out);
                assertTrue(out.find("rror") == std::string::npos, out);
                assertTrue(out.find("=> 3 : Integer") != std::string::npos, out);
                // Each of the five lines answers at most once: one result.
                assertTrue(out.find("=>") == out.rfind("=>"), out);
            }
        });

        it("supports compound assignment to a persisted var", []() {
            // kexhq/kex#604: the BEAM REPL spotted `n = ...` textually and
            // ran it as a statement, but `n += 1` fell through to the
            // expression path — `IO.inspect(n += 1)` — where AssignExpr
            // does not lower ("unimplemented expr node AssignExpr").
            const std::string input = "var n = 5\n"
                                      "n * 2\n"
                                      "n += 1\n"
                                      "n *= 2\n"
                                      "n\n"
                                      "n == 12\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("unimplemented expr node") == std::string::npos, out);
                assertTrue(out.find("=> 10 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 6 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 12 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> true : Bool") != std::string::npos, out);
            }
        });

        it("rejects a partial pattern rebind with what to do instead", []() {
            // PR #607 review: `var (i, j)` then `var j = 5` used to fail
            // with a redeclare that retrying never cleared — the earlier
            // line is atomic, so replaying it redeclares `j` while dropping
            // it loses `i`. Full-pattern re-entry works and siblings keep
            // working, for `var` and `let` patterns alike.
            const std::vector<std::string> inputs = {
                "var (i, j) = (1, 2)\n"
                "var j = 5\n"
                "i\n"
                "var (i, j) = (3, 4)\n"
                "i\n"
                "j\n",
                "let (a, b) = (1, 2)\n"
                "var b = 7\n"
                "a\n",
            };
            for (const auto& input : inputs) {
                for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                    assertTrue(out.find("cannot rebind '") != std::string::npos, out);
                    assertTrue(out.find("re-enter the whole pattern") != std::string::npos, out);
                }
            }
            for (const auto& out : {runRepl(inputs[0]), runBeamRepl(inputs[0])}) {
                assertTrue(out.find("=> 1 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 3 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 4 : Integer") != std::string::npos, out);
            }
            for (const auto& out : {runRepl(inputs[1]), runBeamRepl(inputs[1])}) {
                assertTrue(out.find("=> 1 : Integer") != std::string::npos, out);
            }
        });

        it("shows the bound value's type for var, not Void", []() {
            // kexhq/kex#604: `var n = 1` echoed `1 : Void` while `let x = 5`
            // echoes `5 : Integer` — the REPL showed the declaration's own
            // unit type instead of unwrapping to the bound value like `let`.
            for (const auto& out : {runRepl("var n = 1\n"), runBeamRepl("var n = 1\n")}) {
                assertTrue(out.find("=> 1 : Integer") != std::string::npos, out);
            }
        });

        it("binds an ALL-CAPS constant to its value, not its function", []() {
            // `let UPPER = expr` is a zero-arg constant definition. Classified
            // with the destructuring patterns (`let Just(x) = ...`), the name
            // stayed bound to the constant's own function: `UP` echoed
            // `<function:<lambda>>` on the interpreter and failed to parse at
            // all on BEAM, so a constant was unusable in either REPL.
            const std::string input = "let UP = 42\n"
                                      "UP\n"
                                      "UP + 1\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("function:") == std::string::npos, out);
                assertTrue(out.find("expected ')'") == std::string::npos, out);
                assertTrue(out.find("=> 42 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 43 : Int") != std::string::npos, out);
            }
        });

        it("still destructures an uppercase constructor pattern", []() {
            auto out = runRepl("let Just(x) = Just(9)\nx\n");
            assertTrue(out.find("=> 9 : Int") != std::string::npos, out);
        });

        it("accepts indentation before persisted let bindings", []() {
            const std::string input =
                "  let source = \"{ /* profile */ \\\"name\\\": \\\"Kex\\\" }\"\n"
                "source\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("unimplemented expr node") == std::string::npos, out);
                assertTrue(out.find("\\\"name\\\"") != std::string::npos, out);
            }
        });

        it("prints the source-level capability type of an open file", []() {
            auto out = runRepl(
                "using FS\n"
                "Mock.FS.File(\"typed.txt\", \"\")\n"
                "let f = FS.File.open(\"typed.txt\", FS.Write)\n"
                "f.try\n"
                "let f = FS.File.open(\"typed.txt\", FS.Write).try\n"
                "f\n");
            assertTrue(out.find("FileHandle<CannotRead, CanWrite>") != std::string::npos, out);
            assertTrue(out.find(": FileHandle\n") == std::string::npos, out);
        });

        it("does not execute readable functions on a write-only handle", []() {
            auto out = runRepl(
                "using FS\n"
                "Mock.FS.File(\"typed.txt\", \"contents\")\n"
                "let writer = FS.File.open(\"typed.txt\", FS.Write).try\n"
                "writer.get\n"
                "writer.readChar\n"
                "writer.read\n");
            assertTrue(out.find("FileHandle<CannotRead, CanWrite>") != std::string::npos, out);
            assertTrue(out.find("=> None : Optional") == std::string::npos, out);
            assertTrue(out.find("=> \"\" : String") == std::string::npos, out);
            assertTrue(out.find("[KEXET-") != std::string::npos, out);
        });

        it("renders filesystem read Results and EOF Optionals", []() {
            auto out = runRepl(
                "Mock.FS.File(\"optional.txt\", \"contents\")\n"
                "FS.File.read(\"optional.txt\")\n"
                "let reader = FS.File.open(\"optional.txt\", FS.Read).try\n"
                "reader.readLine\n"
                "reader.readLine\n");
            // `String?` is the source-level spelling the checker renders;
            // the value-derived fallback said `Optional<String>`.
            assertTrue(
                out.find("Ok(\"contents\") : Result<String, FS.FileError>") != std::string::npos,
                out);
            assertTrue(
                out.find("Ok(Just(\"contents\")) : Result<String?, ReadError>") !=
                    std::string::npos,
                out);
            assertTrue(out.find("Ok(None) : Result<String?, ReadError>") != std::string::npos, out);
        });

        it("acknowledges native definitions", []() {
            auto out = runRepl(
                "let double(n) = n * 2\n"
                "type Traffic = Red | Go(Integer)\n");
            assertTrue(out.find("=> defined double") != std::string::npos, out);
            assertTrue(out.find("=> defined Traffic") != std::string::npos, out);
        });

        it("continues multiline raw backtick literals", []() {
            auto out = runRepl(
                "`\n"
                "    hello\n"
                "    `\n");
            assertTrue(out.find("=> \"hello\\n\" : String") != std::string::npos, out);
        });

        it("continues interpolating backticks with an open hole", []() {
            auto out = runRepl(
                "$`answer: ${\n"
                "  40 + 2\n"
                "}`\n");
            assertTrue(out.find("=> \"answer: 42\" : String") != std::string::npos, out);
        });

        it("continues expressions with open delimiters", []() {
            auto out = runRepl(
                "(\n"
                "  1 + 2\n"
                ")\n");
            assertTrue(out.find("=> 3 : Int") != std::string::npos, out);
        });
    });

    // Code pasted into the REPL reads as it does from a file (kexhq/kex#718):
    // a chain whose links start their lines, an `if` (which takes no `do`)
    // spread over lines, and a whole `main do ... end`.
    describe("REPL CLI — pasted multi-line code", []() {
        const std::string pasted = "[\"1\", \"x\", \"3\"]\n"
                                   "  .map { |s| Integer.parse(s).to(Optional) }\n"
                                   "  .filter(~set?)\n"
                                   "  .map { |o| o.or(0) }\n"
                                   "let n = 5\n"
                                   "if n > 3\n"
                                   "  IO.printLine(\"big\")\n"
                                   "else\n"
                                   "  IO.printLine(\"small\")\n"
                                   "end\n"
                                   "let size(x: Integer) -> String do\n"
                                   "  if x > 1  # not done yet\n"
                                   "    return \"many: do\"\n"
                                   "  end\n"
                                   "  \"one\"\n"
                                   "end\n"
                                   "size(3)\n"
                                   "main do\n"
                                   "  IO.printLine(\"in main\")\n"
                                   "end\n";
        it("runs it as the file would, in both REPLs", [pasted]() {
            for (const auto& out : {runRepl(pasted), runBeamRepl(pasted)}) {
                assertTrue(out.find("=> [1, 3] : [Integer]") != std::string::npos, out);
                assertTrue(out.find("\nbig\n") != std::string::npos, out);
                assertTrue(out.find("\nsmall\n") == std::string::npos, out);
                assertTrue(out.find("\"many: do\"") != std::string::npos, out);
                assertTrue(out.find("\nin main\n") != std::string::npos, out);
                assertTrue(out.find("Error") == std::string::npos, out);
            }
        });
    });

#ifdef __linux__
    // A paste into a terminal arrives as one input. Run whole, a paste of two
    // `let`s bound only the first at run time while the checker saw both:
    // the next line failed on `velocity` as undefined, and `let velocity`
    // again as a redeclaration.
    describe("REPL CLI — a paste runs statement by statement", []() {
        const std::vector<std::string> pastes = {
            "record Vector2D do\n  x : Float\n  y : Float\nend\n\n"
            "make Vector2D do\n  let +(other: This) -> This do\n"
            "    return Vector2D { x: @x + other.x, y: @y + other.y }\n  end\nend",
            "  let position = Vector2D { x: 3.0, y: 4.0 }\n"
            "  # where it heads\n"
            "  let velocity = Vector2D { x: 1.0, y: -0.5 }",
            "position + velocity",
        };
        it("binds every statement of the paste, in both REPLs", [pastes]() {
            for (const auto& out : {runReplPasted("-i", pastes), runReplPasted("", pastes)}) {
                assertTrue(out.find("=> defined Vector2D") != std::string::npos, out);
                assertTrue(
                    out.find("=> Vector2D { x: 3.0, y: 4.0 } : Vector2D") != std::string::npos,
                    out);
                assertTrue(
                    out.find("=> Vector2D { x: 1.0, y: -0.5 } : Vector2D") != std::string::npos,
                    out);
                assertTrue(
                    out.find("=> Vector2D { x: 4.0, y: 3.5 } : Vector2D") != std::string::npos,
                    out);
                assertTrue(out.find("Error") == std::string::npos, out);
            }
        });
    });
#endif

    // A runtime error names a position in what was typed. The BEAM REPL named
    // one in the program it builds for an input (the session's definitions,
    // `main`, the replayed bindings), so the first line typed after a long
    // definition read as line 25; the walker REPL was one line off, and named
    // a definition's lines as `<stdin>`.
    describe("REPL CLI — runtime error positions", []() {
        const std::string input = "let pick(xs: [Integer]) -> Integer do\n"
                                  "  let n = 1\n"
                                  "  xs.first.or(0) / 0\n"
                                  "end\n"
                                  "pick([])\n"
                                  "let one = 1\n"
                                  "if one > 0\n"
                                  "  IO.printLine(\"before\")\n"
                                  "  one / 0\n"
                                  "end\n";
        it("counts lines from the input, or the definition, as typed", [input]() {
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(
                    out.find("error: <repl:pick>:3:20: runtime error: division by zero") !=
                        std::string::npos,
                    out);
                assertTrue(
                    out.find("error: <repl>:3:9: runtime error: division by zero") !=
                        std::string::npos,
                    out);
                assertTrue(out.find("<stdin>") == std::string::npos, out);
                assertTrue(out.find("<repl session>") == std::string::npos, out);
            }
        });
        it("prints what the input printed before its error", [input]() {
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                const auto printed = out.find("before\n");
                const auto error = out.find("error: <repl>:3:");
                assertTrue(printed != std::string::npos && printed < error, out);
                assertTrue(out.find("error: before") == std::string::npos, out);
            }
        });
    });

    describe("REPL CLI — /clear", []() {
        it("lists /clear in /help", []() {
            auto out = runRepl("/help\n");
            assertTrue(out.find("/clear") != std::string::npos, out);
            assertTrue(out.find("Clear the terminal screen") != std::string::npos, out);
        });

        it("clears the screen and keeps evaluating", []() {
            // Over a pipe the terminal never actually clears — the screen-wipe
            // escape is just bytes (which stripAnsi removes) — so the testable
            // contract is that /clear is recognized as a command (no error) and
            // the loop keeps evaluating subsequent input.
            auto out = runRepl("1 + 2\n/clear\n3 + 4\n");
            assertTrue(out.find("error:") == std::string::npos, out);
            assertTrue(out.find("=> 7 : Int") != std::string::npos, out);
        });

        it("clears the screen in the BEAM REPL too", []() {
            auto out = runBeamRepl("/clear\n3 + 4\n");
            assertTrue(out.find("error:") == std::string::npos, out);
            assertTrue(out.find("=> 7 : Int") != std::string::npos, out);
        });
    });

    describe("REPL CLI — Immutability", []() {
        it("rejects plain assignment to a let binding with a runtime error", []() {
            auto out = runRepl("let kx = \"a\"\nkx = \"b\"\nkx\n");
            assertTrue(
                out.find("cannot assign to immutable binding: kx") != std::string::npos, out);
            assertTrue(out.find("=> \"a\" : String") != std::string::npos, out);
        });
    });

    describe("REPL CLI — loaded definitions", []() {
        // A loaded file is checked as the definitions that run, so a call into
        // it reads the checker's decisions: `site.put` on a `Process.Shared`
        // (an erased String at run time) went to String.
        it("runs a loaded definition on the checker's decisions", []() {
            char sourcePath[] = "/tmp/kex_repl_load_test_XXXXXX.kex";
            int fd = mkstemps(sourcePath, 4);
            assertTrue(fd >= 0, "mkstemps should create a Kex source file");
            {
                std::ofstream f(sourcePath);
                f << "foul stash(text: String) -> String do\n"
                     "  let site : Process.Shared<String> = "
                     "Process.Shared.named(\"repl.load\")\n"
                     "  site.put(text)\n"
                     "  site.get.or(\"\")\n"
                     "end\n";
            }
            close(fd);
            auto out = runRepl(std::string("/load ") + sourcePath + "\nstash(\"loaded\")\n");
            std::remove(sourcePath);
            assertTrue(out.find("=> \"loaded\" : String") != std::string::npos, out);
            assertTrue(out.find("undefined function") == std::string::npos, out);
        });

        it("keeps a loaded module's AST alive for later bindings", []() {
            char sourcePath[] = "/tmp/kex_repl_load_test_XXXXXX.kex";
            int fd = mkstemps(sourcePath, 4);
            assertTrue(fd >= 0, "mkstemps should create a Kex source file");
            {
                std::ofstream f(sourcePath);
                f << "module Loaded do\n"
                     "  let values() = [5, 6, 7]\n"
                     "end\n";
            }
            close(fd);

            auto out =
                runRepl(std::string("/load ") + sourcePath + "\nlet t = Loaded.values()\nt\n");
            std::remove(sourcePath);
            assertTrue(out.find("loaded ") != std::string::npos, out);
            // `[Integer]`, not the runtime-inspected `[Int]`: the checker now
            // knows a loaded module function's signature (see
            // publishQualifiedSignatures), so the REPL reports the static type
            // here exactly as it does for every other known binding.
            assertTrue(out.find("=> [5, 6, 7] : [Integer]") != std::string::npos, out);
        });
    });

    describe("REPL CLI — ADT Display", []() {
        it("renders positional records as Name(args), not a field dump", []() {
            auto out = runRepl("Ok(\"hi\")\n");
            // : Result<String, ?> — the parent generic type with its
            // resolved type param, not the bare constructor tag "Ok" (see
            // Value::ok/just/error in value.cxx and VariantValue's
            // typeParams/argParamIndex).
            assertTrue(out.find("=> Ok(\"hi\") : Result<String, ?>") != std::string::npos, out);
            assertTrue(out.find("{ 0:") == std::string::npos, out);
        });

        it("renders Error(...) the same way", []() {
            auto out = runRepl("Error(\"bad\")\n");
            assertTrue(out.find("=> Error(\"bad\") : Result<?, String>") != std::string::npos, out);
        });

        it("renders Just(...) the same way", []() {
            auto out = runRepl("Just(42)\n");
            assertTrue(out.find("=> Just(42) : Integer?") != std::string::npos, out);
        });
    });

    describe("REPL CLI — Char Display", []() {
        it("renders a Char literal with quotes, not a bare '?'", []() {
            auto out = runRepl("'a'\n");
            assertTrue(out.find("=> 'a' : Char") != std::string::npos, out);
        });
    });

    describe("BEAM CLI — Script Arguments", []() {
        it("passes main(args) path values as Kex strings", []() {
            char inputPath[] = "/tmp/kex_beam_arg_test_XXXXXX";
            int fd = mkstemp(inputPath);
            assertTrue(fd >= 0, "mkstemp should create an input file");
            close(fd);

            auto out = runBeamFile(
                "using FS\n"
                "main(args) do\n"
                "  IO.printLine(FS.File.exists?(args.first.or(\"\")))\n"
                "end\n",
                inputPath);
            std::remove(inputPath);
            assertTrue(out.find("true") != std::string::npos, out);
        });

        // Everything after the program's file is the program's (kexhq/kex#654):
        // kex's option parsing went on past the file, so `-n` was taken as
        // `--no-check`, `-v` printed kex's version, and an option kex does not
        // know (`--limit`) aborted the run before the program started.
        it("hands options after the file to the program", []() {
            const std::string program = "main(args) do\n  IO.printLine(args)\nend\n";
            auto out = runBeamFile(program, "x -n 3 -v --limit 3 -- -q");
            assertTrue(
                out.find(R"(["x", "-n", "3", "-v", "--limit", "3", "--", "-q"])") !=
                    std::string::npos,
                "the program did not receive its options: " + out);
            // One `--` directly after the file only separates, as before:
            // Tey runs every program as `kex app.kex -- args`.
            auto separated = runBeamFile(program, "-- -v --force");
            assertTrue(
                separated.find(R"(["-v", "--force"])") != std::string::npos,
                "a `--` after the file was not taken as the separator: " + separated);
            char sourcePath[] = "/tmp/kex_walker_arg_test_XXXXXX.kex";
            int fd = mkstemps(sourcePath, 4);
            assertTrue(fd >= 0, "mkstemps should create a Kex source file");
            {
                std::ofstream f(sourcePath);
                f << program;
            }
            close(fd);
            auto walked = runCommand(
                std::string(KEX_BINARY_PATH) + " -R --no-colors " + sourcePath +
                " x -n 3 --limit 3 2>&1");
            std::remove(sourcePath);
            assertTrue(
                walked.find(R"(["x", "-n", "3", "--limit", "3"])") != std::string::npos,
                "the walker's program did not receive its options: " + walked);
        });
    });

    describe("BEAM REPL — serving", []() {
        const std::string entries = "record Entries do\n"
                                    "  values : {String: String} = {}\n"
                                    "end\n"
                                    "serving Entries do\n"
                                    "  slot put(key: String, value: String) -> Integer do\n"
                                    "    new.values = @values.put(key, value)\n"
                                    "    new.values.count\n"
                                    "  end\n"
                                    "  slot get(key: String) -> String? = @values.get(key)\n"
                                    "  slot keys -> [String] = @values.keys.sort\n"
                                    "end\n"
                                    "let pa = Process.spawn(Entries {})\n";

        it("accepts a serving block entered after its record", [entries]() {
            auto out = runBeamRepl(entries);
            assertTrue(out.find("defined serving Entries") != std::string::npos, out);
            assertTrue(out.find(": Server<Entries>") != std::string::npos, out);
        });

        // The replayed binding used to come back untyped, so `pa.get` was
        // dispatched by name and lost to every other `get`.
        it("calls a slot that shares a name with other functions", [entries]() {
            auto out = runBeamRepl(
                entries + "pa.put(\"name\", \"kex\")\n"
                          "pa.get(\"name\")\n");
            assertTrue(
                out.find("Ok(Just(\"kex\")) : Result<String?, MessageError>") != std::string::npos,
                out);
            assertTrue(out.find("undefined function") == std::string::npos, out);
        });

        // Both REPLs complete through the editor's analysis: the receiver is
        // typed from the session's program, not guessed from the line.
        it("completes a binding's slots and the server's own functions", [entries]() {
            for (const auto& out :
                 {runRepl(entries + "/complete pa.\n"), runBeamRepl(entries + "/complete pa.\n")}) {
                for (const auto* member :
                     {"get", "keys", "put", "alive?", "link", "monitor", "unlink", "within"}) {
                    assertTrue(
                        out.find(std::string("  pa.") + member + "\n") != std::string::npos, out);
                }
            }
        });

        it("completes call results, chains, lambda parameters and literals", []() {
            const std::string input = "let s = \"x\"\n"
                                      "/complete s.upp\n"
                                      "/complete [1, 2].map { |x| x }.fil\n"
                                      "/complete [\"a\"].map { |w| w.upp\n"
                                      "/complete \"a\".upp\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                for (const auto* expected :
                     {"  s.upperCase\n", "  [1, 2].map { |x| x }.filter\n",
                      "  [\"a\"].map { |w| w.upperCase\n", "  \"a\".upperCase\n"}) {
                    assertTrue(out.find(expected) != std::string::npos, out);
                }
            }
        });

        // A record of a module loaded on demand is known only from its
        // compiled interface, whose field names were offered nowhere: a
        // `Culture.Culture` completed to nothing, after `.try` or not
        // (kexhq/kex#700).
        it("completes the fields of a record a loaded module declares", []() {
            const std::string input = "let c = Culture.Culture.DEFAULT\n"
                                      "/complete c.\n"
                                      "/complete Culture.Culture.of(\"hu-HU\").try.\n"
                                      "/complete Culture.Culture.of(\"hu-HU\").try.numbers.dec\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                for (const auto* expected :
                     {"  c.name\n", "  c.numbers\n", "  c.time\n",
                      "  Culture.Culture.of(\"hu-HU\").try.name\n",
                      "  Culture.Culture.of(\"hu-HU\").try.numbers.decimalSeparator\n"}) {
                    assertTrue(out.find(expected) != std::string::npos, out);
                }
            }
        });

        // A module under the session's source roots is offered before
        // anything has loaded it: its name from the file's header alone, and
        // its members once a path names it.
        it("completes the modules under the source roots, and their members", []() {
            namespace fs = std::filesystem;
            char tmp[] = "/tmp/kex_repl_root_modules_XXXXXX";
            const fs::path project = mkdtemp(tmp);
            const auto write = [&](const fs::path& file, const std::string& text) {
                fs::create_directories((project / file).parent_path());
                std::ofstream(project / file) << text;
            };
            write("src/config.kex", "# Settings.\nmodule Config\n\nlet port() = 4000\n");
            write("src/db/schema.kex", "module DB.Schema\n");
            write(
                "src/db/repositories/users.kex", "module DB.Repositories.Users\n\n"
                                                 "let find(id: Integer) = id\n"
                                                 "let named(name: String) = name\n");
            // Not modules of the project: a build directory's copy, and a
            // `module` line that is not the file's header.
            write("src/build/stale.kex", "module Stale\n");
            write("src/notes.kex", "let text = \"\"\"\nmodule Fake\n\"\"\"\n");
            write(
                "input.txt", "/complete Conf\n"
                             "/complete DB.\n"
                             "/complete DB.Repositories.Users.\n"
                             "/complete Sta\n"
                             "/complete Fak\n");
            const auto run = [&](const std::string& flags) {
                return runCommand(
                    "cd " + project.string() + " && " + std::string(KEX_BINARY_PATH) + flags +
                    " --no-colors < input.txt 2>&1");
            };
            for (const auto& out : {run(" -i"), run("")}) {
                for (const auto* expected :
                     {"  Config\n", "  DB.Repositories\n", "  DB.Schema\n",
                      "  DB.Repositories.Users.find\n", "  DB.Repositories.Users.named\n",
                      "(no completions for \"Sta\")", "(no completions for \"Fak\")"}) {
                    assertTrue(out.find(expected) != std::string::npos, out);
                }
            }
            fs::remove_all(project);
        });
    });

    describe("CLI — spawning a serving record", []() {
        it("rejects the record's name where its initial state belongs", []() {
            auto out = runBeamFile(
                "record Entries do\n"
                "  values : {String: String} = {}\n"
                "end\n"
                "serving Entries do\n"
                "  slot keys -> [String] = @values.keys\n"
                "end\n"
                "main do\n"
                "  let p = Process.spawn(Entries)\n"
                "end\n",
                "");
            assertTrue(
                out.find("`Process.spawn(Entries)` passes the type, not a value") !=
                    std::string::npos,
                out);
            assertTrue(out.find("`Process.spawn(Entries {})`") != std::string::npos, out);
        });
    });

    describe("BEAM REPL — Kex Value Display", []() {
        it("renders file results and typestates like the tree REPL", []() {
            auto out = runBeamRepl(
                "using FS\n"
                "Mock.FS.File(\"typed.txt\", \"contents\")\n"
                "let f = FS.File.open(\"typed.txt\", FS.Write)\n"
                "let opened = f.try\n"
                "opened\n"
                "opened.close\n");
            assertTrue(
                out.find(
                    "Ok(<FileHandle: \"typed.txt\">) : "
                    "Result<FileHandle<CannotRead, CanWrite>, FS.FileError>") != std::string::npos,
                out);
            assertTrue(
                out.find(
                    "<FileHandle: \"typed.txt\"> : "
                    "FileHandle<CannotRead, CanWrite>") != std::string::npos,
                out);
            assertTrue(out.find(": Tuple") == std::string::npos, out);
            assertTrue(out.find(":MockFileHandle") == std::string::npos, out);
        });

        it("renders filesystem read Results and EOF Optionals", []() {
            auto out = runBeamRepl(
                "Mock.FS.File(\"optional.txt\", \"contents\")\n"
                "FS.File.read(\"optional.txt\")\n"
                "let reader = FS.File.open(\"optional.txt\", FS.Read).try\n"
                "reader.readLine\n"
                "reader.readLine\n");
            // `String?` is the source-level spelling the checker renders;
            // the value-derived fallback said `Optional<String>`.
            assertTrue(
                out.find("Ok(\"contents\") : Result<String, FS.FileError>") != std::string::npos,
                out);
            assertTrue(
                out.find("Ok(Just(\"contents\")) : Result<String?, ReadError>") !=
                    std::string::npos,
                out);
            assertTrue(out.find("Ok(None) : Result<String?, ReadError>") != std::string::npos, out);
        });

        it("does not execute readable functions on a write-only handle", []() {
            auto out = runBeamRepl(
                "using FS\n"
                "Mock.FS.File(\"typed.txt\", \"contents\")\n"
                "let writer = FS.File.open(\"typed.txt\", FS.Write).try\n"
                "writer.readLine\n"
                "writer.print(\"ok\")\n");
            assertTrue(out.find("[KEXET-") != std::string::npos, out);
            assertTrue(out.find("=> None : Option") == std::string::npos, out);
            // The write SUCCEEDS, and answers Void rather than the Bool it
            // used to (kexhq/kex#139) — so the REPL suppresses its result the
            // way it suppresses `IO.printLine`, and the only "error:" above is
            // the readLine one.
            assertTrue(out.find("=> true : Bool") == std::string::npos, out);
            assertTrue(out.find("badarg") == std::string::npos, out);
        });

        it("keeps loaded modules visible to later bindings", []() {
            char sourcePath[] = "/tmp/kex_beam_repl_load_test_XXXXXX.kex";
            int fd = mkstemps(sourcePath, 4);
            assertTrue(fd >= 0, "mkstemps should create a Kex source file");
            {
                std::ofstream f(sourcePath);
                f << "module Loaded do\n"
                     "  let values() = [5, 6, 7]\n"
                     "end\n";
            }
            close(fd);

            auto out =
                runBeamRepl(std::string("/load ") + sourcePath + "\nlet t = Loaded.values()\nt\n");
            std::remove(sourcePath);
            assertTrue(out.find("loaded ") != std::string::npos, out);
            // `[Integer]`, not the runtime-inspected `[Int]`: the checker now
            // knows a loaded module function's signature (see
            // publishQualifiedSignatures), so the REPL reports the static type
            // here exactly as it does for every other known binding.
            assertTrue(out.find("=> [5, 6, 7] : [Integer]") != std::string::npos, out);
        });

        // `/load` brings in the modules the file uses, found under the
        // session's source roots as a build would find them. It used to load
        // only the file itself: `Store`'s `using Wire` left `Statement`
        // unknown, and every later input failed with it, even `let x = 1`.
        // A file that does not check is refused at `/load` instead.
        it("loads a module's dependencies and refuses one that does not check", []() {
            char dir[] = "/tmp/kex_repl_load_deps_XXXXXX";
            assertTrue(mkdtemp(dir) != nullptr, "mkdtemp should create a directory");
            const std::string root = dir;
            std::filesystem::create_directory(root + "/lib");
            std::ofstream(root + "/lib/wire.kex")
                << "module Wire\n\nrecord Statement do\n  text : String\nend\n";
            std::ofstream(root + "/lib/store.kex")
                << "module Store\n\nusing Wire, only: [Statement]\n\n"
                   "let prepared(text: String) -> Statement = "
                   "Statement { text: text }\n\n"
                   "let shown(text: String) -> String = prepared(text).text\n";
            std::ofstream(root + "/lib/broken.kex")
                << "module Broken\n\nlet bad() -> Integer = \"no\"\n";
            // A dependency that does not parse is a refused load too: it used
            // to reach the build's `exit(1)` and end the session.
            std::ofstream(root + "/lib/shaky.kex")
                << "module Shaky\n\nrecord Half do\n  text : String\n";
            std::ofstream(root + "/lib/leaning.kex")
                << "module Leaning\n\nusing Shaky\n\nlet lean() -> String = \"no\"\n";
            std::ofstream(root + "/input.txt")
                << "/load lib/store.kex\nStore.shown(\"select 1\")\n"
                   "/load lib/broken.kex\n/load lib/leaning.kex\nlet x = 1\n";
            for (const auto* flags : {" --no-colors", " -i --no-colors"}) {
                auto out = runCommand(
                    "cd " + root + " && " + std::string(KEX_BINARY_PATH) + flags +
                    " < input.txt 2>&1");
                assertTrue(out.find("\"select 1\" : String") != std::string::npos, out);
                assertTrue(out.find("unknown type") == std::string::npos, out);
                assertTrue(out.find("lib/broken.kex was not loaded") != std::string::npos, out);
                assertTrue(
                    out.find(
                        "lib/leaning.kex was not loaded: "
                        "could not parse module Shaky") != std::string::npos,
                    out);
                assertTrue(out.find("=> 1 : Integer") != std::string::npos, out);
            }
            std::filesystem::remove_all(root);
        });

        it("keeps a /with capability replacement for the session", []() {
            // kexhq/kex#550: a `with` closes at its `end`, so an app console
            // had to wrap every query in one.
            char dir[] = "/tmp/kex_repl_with_XXXXXX";
            assertTrue(mkdtemp(dir) != nullptr, "mkdtemp should create a directory");
            const std::string root = dir;
            std::filesystem::create_directory(root + "/lib");
            std::ofstream(root + "/lib/tickers.kex")
                << "module Tickers\n\ncapability Ticker do\n"
                   "  foul now() -> Integer do\n    return 1000\n  end\nend\n\n"
                   "record FrozenTicker do\n  at : Integer\nend\n\n"
                   "make FrozenTicker, implement: Ticker do\n"
                   "  foul now() -> Integer = @at\nend\n\n"
                   "foul stamp() -> String = \"at ${Ticker.now()}\"\n";
            std::ofstream(root + "/input.txt") << "using Tickers\n"
                                                  "let frozen = FrozenTicker { at: 7 }\n"
                                                  "/with Tickers.Ticker = frozen\n"
                                                  "stamp()\n"
                                                  "let later = stamp()\n"
                                                  "/with\n"
                                                  "/with Tickers.Ticker = 5\n"
                                                  "/without Tickers.Ticker\n"
                                                  "stamp()\n"
                                                  "later\n";
            for (const auto* flags : {" --no-colors", " -i --no-colors"}) {
                auto out = runCommand(
                    "cd " + root + " && " + std::string(KEX_BINARY_PATH) + flags +
                    " < input.txt 2>&1");
                assertTrue(out.find("(with Tickers.Ticker)") != std::string::npos, out);
                assertTrue(out.find("=> \"at 7\" : String") != std::string::npos, out);
                assertTrue(out.find("  Tickers.Ticker = frozen") != std::string::npos, out);
                assertTrue(out.find("does not implement it: Integer") != std::string::npos, out);
                assertTrue(out.find("(without Tickers.Ticker)") != std::string::npos, out);
                assertTrue(out.find("=> \"at 1000\" : String") != std::string::npos, out);
                // A binding made under the replacement keeps what it saw.
                assertTrue(
                    out.rfind("=> \"at 7\" : String") > out.find("=> \"at 1000\" : String"), out);
            }
            std::filesystem::remove_all(root);
        });

        it("keeps imported unit modules and lambda bindings live across reloads", []() {
            auto out = runBeamRepl(
                "Units.Data.B\n"
                "using Units.SI\n"
                "3.kilowatt.to(String)\n"
                "let kilowatts = &.kilowatt.to(String)\n"
                "kilowatts(54)\n"
                "kilowatts(99)\n");
            assertTrue(out.find(": Unit<Quantity.Data>") != std::string::npos, out);
            assertTrue(out.find("\"3.0 kW\"") != std::string::npos, out);
            assertTrue(out.find("\"54.0 kW\"") != std::string::npos, out);
            assertTrue(out.find("\"99.0 kW\"") != std::string::npos, out);
            assertTrue(out.find("badfun") == std::string::npos, out);
        });

        it("renders String lists as Kex strings and suppresses IO Void", []() {
            auto out = runBeamRepl(
                "(1..3).items.map(&.to(String).or(\"\"))\n"
                "IO.printLine({ \"kex\": 3 })\n");
            assertTrue(out.find("=> [\"1\", \"2\", \"3\"] : [String]") != std::string::npos, out);
            assertTrue(out.find("<<\"1\">>") == std::string::npos, out);
            assertTrue(out.find("=> :ok : Atom") == std::string::npos, out);
        });

        it("renders prelude ADT variants by constructor, not as raw data", []() {
            // The prelude's own display info was registered by nobody, so
            // BEAM printed `(:InvalidFormat, "x")` where the walker printed
            // `InvalidFormat("x")`.
            const std::string input = "Date.of(2026, 2, 30)\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("Error(InvalidDate(2026, 2, 30))") != std::string::npos, out);
                assertTrue(out.find(":InvalidDate") == std::string::npos, out);
            }
        });

        it("types a nullary variant by its ADT, not as an atom", []() {
            const std::string input = "type Colour = Red | Blue(Integer)\n"
                                      "[Red, Red]\n"
                                      "Just(Red)\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("[Red, Red] : [Colour]") != std::string::npos, out);
                assertTrue(out.find("Just(Red) : Colour?") != std::string::npos, out);
                assertTrue(out.find("Atom") == std::string::npos, out);
            }
        });

        it("shows the checked type where the value cannot carry it", []() {
            // A Result's unused half and a record's element types are erased
            // at runtime, so the value-derived name reported `?`. The checked
            // type knows them.
            const std::string input = "Time.parse(\"14:03\")\n"
                                      "Date.of(2026, 2, 30)\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(
                    out.find(": Result<Time.Time, Time.TimeError>") != std::string::npos, out);
                assertTrue(
                    out.find(": Result<Date.Date, Time.TimeError>") != std::string::npos, out);
            }
        });

        it("echoes a binding with the type its name is bound to", []() {
            // A `let` or `var` echoed the type of its initializer: `None`
            // alone is a bare `Optional`, and `Ok(1)` knows nothing of its
            // error half. The name is bound to the declared type
            // (kexhq/kex#1142).
            const std::string input = "let o: Integer? = None\n"
                                      "let r: Result<Integer, String> = Ok(1)\n"
                                      "var xs: [String] = []\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("None : Integer?") != std::string::npos, out);
                assertTrue(out.find("Ok(1) : Result<Integer, String>") != std::string::npos, out);
                assertTrue(out.find("[] : [String]") != std::string::npos, out);
            }
        });

        it("widens a nullary constructor to its ADT when showing a type", []() {
            // The checked type of `Red` is `Red`; what a reader wants is the
            // type it belongs to.
            const std::string input = "type Colour = Red | Blue(Integer)\n"
                                      "Red\n"
                                      "[Red, Blue(2)]\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("Red : Colour") != std::string::npos, out);
                assertTrue(out.find("[Red, Blue(2)] : [Colour]") != std::string::npos, out);
            }
        });

        it("falls back to the value when the checked type is not concrete", []() {
            // An empty list has no element type to infer, so the static type
            // is `[?]` — no better than what the value reports, and the
            // fallback must still produce something rather than nothing.
            const std::string input = "[]\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("=> []") != std::string::npos, out);
                assertTrue(out.find(" : ") != std::string::npos, out);
            }
        });

        it("renders Optional and Result values as Kex ADTs", []() {
            auto out = runBeamRepl(
                "Just(42)\n"
                "Ok(\"ready\")\n"
                "Error(\"bad\")\n");
            assertTrue(out.find("=> Just(42) : Integer?") != std::string::npos, out);
            assertTrue(out.find("=> Ok(\"ready\") : Result<String, ?>") != std::string::npos, out);
            assertTrue(out.find("=> Error(\"bad\") : Result<?, String>") != std::string::npos, out);
            assertTrue(out.find("{'Just',42}") == std::string::npos, out);
        });

        it("renders tuples, maps, and nullary variants without Erlang syntax", []() {
            auto out = runBeamRepl(
                "(1, \"x\")\n"
                "{ \"x\": 1 }\n"
                "Less\n");
            assertTrue(out.find("=> (1, \"x\") : (Integer, String)") != std::string::npos, out);
            assertTrue(out.find("=> { \"x\": 1 } : {String: Integer}") != std::string::npos, out);
            assertTrue(out.find("=> Less : Ordering") != std::string::npos, out);
            assertTrue(out.find("#{") == std::string::npos, out);
            assertTrue(out.find("<<\"x\">>") == std::string::npos, out);
        });

        it("renders custom nullary and payload ADTs with their declared type", []() {
            auto out = runBeamRepl(
                "type Traffic = Red | Go(Integer)\n"
                "Red\n"
                "Go(3)\n");
            assertTrue(out.find("=> defined Traffic") != std::string::npos, out);
            assertTrue(out.find("=> Red : Traffic") != std::string::npos, out);
            assertTrue(out.find("=> Go(3) : Traffic") != std::string::npos, out);
            assertTrue(out.find("{'Go',3}") == std::string::npos, out);
        });
    });

    describe("CLI — Map Display", []() {
        it("uses canonical key order on both backends", []() {
            const std::string source = "main do\n"
                                       "  IO.printLine({ \"kex\": 3, \"fast\": 4, \"is\": 2 })\n"
                                       "end\n";
            const std::string expected = R"({ "fast": 4, "is": 2, "kex": 3 })";
            auto interpreter = runRepl("IO.printLine({ \"kex\": 3, \"fast\": 4, \"is\": 2 })\n");
            auto beam = runBeamFile(source, "");
            assertTrue(interpreter.find(expected) != std::string::npos, interpreter);
            assertTrue(beam.find(expected) != std::string::npos, beam);
        });
    });

    describe("CLI — opt-in JSON and Parsing stdlib", []() {
        it("parses commented JSON and serializes it on BEAM", []() {
            const std::string source = "using JSON\n"
                                       "main do\n"
                                       "  let Ok(value) = JSON.parse(\"{/*c*/\\\"x\\\":1}\", "
                                       "options: { allowComments: true })\n"
                                       "  IO.printLine(JSON.stringify(value))\n"
                                       "end\n";
            assertEqual(runBeamFile(source, ""), std::string("{\"x\":1}\n"));
        });

        it("accesses parsed JSON values in the BEAM REPL", []() {
            auto out = runBeamRepl(
                "let source = `{ \"active\": true }`\n"
                // A parsed value is an `Any` until a type pattern narrows it.
                "let config = match JSON.parse(source).try do\n"
                "  fields: {String: Any} => fields\n"
                "  _ => {}\n"
                "end\n"
                "config[\"active\"]\n"
                "config[\"missing\"]\n");
            assertTrue(out.find("if_clause") == std::string::npos, out);
            assertTrue(out.find("Just(true)") != std::string::npos, out);
            assertTrue(out.find("None : Any?") != std::string::npos, out);
        });

        it("exposes parser combinators on BEAM", []() {
            const std::string source =
                "using Parsing\n"
                "main do\n"
                "  let input = Input { input: \"12x\" }\n"
                "  let Ok((digits, rest)) = "
                "input.some { |p| p.charWhen(&.digit?) }\n"
                "  IO.printLine(\"${digits.join(\"\")}|${rest.remaining}\")\n"
                "end\n";
            assertEqual(runBeamFile(source, ""), std::string("12|x\n"));
        });
    });

    // Every case below is a bug that reached a user's terminal because the
    // REPL paths had no coverage: module resolution, pattern-let bindings,
    // record rendering, and `using` being announced as a definition.
    describe("REPL CLI — opt-in modules and pattern lets", []() {
        it("resolves an opt-in stdlib module in the tree REPL", []() {
            // The tree REPL kept its default RELATIVE {"lib","src"} module
            // roots, so `using Regex` failed with "Unknown module" while the
            // same input worked in a script and in the BEAM REPL.
            auto out = runRepl("using Regex\nregex(\"\\\\d+\")\n");
            assertTrue(out.find("unknown module") == std::string::npos, out);
            assertTrue(out.find("Ok(Regex.Regex { source:") != std::string::npos, out);
        });

        it("announces `using` as an import, not a definition (BEAM)", []() {
            auto out = runBeamRepl("using Regex\n");
            assertTrue(out.find("using Regex") != std::string::npos, out);
            assertTrue(out.find("defined Regex") == std::string::npos, out);
        });

        it("refuses `using` of a module that does not exist (BEAM)", []() {
            // Accepted with "=> using Com" and kept in the session, while a
            // file's `using Com` is KEXEM-0009 (kexhq/kex#892).
            auto out = runBeamRepl("using Com\nusing Complex\nComplex.I * 2\n");
            assertTrue(
                out.find("[KEXEM-0009]: Error, module not found in source roots: Com") !=
                    std::string::npos,
                out);
            assertTrue(out.find("=> using Com\n") == std::string::npos, out);
            // Refused, it is not replayed: the next inputs still run.
            assertTrue(out.find("=> using Complex") != std::string::npos, out);
            assertTrue(out.find("(0+2i)") != std::string::npos, out);
        });

        it("retains argument-type dispatch under BEAM --no-check", []() {
            auto out = runBeamFile(
                "using Regex\n"
                "main do\n"
                "  IO.printLine(\"a-b-c\".replace(\"-\", \"+\"))\n"
                "  IO.printLine(\"a1b2\".replace(regex`\\d`, \"#\"))\n"
                "end\n",
                "", true);
            assertEqual(out, std::string("a+b+c\na#b#\n"));
        });

        it("binds variables from a destructuring let in the tree REPL", []() {
            // `let Just(x) = ...` was read as DEFINING a function named Just:
            // the REPL echoed "defined Just", waited for more clauses, and the
            // right-hand side's locals were gone by the time it re-ran.
            auto out = runRepl(
                "let opt = Just(42)\n"
                "let Just(x) = opt\n"
                "x\n");
            assertTrue(out.find("defined Just") == std::string::npos, out);
            assertTrue(out.find("undefined identifier") == std::string::npos, out);
            assertTrue(out.find("42") != std::string::npos, out);
        });

        it("binds variables from a destructuring let in the BEAM REPL", []() {
            auto out = runBeamRepl(
                "let opt = Just(42)\n"
                "let Just(x) = opt\n"
                "x\n");
            assertTrue(out.find("defined Just") == std::string::npos, out);
            assertTrue(out.find("undefined identifier") == std::string::npos, out);
            assertTrue(out.find("42") != std::string::npos, out);
        });

        it("binds tuple, list and record patterns in the BEAM REPL", []() {
            // Only CONSTRUCTOR patterns took the pattern path (an uppercase
            // initial). `let (a, b) = …` matched the `name(params)` shape
            // instead, so the REPL announced "defined" and bound nothing.
            auto tuple = runBeamRepl("let (a, b) = (1, 2)\na + b\n");
            assertTrue(tuple.find("defined") == std::string::npos, tuple);
            assertTrue(tuple.find("=> 3 : Int") != std::string::npos, tuple);

            auto list = runBeamRepl("let [x, y] = [10, 20]\nx + y\n");
            assertTrue(list.find("=> 30 : Int") != std::string::npos, list);

            auto cons = runBeamRepl("let [h | t] = [1, 2, 3]\nh + t.length()\n");
            assertTrue(cons.find("=> 3 : Int") != std::string::npos, cons);

            // Record fields need collectPatternNames to know RecordPattern.
            auto record = runBeamRepl(
                "let { major, minor } = Kex.VERSION\n"
                "major >= 0 && minor >= 0\n");
            assertTrue(record.find("defined") == std::string::npos, record);
            assertTrue(record.find("=> true : Bool") != std::string::npos, record);
        });

        it("echoes the whole matched value for a destructuring let", []() {
            // The type is inferred for the binding as a whole, so echoing the
            // first name bound out of the pattern disagreed with it:
            // `let (a, b) = (1, 2)` printed `1 : (Integer, Integer)`.
            for (auto* run : {&runBeamRepl, &runRepl}) {
                auto out = (*run)("let (a, b) = (1, 2)\n");
                assertTrue(out.find("=> (1, 2) : (Integer, Integer)") != std::string::npos, out);
            }
        });

        it("evaluates a destructured right-hand side exactly once", []() {
            // The echo binds the right-hand side to a temporary rather than
            // re-running it, so its side effects happen once.
            auto out = runBeamRepl("let (p, q) = (IO.printLine(\"ONCE\"), 7)\nq\n");
            // The REPL echoes the input line, which itself contains the
            // marker, so count only lines that are the marker on its own.
            size_t printed = 0;
            for (size_t i = out.find("\nONCE\n"); i != std::string::npos;
                 i = out.find("\nONCE\n", i + 1)) {
                printed++;
            }
            assertEqual(printed, size_t(1), out);
            assertTrue(out.find("=> 7 : Int") != std::string::npos, out);
        });

        it("does not split a destructuring let on an `=` inside a string", []() {
            auto out = runBeamRepl("let (s, n) = (\"x=1\", 2)\ns\n");
            assertTrue(out.find("=> \"x=1\" : String") != std::string::npos, out);
        });

        it("keeps pattern-let bindings usable on later BEAM inputs", []() {
            // The value was stored in the process dictionary but never
            // replayed into the next input's scope, so `x` came back empty.
            auto out = runBeamRepl(
                "let Just(x) = Just(42)\n"
                "x\n"
                "x + 1\n");
            assertTrue(out.find("43") != std::string::npos, out);
        });

        it("binds every name of a tuple pattern let", []() {
            auto out = runRepl("let (a, b) = (1, 2)\na\nb\n");
            assertTrue(out.find("undefined identifier") == std::string::npos, out);
        });
    });

    describe("BEAM REPL — record rendering", []() {
        it("renders records by name, not as raw tagged tuples", []() {
            // A record, a prelude one included, prints by name rather than as
            // the tagged tuple it is on BEAM.
            auto out = runBeamRepl("DateFormat.parse(\"yyyy-QQ\")\n");
            assertTrue(out.find("PatternError {") != std::string::npos, out);
            assertTrue(out.find("(:PatternError") == std::string::npos, out);
        });

        it("reports a record's type by name, not Tuple", []() {
            // The checked type also fills in the Ok half, which the value
            // alone cannot know (it only ever holds one side).
            auto out = runBeamRepl("Integer.parse(\"12x\")\n");
            assertTrue(
                out.find("Result<Integer, NumberParseError.NumberParseError<Integer>>") !=
                    std::string::npos,
                out);
            assertTrue(out.find("Tuple") == std::string::npos, out);
        });

        it("reports a genuine tuple by its element types", []() {
            // Still not mistaken for a record or a variant — but the checked
            // type names the elements, where the value-derived name could
            // only say "Tuple".
            auto out = runBeamRepl("(1, \"a\")\n");
            assertTrue(out.find(": (Integer, String)") != std::string::npos, out);
        });
    });

    describe("BEAM REPL — code that outlives its input", []() {
        it("keeps a stored lambda callable after later inputs", []() {
            // Every input reloaded one stable session module, so the version
            // a fun was created in was purged two inputs later: badfun.
            auto out = runBeamRepl("let f = { 42 }\n1\n2\nf()\n");
            assertTrue(out.find("badfun") == std::string::npos, out);
            assertTrue(out.find("=> 42 : Integer") != std::string::npos, out);
        });

        it("keeps a process blocked in receive alive across inputs", []() {
            // The same purge killed any process still waiting in a receive
            // it entered on the purged version.
            auto out = runBeamRepl(
                "foul echo do\n"
                "  loop do\n"
                "    receive do\n"
                "      msg => IO.printLine(\"got ${msg}\")\n"
                "    end\n"
                "  end\n"
                "end\n"
                "let p = spawn do echo() end\n"
                "1\n2\n3\n"
                "p.send(\"one\")\n"
                "Task.sleep(100.millisecond)\n"
                "p.alive?\n");
            assertTrue(out.find("got one") != std::string::npos, out);
            assertTrue(out.find("=> true : Bool") != std::string::npos, out);
        });

        it("shows output a spawned process writes between inputs", []() {
            // Output arriving after an input's sentinel was read as the next
            // compile's diagnostics and dropped.
            auto out = runBeamRepl(
                "spawn do IO.printLine(\"from child\") end\n"
                "Task.sleep(100.millisecond)\n"
                "1\n");
            assertTrue(out.find("from child") != std::string::npos, out);
        });

        it("reads `let name do ... end` with an arm arrow as a definition", []() {
            // The `=` of `=>` was taken for a binding, so this became a local
            // holding a lambda rather than a function.
            auto out = runBeamRepl(
                "let pick do\n"
                "  match 1 do\n"
                "    1 => 10\n"
                "    _ => 0\n"
                "  end\n"
                "end\n"
                "pick\n");
            assertTrue(out.find("defined pick") != std::string::npos, out);
            assertTrue(out.find("=> 10 : Integer") != std::string::npos, out);
        });

        it("refuses in the tree walker what the checker refuses, as on BEAM", []() {
            const std::string input = "let label(x: Integer) -> String = x\n"
                                      "make Integer do\n  let abs -> Integer = 0\nend\n"
                                      "(-3).abs\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("[KEXET-0127]") != std::string::npos, out);
                assertTrue(out.find("[KEXET-0128]") != std::string::npos, out);
                assertTrue(out.find("defined") == out.find("defined twice"), out);
                assertTrue(out.find("=> 3 : Integer") != std::string::npos, out);
            }
        });

        it("replaces a function, a record or a module entered again", []() {
            const std::string input = "let f(n) = 1\nlet f(n) = 20\nf(5)\n"
                                      "record Spot do\n  a : Integer\nend\n"
                                      "record Spot do\n  b : Integer\nend\n"
                                      "Spot { b: 31 }.b\n"
                                      "module Mo do\n  let one = 1\nend\n"
                                      "module Mo do\n  let one = 42\nend\n"
                                      "Mo.one\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("=> 20 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 31 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 42 : Integer") != std::string::npos, out);
                assertTrue(out.find("Error") == std::string::npos, out);
            }
        });

        it("survives a `make` that defines a function twice", []() {
            const auto out = runRepl(
                "make Integer do\n  let plusOne -> Integer = this + 1\nend\n"
                "make Integer do\n  let plusOne -> Integer = this + 2\nend\n"
                "5.plusOne\n");
            assertTrue(out.find("[KEXES-0004]") != std::string::npos, out);
            assertTrue(out.find("=> 6 : Integer") != std::string::npos, out);
        });

        it("takes a function clause by clause, replacing one in place", []() {
            const std::string input = "let fact(0) = 1\nlet fact(n) = n * fact(n - 1)\nfact(5)\n"
                                      "let fact(0) = 2\nfact(5)\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("=> 120 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 240 : Integer") != std::string::npos, out);
                assertTrue(out.find("Error") == std::string::npos, out);
            }
        });

        it("keeps a signature entered alone for the function that follows", []() {
            const std::string input = "half : Integer -> Nope\n"
                                      "half : Integer -> Integer\n"
                                      "let half(n) = \"x\"\n"
                                      "let half(n) = n / 2\n"
                                      "half(8)\n"
                                      "fact : Integer -> Integer\n"
                                      "let fact(0) = 1\nlet fact(n) = n * fact(n - 1)\nfact(5)\n";
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(out.find("[KEXET-0145]") != std::string::npos, out);
                assertTrue(out.find("=> declared half") != std::string::npos, out);
                assertTrue(out.find("[KEXET-0127]") != std::string::npos, out);
                assertTrue(out.find("=> 4 : Integer") != std::string::npos, out);
                assertTrue(out.find("=> 120 : Integer") != std::string::npos, out);
                assertTrue(out.find("KEXEP") == std::string::npos, out);
            }
        });

        it("rejects a definition the checker rejects and keeps going", []() {
            // A definition was only parsed, so a pure `let` that receives was
            // kept and every later input failed with its error.
            auto out = runBeamRepl(
                "let wait do\n"
                "  receive do\n"
                "    msg => msg\n"
                "  end\n"
                "end\n"
                "1 + 1\n");
            assertTrue(out.find("pure context") != std::string::npos, out);
            assertTrue(out.find("=> 2 : Integer") != std::string::npos, out);
        });
    });

    describe("CLI — inspect on both backends", []() {
        it("supports postfix .inspect on BEAM", []() {
            // A top-level prelude function was only registered for UFCS with
            // >= 2 params, so the no-argument postfix form `x.inspect` failed
            // with "Undefined function: inspect" on BEAM only.
            auto beam = runBeamRepl("[1, 2].inspect\n");
            assertTrue(beam.find("undefined function") == std::string::npos, beam);
            assertTrue(beam.find("[1, 2]") != std::string::npos, beam);
        });

        it("renders identically on both backends", []() {
            auto tree = runRepl("{ \"a\": 1 }.inspect\n");
            auto beam = runBeamRepl("{ \"a\": 1 }.inspect\n");
            assertTrue(tree.find("{ \"a\": 1 }") != std::string::npos, tree);
            assertTrue(beam.find("{ \"a\": 1 }") != std::string::npos, beam);
        });
    });

    // Chain collapse changes only the EMITTED code, so a program that fails to
    // collapse still runs and prints the right answer. `--collapse-report` is
    // the only thing that makes the difference visible without decoding Core
    // Erlang by hand — which is the whole reason it exists.
    describe("CLI — collapse report", []() {
        it("says nothing for a program with no compiled block", []() {
            auto out = collapseReportFor("main do\n  IO.printLine(\"hi\")\nend\n");
            assertTrue(out.find("collapse:") == std::string::npos, out);
            assertTrue(out.find("hi") != std::string::npos, out);
        });

        it("names the value that stopped a collapse", []() {
            auto out = collapseReportFor(
                std::string(kCollapseBuilder) + "main do\n"
                                                "  let n = 5\n"
                                                "  IO.printLine(\"${Boxes.of(n).scaled(10)}\")\n"
                                                "end\n");
            // The reason, not just the verdict: knowing WHICH name is missing
            // is the difference between a report and a shrug.
            assertTrue(out.find("kept") != std::string::npos, out);
            assertTrue(
                out.find("the value of `n` is not known at compile time") != std::string::npos,
                out);
            // and the program still runs, correctly
            assertTrue(out.find("50") != std::string::npos, out);
        });

        it("reports a collapse that did happen", []() {
            auto out = collapseReportFor(
                std::string(kCollapseBuilder) + "main do\n"
                                                "  IO.printLine(\"${Boxes.of(5).scaled(10)}\")\n"
                                                "end\n");
            assertTrue(out.find("collapsed") != std::string::npos, out);
            assertTrue(out.find("kept") == std::string::npos, out);
            assertTrue(out.find("50") != std::string::npos, out);
        });
    });

    // A record is a TUPLE on BEAM (`One { a: 1 }` is `{'One', 1}`), so without
    // an explicit check a two-parameter block over a list of one-field records
    // received the tag and the field and printed a plausible `One 1`. The
    // walker keeps RecordValue and TupleValue apart and rejects it, so this was
    // a silent backend divergence producing a wrong answer.
    //
    // Not a spec: both backends must now REFUSE this, and they word the refusal
    // differently (the walker names the unbound variable, BEAM reports
    // badarity), so there is no single expected output to compare.
    describe("CLI — records do not spread across block params", []() {
        it("refuses on BEAM rather than spreading the tag", []() {
            auto beam = runBeamFile(kRecordSpreadProbe, "", /*noCheck=*/true);
            // The exact error differs by backend; what must never appear is a
            // successful spread of the record's tag into the first parameter.
            assertTrue(beam.find("spread: One 1") == std::string::npos, beam);
            assertTrue(beam.find("spread:") == std::string::npos, beam);
        });

        it("refuses in the tree walker too", []() {
            auto tree = runWalkerFile(kRecordSpreadProbe, /*noCheck=*/true);
            assertTrue(tree.find("spread:") == std::string::npos, tree);
        });
    });

    // One version, three places it surfaces. A program asking
    // `Kex.VERSION` is asking "what am I running on?", so a mismatch
    // with what the CLI prints would make the answer worse than useless.
    describe("version reporting", []() {
        it("prints the version on the command line", []() {
            auto out = runCommand(std::string(KEX_BINARY_PATH) + " --version");
            assertTrue(
                out.find("kex " + kex::versionNumber()) != std::string::npos,
                "expected the version number, got: " + out);
        });

        it("shows the same version in the REPL banner", []() {
            auto out = runRepl("1\n");
            assertTrue(
                out.find(kex::versionNumber()) != std::string::npos,
                "expected the version number in the banner, got: " + out);
        });

        it("reports the same version to a Kex program", []() {
            auto out = runRepl("Kex.VERSION.number\n");
            assertTrue(
                out.find(kex::versionNumber()) != std::string::npos,
                "Kex.VERSION disagrees with the binary: " + out);
        });

        it("reports this build's git revision when there is one", []() {
            auto out = runRepl("Kex.VERSION.revision\n");
            if (*kex::kGitRevision) {
                assertTrue(
                    out.find(kex::kGitRevision) != std::string::npos,
                    "expected the revision in the tuple, got: " + out);
                auto cli = runCommand(std::string(KEX_BINARY_PATH) + " --version");
                assertTrue(
                    cli.find(kex::kGitRevision) != std::string::npos,
                    "expected the revision on the CLI, got: " + cli);
            } else {
                // A source archive has no commit to name, and says so.
                assertTrue(
                    out.find("None") != std::string::npos,
                    "expected None without a revision, got: " + out);
            }
        });
    });

    // `-e` runs its code and exits, as `ruby -e` does (kexhq/kex#834): no
    // banner, no prompt, no `=> value` echo, and stdin is the program's own.
    describe("--eval", []() {
        const std::string kex = std::string(KEX_BINARY_PATH) + " --no-colors";

        it("runs its code in order and exits, on both backends", [kex]() {
            for (const std::string backend : {"", " -r", " -R"}) {
                auto out = runCommand(
                    "echo 'IO.printLine(\"typed\")' | " + kex + backend +
                    " -e 'IO.printLine(\"hi\")' -e '1 + 1'"
                    " -e 'let double(n) do\n  n * 2\nend' -e 'IO.printLine(double(21))'"
                    " 2>&1; echo \"status=$?\"");
                assertEqual(out, std::string("hi\n42\nstatus=0\n"));
            }
        });

        it("exits with status 1 when a line fails to check or raises", [kex]() {
            for (const std::string backend : {"", " -r", " -R"}) {
                for (const std::string failing :
                     {"let y = undefinedThing", "IO.printLine([1].at(5).try)"}) {
                    auto out = runCommand(
                        kex + backend + " -e '" + failing + "' -e 'IO.printLine(\"later\")'" +
                        " 2>&1; echo \"status=$?\"");
                    assertTrue(
                        out.find("status=1") != std::string::npos &&
                            out.find("later") == std::string::npos,
                        "a failed line did not end the run with 1 (" + failing + "): " + out);
                }
            }
        });

        // With no backend flag, -e runs on the walker when it supports all the
        // code reaches, so no VM starts; code that needs BEAM (interop) runs
        // there. An `erl` that does not exist tells which one ran.
        it("runs on the walker unless the code needs BEAM", [kex]() {
            const std::string noErl = "KEX_ERL=/nonexistent/erl ";
            auto walker = runCommand(
                noErl + kex + " -e 'IO.printLine([3, 1, 2].sort)' 2>&1; echo \"status=$?\"");
            assertEqual(walker, std::string("[1, 2, 3]\nstatus=0\n"));
            auto forced =
                runCommand(noErl + kex + " -r -e 'IO.printLine(1)' 2>&1; echo \"status=$?\"");
            assertTrue(
                forced.find("status=0") == std::string::npos,
                "-r -e ran without erl, so not on BEAM: " + forced);
            auto interop = runCommand(
                noErl + kex + " -e 'IO.printLine(BEAM.lists.reverse([1, 2]))' 2>&1;" +
                " echo \"status=$?\"");
            assertTrue(
                interop.find("status=0") == std::string::npos,
                "BEAM interop ran without erl, so not on BEAM: " + interop);
            auto beam = runCommand(
                kex + " -e 'IO.printLine(BEAM.lists.reverse([1, 2]))' 2>&1; echo \"status=$?\"");
            assertEqual(beam, std::string("[2, 1]\nstatus=0\n"));
        });

        it("refuses a file", [kex]() {
            auto out = runCommand(kex + " -e '1' some.kex 2>&1; echo \"status=$?\"");
            assertTrue(
                out.find("status=1") != std::string::npos &&
                    out.find("take no file") != std::string::npos,
                "expected --eval to refuse a file: " + out);
        });

        it("refuses a / command, which is the interactive REPL's", [kex]() {
            for (const std::string backend : {"", " -r", " -R"}) {
                for (const std::string command : {"/complete IO.pr", "/help", "/exit"}) {
                    auto out = runCommand(
                        kex + backend + " -e '" + command + "' -e 'IO.printLine(\"later\")'" +
                        " 2>&1; echo \"status=$?\"");
                    const auto word = command.substr(0, command.find(' '));
                    assertEqual(
                        out, "error: " + word +
                                 " is a REPL command; --eval takes Kex code only\nstatus=1\n");
                }
            }
        });

        // Code that is never typed has no history to read or write: the file
        // is the user's. Loading a long one was most of -e's start, and the
        // test suites piping into the REPL filled it with their inputs.
        it("leaves the REPL history alone, and so does piped input", [kex]() {
            namespace fs = std::filesystem;
            const auto home = fs::temp_directory_path() / "kex-eval-history-home";
            fs::remove_all(home);
            fs::create_directories(home);
            for (const std::string backend : {"", " -R"}) {
                auto out = runCommand(
                    "HOME=" + home.string() + " " + kex + backend +
                    " -e 'IO.printLine(1)' 2>&1; echo \"status=$?\"");
                assertEqual(out, std::string("1\nstatus=0\n"));
            }
            for (const std::string repl : {"", " -R"}) {
                runCommand(
                    "printf 'IO.printLine(2)\\n' | HOME=" + home.string() + " " + kex + repl +
                    " 2>&1");
            }
            const bool touched = fs::exists(home / ".config" / "kex");
            fs::remove_all(home);
            assertFalse(touched, "a session that was never typed into created ~/.config/kex");
        });
    });

    // `-U M` enters `using M` before anything else, for -e and a REPL alike.
    describe("--using", []() {
        const std::string kex = std::string(KEX_BINARY_PATH) + " --no-colors";

        it("brings a module's names in bare, on both backends", [kex]() {
            const auto file = std::filesystem::temp_directory_path() /
                              ("kex_repl_using_" + std::to_string(::getpid()) + ".txt");
            std::ofstream(file) << "from a file";
            for (const std::string backend : {"", " -R"}) {
                auto out = runCommand(
                    kex + backend + " -U FS -e 'IO.printLine(File.read(\"" + file.string() +
                    "\").or(\"\"))' 2>&1; echo \"status=$?\"");
                assertEqual(out, std::string("from a file\nstatus=0\n"));
            }
            std::filesystem::remove(file);
        });
    });

    // `--init` boots a session before the first prompt (kexhq/kex#549,
    // kexhq/kex#834): what it defines is there for the first typed line, and a
    // line that fails ends the session instead of leaving it half booted.
    describe("--init", []() {
        const std::string kex = std::string(KEX_BINARY_PATH) + " --no-colors";
        // ` --init <file>`, the file holding `text`.
        const auto init = [](const std::string& name, const std::string& text) {
            const auto file = std::filesystem::temp_directory_path() /
                              ("kex_repl_init_" + name + "_" + std::to_string(::getpid()) + ".kex");
            std::ofstream(file) << text;
            return " --init " + file.string();
        };
        const std::string boot = init("boot", "let x = 41\nlet double(n) do\n  n * 2\nend\n");

        it("enters its lines before the first prompt in both REPLs", [kex, boot]() {
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand("echo 'double(x + 1)' | " + kex + repl + boot + " 2>&1");
                assertTrue(
                    out.find("=> 84") != std::string::npos,
                    "the typed line did not see the boot bindings: " + out);
            }
        });

        it("prints no value for its lines, only for the ones typed after", [kex, init]() {
            const auto quiet = init(
                "quiet", "using FS\n6 * 7\nlet z = 41\nlet twice(n: Integer) -> Integer = n * 2\n"
                         "IO.printLine(\"booted\")\n");
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand("echo 'twice(z)' | " + kex + repl + quiet + " 2>&1");
                assertTrue(
                    out.find("booted") != std::string::npos,
                    "what a boot line prints itself is missing: " + out);
                const auto echo = out.find("=> ");
                assertTrue(
                    echo != std::string::npos && out.compare(echo, 5, "=> 82") == 0,
                    "a boot line was echoed, or the typed one was not: " + out);
            }
        });

        it("runs -e in the booted session, then exits", [kex, boot]() {
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand(
                    kex + repl + boot + " -e 'IO.printLine(double(x))' 2>&1; echo \"status=$?\"");
                assertTrue(
                    out.find("82\nstatus=0") != std::string::npos,
                    "-e did not run in the booted session: " + out);
            }
        });

        it("ends the session with status 1 when a line fails", [kex, init]() {
            const auto failing =
                init("failing", "let y = undefinedThing\nIO.printLine(\"later\")\n");
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand(
                    "echo 'IO.printLine(\"typed\")' | " + kex + repl + failing +
                    " 2>&1; echo \"status=$?\"");
                assertTrue(
                    out.find("status=1") != std::string::npos,
                    "a failed boot did not exit with 1: " + out);
                assertTrue(
                    out.find("later") == std::string::npos &&
                        out.find("typed") == std::string::npos,
                    "the session went on after a failed boot: " + out);
            }
        });

        it("refuses a file that is not there", [kex]() {
            auto out = runCommand(kex + " --init /no/such/boot.kex 2>&1; echo \"status=$?\"");
            assertTrue(
                out.find("status=1") != std::string::npos &&
                    out.find("no such file") != std::string::npos,
                "expected --init to refuse a missing file: " + out);
        });

        // kexhq/kex#89: only what the program prints itself.
        it("echoes no values with --no-inspect, in both REPLs", [kex, init]() {
            const auto halves = init("halves", "let x = 21\nlet half(n) = n / 2\n");
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand(
                    "printf '1 + 1\\nIO.printLine(\"twice: ${x * 2}\")\\nIO.inspect(x)\\n' | " +
                    kex + repl + " --no-inspect" + halves + " 2>&1");
                assertTrue(out.find("twice: 42") != std::string::npos, "lost printLine: " + out);
                assertTrue(out.find("21 : Integer") != std::string::npos, "lost inspect: " + out);
                assertTrue(out.find("=> ") == std::string::npos, "echoed a value: " + out);
            }
        });

        // A `.try` with no rescue, at the top level of the BEAM REPL, ended
        // its VM: erl_crash.dump was written and every later input "failed to
        // load session module".
        it("goes on after a .try fails, in both REPLs", [kex]() {
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand(
                    "printf '[1].at(5).try\\nIO.printLine(\"after\")\\n' | " + kex + repl +
                    " 2>&1");
                assertTrue(
                    out.find(".try failed with no rescue handler: None") != std::string::npos,
                    "the failed .try was not reported: " + out);
                assertTrue(
                    out.find("after") != std::string::npos &&
                        out.find("failed to load session module") == std::string::npos,
                    "the session did not go on after the failed .try: " + out);
            }
        });

        // kexhq/kex#728: the checker's type, and nothing run.
        it("/type answers from the checker, the same in both REPLs", [kex, init]() {
            const auto defs =
                init("type", "let inc(n: Integer) -> Integer = n + 1\nlet xs = [1, 2]\n");
            std::vector<std::string> outputs;
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand(
                    "printf '/type List.first\\n/type [1, 2].first\\n/type inc\\n/type xs\\n"
                    "/type 1 / 0\\n/type IO.readLine()\\n/type List\\n/type nope\\n"
                    "IO.printLine(\"still here\")\\n' | " +
                    kex + repl + defs + " 2>&1");
                const auto has = [&](const std::string& part) {
                    assertTrue(out.find(part) != std::string::npos, "missing " + part + ": " + out);
                };
                has("\nList.first : [A] -> A?\n");
                has("\nInteger?\n");
                has("\ninc : Integer -> Integer\n");
                has("\nxs : [Integer]\n");
                // Checked, not run: no division by zero, and no line read.
                has("\nInteger\n");
                has("\nResult<String?, ReadError>\n");
                has("still here");
                has("`List` is a module or a type, not a value");
                has("nope");
                // The boot lines are echoed; nothing after them is.
                assertTrue(
                    out.find("=> ", out.find("/type List.first")) == std::string::npos,
                    "evaluated an input: " + out);
                assertTrue(out.find("unexpected token: /") == std::string::npos, out);
                // From the first answer on: the banners differ.
                const auto from = out.find("List.first :");
                outputs.push_back(
                    withoutPrompts(out.substr(from, out.find("/help\n", from) - from)));
            }
            assertEqual(outputs[0], outputs[1]);
        });

        // kexhq/kex#729: `/type`'s answer plus the documentation.
        it("/help <name> shows the type and the docs, the same in both REPLs", [kex, init]() {
            const auto defs = init("help", "let xs = [1, 2]\nlet double(n: Integer) = n * 2\n");
            std::vector<std::string> outputs;
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand(
                    "printf '/help List.first\\n/help xs\\n/help List\\n/help double\\n"
                    "/help nope\\n/help\\n' | " +
                    kex + repl + defs + " 2>&1");
                const auto has = [&](const std::string& part) {
                    assertTrue(out.find(part) != std::string::npos, "missing " + part + ": " + out);
                };
                has("List.first : [A] -> A?\n\nList.first  (make [X])\n  first :> X?\n");
                has("Returns: X?");
                has("  [1, 2, 3].first   # => Just(1)");
                has("xs : [Integer]");
                has("type List<X> = [X]");
                has("double : Integer -> Integer");
                has("no help for `nope`");
                // Bare `/help` still lists the commands.
                has("/type <expr>");
                const auto from = out.find("List.first :");
                outputs.push_back(
                    withoutPrompts(out.substr(from, out.find("/help\n", from) - from)));
            }
            assertEqual(outputs[0], outputs[1]);
        });

        // A record a pattern binds from a module under a source root: the
        // name replayed untyped into the next input, which then read its
        // field by name at run time, where nothing answered it ("Undefined
        // function: id for Shop.Cart.Cart", kexhq/kex#575).
        it("reads a field of a record bound by a pattern in an earlier input", [kex, init]() {
            const auto root = std::filesystem::temp_directory_path() /
                              ("kex_repl_575_" + std::to_string(::getpid()));
            std::filesystem::create_directories(root / "shop");
            {
                std::ofstream cart(root / "shop" / "cart.kex");
                cart << "module Shop.Cart\n\nrecord Cart do\n  id : String\n"
                        "  items : Integer\nend\n\n"
                        "let carts() -> [Cart] do\n"
                        "  return [Cart { id: \"c1\", items: 2 }]\nend\n";
            }
            auto out = runCommand(
                "cd " + root.string() + " && echo 'cart.id' | " + kex + " --source-root ." +
                init("575", "let Just(cart) = Shop.Cart.carts.first\n") + " 2>&1");
            std::filesystem::remove_all(root);
            assertTrue(
                out.find("=> \"c1\" : String") != std::string::npos,
                "the field of the bound record was not read: " + out);
        });

        // An opt-in standard library module that only a module under a source
        // root uses, never the input: the REPL compiled the ones the input
        // named, so the call reached `'Kex.DateTime':'epochNanos$free'` and
        // failed with `undef` until an input named DateTime itself. Slick's
        // console could not run a query: Harmat times them with DateTime.
        it("loads an opt-in module that only a project module uses", [kex]() {
            const auto root = std::filesystem::temp_directory_path() /
                              ("kex_repl_optin_" + std::to_string(::getpid()));
            std::filesystem::create_directories(root / "lib");
            std::ofstream(root / "lib" / "clock.kex")
                << "module Clock\n\nfoul stamped -> Bool = DateTime.epochNanos() > 0\n";
            auto out = runCommand(
                "cd " + root.string() + " && echo 'Clock.stamped' | " + kex +
                " --source-root lib 2>&1");
            std::filesystem::remove_all(root);
            assertTrue(
                out.find("=> true : Bool") != std::string::npos,
                "the project module's DateTime call did not run: " + out);
        });

        // `Date` and `FS` name types of their own (`Weekday`, `Permission`)
        // that no module declares. Each was looked for in every file below the
        // source roots, so `Date.now` took ten seconds in a home directory. The
        // misplaced files are what such a search finds.
        it("looks for no name of the standard library's own in the project", [kex]() {
            const auto root = std::filesystem::temp_directory_path() /
                              ("kex_repl_stdlib_walk_" + std::to_string(::getpid()));
            std::filesystem::create_directories(root / "lib");
            std::ofstream(root / "lib" / "first.kex") << "module Weekday.Weekday\n";
            std::ofstream(root / "lib" / "second.kex") << "module Permission.Permission\n";
            const auto run = [&](const std::string& input) {
                return runCommand(
                    "cd " + root.string() + " && echo '" + input + "' | " + kex + " 2>&1");
            };
            const auto date = run("Date.now");
            const auto dateTime = run("DateTime.now");
            const auto file = run("FS.File.exists?(\"lib/first.kex\")");
            std::filesystem::remove_all(root);
            assertTrue(date.find(": Date.Date") != std::string::npos, "Date.now: " + date);
            assertTrue(
                dateTime.find(": DateTime.DateTime") != std::string::npos,
                "DateTime.now: " + dateTime);
            assertTrue(file.find("=> true : Bool") != std::string::npos, "File: " + file);
        });

        // With no lib/ or src/ the working directory is the root: a module the
        // REPL does not know is unknown, without a search through all of it. In
        // a project the search still names the misplaced file.
        it("searches a project, and no bare directory, for a misplaced module", [kex]() {
            const auto root = std::filesystem::temp_directory_path() /
                              ("kex_repl_misplaced_" + std::to_string(::getpid()));
            std::filesystem::create_directories(root / "bare");
            std::filesystem::create_directories(root / "project" / "lib");
            std::ofstream(root / "bare" / "other.kex") << "module Misplaced\n";
            std::ofstream(root / "project" / "lib" / "other.kex") << "module Misplaced\n";
            for (const auto* flags : {"", " -i"}) {
                const auto run = [&](const std::string& directory) {
                    return runCommand(
                        "cd " + (root / directory).string() + " && echo 'Misplaced.go' | " + kex +
                        flags + " 2>&1");
                };
                const auto bare = run("bare");
                const auto project = run("project");
                assertTrue(bare.find("unknown module `Misplaced`") != std::string::npos, bare);
                assertTrue(project.find("[KEXEM-0011]") != std::string::npos, project);
            }
            std::filesystem::remove_all(root);
        });

        // Opening a named pipe nothing writes to never returns, so a Tab that
        // waits for the files below the working directory is never answered: not
        // for the modules it offers, nor to check the receiver.
        it("answers Tab without reading the files below the working directory", []() {
            const auto root = std::filesystem::temp_directory_path() /
                              ("kex_repl_tab_" + std::to_string(::getpid()));
            std::filesystem::create_directories(root);
            assertEqual(mkfifo((root / "endless.kex").c_str(), 0600), 0);
            const std::string clear = "\x15";
            std::string missing;
            for (const char* flag : {static_cast<const char*>(nullptr), "-i"}) {
                missing += unansweredKeys(
                    root.string(), flag,
                    {{"", "> "},
                     {"\"a\".upp\t", "upperCase"},
                     {clear + "Date.now.yea\t", "Date.now.year"},
                     {clear + "DateTime.now.offs\t", "DateTime.now.offset"},
                     {clear + "Nope.fo\t" + clear + "\"b\".upp\t", "\"b\".upperCase"}});
            }
            std::filesystem::remove_all(root);
            assertTrue(missing.empty(), "not shown: " + missing);
        });

        // Names outside ASCII: the BEAM REPL found a binding's name with an
        // ASCII-only scan, so `let árvíz = 2` lost its name ("Unexpected
        // token: )"); `let Φ = 1.618` showed the constant's function on both;
        // and `名前` reached erlc as a variable no name may start with.
        it("binds and shows names written outside ASCII in both REPLs", [kex, init]() {
            const auto names = init(
                "names",
                "let árvíztűrő = \"tükörfúrógép\"\nvar ő = 1\nő = ő + 1\nlet 名前 = ő + 1\n"
                "let Φ = 1.618\nIO.printLine(\"${árvíztűrő} ${ő} ${名前} ${Φ}\")\n");
            for (const std::string repl : {"", " -i"}) {
                auto out = runCommand("echo ':árvíz' | " + kex + repl + names + " 2>&1");
                assertTrue(
                    out.find("tükörfúrógép 2 3 1.618") != std::string::npos,
                    "the bindings did not hold their values (repl'" + repl + "'): " + out);
                assertTrue(
                    out.find("=> :árvíz : Atom") != std::string::npos,
                    "the atom was not shown as written (repl'" + repl + "'): " + out);
            }
        });
    });

    // `--beam-dir`: the BEAM REPL on a compiled program, as `tey console`
    // starts it. Its modules come from their beams and interfaces, from a
    // directory where none of their sources can be found.
    describe("--beam-dir", []() {
        namespace fs = std::filesystem;
        const std::string kex = std::string(KEX_BINARY_PATH) + " --no-colors";
        const auto root =
            fs::temp_directory_path() / ("kex_repl_beam_dir_" + std::to_string(::getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "src" / "shapes");
        fs::create_directories(root / "elsewhere");
        std::ofstream(root / "src" / "shapes" / "area.kex")
            << "module Shapes.Area\n\n"
               "record Square do\n  side : Integer\nend\n\n"
               "type Shape = Circle(Integer) | Box(Square)\n\n"
               "let of(shape: Shape) -> Integer do\n"
               "  match shape do\n"
               "    Circle(r) => 3 * r * r\n"
               "    Box(square) => square.side * square.side\n"
               "  end\n"
               "end\n\n"
               "foul stamped(n: Integer) -> Bool = DateTime.epochNanos > n\n";
        std::ofstream(root / "src" / "shapes" / "reflect.kex")
            << "module Shapes.Reflect\n\nbuilt : Type<T> -> {String: Any} -> T or! String\n"
               "let built(kind, values) = Type.of(kind).construct(values)\n";
        std::ofstream(root / "src" / "shapes" / "catalog.kex")
            << "module Shapes.Catalog\n\nusing Shapes.Area, only: [Square]\n\n"
               "let square -> Square or! String = Shapes.Reflect.built(Square, { \"side\": 4 })\n";
        std::ofstream(root / "src" / "main.kex")
            << "using Shapes.Area\nusing Shapes.Catalog\n\nmain do\n  "
               "IO.printLine(Shapes.Area.of(Box(Square { side: 2 "
               "})))\nend\n";
        const auto built = (root / "ebin").string();
        runCommand(
            "cd " + root.string() + " && " + kex + " -q -c -o " + built + " src/main.kex 2>&1");
        const auto inElsewhere = "cd " + (root / "elsewhere").string() + " && ";

        it("uses the program's records, variants and functions", [=]() {
            auto out = runCommand(
                inElsewhere + kex + " --beam-dir " + built +
                " -e 'IO.printLine(Shapes.Area.of(Shapes.Area.Box(Shapes.Area.Square { side: 3 "
                "})))'"
                " -e 'IO.printLine(Shapes.Area.of(Shapes.Area.Circle(1)))' 2>&1; echo "
                "\"status=$?\"");
            assertTrue(
                out.find("9\n3\nstatus=0") != std::string::npos,
                "the compiled module was not usable: " + out);
        });

        it("runs what the program compiled in, opt-in modules included", [=]() {
            auto out = runCommand(
                inElsewhere + kex + " --beam-dir " + built +
                " -e 'IO.printLine(Shapes.Area.stamped(0))' 2>&1; echo \"status=$?\"");
            assertTrue(
                out.find("true\nstatus=0") != std::string::npos,
                "DateTime, which the program uses, was not there: " + out);
        });

        // Each Tab read the used modules' sources and checked them again.
        it("completes from what the program compiled, not from its sources", [=]() {
            const auto area = root / "src" / "shapes" / "area.kex";
            const auto aside = root / "area.kex.completed";
            fs::rename(area, aside);
            std::ofstream(area) << "module Shapes.Area\n\nlet onlyInSource(n: Integer) = n\n";
            std::ofstream(root / "complete.txt") << "using Shapes.Area\n"
                                                    "let square = Square { side: 2 }\n"
                                                    "/complete stam\n"
                                                    "/complete square.si\n"
                                                    "/complete Shapes.Area.\n"
                                                    "/complete onlyIn\n";
            auto out = runCommand(
                "cd " + (root / "src").string() + " && " + kex + " --beam-dir " + built +
                " < ../complete.txt 2>&1");
            fs::rename(aside, area);
            for (const auto* expected :
                 {"  stamped\n", "  square.side\n", "  Shapes.Area.of\n", "  Shapes.Area.stamped\n",
                  "(no completions for \"onlyIn\")"}) {
                assertTrue(out.find(expected) != std::string::npos, out);
            }
        });

        // From beside its sources, as `tey console` runs: `using` read the
        // module's file again, where a qualified name took it as compiled.
        it("takes a module named by `using` as compiled",
           [=]() {
               const auto area = root / "src" / "shapes" / "area.kex";
               const auto aside = root / "area.kex.aside";
               fs::rename(area, aside);
               std::ofstream(area)
                   << "module Shapes.Area\n\nlet of(shape: String) -> String = shape\n";
               auto out = runCommand(
                   "cd " + (root / "src").string() + " && " + kex + " --beam-dir " + built +
                   " -e 'using Shapes.Area' -e 'IO.printLine(of(Circle(1)))' 2>&1; echo "
                   "\"status=$?\"");
               fs::rename(aside, area);
               assertTrue(
                   out.find("3\nstatus=0") != std::string::npos,
                   "the module was read from its source: " + out);
           });

        // `Regex` and `DateTime` both use library modules the program
        // carries: compiling them a second time was refused as ambiguous
        // (kexhq/kex#1664).
        it("takes a library module the program does not use", [=]() {
            auto out = runCommand(
                inElsewhere + kex + " --beam-dir " + built +
                " -e 'using Regex' -e 'IO.printLine(Shapes.Area.stamped(0))' 2>&1; echo "
                "\"status=$?\"");
            assertTrue(
                out.find("ambiguous") == std::string::npos &&
                    out.find("true\nstatus=0") != std::string::npos,
                "Regex could not be used beside the program's modules: " + out);
        });

        // The VM loads a module as something first calls into it, and a type
        // passed by name calls nothing: `all(as: Organization)` answered
        // "not a record type" until the prompt had used Organization's module.
        it("knows a record passed by its name before its module is called", [=]() {
            auto out = runCommand(
                inElsewhere + kex + " --beam-dir " + built +
                " -e 'IO.inspect(Shapes.Catalog.square)' 2>&1; echo \"status=$?\"");
            assertTrue(
                out.find("Ok(") != std::string::npos && out.find("side: 4") != std::string::npos &&
                    out.find("status=0") != std::string::npos,
                "the record's module was not loaded for its name: " + out);
        });

        it("refuses a directory that is not there", [kex]() {
            auto out =
                runCommand(kex + " --beam-dir /no/such/ebin -e '1' 2>&1; echo \"status=$?\"");
            assertTrue(
                out.find("no such directory") != std::string::npos &&
                    out.find("status=1") != std::string::npos,
                "expected --beam-dir to refuse a missing directory: " + out);
        });

        it("refuses a file or the tree-walk REPL", [=]() {
            for (const std::string other : {" src/main.kex", " -i"}) {
                auto out = runCommand(
                    "cd " + root.string() + " && " + kex + " --beam-dir " + built + other +
                    " </dev/null 2>&1; echo \"status=$?\"");
                assertTrue(
                    out.find("--beam-dir starts the BEAM REPL") != std::string::npos &&
                        out.find("status=1") != std::string::npos,
                    "expected --beam-dir to be refused with" + other + ": " + out);
            }
        });
    });

    // Compile-time expansion is what a file run gets before anything else
    // sees the program; the REPL skipped it, so `Kex.embed` reached run time
    // as "Undefined function: Kex.embed" (kexhq/kex#543). An input has no
    // file, so the embedded paths here are absolute.
    describe("compile-time expansion in the REPL", []() {
        const auto views =
            std::filesystem::temp_directory_path() / ("kex_repl_embed_" + std::to_string(getpid()));
        std::filesystem::create_directories(views);
        std::ofstream(views / "hello.ket") << "---\nparams: [who: String]\n---\nHi <%= who %>";
        std::ofstream(views / "bye.ket") << "---\nparams: [who: String]\n---\nBye <%= who %>";
        const auto dir = views.string();
        const auto input = "let greet = Template.text(Kex.embed(\"" + dir +
                           "/hello.ket\"))\n"
                           "greet(\"Ann\")\n"
                           "let render(name: String, who: String) -> String = "
                           "Template.text(Kex.embed(\"" +
                           dir +
                           "/${name}.ket\"))(who)\n"
                           "render(\"bye\", \"Bo\")\n"
                           "compiled do\n"
                           "  [\"hello\"].each do |name|\n"
                           "    let %name(who: String) -> String = "
                           "Template.text(Kex.embed(\"" +
                           dir +
                           "/${name}.ket\"))(who)\n"
                           "  end\n"
                           "end\n"
                           "hello(\"Cy\")\n";

        it("embeds, renders and generates in both REPLs", [input]() {
            for (const auto& out : {runRepl(input), runBeamRepl(input)}) {
                assertTrue(
                    out.find("\"Hi Ann\"") != std::string::npos,
                    "expected the embedded template, got: " + out);
                assertTrue(
                    out.find("\"Bye Bo\"") != std::string::npos,
                    "a later input reused an earlier template: " + out);
                assertTrue(
                    out.find("\"Hi Cy\"") != std::string::npos,
                    "expected the compiled do block to generate: " + out);
                assertTrue(out.find("error") == std::string::npos, "unexpected error: " + out);
            }
        });
    });

    return runAll();
}
