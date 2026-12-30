#include "../src/semantic/constructors.hxx"
#include "test.hxx"

#include <algorithm>

using kex::semantic::Constructor;
using kex::semantic::ConstructorScope;
using kex::semantic::ConstructorTable;

namespace {

auto declare(
    ConstructorTable& table,
    const std::string& module,
    const std::string& type,
    const std::string& name,
    std::size_t arity = 0,
    bool here = true) -> void {
    Constructor constructor;
    constructor.name = name;
    constructor.module = module;
    constructor.adt = module.empty() ? type : module + "." + type;
    constructor.arity = arity;
    constructor.declaredHere = here;
    table.add(std::move(constructor));
}

auto ownerOf(
    const ConstructorTable& table,
    const std::string& name,
    const std::string& module,
    const std::vector<std::string>& used = {},
    std::optional<std::size_t> values = std::nullopt) -> std::string {
    const ConstructorScope scope{module, [&](const Constructor& one) {
                                     return std::ranges::find(used, one.module) != used.end();
                                 }};
    const auto found = table.resolve(name, scope, values);
    return found.constructor             ? found.constructor->adt
           : found.candidates.size() > 1 ? "ambiguous"
                                         : "none";
}

} // namespace

int main() {
    using namespace test;

    // `On` of two modules, `Done` of a module, this file and the prelude.
    ConstructorTable table;
    declare(table, "Alpha", "Light", "On");
    declare(table, "Beta", "Power", "On", 1);
    declare(table, "Retry", "Decision", "Done", 1);
    declare(table, "Retry.Inner", "Step", "Halt");
    declare(table, "", "Job", "Done");
    declare(table, "", "Async", "Done", 0, false);
    declare(table, "", "Async", "Later", 0, false);
    declare(table, "Alpha", "Light", "Later");

    describe("ConstructorTable::resolve", [&]() {
        it("keeps one entry for a type met as an import and in this program", []() {
            ConstructorTable twice;
            declare(twice, "Tree", "Tree", "Empty", 0, false);
            declare(twice, "Tree", "Tree", "Empty");
            declare(twice, "Tree", "Tree", "Empty", 0, false);
            assertEqual(twice.named("Empty").size(), std::size_t{1});
            assertTrue(twice.named("Empty").front()->declaredHere);
            assertEqual(ownerOf(twice, "Empty", "Tree"), std::string("Tree.Tree"));
        });
        it("finds nothing of a module that is not in scope",
           [&]() { assertEqual(ownerOf(table, "On", ""), std::string("none")); });
        it("takes the enclosing module's before the file's and the prelude's", [&]() {
            assertEqual(ownerOf(table, "Done", "Retry"), std::string("Retry.Decision"));
            assertEqual(ownerOf(table, "Done", "Retry.Inner"), std::string("Retry.Decision"));
        });
        it("takes the file's before an imported one and the prelude's",
           [&]() { assertEqual(ownerOf(table, "Done", "", {"Retry"}), std::string("Job")); });
        it("takes an imported one before the prelude's", [&]() {
            assertEqual(ownerOf(table, "Later", "", {"Alpha"}), std::string("Alpha.Light"));
            assertEqual(ownerOf(table, "Later", ""), std::string("Async"));
        });
        it("is ambiguous between two imported ones, unless the values tell them apart", [&]() {
            assertEqual(ownerOf(table, "On", "", {"Alpha", "Beta"}), std::string("ambiguous"));
            assertEqual(ownerOf(table, "On", "", {"Alpha", "Beta"}, 1), std::string("Beta.Power"));
            assertEqual(ownerOf(table, "On", "", {"Alpha", "Beta"}, 2), std::string("ambiguous"));
        });
    });

    describe("ConstructorTable::ofType / inModule", [&]() {
        it("tells two of one spelling apart", [&]() {
            assertEqual(table.ofType("Beta.Power", "On")->arity, std::size_t{1});
            assertEqual(table.inModule("Alpha", "On")->adt, std::string("Alpha.Light"));
            assertTrue(table.ofType("Alpha.Light", "Done") == nullptr);
        });
        it("takes this program's module before a library's of that name", []() {
            ConstructorTable both;
            declare(both, "Net", "NetErrorKind", "Connect", 0, false);
            declare(both, "Net", "Grant", "Connect", 1);
            assertEqual(both.inModule("Net", "Connect")->adt, std::string("Net.Grant"));
        });
    });

    return runAll();
}
