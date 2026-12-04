#include "test.hxx"
#include "../src/common/prelude_loader.hxx"
#include "../src/module/resolver.hxx"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>

using namespace test;

int main() {
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path() / "kex-module-resolver-test";
    fs::remove_all(base);
    fs::create_directories(base / "lib/http");
    fs::create_directories(base / "src/http");
    fs::create_directories(base / "prelude");
    fs::create_directories(base / "prelude/extra");
    {
        std::ofstream libFile(base / "lib/http/router.kex");
        libFile << "module Http.Router\n";
        libFile.close();
        std::ofstream srcFile(base / "src/http/router.kex");
        srcFile << "module Http.Router\n";
        srcFile.close();
        std::ofstream containerFile(base / "lib/shop.kex");
        containerFile << "module Shop do\n  module Cart do\n  end\nend\n";
        containerFile.close();
        std::ofstream(base / "prelude/z.kex") << "module Z\n";
        std::ofstream(base / "prelude/a.kex") << "module A\n";
        std::ofstream(base / "prelude/prelude.kex") << "using Z\nusing A\n";
        std::ofstream(base / "prelude/optional.kex") << "module OptionalLibrary\n";
        std::ofstream(base / "prelude/extra/deep.kex") << "module Extra.Deep\n";
        std::ofstream(base / "prelude/ignored.txt") << "not kex\n";
        fs::create_directories(base / "bad_manifest");
        std::ofstream(base / "bad_manifest/prelude.kex")
            << "using Good\nthis is not a manifest entry\n";
        std::ofstream(base / "bad_manifest/good.kex") << "module Good\n";
        fs::create_directories(base / "snake/web");
        std::ofstream(base / "snake/mock_data.kex") << "module MockData\n";
        std::ofstream(base / "snake/web/http_client.kex") << "module Web.HTTPClient\n";
        std::ofstream(base / "snake/plainname.kex") << "module PlainName\n";
        fs::create_directories(base / "numbered/db/migrate");
        std::ofstream(base / "numbered/db/migrate/N0001_create_users.kex")
            << "module DB.Migrate.N0001CreateUsers\n";
        std::ofstream(base / "numbered/db/migrate/n0002_add_names.kex")
            << "module DB.Migrate.N0002AddNames\n";
        fs::create_directories(base / "nested/db");
        std::ofstream(base / "nested/db/schema.kex")
            << "module DB.Schema\n\nmodule Holdings do\nend\n";
        std::ofstream(base / "nested/db.kex") << "module DB\n";
        fs::create_directories(base / "siblings/db");
        std::ofstream(base / "siblings/db/schema.kex") << "module DB.Schema\n";
        std::ofstream(base / "siblings/db/migrate.kex") << "module DB.Migrate\n";
        fs::create_directories(base / "duplicate_manifest");
        std::ofstream(base / "duplicate_manifest/prelude.kex") << "using Good\nusing Good\n";
        std::ofstream(base / "duplicate_manifest/good.kex") << "module Good\n";
        fs::create_directories(base / "tiered/nested");
        std::ofstream(base / "tiered/z.kex") << "module Z\n";
        std::ofstream(base / "tiered/a.kex") << "module A\n";
        std::ofstream(base / "tiered/b.kex") << "module B\n";
        std::ofstream(base / "tiered/nested/c.kex") << "module Nested.C\n";
        std::ofstream(base / "tiered/prelude.kex") << "# The header.\n\n# Tier 0\nusing Z\n"
                                                      "# within a tier\nusing A\n\n"
                                                      "using B\n\n\n# Tier 2\nusing Nested.C\n";
    }

    describe("Module resolver", [&]() {
        it("maps dotted module names and keeps source-root precedence", [&]() {
            kex::module::Resolver resolver({(base / "lib").string(), (base / "src").string()});
            auto resolved = resolver.resolve("Http.Router");
            assertTrue(resolved.has_value());
            assertEqual(resolved->moduleName, std::string("Http.Router"));
            assertEqual(resolved->path, (base / "lib/http/router.kex").string());
            assertEqual(resolved->shadowedPaths.size(), size_t{1});
            assertEqual(resolved->shadowedPaths[0], (base / "src/http/router.kex").string());
        });

        it("resolves a relative module against its enclosing module", [&]() {
            kex::module::Resolver resolver({(base / "lib").string()});
            auto resolved = resolver.resolve("Router", "Http");
            assertTrue(resolved.has_value());
            assertEqual(resolved->moduleName, std::string("Http.Router"));
        });

        it("falls back to a containing module file", [&]() {
            kex::module::Resolver resolver({(base / "lib").string()});
            auto resolved = resolver.resolve("Shop.Cart");
            assertTrue(resolved.has_value());
            assertEqual(resolved->moduleName, std::string("Shop.Cart"));
            assertEqual(resolved->path, (base / "lib/shop.kex").string());
        });

        it("finds a nested module in its nearest enclosing module's file", [&]() {
            // kexhq/kex#454: `module Holdings do` inside db/schema.kex's
            // file-level `DB.Schema` is in that file, not in db.kex.
            kex::module::Resolver resolver({(base / "nested").string()});
            auto resolved = resolver.resolve("DB.Schema.Holdings");
            assertTrue(resolved.has_value());
            assertEqual(resolved->path, (base / "nested/db/schema.kex").string());
        });

        it("never resolves a sibling to the current module's own file", [&]() {
            // `DB.Schema` used in `DB.Migrate`: the relative candidate
            // `DB.Migrate.DB.Schema` must not walk up to db/migrate.kex,
            // which made the module import itself forever.
            kex::module::Resolver resolver({(base / "siblings").string()});
            auto resolved = resolver.resolve("DB.Schema", "DB.Migrate");
            assertTrue(resolved.has_value());
            assertEqual(resolved->moduleName, std::string("DB.Schema"));
            assertEqual(resolved->path, (base / "siblings/db/schema.kex").string());
        });

        it("finds a numbered file written with its capital", [&]() {
            // `module DB.Migrate.N0001CreateUsers` in
            // `db/migrate/N0001_create_users.kex`: the `N` is there because a
            // module name cannot start with a digit, and people write it as
            // a capital. Both lowered spellings miss that file wherever file
            // names are case-sensitive, so the directory built on macOS and
            // failed with "Unknown module" on Linux.
            kex::module::Resolver resolver({(base / "numbered").string()});
            const auto capital = base / "numbered/db/migrate/N0001_create_users.kex";
            auto resolved = resolver.resolve("DB.Migrate.N0001CreateUsers");
            assertTrue(resolved.has_value());
            assertTrue(fs::equivalent(resolved->path, capital));

            // The all-lowercase file name keeps working.
            auto lower = resolver.resolve("DB.Migrate.N0002AddNames");
            assertTrue(lower.has_value());
            assertTrue(
                fs::equivalent(lower->path, base / "numbered/db/migrate/n0002_add_names.kex"));

            // Only a numbered part gets the capital spelling: an ordinary
            // module is still found under its lowered names alone.
            assertFalse(resolver.resolve("DB.Migrate.CreateUsers").has_value());
        });

        it("finds a snake_case file for a CamelCase module name", [&]() {
            // `module MockData` in `src/mock_data.kex`. The resolver only
            // lowercased the name, so the file had to be `mockdata.kex` —
            // and the miss surfaced as every type the module exported being
            // unknown, which reads like a broken module, not a misnamed file.
            kex::module::Resolver resolver({(base / "snake").string()});
            auto resolved = resolver.resolve("MockData");
            assertTrue(resolved.has_value());
            assertEqual(resolved->path, (base / "snake/mock_data.kex").string());

            auto nested = resolver.resolve("Web.HTTPClient");
            assertTrue(nested.has_value());
            assertEqual(nested->path, (base / "snake/web/http_client.kex").string());

            // The run-together spelling still wins where it exists.
            auto exact = resolver.resolve("PlainName");
            assertTrue(exact.has_value());
            assertEqual(exact->path, (base / "snake/plainname.kex").string());
        });

        it("does not source-resolve foreign module namespaces", [&]() {
            kex::module::Resolver resolver({(base / "lib").string()});
            assertTrue(!resolver.resolve("BEAM.gen_server").has_value());
            assertTrue(!resolver.resolve("BEAM.Elixir.Phoenix.Router").has_value());
            assertTrue(kex::module::Resolver::isForeignNamespace("BEAM.net_kernel"));
        });

        it("treats only BEAM. as foreign, never the retired prefixes", [&]() {
            assertTrue(!kex::module::Resolver::isForeignNamespace("Erlang.Lists"));
            assertTrue(!kex::module::Resolver::isForeignNamespace("Elixir.Enum"));
            assertTrue(!kex::module::Resolver::isForeignNamespace("Gleam.Http"));
            assertTrue(!kex::module::Resolver::isForeignNamespace("BEAMS.lists"));
        });
    });

    describe("Prelude source discovery", [&]() {
        it("prefers KEX_STDLIB_DIR and follows its prelude manifest", [&]() {
            std::optional<std::string> previous;
            if (const char* value = std::getenv("KEX_STDLIB_DIR")) {
                previous = value;
            }
            setenv("KEX_STDLIB_DIR", (base / "prelude").c_str(), 1);

            const auto files = kex::preludeSourceFiles();

            if (previous) {
                setenv("KEX_STDLIB_DIR", previous->c_str(), 1);
            } else {
                unsetenv("KEX_STDLIB_DIR");
            }

            assertEqual(files.size(), size_t{2});
            assertEqual(files[0], (base / "prelude/z.kex").string());
            assertEqual(files[1], (base / "prelude/a.kex").string());
        });

        it("discovers nested opt-in stdlib sources recursively", [&]() {
            std::optional<std::string> previous;
            if (const char* value = std::getenv("KEX_STDLIB_DIR")) {
                previous = value;
            }
            setenv("KEX_STDLIB_DIR", (base / "prelude").c_str(), 1);

            const auto files = kex::standardLibrarySourceFiles();
            const auto root = kex::standardLibraryRoot();
            const auto artifact = kex::standardLibraryArtifactSourceFiles();

            if (previous) {
                setenv("KEX_STDLIB_DIR", previous->c_str(), 1);
            } else {
                unsetenv("KEX_STDLIB_DIR");
            }

            assertEqual(files.size(), size_t{2});
            assertEqual(files[0], (base / "prelude/extra/deep.kex").string());
            assertEqual(files[1], (base / "prelude/optional.kex").string());

            // The root is the manifest's directory, not a prelude file's.
            assertTrue(root.has_value());
            assertEqual(root->string(), (base / "prelude").string());
            // A nested opt-in module is compiled into the artifact too.
            const auto optIn = kex::optInStdlibSources(*root);
            assertEqual(optIn.size(), size_t{2});
            assertEqual(optIn[0], (base / "prelude/extra/deep.kex").string());
            assertEqual(artifact.size(), size_t{4});
            assertEqual(artifact[0], (base / "prelude/z.kex").string());
            assertEqual(artifact[1], (base / "prelude/a.kex").string());
            assertEqual(artifact[2], (base / "prelude/extra/deep.kex").string());
            assertEqual(artifact[3], (base / "prelude/optional.kex").string());
        });

        it("reads compilation tiers from the manifest", [&]() {
            const auto tiers = kex::preludeTiersFromRoot(base / "tiered");
            assertEqual(tiers.size(), size_t{3});
            assertEqual(tiers[0].size(), size_t{2});
            assertEqual(tiers[0][0], (base / "tiered/z.kex").string());
            assertEqual(tiers[0][1], (base / "tiered/a.kex").string());
            assertEqual(tiers[1].size(), size_t{1});
            assertEqual(tiers[1][0], (base / "tiered/b.kex").string());
            assertEqual(tiers[2].size(), size_t{1});
            assertEqual(tiers[2][0], (base / "tiered/nested/c.kex").string());

            // Manifest order is the compilation order: nothing reorders it.
            const auto files = kex::preludeFilesFromRoot(base / "tiered");
            assertEqual(files.size(), size_t{4});
            assertEqual(files[0], (base / "tiered/z.kex").string());
            assertEqual(files[2], (base / "tiered/b.kex").string());
            assertEqual(files[3], (base / "tiered/nested/c.kex").string());
        });

        it("rejects malformed prelude manifest entries", [&]() {
            bool rejected = false;
            try {
                (void)kex::preludeFilesFromRoot(base / "bad_manifest");
            } catch (const std::runtime_error& error) {
                rejected =
                    std::string(error.what()).find("expected a bare `using Module.Name` entry") !=
                    std::string::npos;
            }
            assertTrue(rejected);
        });

        it("rejects duplicate prelude imports", [&]() {
            bool rejected = false;
            try {
                (void)kex::preludeFilesFromRoot(base / "duplicate_manifest");
            } catch (const std::runtime_error& error) {
                rejected =
                    std::string(error.what()).find("duplicate prelude import") != std::string::npos;
            }
            assertTrue(rejected);
        });
    });

    const int result = test::runAll();
    fs::remove_all(base);
    return result;
}
