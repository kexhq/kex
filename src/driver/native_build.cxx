#include "native_build.hxx"

#include "../common/process.hxx"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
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

auto starts(const std::string& program) -> bool {
    bool found = false;
    process::runCommandsTogether({{program, "--version"}}, true, [&](std::size_t, int status) {
        found = process::exitStatusOf(status) == 0;
    });
    return found;
}

// What pkg-config says `variable` of GMP is, or nothing.
auto gmpVariable(const std::string& variable) -> std::string {
    std::string out;
    auto* pipe = popen(("pkg-config --variable=" + variable + " gmp 2>/dev/null").c_str(), "r");
    if (!pipe) {
        return out;
    }
    std::array<char, 1024> line{};
    if (fgets(line.data(), line.size(), pipe)) {
        out = line.data();
        while (out.ends_with('\n')) {
            out.pop_back();
        }
    }
    pclose(pipe);
    return out;
}

// Where GMP is, when clang does not look there by itself: Homebrew's, mostly.
// A folder clang knows is left out, since naming it changes the order the
// system's headers are found in.
auto gmpArguments() -> std::vector<std::string> {
    auto headers = gmpVariable("includedir");
    auto library = gmpVariable("libdir");
    if (headers.empty() || library.empty()) {
        const char* prefix = std::getenv("HOMEBREW_PREFIX");
        for (const std::string& each :
             {std::string(prefix ? prefix : ""), std::string("/opt/homebrew"),
              std::string("/usr/local"), std::string("/home/linuxbrew/.linuxbrew")}) {
            std::error_code ec;
            if (!each.empty() && fs::exists(each + "/include/gmp.h", ec)) {
                headers = each + "/include";
                library = each + "/lib";
                break;
            }
        }
    }
    std::vector<std::string> arguments;
    if (!headers.empty() && !headers.starts_with("/usr/include")) {
        arguments.push_back("-I" + headers);
    }
    if (!library.empty() && !library.starts_with("/usr/lib")) {
        arguments.push_back("-L" + library);
        // Found there again when the program runs.
        arguments.push_back("-Wl,-rpath," + library);
    }
    arguments.emplace_back("-lgmp");
    arguments.emplace_back("-lm");
    return arguments;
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
    if (!starts(compiler)) {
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
    process::Command command{compiler, "-O2", "-std=c++20", "-Wno-override-module"};
    for (const auto& file : files) {
        const auto path = folder.path() / file.moduleName;
        std::ofstream out(path);
        out << file.source;
        if (!out.flush()) {
            std::cerr << "error: cannot write " << path.string() << "\n";
            return false;
        }
        command.push_back(path.string());
    }
    for (auto& argument : gmpArguments()) {
        command.push_back(std::move(argument));
    }
    command.insert(command.end(), {"-o", executable});
    if (process::exitStatusOf(process::runCommand(command)) != 0) {
        std::cerr << "error: clang could not build " << executable
                  << "\n"
                     "  It needs GMP, the library for large Integers, with its headers\n"
                     "  (`apt install libgmp-dev`, `brew install gmp`)\n";
        return false;
    }
    return true;
}

} // namespace kex::driver
