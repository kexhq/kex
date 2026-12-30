// The standard library's interface, as the compiler hands it to a program:
// the checked description `kex` installs (registerCheckedStdlibInterfaces),
// not the source-derived fallback.
#include "test.hxx"
#include "../src/common/mangle.hxx"
#include "../src/common/prelude_interfaces.hxx"
#include "../src/driver/stdlib_interfaces.hxx"
#include "../src/semantic/types.hxx"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <unordered_map>
#include <string>
#include <vector>

using namespace kex;
using namespace test;

namespace {

auto unknownIn(const semantic::TypePtr& type) -> bool {
    return !type || semantic::anyType(type, [](const semantic::TypePtr& node) {
        const auto* unknown = std::get_if<semantic::UnknownType>(&node->kind);
        return unknown && !unknown->written;
    });
}

auto shown(const semantic::ImportedFunction& function) -> std::string {
    std::string text = function.sourceModule + " " + function.signature.name + " : ";
    for (const auto& param : function.signature.params) {
        text += semantic::typeToString(param) + " -> ";
    }
    return text + semantic::typeToString(function.signature.result);
}

} // namespace

int main() {
    describe("Stdlib interface", []() {
        // An Unknown nobody wrote is a contract the checker never learned:
        // every call through it goes unchecked.
        it("has no unwritten Unknown in any signature", []() {
            driver::registerCheckedStdlibInterfaces();
            const auto& interfaces = preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
            // The opt-in modules are described too, not only the prelude.
            for (const auto* module : {"JSON", "Regex", "Evaluator", "Kex.AST", "Units.SI"}) {
                assertTrue(interfaces.modules.contains(module), std::string("missing ") + module);
            }
            std::vector<std::string> untyped;
            const auto collect = [&](const semantic::ImportedFunction& function) {
                bool bad = unknownIn(function.signature.result);
                for (const auto& param : function.signature.params) {
                    bad = bad || unknownIn(param);
                }
                if (bad) {
                    untyped.push_back(shown(function));
                }
            };
            for (const auto& [_, functions] : interfaces.receiverFunctions) {
                for (const auto& function : functions) {
                    collect(function);
                }
            }
            for (const auto& [_, module] : interfaces.modules) {
                for (const auto& [__, functions] : module.exports) {
                    for (const auto& function : functions) {
                        if (!function.isReceiverFunction) {
                            collect(function);
                        }
                    }
                }
            }
            std::sort(untyped.begin(), untyped.end());
            untyped.erase(std::unique(untyped.begin(), untyped.end()), untyped.end());
            std::string listed;
            for (const auto& line : untyped) {
                listed += "\n  " + line;
            }
            assertTrue(untyped.empty(), "stdlib signatures with an Unknown:" + listed);
        });
        // The runtime builds and matches the library's constructors in Erlang,
        // where nothing checks a name: `'NotFound'` for `'FS.NotFound'` only
        // fails to match.
        it("spells its constructors in the runtime as it declares them", []() {
            driver::registerCheckedStdlibInterfaces();
            const auto& interfaces = preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
            // The runtime's own: `()`, and what an accepted WebSocket upgrade passes
            // from one of its files to another.
            std::set<std::string> known{"Kex.Unit", "Net.HTTP.WebSocket.UpgradeResponse"};
            std::map<std::string, std::string> inModule;
            for (const auto& adt : interfaces.adts) {
                known.insert(adt.name);
                for (const auto& constructor : adt.constructors) {
                    const auto tag = mangle::constructorTag(adt.name, constructor);
                    known.insert(tag);
                    inModule[constructor] = tag;
                }
            }
            known.insert(interfaces.typeNames.begin(), interfaces.typeNames.end());
            for (const auto& [name, _] : interfaces.recordArities) {
                known.insert(name);
            }
            for (const auto& [name, _] : interfaces.modules) {
                known.insert(name);
            }
            const std::regex atom("'([A-Z][A-Za-z0-9.]*)'");
            std::set<std::string> wrong;
            std::size_t checked = 0;
            for (const auto& file : std::filesystem::directory_iterator(KEX_RUNTIME_SOURCE_DIR)) {
                if (file.path().extension() != ".erl") {
                    continue;
                }
                std::ifstream input(file.path());
                for (std::string line; std::getline(input, line);) {
                    line = line.substr(0, line.find("%%"));
                    for (std::sregex_iterator at(line.begin(), line.end(), atom), end; at != end;
                         ++at) {
                        const auto name = (*at)[1].str();
                        ++checked;
                        const auto module = inModule.find(name);
                        if (known.contains(name)) {
                            continue;
                        }
                        if (module != inModule.end()) {
                            wrong.insert(
                                "\n  " + file.path().filename().string() + ": '" + name + "' is '" +
                                module->second + "'");
                        } else if (name.find('.') != std::string::npos) {
                            wrong.insert(
                                "\n  " + file.path().filename().string() + ": '" + name +
                                "' is nothing the library declares");
                        }
                    }
                }
            }
            std::string listed;
            for (const auto& one : wrong) {
                listed += one;
            }
            assertTrue(checked > 100, "no atoms read from the runtime");
            assertTrue(wrong.empty(), "constructors the library declares otherwise:" + listed);
        });
        // Without a compiled unit the traits are read from source. A requirement
        // had only its name there, so a call it answered had no type at all, and
        // checking `"${msg.showValue}"` crashed.
        it("types a trait's requirements from source as the compiled unit does", []() {
            driver::registerCheckedStdlibInterfaces();
            const auto& compiled = preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
            const auto& source = preludeSemanticInterfaces("");
            std::size_t checked = 0;
            std::string wrong;
            for (const auto& trait : source.traits) {
                const auto other = std::find_if(
                    compiled.traits.begin(), compiled.traits.end(),
                    [&](const auto& candidate) { return candidate.name == trait.name; });
                for (const auto& required : trait.requiredFunctions) {
                    const auto name = "\n  " + trait.name + "." + required.name;
                    ++checked;
                    if (!required.result) {
                        wrong += name + " has no result type";
                        continue;
                    }
                    if (other == compiled.traits.end()) {
                        continue;
                    }
                    const auto same = std::any_of(
                        other->requiredFunctions.begin(), other->requiredFunctions.end(),
                        [&](const auto& candidate) {
                            return candidate.name == required.name &&
                                   candidate.params.size() == required.params.size();
                        });
                    if (!same) {
                        wrong += name + " takes " + std::to_string(required.params.size()) +
                                 " parameters, unlike the compiled one";
                    }
                }
            }
            assertTrue(checked > 0, "no requirements read from source");
            assertTrue(wrong.empty(), "requirements read from source:" + wrong);
        });
        // Tooling reads a function's documentation where it is declared: a
        // declaration missing, or off by a line, shows nothing or another
        // function's prose (a list's `count` hovered as Bits.count's).
        it("says where each function is declared", []() {
            driver::registerCheckedStdlibInterfaces();
            const auto& interfaces = preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
            std::unordered_map<std::string, std::vector<std::string>> files;
            const auto lineOf = [&](const std::string& file, int line) -> std::string {
                auto found = files.find(file);
                if (found == files.end()) {
                    std::vector<std::string> lines;
                    std::ifstream input(file);
                    for (std::string text; std::getline(input, text);) {
                        lines.push_back(text);
                    }
                    found = files.emplace(file, std::move(lines)).first;
                }
                return line >= 1 && static_cast<std::size_t>(line) <= found->second.size()
                           ? found->second[static_cast<std::size_t>(line) - 1]
                           : std::string{};
            };
            std::vector<std::string> wrong;
            std::size_t checked = 0;
            const auto check = [&](const semantic::ImportedFunction& function) {
                if (function.isConstructor) {
                    return;
                }
                const auto& at = function.signature.declaredAt;
                const auto text = lineOf(std::string(at.file), at.line);
                // The line declares it: `let name`, `name :`, `foul name`, ... A
                // module's function is named there as its module writes it.
                const auto& name = function.signature.name;
                const auto written =
                    name.substr(name.rfind('.') == std::string::npos ? 0 : name.rfind('.') + 1);
                // A name a compile-time template generates (`let %{...}`) is
                // declared at the template.
                if (at.line <= 0 || (text.find(written) == std::string::npos &&
                                     text.find("%{") == std::string::npos)) {
                    wrong.push_back(
                        shown(function) + " at " + std::string(at.file) + ":" +
                        std::to_string(at.line) + " `" + text + "`");
                }
                ++checked;
            };
            for (const auto& [_, functions] : interfaces.receiverFunctions) {
                for (const auto& function : functions) {
                    check(function);
                }
            }
            for (const auto& [_, module] : interfaces.modules) {
                for (const auto& [__, functions] : module.exports) {
                    for (const auto& function : functions) {
                        if (!function.isReceiverFunction) {
                            check(function);
                        }
                    }
                }
            }
            std::sort(wrong.begin(), wrong.end());
            wrong.erase(std::unique(wrong.begin(), wrong.end()), wrong.end());
            std::string listed;
            for (const auto& line : wrong) {
                listed += "\n  " + line;
            }
            assertTrue(checked > 1000, "too few stdlib functions: " + std::to_string(checked));
            assertTrue(
                wrong.empty(), std::to_string(wrong.size()) + " misplaced declarations:" + listed);
        });
    });

    return runAll();
}
