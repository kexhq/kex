// A named function passed to one a `using` brings in from another module of
// the program: it is typed from that function's parameters, as a block is, in
// a run on BEAM (the module compiled apart), a run in the walker and a check.
//
// - where the module's function takes any container (`F is Applicable`), the
//   container comes from the function passed;
// - a function that hands its own container to the module's passes it on;
// - a function that does not take what it would be given is refused.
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

const char* const HELPER = R"KEX(module Helper

let across(F is Applicable => xs: [A], f: A -> F<B>) -> F<[B]> do
  return xs.reduce(F.wrap([])) do |gathered, x|
    gathered.mapWith(f(x)) { |done, item| done + [item] }
  end
end

let each2(xs: [A], f: A -> B) -> [B] = xs.map(f)
)KEX";

const char* const ACROSS = R"KEX(using Helper, only: [across]

let small(n: Integer) -> Integer or! String = n < 5 then Ok(n) else Error("big")

main do
  IO.printLine(across([1, 2], ~small).inspected)
  IO.printLine([1, 9].across(~small).inspected)
end
)KEX";

const char* const HANDED_ON =
    R"KEX(let outer(F is Applicable => xs: [A], f: A -> F<B>) -> F<[B]> = Helper.across(xs, f)

let small(n: Integer) -> Integer or! String = n < 5 then Ok(n) else Error("big")

main do
  IO.printLine(outer([1, 2], ~small).inspected)
  IO.printLine(outer([1, 9], ~small).inspected)
end
)KEX";

const char* const WRONG = R"KEX(using Helper

let shout(s: String) -> String = s.upperCase

main do
  IO.printLine(each2([1, 2], ~shout))
end
)KEX";

struct Project {
    std::filesystem::path root;

    Project() {
        char path[] = "/tmp/kex_imported_callback_XXXXXX";
        root = mkdtemp(path);
        write("helper.kex", HELPER);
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

auto prints(const std::string& mode, const char* program, const std::string& expected) -> void {
    const auto [status, text] = Project().run(mode, program);
    assertTrue(status == 0, "the program failed: " + text);
    assertTrue(text == expected, "unexpected output: " + text);
}

} // namespace

int main() {
    describe("a named function passed to another module's function", []() {
        for (const std::string mode : {"", "-R"}) {
            const auto backend = mode.empty() ? std::string(" on BEAM") : " in the walker";
            it("gives the container it answers in" + backend,
               [mode]() { prints(mode, ACROSS, "Ok([1, 2])\nError(\"big\")\n"); });
            it("keeps the container through a function that hands it on" + backend,
               [mode]() { prints(mode, HANDED_ON, "Ok([1, 2])\nError(\"big\")\n"); });
        }
        for (const std::string mode : {"", "-R", "--check"}) {
            it("is refused where it does not take the item, with `kex " + mode + "`", [mode]() {
                const auto [status, text] = Project().run(mode, WRONG);
                assertTrue(status != 0, "the program was accepted: " + text);
                assertTrue(
                    text.find("`shout` expects argument 1 to be String, but got Integer") !=
                        std::string::npos,
                    "not the expected error: " + text);
            });
        }
    });
    return runAll();
}
