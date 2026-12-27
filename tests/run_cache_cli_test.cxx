// Regression test for kexhq/kex#372: the `--run` run cache's fingerprint
// used to depend only on `kGitRevision` + the stdlib sources' size/mtime,
// never on the `kex` binary itself. Rebuilding the compiler from uncommitted
// changes without moving the git HEAD (the ordinary state while iterating on
// it) left the cache unable to tell the new binary apart from the one that
// populated a given entry, so a stale `.beam`/`mainArity` could be served
// forever until something else in the fingerprint happened to change. Drives
// the real `kex` binary (this bug lives entirely in main.cxx's cache-key
// material, unreachable from the in-process test harness) against an
// isolated `KEX_CACHE` directory, so it never touches — or is affected by —
// the real `~/.cache/kex` a developer or another concurrent process is using.
#include "test.hxx"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

using namespace test;
namespace fs = std::filesystem;

namespace {

auto runKex(
    const std::string& cacheDir,
    const std::string& sourcePath,
    const std::string& binary = KEX_BINARY_PATH) -> std::string {
    std::string cmd = std::string("KEX_CACHE=") + cacheDir + " " + binary + " --run --no-colors " +
                      sourcePath + " 2>&1";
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
    return result;
}

auto writeTempSource(const std::string& source) -> std::string {
    char tmp[] = "/tmp/kex_run_cache_src_XXXXXX";
    int fd = mkstemp(tmp);
    close(fd);
    std::string path = std::string(tmp) + ".kex";
    std::rename(tmp, path.c_str());
    {
        std::ofstream f(path);
        f << source;
    }
    return path;
}

// The number of distinct per-key subdirectories under `<cacheDir>/run`: a
// cache HIT reuses the same directory across calls, a MISS creates another.
auto runCacheEntryCount(const std::string& cacheDir) -> size_t {
    std::error_code ec;
    const auto runDir = fs::path(cacheDir) / "run";
    if (!fs::exists(runDir, ec)) {
        return 0;
    }
    size_t count = 0;
    for (const auto& shard : fs::directory_iterator(runDir, ec)) {
        if (!shard.is_directory()) {
            continue;
        }
        for (const auto& entry : fs::directory_iterator(shard.path(), ec)) {
            if (entry.is_directory()) {
                ++count;
            }
        }
    }
    return count;
}

// The one template scan kept under `<cacheDir>/templates`, or an empty path.
auto scanCacheEntry(const std::string& cacheDir) -> fs::path {
    std::error_code ec;
    const auto templates = fs::path(cacheDir) / "templates";
    for (fs::recursive_directory_iterator walk(templates, ec), end; !ec && walk != end;
         walk.increment(ec)) {
        if (walk->path().extension() == ".scan") {
            return walk->path();
        }
    }
    return {};
}

// Backdates the binary's mtime rather than touching it forward: some
// filesystems/`touch` truncate mtime resolution, and a backdate is always
// observably different from "whatever it is right now" regardless of
// resolution or clock skew — the same property an actual rebuild has.
auto backdateFile(const std::string& path) -> void {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        return;
    }
    struct utimbuf times{};
    times.actime = st.st_atime;
    times.modtime = st.st_mtime - 3600;
    utime(path.c_str(), &times);
}

// A private copy of the real binary to backdate. Mutating KEX_BINARY_PATH
// itself would invalidate every mtime-keyed cache entry of every test
// running in parallel (ctest -j), flaking cache-reuse assertions elsewhere.
// The copy sits alongside the original: stdlib/runtime discovery is
// executable-relative, so only a sibling directory resolves the same way.
auto copyBinaryForBackdate() -> std::string {
    const auto dest = fs::path(KEX_BINARY_PATH).parent_path() /
                      ("kex-backdate-probe-" + std::to_string(getpid()));
    std::error_code ec;
    fs::copy_file(KEX_BINARY_PATH, dest, fs::copy_options::overwrite_existing, ec);
    chmod(dest.c_str(), 0755);
    return dest.string();
}

// An `erlc` of its own at `path`: runs `first`, then the usual one.
auto writeErlcLauncher(const fs::path& path, const std::string& first) -> void {
    std::string erlc = "erlc";
    if (const char* erl = std::getenv("KEX_ERL"); erl && *erl) {
        const auto sibling = fs::path(erl).parent_path() / "erlc";
        if (fs::exists(sibling)) {
            erlc = sibling.string();
        }
    }
    std::ofstream f(path);
    f << "#!/bin/sh\n" << first << "\nexec '" << erlc << "' \"$@\"\n";
    f.close();
    chmod(path.c_str(), 0755);
}

} // namespace

int main() {
    describe("Run cache — fingerprint reacts to the compiler binary itself", []() {
        it("misses the cache when the kex binary's mtime changes under an unchanged git HEAD",
           []() {
               char cacheTmp[] = "/tmp/kex_run_cache_test_XXXXXX";
               std::string cacheDir = mkdtemp(cacheTmp);
               auto path = writeTempSource(
                   "main do\n"
                   "  IO.printLine(\"cached\")\n"
                   "end\n");
               const auto binary = copyBinaryForBackdate();

               auto first = runKex(cacheDir, path, binary);
               assertEqual(first, std::string("cached\n"));
               auto afterFirst = runCacheEntryCount(cacheDir);
               assertTrue(afterFirst >= 1, "expected the first run to populate a cache entry");

               backdateFile(binary);

               auto second = runKex(cacheDir, path, binary);
               assertEqual(second, std::string("cached\n"));
               auto afterSecond = runCacheEntryCount(cacheDir);
               assertTrue(
                   afterSecond > afterFirst,
                   "a changed binary mtime should mint a new cache entry, not reuse "
                   "the old one (kexhq/kex#372): " +
                       std::to_string(afterFirst) + " -> " + std::to_string(afterSecond));

               std::remove(path.c_str());
               std::remove(binary.c_str());
               fs::remove_all(cacheDir);
           });
    });

    describe("Run cache — the Erlang that compiled the program", []() {
        it("compiles again when erlc changes", []() {
            // `erlc` is part of the key by its file: a link to the real one in
            // another directory would resolve to the same file, so this is a
            // launcher of its own.
            char cacheTmp[] = "/tmp/kex_run_cache_erlc_test_XXXXXX";
            std::string cacheDir = mkdtemp(cacheTmp);
            auto path = writeTempSource(
                "main do\n"
                "  IO.printLine(\"cached\")\n"
                "end\n");
            const auto launcher = fs::path(cacheDir) / "erlc-of-another-release";
            const auto marker = fs::path(cacheDir) / "ran";
            writeErlcLauncher(launcher, "touch '" + marker.string() + "'");

            assertEqual(runKex(cacheDir, path), std::string("cached\n"));
            assertTrue(!fs::exists(marker), "the first run uses the usual erlc");

            setenv("KEX_ERLC", launcher.c_str(), 1);
            const auto second = runKex(cacheDir, path);
            unsetenv("KEX_ERLC");
            assertEqual(second, std::string("cached\n"));
            assertTrue(
                fs::exists(marker),
                "a program another erlc compiled was served from the cache instead of "
                "being compiled again");

            std::remove(path.c_str());
            fs::remove_all(cacheDir);
        });
    });

    describe("A build stopped by a type error", []() {
        it("says only the type error, whatever erlc was still compiling", []() {
            // Enough modules for an early erlc batch, which is made slow: it is
            // still running when the entry's own check fails.
            char cacheTmp[] = "/tmp/kex_early_erlc_test_XXXXXX";
            std::string cacheDir = mkdtemp(cacheTmp);
            auto path = writeTempSource(
                "main do\n"
                "  let answer = Net.HTTP.get(\"http://localhost\")\n"
                "  IO.printLine(1 + \"one\")\n"
                "end\n");
            const auto launcher = fs::path(cacheDir) / "slow-erlc";
            writeErlcLauncher(launcher, "sleep 1");

            setenv("KEX_ERLC", launcher.c_str(), 1);
            const auto output = runKex(cacheDir, path);
            unsetenv("KEX_ERLC");
            assertTrue(output.find("KEXET-") != std::string::npos, output);
            assertTrue(output.find("erlc failed") == std::string::npos, output);
            assertTrue(output.find("no such file") == std::string::npos, output);

            std::remove(path.c_str());
            fs::remove_all(cacheDir);
        });
    });

    describe("Run cache — Kex.embed reads outside a `compiled do` block", []() {
        it("keeps the run, and the embedded file's current content still wins", []() {
            // `Template.text`/`Template.html` call `Kex.embed` directly, with
            // no `compiled do ... end` wrapper for `sourceMentionsCompiledBlock`
            // to see — the cache key used to be blind to this input entirely,
            // so the SECOND run silently kept serving the first run's embedded
            // text even after the file on disk changed. The content-addressed
            // cache still writes nothing for such a source; the run is kept by
            // its entry instead, with the embedded file among the files it was
            // built from, so a changed file means a fresh build.
            char cacheTmp[] = "/tmp/kex_run_cache_embed_test_XXXXXX";
            std::string cacheDir = mkdtemp(cacheTmp);
            auto path = writeTempSource(
                "main do\n"
                "  let t = Template.text(Kex.embed(\"greeting.txt\"))\n"
                "  IO.print(t())\n"
                "end\n");
            auto dir = fs::path(path).parent_path();
            auto embedPath = dir / "greeting.txt";

            {
                std::ofstream f(embedPath);
                f << "version one";
            }
            auto first = runKex(cacheDir, path);
            assertEqual(first, std::string("version one"));
            assertEqual(
                runCacheEntryCount(cacheDir), size_t{1},
                "the run should be kept by its entry, and only so");

            {
                std::ofstream f(embedPath);
                f << "version two";
            }
            auto second = runKex(cacheDir, path);
            assertEqual(
                second, std::string("version two"),
                "changing the embedded file must not serve the first "
                "run's stale text");

            std::remove(path.c_str());
            std::remove(embedPath.c_str());
            fs::remove_all(cacheDir);
        });
    });

    describe("Template scan cache — kept between builds under KEX_CACHE", []() {
        // The source's `run` entry is removed before each later run, so the
        // program is compiled again and only the template scan can come from
        // the cache.
        const auto source = "main do\n"
                            "  let page = Template.text(\"hello <%= name %>\")\n"
                            "  IO.printLine(page(\"cached\"))\n"
                            "end\n";

        it("reuses a kept scan instead of scanning the template again", [source]() {
            char cacheTmp[] = "/tmp/kex_scan_cache_test_XXXXXX";
            std::string cacheDir = mkdtemp(cacheTmp);
            auto path = writeTempSource(source);

            assertEqual(runKex(cacheDir, path), std::string("hello cached\n"));
            auto entry = scanCacheEntry(cacheDir);
            assertTrue(!entry.empty(), "expected the first build to keep the template's scan");

            // Same lengths, other text: only a build that read the entry
            // prints it.
            {
                std::ofstream f(entry, std::ios::binary);
                f << "kex-template-scan\n2 0 6\nhowdy  1 4\nname 0";
            }
            fs::remove_all(fs::path(cacheDir) / "run");
            assertEqual(runKex(cacheDir, path), std::string("howdy cached\n"));

            std::remove(path.c_str());
            fs::remove_all(cacheDir);
        });

        it("reads a garbled entry as no entry, and scans again", [source]() {
            char cacheTmp[] = "/tmp/kex_scan_cache_garbled_test_XXXXXX";
            std::string cacheDir = mkdtemp(cacheTmp);
            auto path = writeTempSource(source);

            assertEqual(runKex(cacheDir, path), std::string("hello cached\n"));
            auto entry = scanCacheEntry(cacheDir);
            assertTrue(!entry.empty(), "expected the first build to keep the template's scan");

            // A length no file holds: it used to be allocated before a byte
            // was read, and the compile died with std::length_error.
            {
                std::ofstream f(entry, std::ios::binary);
                f << "kex-template-scan\n1 0 18446744073709551615\nx";
            }
            fs::remove_all(fs::path(cacheDir) / "run");
            assertEqual(runKex(cacheDir, path), std::string("hello cached\n"));

            std::remove(path.c_str());
            fs::remove_all(cacheDir);
        });
    });

    return runAll();
}
