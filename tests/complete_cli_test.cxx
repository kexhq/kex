// `kex --complete PREFIX`: the completions shell completion reads, one per
// line, each the whole prefix as completed. The prefix is checked as the
// REPL checks a line, so a receiver is what the checker resolves it to.
#include "test.hxx"
#include <array>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

using namespace test;

namespace {

auto runKex(const std::string& args, bool withErrors = false) -> std::string {
    std::string cmd =
        std::string(KEX_BINARY_PATH) + " " + args + (withErrors ? " 2>&1" : " 2>/dev/null");
    std::string result;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        return result;
    }
    std::array<char, 4096> buf;
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0) {
        result.append(buf.data(), n);
    }
    pclose(pipe);
    return result;
}

auto completions(const std::string& prefix) -> std::vector<std::string> {
    std::istringstream lines(runKex("--complete '" + prefix + "'"));
    std::vector<std::string> result;
    for (std::string line; std::getline(lines, line);) {
        result.push_back(line);
    }
    return result;
}

auto offers(const std::vector<std::string>& matches, const std::string& match) -> bool {
    for (const auto& each : matches) {
        if (each == match) {
            return true;
        }
    }
    return false;
}

} // namespace

int main() {
    describe("kex --complete", []() {
        it("offers a type's functions and its module's members after its name", []() {
            const auto matches = completions("Rational.");
            assertTrue(offers(matches, "Rational.of"));
            assertTrue(offers(matches, "Rational.ZERO"));
            assertTrue(offers(matches, "Rational.floor"));
        });

        it("offers none of Type's own functions after a type's name", []() {
            const auto matches = completions("Rational.");
            assertFalse(offers(matches, "Rational.fields"));
            assertFalse(offers(matches, "Rational.adt?"));
        });

        it("filters a half-typed member", []() {
            const auto matches = completions("Rational.f");
            assertTrue(offers(matches, "Rational.floor"));
            assertFalse(offers(matches, "Rational.ZERO"));
        });

        it("completes a module's functions",
           []() { assertTrue(offers(completions("IO.pri"), "IO.printLine")); });

        it("completes a literal's functions",
           []() { assertTrue(offers(completions("[1, 2].ma"), "[1, 2].map")); });

        it("completes a bare name", []() { assertTrue(offers(completions("Ratio"), "Rational")); });
    });
    return runAll();
}
