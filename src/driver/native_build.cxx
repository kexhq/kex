#include "native_build.hxx"

#include "../backend/backend.hxx"
#include "../cache/cache.hxx"
#include "../common/digest.hxx"
#include "../common/process.hxx"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
// mkdtemp: macOS has it here, not in <cstdlib>.
#include <unistd.h>

namespace kex::driver {

namespace {

namespace fs = std::filesystem;

// Where the files are written for clang, gone with this.
class BuildFolder {
public:
    BuildFolder() {
        auto name = (fs::temp_directory_path() / "kex_native_XXXXXX").string();
        if (const char* made = mkdtemp(name.data())) {
            m_path = made;
        }
    }
    BuildFolder(const BuildFolder&) = delete;
    auto operator=(const BuildFolder&) -> BuildFolder& = delete;
    ~BuildFolder() {
        if (!m_path.empty()) {
            std::error_code ec;
            fs::remove_all(m_path, ec);
        }
    }
    auto path() const -> const fs::path& {
        return m_path;
    }

private:
    fs::path m_path;
};

auto clang() -> std::string {
    const char* configured = std::getenv("KEX_CLANG");
    return configured && *configured ? configured : "clang";
}

// What `command` prints, or nothing when it does not run.
auto printedBy(const std::string& command) -> std::string {
    std::string out;
    auto* pipe = popen((command + " 2>/dev/null").c_str(), "r");
    if (!pipe) {
        return out;
    }
    std::array<char, 1024> part{};
    while (fgets(part.data(), part.size(), pipe)) {
        out += part.data();
    }
    return process::exitStatusOf(pclose(pipe)) == 0 ? out : "";
}

// A library the program is linked with.
struct NativeLibrary {
    std::string package;
    std::string header;
    std::string flag;
};
const NativeLibrary kGmp{"gmp", "gmp.h", "-lgmp"};
const NativeLibrary kPcre2{"libpcre2-8", "pcre2.h", "-lpcre2-8"};

// What pkg-config says `variable` of the library is, or nothing.
auto variableOf(const NativeLibrary& library, const std::string& variable) -> std::string {
    const auto printed = printedBy("pkg-config --variable=" + variable + " " + library.package);
    return printed.substr(0, printed.find('\n'));
}

struct LibraryArguments {
    std::vector<std::string> compile;
    std::vector<std::string> link;
};

// Where the library is, when clang does not look there by itself: Homebrew's,
// mostly. A folder clang knows is left out, since naming it changes the order
// the system's headers are found in.
auto argumentsFor(const NativeLibrary& library) -> LibraryArguments {
    auto headers = variableOf(library, "includedir");
    auto folder = variableOf(library, "libdir");
    if (headers.empty() || folder.empty()) {
        const char* prefix = std::getenv("HOMEBREW_PREFIX");
        for (const std::string& each :
             {std::string(prefix ? prefix : ""), std::string("/opt/homebrew"),
              std::string("/usr/local"), std::string("/home/linuxbrew/.linuxbrew")}) {
            std::error_code ec;
            if (!each.empty() && fs::exists(each + "/include/" + library.header, ec)) {
                headers = each + "/include";
                folder = each + "/lib";
                break;
            }
        }
    }
    LibraryArguments arguments;
    if (!headers.empty() && !headers.starts_with("/usr/include")) {
        arguments.compile.push_back("-I" + headers);
    }
    if (!folder.empty() && !folder.starts_with("/usr/lib")) {
        arguments.link.push_back("-L" + folder);
        // Found there again when the program runs.
        arguments.link.push_back("-Wl,-rpath," + folder);
    }
    arguments.link.push_back(library.flag);
    return arguments;
}

auto runs(const process::Command& command) -> bool {
    return process::exitStatusOf(process::runCommand(command)) == 0;
}

// The runtime compiled, which is most of the work of a build and the same for
// every program: kept in the cache for the next one. `version` is what the
// compiler says it is, its target included.
auto compiledRuntime(
    const fs::path& source,
    const std::string& text,
    process::Command compile,
    const std::string& version) -> std::optional<fs::path> {
    auto key = text + '\0' + version;
    for (const auto& argument : compile) {
        key += '\0' + argument;
    }
    std::optional<fs::path> kept;
    if (const auto dir = cache::directory("native-runtime")) {
        kept = *dir / (sha256Hex(key) + ".o");
        std::error_code ec;
        if (fs::exists(*kept, ec)) {
            return kept;
        }
    }
    auto object = source;
    object.replace_extension(".o");
    compile.insert(compile.end(), {"-c", source.string(), "-o", object.string()});
    if (!runs(compile)) {
        return std::nullopt;
    }
    if (kept) {
        cache::atomicCopy(object, *kept);
    }
    return object;
}

} // namespace

auto buildExecutable(const std::vector<ir::EmitResult>& files, const std::string& executable)
    -> bool {
    std::error_code ec;
    if (fs::is_directory(executable, ec)) {
        std::cerr << "error: cannot write the program to " << executable
                  << ", which is a directory; name another place with -o\n";
        return false;
    }
    const auto compiler = clang();
    const auto version = printedBy(process::shellSingleQuote(compiler) + " --version");
    if (version.empty()) {
        std::cerr << "error: a native program is compiled with clang, and `" << compiler
                  << "` does not run\n"
                     "  Install it (`apt install clang`, `brew install llvm`, or on macOS\n"
                     "  `xcode-select --install`), or name one in KEX_CLANG\n";
        return false;
    }
    const BuildFolder folder;
    if (folder.path().empty()) {
        std::cerr << "error: cannot make a temporary folder\n";
        return false;
    }
    const bool usesPcre2 = std::ranges::any_of(
        files, [](const auto& file) { return file.source.starts_with(backend::kUsesPcre2); });
    auto libraries = argumentsFor(kGmp);
    if (usesPcre2) {
        const auto pcre2 = argumentsFor(kPcre2);
        libraries.compile.insert(
            libraries.compile.end(), pcre2.compile.begin(), pcre2.compile.end());
        libraries.link.insert(libraries.link.end(), pcre2.link.begin(), pcre2.link.end());
    }
    libraries.link.emplace_back("-lm");
    process::Command compile{compiler, "-O2", "-std=c++20", "-fno-exceptions"};
    compile.insert(compile.end(), libraries.compile.begin(), libraries.compile.end());
    process::Command link{compiler, "-O2", "-Wno-override-module"};
    bool built = true;
    for (const auto& file : files) {
        const auto path = folder.path() / file.moduleName;
        std::ofstream out(path);
        out << file.source;
        if (!out.flush()) {
            std::cerr << "error: cannot write " << path.string() << "\n";
            return false;
        }
        if (path.extension() != ".cxx") {
            link.push_back(path.string());
        } else if (const auto runtime = compiledRuntime(path, file.source, compile, version)) {
            link.push_back(runtime->string());
        } else {
            built = false;
        }
    }
    link.insert(link.end(), libraries.link.begin(), libraries.link.end());
    link.insert(link.end(), {"-o", executable});
    if (!built || !runs(link)) {
        std::cerr << "error: clang could not build " << executable
                  << "\n"
                     "  It needs GMP, the library for large Integers, with its headers\n"
                     "  (`apt install libgmp-dev`, `brew install gmp`)\n";
        if (usesPcre2) {
            std::cerr << "  This program has regular expressions, which need PCRE2 as well\n"
                         "  (`apt install libpcre2-dev`, `brew install pcre2`)\n";
        }
        return false;
    }
    return true;
}

} // namespace kex::driver
