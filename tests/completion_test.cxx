#include "test.hxx"
#include "workspace_index.hxx"
#include "../src/lsp/workspace.hxx"
#include "../src/semantic/analyzer.hxx"
#include "../src/common/completion.hxx"
#include "../src/common/prelude_interfaces.hxx"
#include "../src/semantic/completion_at.hxx"
#include "../src/lexer/lexer.hxx"
#include "../src/parser/parser.hxx"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>

using namespace test;
using kex::lsp::Workspace;

static auto makePreludeDb() -> Workspace {
    Workspace db;
    std::filesystem::path dir = "src/stdlib";
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().extension() != ".kex") {
            continue;
        }
        std::ifstream f(entry.path());
        std::ostringstream ss;
        ss << f.rdbuf();
        db.updateFile(entry.path().string(), ss.str());
    }
    return db;
}

static auto interfaces() -> const kex::semantic::ImportedInterfaces& {
#ifdef KEX_RUNTIME_BEAM_DIR
    return kex::preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
#else
    static const kex::semantic::ImportedInterfaces none;
    return none;
#endif
}

// The names every completion offers: the stdlib sources', read once.
static auto preludeSymbols() -> const std::vector<kex::semantic::SymbolInfo>& {
    static const auto symbols = [] {
        std::vector<std::string> paths;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator("src/stdlib", ec)) {
            if (entry.path().extension() == ".kex") {
                paths.push_back(entry.path().string());
            }
        }
        return kex::semantic::symbolsOfFiles(paths, {});
    }();
    return symbols;
}

// A buffer checked for completion: parsed and analyzed, its names checked.
static auto checkSource(const std::string& path, const std::string& source)
    -> std::optional<kex::semantic::CheckedSource> {
    auto program = std::make_shared<kex::ast::Program>();
    kex::Lexer lexer(source, path);
    kex::Parser parser(lexer.tokenizeAll(), path);
    *program = parser.parseProgram();
    auto analyzer = std::make_shared<kex::semantic::Analyzer>(&interfaces());
    analyzer->setEntryFiles({path});
    analyzer->setIndexesNames(true);
    analyzer->analyze(*program);
    return kex::semantic::CheckedSource{program, analyzer, nullptr};
}

// What the editor and the REPL offer at the `<|>` in `marked`.
static auto completeAt(const std::string& marked) -> std::vector<std::string> {
    const auto cursor = marked.find("<|>");
    auto source = marked;
    source.erase(cursor, 3);
    return kex::semantic::completeAt(
               preludeSymbols(), checkSource, "<completion>", source, cursor, &interfaces())
        .matches;
}

static auto has(const std::vector<std::string>& v, const std::string& s) -> bool {
    return std::find(v.begin(), v.end(), s) != v.end();
}

// Simulates the full completion pipeline: resolveCompletionQuery + DB lookup +
// rewriteCompletions — returning what readline would actually insert.
static auto simulate(Workspace& db, const std::string& linebuf, int start, const char* text)
    -> std::vector<std::string> {
    auto cq = kex::resolveCompletionQuery(linebuf.c_str(), start, text);
    auto raw = db.completionsFor(cq.dbQuery);
    return kex::rewriteCompletions(std::move(raw), cq.rewriteFrom, cq.rewriteTo);
}

int main() {
    // ── qualifierFromBefore ─────────────────────────────────────────────────
    describe("qualifierFromBefore", []() {
        it("identifier maps to itself", []() {
            assertEqual(kex::qualifierFromBefore("IO"), std::string("IO"));
            assertEqual(kex::qualifierFromBefore("Math"), std::string("Math"));
        });
        it("list literal maps to List", []() {
            assertEqual(kex::qualifierFromBefore("[1,2,3]"), std::string("List"));
            assertEqual(kex::qualifierFromBefore("]"), std::string("List"));
        });
        it("integer literal maps to Integer", []() {
            assertEqual(kex::qualifierFromBefore("42"), std::string("Integer"));
            assertEqual(kex::qualifierFromBefore("0"), std::string("Integer"));
        });
        it("char literal maps to Char",
           []() { assertEqual(kex::qualifierFromBefore("'a'"), std::string("Char")); });
        it("string literal maps to String",
           []() { assertEqual(kex::qualifierFromBefore("\"hi\""), std::string("String")); });
    });

    // ── resolveCompletionQuery ──────────────────────────────────────────────
    describe("resolveCompletionQuery", []() {
        it("no dot — passthrough, no rewrite", []() {
            auto cq = kex::resolveCompletionQuery("pri", 0, "pri");
            assertEqual(cq.dbQuery, std::string("pri"));
            assertEqual(cq.rewriteFrom, std::string(""));
            assertEqual(cq.rewriteTo, std::string(""));
        });

        // ── Case A: readline split on '.' ──────────────────────────────────
        it("A: identifier split — IO. text=''", []() {
            auto cq = kex::resolveCompletionQuery("IO.", 3, "");
            assertEqual(cq.dbQuery, std::string("IO."));
            assertEqual(cq.rewriteFrom, std::string("IO."));
            assertEqual(cq.rewriteTo, std::string(""));
        });
        it("A: identifier split — IO.pr text='pr'", []() {
            auto cq = kex::resolveCompletionQuery("IO.pr", 3, "pr");
            assertEqual(cq.dbQuery, std::string("IO.pr"));
            assertEqual(cq.rewriteFrom, std::string("IO."));
            assertEqual(cq.rewriteTo, std::string(""));
        });
        it("A: list literal split — [1,2,3]. text=''", []() {
            auto cq = kex::resolveCompletionQuery("[1,2,3].", 8, "");
            assertEqual(cq.dbQuery, std::string("List."));
            assertEqual(cq.rewriteFrom, std::string("List."));
            assertEqual(cq.rewriteTo, std::string(""));
        });
        it("A: list literal split — [1,2,3].ma text='ma'", []() {
            auto cq = kex::resolveCompletionQuery("[1,2,3].ma", 8, "ma");
            assertEqual(cq.dbQuery, std::string("List.ma"));
            assertEqual(cq.rewriteFrom, std::string("List."));
            assertEqual(cq.rewriteTo, std::string(""));
        });

        // ── Case B: readline did NOT split ─────────────────────────────────
        it("B: full IO.pr text='IO.pr' start=0 — no rewrite (identifier)", []() {
            auto cq = kex::resolveCompletionQuery("IO.pr", 0, "IO.pr");
            assertEqual(cq.dbQuery, std::string("IO.pr"));
            assertEqual(cq.rewriteFrom, std::string("IO."));
            assertEqual(cq.rewriteTo, std::string("IO.")); // identity rewrite
        });
        it("B: list literal [1,2,3]. text='[1,2,3].' start=0", []() {
            auto cq = kex::resolveCompletionQuery("[1,2,3].", 0, "[1,2,3].");
            assertEqual(cq.dbQuery, std::string("List."));
            assertEqual(cq.rewriteFrom, std::string("List."));
            assertEqual(cq.rewriteTo, std::string("[1,2,3]."));
        });
        it("B: list literal with member [1,2,3].ma text='[1,2,3].ma' start=0", []() {
            auto cq = kex::resolveCompletionQuery("[1,2,3].ma", 0, "[1,2,3].ma");
            assertEqual(cq.dbQuery, std::string("List.ma"));
            assertEqual(cq.rewriteFrom, std::string("List."));
            assertEqual(cq.rewriteTo, std::string("[1,2,3]."));
        });
        it("B: integer literal 23. text='23.' start=0", []() {
            auto cq = kex::resolveCompletionQuery("23.", 0, "23.");
            assertEqual(cq.dbQuery, std::string("Integer."));
            assertEqual(cq.rewriteFrom, std::string("Integer."));
            assertEqual(cq.rewriteTo, std::string("23."));
        });
        it("B: char literal 's'. text=\"'s'.\" start=0", []() {
            auto cq = kex::resolveCompletionQuery("'s'.", 0, "'s'.");
            assertEqual(cq.dbQuery, std::string("Char."));
            assertEqual(cq.rewriteFrom, std::string("Char."));
            assertEqual(cq.rewriteTo, std::string("'s'."));
        });
        it("B: identifier in expression — 'foo + Math.s' text='Math.s' start=6", []() {
            // readline did not split: text is "Math.s", start=6 (after space)
            auto cq = kex::resolveCompletionQuery("foo + Math.s", 6, "Math.s");
            assertEqual(cq.dbQuery, std::string("Math.s"));
            assertEqual(cq.rewriteFrom, std::string("Math."));
            assertEqual(cq.rewriteTo, std::string("Math."));
        });
    });

    // ── rewriteCompletions ──────────────────────────────────────────────────
    describe("rewriteCompletions", []() {
        it("strip only (rewriteTo empty)", []() {
            auto r = kex::rewriteCompletions({"IO.print", "IO.printLine"}, "IO.", "");
            assertTrue(has(r, "print"));
            assertTrue(has(r, "printLine"));
            assertTrue(!has(r, "IO.print"));
        });
        it("identity rewrite (from == to) — no change", []() {
            auto r = kex::rewriteCompletions({"IO.print"}, "IO.", "IO.");
            assertTrue(has(r, "IO.print"));
        });
        it("non-identifier prefix rewrite", []() {
            auto r = kex::rewriteCompletions({"List.map", "List.filter"}, "List.", "[1,2,3].");
            assertTrue(has(r, "[1,2,3].map"));
            assertTrue(has(r, "[1,2,3].filter"));
            assertTrue(!has(r, "List.map"));
        });
        it("empty rewriteFrom — passthrough", []() {
            auto r = kex::rewriteCompletions({"print", "printLine"}, "", "");
            assertTrue(has(r, "print"));
            assertTrue(has(r, "printLine"));
        });
    });

    // ── completeAt: receivers typed by analysis ───────────────────────────
    describe("completeAt", []() {
        it("types a variable from its binding", []() {
            auto r = completeAt("main do\n  let s = \"x\"\n  s.upp<|>\nend\n");
            assertTrue(has(r, "upperCase"), "String member missing");
        });
        it("types a call result", []() {
            auto r = completeAt("let words() = [\"a\"]\nmain do\n  words().ma<|>\nend\n");
            assertTrue(has(r, "map"), "List member missing");
        });
        it("types a chain", []() {
            auto r = completeAt("main do\n  [1, 2].map { |x| x + 1 }.fil<|>\nend\n");
            assertTrue(has(r, "filter"), "List member missing");
        });
        it("types a lambda parameter", []() {
            auto r = completeAt("main do\n  [\"a\"].map { |w| w.upp<|> }\nend\n");
            assertTrue(has(r, "upperCase"), "String member missing");
        });
        it("types a lambda parameter on a half-typed line", []() {
            const std::string line = "  [\"a\"].map { |w| w.";
            auto source =
                "main do\n" + line + "<|>" + kex::semantic::completionClosers(line) + "\nend\n";
            auto r = completeAt(source);
            assertTrue(has(r, "upperCase"), "String member missing");
        });
        it("types a literal", []() {
            auto r = completeAt("main do\n  [1, 2, 3].<|>\nend\n");
            assertTrue(has(r, "map") && has(r, "count"), "List members missing");
        });
        it("types an index as the value it answers, not the list", []() {
            const std::string xs = "main do\n  let xs = [[\"a\"], [\"b\"]]\n  ";
            const auto indexed = completeAt(xs + "xs[0].<|>\nend\n");
            assertTrue(has(indexed, "or") && !has(indexed, "sortBy"), "not an optional's members");
            const auto twice = completeAt(xs + "xs[0].or([])[0].<|>\nend\n");
            assertTrue(has(twice, "or") && !has(twice, "sortBy"), "not an optional's members");
            const auto literal = completeAt("main do\n  [1, 2][0].<|>\nend\n");
            assertTrue(has(literal, "or") && !has(literal, "sortBy"), "not an optional's members");
        });
        it("types a tuple", []() {
            const auto r = completeAt("main do\n  let t = (1, \"a\")\n  t.<|>\nend\n");
            assertTrue(has(r, "items") && !has(r, "sortBy"), "Tuple member missing");
        });
        it("types a make-block parameter", []() {
            auto db = makePreludeDb();
            auto r = completeAt(
                "make String do\n"
                "  let shout(s: String) -> String = s.upp<|>\n"
                "end\n");
            assertTrue(has(r, "upperCase"), "String member missing");
        });
        it("falls back to module paths", []() {
            auto r = completeAt("main do\n  IO.pr<|>\nend\n");
            assertTrue(has(r, "printLine"), "IO member missing");
        });
        it("offers a type's functions and its module's members together", []() {
            // `Rational.from` is the nested module `Rational.Rational`'s, and
            // `Rational.floor` the type's: a type before a dot offers both.
            auto r = completeAt("main do\n  Rational.<|>\nend\n");
            assertTrue(has(r, "from") && has(r, "parse"), "module function missing");
            assertTrue(has(r, "ZERO") && has(r, "ONE"), "module constant missing");
            assertTrue(has(r, "floor") && has(r, "abs"), "type function missing");
            assertFalse(has(r, "+") || has(r, "*"), "operator offered after a type");
            auto f = completeAt("main do\n  Rational.f<|>\nend\n");
            assertTrue(has(f, "from") && has(f, "floor"), "prefix lost a member");
        });
        it("offers a local type's module beside its make functions", []() {
            auto r = completeAt(
                "record Box do\n  size : Integer\nend\n"
                "module Box do\n  let empty -> Box = Box { size: 0 }\nend\n"
                "make Box do\n  let grown -> Box = Box { size: @size + 1 }\nend\n"
                "main do\n  Box.<|>\nend\n");
            assertTrue(has(r, "empty"), "module function missing");
            assertTrue(has(r, "grown"), "make function missing");
        });
        it("offers bindings in scope for a bare name", []() {
            auto r = completeAt("main do\n  let localValue = 1\n  loc<|>\nend\n");
            assertTrue(has(r, "localValue"), "local binding missing");
        });
    });

    describe("completionClosers", []() {
        it("closes delimiters and blocks in order", []() {
            assertEqual(kex::semantic::completionClosers("xs.map { |x| f(x"), std::string(")}"));
            assertEqual(
                kex::semantic::completionClosers("make String do\n  [1, \"]\""),
                std::string("]\nend"));
            assertEqual(kex::semantic::completionClosers("f(1) do end"), std::string(""));
        });
    });

    // ── full pipeline (DB + query resolution + rewrite) ────────────────────
    describe("Completion pipeline — prelude", []() {
        it("IO. split at dot (A) — returns bare member names", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "IO.", 3, "");
            assertTrue(!r.empty());
            assertTrue(has(r, "printLine"));
            assertTrue(has(r, "print"));
            assertTrue(!has(r, "IO.printLine"));
        });
        it("IO.pr split at dot (A) — filtered bare member names", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "IO.pr", 3, "pr");
            assertTrue(has(r, "print"));
            assertTrue(has(r, "printLine"));
            assertTrue(!has(r, "inspect"));
        });
        it("IO.pr not split (B) — qualified completions returned as-is", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "IO.pr", 0, "IO.pr");
            assertTrue(has(r, "IO.print"));
            assertTrue(has(r, "IO.printLine"));
        });
        it("Math. not split (B) — math members with Math. prefix", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "Math.", 0, "Math.");
            assertTrue(has(r, "Math.cos"));
            assertTrue(has(r, "Math.sin"));
        });
        it("String. not split (B) — string members", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "String.", 0, "String.");
            assertTrue(has(r, "String.count"));
            assertTrue(has(r, "String.empty?"));
        });
        it("[1,2,3]. not split (B) — list members rewritten with literal prefix", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "[1,2,3].", 0, "[1,2,3].");
            assertTrue(!r.empty());
            assertTrue(has(r, "[1,2,3].map"));
            assertTrue(has(r, "[1,2,3].filter"));
            assertTrue(has(r, "[1,2,3].count"));
            assertTrue(!has(r, "List.map"));
            assertTrue(!has(r, "map"));
        });
        it("[1,2,3].ma not split (B) — filtered with literal prefix", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "[1,2,3].ma", 0, "[1,2,3].ma");
            assertTrue(has(r, "[1,2,3].map"));
            assertTrue(!has(r, "[1,2,3].filter"));
        });
        it("[1,2,3].ma split at dot (A) — bare member name", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "[1,2,3].ma", 8, "ma");
            assertTrue(has(r, "map"));
            assertTrue(!has(r, "[1,2,3].map"));
            assertTrue(!has(r, "List.map"));
        });
        it("FS.File. — canonical filesystem module functions", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "FS.File.", 0, "FS.File.");
            assertTrue(has(r, "FS.File.read"));
            assertTrue(has(r, "FS.File.write"));
            assertTrue(has(r, "FS.File.exists?"));
        });
        it("File. — removed top-level filesystem module", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "File.", 0, "File.");
            assertTrue(!has(r, "File.read"));
            assertTrue(!has(r, "File.write"));
            assertTrue(!has(r, "File.open"));
        });
        it("23. not split (B) — integer functions rewritten with literal prefix", []() {
            auto db = makePreludeDb();
            auto r = simulate(db, "23.", 0, "23.");
            // Integer make-block functions, prefixed with "23."
            for (const auto& s : r) {
                assertTrue(s.rfind("23.", 0) == 0);
            }
        });
        it("top-level bare prefix — global names", []() {
            auto db = makePreludeDb();
            // Module-scoped and make-scoped names are not bare completions;
            // only truly top-level symbols (modules, types, traits) match.
            auto r = simulate(db, "fil", 0, "fil");
            assertTrue(!has(r, "filter"));
            auto r2 = simulate(db, "List.fil", 0, "List.fil");
            assertTrue(has(r2, "List.filter"));
        });
        it("user-defined function after updateFile", []() {
            auto db = makePreludeDb();
            db.updateFile("<repl>", "let myFunc(x) = x + 1\n");
            auto r = simulate(db, "myF", 0, "myF");
            assertTrue(has(r, "myFunc"));
        });
        it("make String user function shows as String member", []() {
            auto db = makePreludeDb();
            db.updateFile(
                "<repl>", "make String do\n"
                          "  let capitalize(s) = s\n"
                          "end\n");
            auto r = simulate(db, "String.", 0, "String.");
            assertTrue(has(r, "String.capitalize"));
        });
        it("accumulated REPL updates keep all definitions", []() {
            auto db = makePreludeDb();
            // Simulate two separate REPL inputs accumulated
            std::string accum = "let foo(x) = x\n"
                                "make String do\n"
                                "  let shout(s) = s\n"
                                "end\n";
            db.updateFile("<repl>", accum);
            auto r1 = simulate(db, "fo", 0, "fo");
            assertTrue(has(r1, "foo"));
            auto r2 = simulate(db, "String.sh", 0, "String.sh");
            assertTrue(has(r2, "String.shout"));
        });
        it("offers a module's own members, not its types' fields", []() {
            auto db = makePreludeDb();
            // `Kex` declares the constant VERSION and the record Version.
            // The record's FIELDS and its make-block functions are members of
            // Version, not of Kex — they carry the declaring module only
            // incidentally, and used to leak here.
            auto members = simulate(db, "Kex.", 0, "Kex.");
            assertTrue(has(members, "Kex.VERSION"), "VERSION missing");
            for (const auto& leaked :
                 {"Kex.major", "Kex.minor", "Kex.patch", "Kex.revision", "Kex.number",
                  "Kex.tuple"}) {
                assertTrue(!has(members, leaked), std::string("leaked into the module: ") + leaked);
            }

            // They still complete where they belong.
            auto fields = simulate(db, "Version.", 0, "Version.");
            assertTrue(has(fields, "Version.major"), "Version.major missing");
            assertTrue(has(fields, "Version.number"), "Version.number missing");
        });
        it("replaces module exports safely when an editor updates a file", []() {
            Workspace db;
            const std::string path = "/tmp/kex-lsp-reload.kex";
            db.updateFile(
                path, "module Old do\n"
                      "  let alpha() = 1\n"
                      "end\n");
            assertTrue(has(db.completionsFor("Old.al"), "Old.alpha"));

            db.updateFile(
                path, "module New do\n"
                      "  let beta() = 2\n"
                      "end\n");
            assertTrue(
                db.completionsFor("Old.al").empty(),
                "stale module export survived an in-memory update");
            assertTrue(has(db.completionsFor("New.be"), "New.beta"));
        });
        it("offers lexical bindings at the requested editor position", []() {
            Workspace db;
            const std::string path = "/tmp/kex-lsp-scope.kex";
            db.updateFile(
                path, "main do\n"
                      "  let localValue = 1\n"
                      "  localValue\n"
                      "end\n");
            resolveTogether(db, {path});
            auto matches = db.completionsAt(path, 3, 7, "loc");
            assertTrue(
                has(matches, "localValue"), "position-aware completion lost a local let binding");
        });
        it("offers the implicit new binding inside make functions", []() {
            Workspace db;
            const std::string path = "/tmp/kex-lsp-new-scope.kex";
            db.updateFile(
                path, "record User do\n"
                      "  age : Integer\n"
                      "end\n"
                      "make User do\n"
                      "  let birthday -> User do\n"
                      "    new.age = new.age + 1\n"
                      "    new\n"
                      "  end\n"
                      "end\n");
            resolveTogether(db, {path});
            auto matches = db.completionsAt(path, 7, 7, "ne");
            assertTrue(has(matches, "new"), "make completion omitted the implicit new binding");
            assertTrue(
                has(db.completionsFor("User."), "User.age"),
                "record receiver completion omitted its fields");
        });
    });

    return runAll();
}
