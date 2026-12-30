#include "test.hxx"
#include "../src/common/digest.hxx"
#include "../src/beam/beam_file.hxx"
#include "../src/beam/collect_metadata.hxx"
#include "../src/beam/etf.hxx"
#include "../src/beam/kexi.hxx"
#include "../src/beam/kexi_registry.hxx"
#include "../src/beam/term_builder.hxx"
#include "../src/ast/convert.hxx"
#include "../src/common/artifact_versions.hxx"
#include "../src/common/prelude_loader.hxx"
#include "../src/lexer/lexer.hxx"
#include "../src/interpreter/value_builder.hxx"
#include "../src/parser/parser.hxx"
#include "../src/semantic/analyzer.hxx"
#include <filesystem>

using namespace kex::beam;

int main() {
    // ── ETF round-trip tests ──────────────────────────────────────────

    test::describe("ETF encoding", []() {
        test::it("round-trips atom", []() {
            auto t = Term::atom("hello");
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertTrue(decoded->isAtom("hello"));
        });

        test::it("round-trips small integer", []() {
            auto t = Term::integer(42);
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertEqual(decoded->asInt(), int64_t(42));
        });

        test::it("round-trips negative integer", []() {
            auto t = Term::integer(-1000);
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertEqual(decoded->asInt(), int64_t(-1000));
        });

        test::it("round-trips large integer via SMALL_BIG_EXT", []() {
            int64_t large = int64_t(1) << 40;
            auto t = Term::integer(large);
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertEqual(decoded->asInt(), large);
        });

        test::it("round-trips arbitrary-precision integers", []() {
            mpz_class large("1234567890123456789012345678901234567890");
            auto decoded = decodeEtf(encodeEtf(Term::integer(large)));
            test::assertEqual(decoded->asBigInt().get_str(), large.get_str());
        });

        test::it("round-trips negative LARGE_BIG_EXT integers", []() {
            mpz_class large = -(mpz_class(1) << 2048);
            auto bytes = encodeEtf(Term::integer(large));
            test::assertEqual(bytes[1], uint8_t(111));
            auto decoded = decodeEtf(bytes);
            test::assertEqual(decoded->asBigInt().get_str(), large.get_str());
        });

        test::it("round-trips NEW_FLOAT_EXT", []() {
            auto decoded = decodeEtf(encodeEtf(Term::floating(3.141592653589793)));
            test::assertEqual(decoded->asFloat(), 3.141592653589793);
        });

        test::it("round-trips binary", []() {
            auto t = Term::binary("hello world");
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertEqual(decoded->asBinaryStr(), std::string("hello world"));
        });

        test::it("round-trips empty list", []() {
            auto t = Term::list({});
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertTrue(decoded->asList().empty());
        });

        test::it("round-trips list of atoms", []() {
            auto t = Term::list({Term::atom("a"), Term::atom("b")});
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            test::assertEqual(decoded->asList().size(), size_t(2));
            test::assertTrue(decoded->asList()[0]->isAtom("a"));
            test::assertTrue(decoded->asList()[1]->isAtom("b"));
        });

        test::it("round-trips tuple", []() {
            auto t = Term::tuple({Term::atom("ok"), Term::integer(1)});
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            auto& elems = decoded->asTuple();
            test::assertEqual(elems.size(), size_t(2));
            test::assertTrue(elems[0]->isAtom("ok"));
            test::assertEqual(elems[1]->asInt(), int64_t(1));
        });

        test::it("round-trips map", []() {
            auto t = Term::map({{Term::atom("key"), Term::binary("value")}});
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            auto val = decoded->mapGet("key");
            test::assertTrue(val != nullptr);
            test::assertEqual(val->asBinaryStr(), std::string("value"));
        });

        test::it("round-trips nested structure", []() {
            auto t = Term::tuple({
                Term::atom("kexi"),
                Term::integer(1),
                Term::list({Term::tuple({Term::binary("foo"), Term::integer(2)})}),
            });
            auto bytes = encodeEtf(t);
            auto decoded = decodeEtf(bytes);
            auto& top = decoded->asTuple();
            test::assertTrue(top[0]->isAtom("kexi"));
            test::assertEqual(top[1]->asInt(), int64_t(1));
            auto& list = top[2]->asList();
            test::assertEqual(list.size(), size_t(1));
            test::assertEqual(list[0]->asTuple()[0]->asBinaryStr(), std::string("foo"));
        });

        test::it("rejects unsupported ETF version", []() {
            std::vector<uint8_t> bad = {99, 0}; // version 99
            try {
                decodeEtf(bad);
                test::assertTrue(false, "should have thrown");
            } catch (const EtfError&) {}
        });
    });

    test::describe("AST term builder", []() {
        test::it("uses the shared type-reference converter", []() {
            kex::Lexer lexer("module T do\nvalue : Result<String, Integer>?\nend");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto& module = std::get<std::unique_ptr<kex::ast::ModuleDef>>(program.items[0]);
            auto& annotation = std::get<std::unique_ptr<kex::ast::TypeAnnotation>>(module->body[0]);

            TermBuilder builder;
            kex::ast::Converter converter(builder);
            auto term = converter.typeRef(*annotation->type);
            auto& nullable = term->asTuple();
            test::assertTrue(nullable[0]->isAtom("NullableType"));
            auto& named = nullable[1]->asTuple();
            test::assertTrue(named[0]->isAtom("NamedType"));
            test::assertEqual(named[1]->asBinaryStr(), std::string("Result"));
            test::assertEqual(named[2]->asList().size(), size_t(2));

            kex::interpreter::ValueBuilder valueBuilder;
            kex::ast::Converter valueConverter(valueBuilder);
            auto value = valueConverter.typeRef(*annotation->type);
            auto& nullableValue = std::get<kex::interpreter::VariantValue>(value->data);
            test::assertEqual(nullableValue.tag, std::string("NullableType"));
            auto& namedValue =
                std::get<kex::interpreter::VariantValue>(nullableValue.args[0]->data);
            test::assertEqual(namedValue.tag, std::string("NamedType"));
            test::assertEqual(
                std::get<kex::interpreter::StringValue>(namedValue.args[0]->data).value,
                std::string("Result"));
        });

        test::it("uses the shared pattern converter", []() {
            kex::Lexer lexer("let pick([Some(value), _]) = value");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto& function = std::get<std::unique_ptr<kex::ast::FunctionDef>>(program.items[0]);
            auto& pattern = **function->clauses[0].params[0].pattern;

            TermBuilder termBuilder;
            kex::ast::Converter termConverter(termBuilder);
            auto term = termConverter.patternRef(pattern);
            auto& listPattern = term->asTuple();
            test::assertTrue(listPattern[0]->isAtom("ListPattern"));
            test::assertEqual(listPattern[1]->asList().size(), size_t(2));
            test::assertTrue(
                listPattern[1]->asList()[0]->asTuple()[0]->isAtom("ConstructorPattern"));

            kex::interpreter::ValueBuilder valueBuilder;
            kex::ast::Converter valueConverter(valueBuilder);
            auto value = valueConverter.patternRef(pattern);
            auto& listValue = std::get<kex::interpreter::VariantValue>(value->data);
            test::assertEqual(listValue.tag, std::string("ListPattern"));
            test::assertEqual(
                std::get<kex::interpreter::ListValue>(listValue.args[0]->data).elements.size(),
                size_t(2));
        });

        test::it("encodes nullary AST variants as Kex constructor atoms", []() {
            TermBuilder builder;
            auto wildcard = builder.variant("WildcardPattern", "Kex.AST.PatternRef", {});
            test::assertTrue(wildcard->isAtom("WildcardPattern"));
        });

        test::it("uses the shared declaration converter", []() {
            kex::Lexer lexer("# Select a value\nlet pick(value : String) : String = value");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto& function = std::get<std::unique_ptr<kex::ast::FunctionDef>>(program.items[0]);

            TermBuilder termBuilder;
            kex::ast::Converter termConverter(termBuilder);
            auto term = termConverter.functionDef(*function, "Select a value", "fixture.kex");
            auto& node = term->asTuple();
            test::assertTrue(node[0]->isAtom("FunctionDef"));
            auto& info = node[1]->asTuple();
            test::assertTrue(info[0]->isAtom("Kex.AST.FunctionInfo"));
            test::assertEqual(info[1]->asBinaryStr(), std::string("pick"));
            test::assertEqual(info[2]->asTuple()[1]->asBinaryStr(), std::string("Select a value"));
            auto& location = info[6]->asTuple();
            test::assertTrue(location[0]->isAtom("Kex.AST.Location"));
            test::assertEqual(location[1]->asBinaryStr(), std::string("fixture.kex"));

            auto wholeProgram =
                termConverter.program(program, "fixture.kex", {{2, "Select a value"}});
            auto& programRecord = wholeProgram->asTuple();
            test::assertTrue(programRecord[0]->isAtom("Kex.AST.Program"));
            test::assertEqual(programRecord[1]->asInt(), int64_t(3));
            test::assertEqual(programRecord[2]->asList().size(), size_t(1));

            kex::interpreter::ValueBuilder valueBuilder;
            kex::ast::Converter valueConverter(valueBuilder);
            auto value = valueConverter.functionDef(*function, "Select a value", "fixture.kex");
            auto& valueNode = std::get<kex::interpreter::VariantValue>(value->data);
            test::assertEqual(valueNode.tag, std::string("FunctionDef"));
            auto& valueInfo = std::get<kex::interpreter::RecordValue>(valueNode.args[0]->data);
            test::assertEqual(
                std::get<kex::interpreter::StringValue>(valueInfo.fields.at("name")->data).value,
                std::string("pick"));
        });

        test::it("preserves named and block call arguments", []() {
            kex::Lexer lexer(
                "bundle \"app\" do\n"
                "  tey(\"dep\", git: \"https://example.test/dep\")\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();

            TermBuilder builder;
            kex::ast::Converter converter(builder);
            auto term = converter.program(program, "package.kex", {});
            auto& mainNode = term->asTuple()[2]->asList()[0]->asTuple();
            auto& mainInfo = mainNode[1]->asTuple();
            test::assertTrue(mainInfo[0]->isAtom("Kex.AST.MainInfo"));
            auto& bundle = mainInfo[3]->asList()[0]->asTuple();
            test::assertTrue(bundle[0]->isAtom("Call"));
            test::assertEqual(bundle.size(), size_t(5));
            auto& block = bundle[4]->asTuple();
            test::assertTrue(block[0]->isAtom("Just"));
            auto& lambda = block[1]->asTuple();
            auto& dependency = lambda[2]->asList()[0]->asTuple();
            auto& named = dependency[3]->asList()[0]->asTuple();
            test::assertTrue(named[0]->isAtom("Kex.AST.NamedArgument"));
            test::assertEqual(named[1]->asBinaryStr(), std::string("git"));
        });
    });

    // ── BEAM file round-trip tests ────────────────────────────────────

    test::describe("BEAM file I/O", []() {
        test::it("round-trips a minimal BEAM file", []() {
            BeamFile bf;
            bf.chunks.push_back({"AtU8", {1, 2, 3}});
            bf.chunks.push_back({"Code", {4, 5, 6, 7}});
            auto bytes = writeBeamFile(bf);
            auto decoded = readBeamFile(bytes);
            test::assertEqual(decoded.chunks.size(), size_t(2));
            test::assertEqual(decoded.chunks[0].id, std::string("AtU8"));
            test::assertEqual(decoded.chunks[0].data.size(), size_t(3));
            test::assertEqual(decoded.chunks[1].id, std::string("Code"));
            test::assertEqual(decoded.chunks[1].data.size(), size_t(4));
        });

        test::it("setChunk replaces existing chunk", []() {
            BeamFile bf;
            bf.chunks.push_back({"KexI", {1}});
            bf.setChunk("KexI", {2, 3});
            test::assertEqual(bf.chunks.size(), size_t(1));
            test::assertEqual(bf.chunks[0].data.size(), size_t(2));
        });

        test::it("setChunk adds new chunk", []() {
            BeamFile bf;
            bf.chunks.push_back({"AtU8", {1}});
            bf.setChunk("KexI", {2});
            test::assertEqual(bf.chunks.size(), size_t(2));
            test::assertEqual(bf.findChunk("KexI")->data[0], uint8_t(2));
        });

        test::it("preserves padding on round-trip", []() {
            BeamFile bf;
            bf.chunks.push_back({"Test", {1, 2, 3}}); // 3 bytes → 1 byte padding
            bf.chunks.push_back({"Tes2", {4, 5}});    // 2 bytes → 2 bytes padding
            auto bytes = writeBeamFile(bf);
            auto decoded = readBeamFile(bytes);
            test::assertEqual(decoded.chunks[0].data.size(), size_t(3));
            test::assertEqual(decoded.chunks[0].data[0], uint8_t(1));
            test::assertEqual(decoded.chunks[1].data.size(), size_t(2));
            test::assertEqual(decoded.chunks[1].data[0], uint8_t(4));
        });

        test::it("rejects non-BEAM file", []() {
            std::vector<uint8_t> bad = {'N', 'O', 'P', 'E'};
            try {
                readBeamFile(bad);
                test::assertTrue(false, "should have thrown");
            } catch (const BeamError&) {}
        });
    });

    // ── KexI chunk round-trip tests ───────────────────────────────────

    test::describe("KexI serialization", []() {
        test::it("round-trips empty chunk", []() {
            KexiChunk chunk;
            chunk.metadata.unitId = "example/test";
            chunk.metadata.sourceModule = "Test";
            chunk.metadata.moduleAtom = "kex_test";
            chunk.metadata.role = KexiModuleRole::Entry;
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.version, KEXI_SCHEMA_VERSION);
            test::assertEqual(decoded.metadata.unitId, std::string("example/test"));
            test::assertEqual(decoded.metadata.sourceModule, std::string("Test"));
            test::assertEqual(decoded.metadata.moduleAtom, std::string("kex_test"));
            test::assertTrue(decoded.typeInterface.exports.empty());
            test::assertTrue(decoded.metadata.companions.empty());
        });

        test::it("round-trips exports", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_test";
            KexiExport exp;
            exp.name = "greet";
            exp.beamFunction = "greet_impl";
            exp.beamArity = 1;
            exp.isFoul = false;
            exp.paramTypes = {kexiPrimitive("String")};
            exp.returnType = kexiPrimitive("String");
            chunk.typeInterface.exports.push_back(std::move(exp));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.typeInterface.exports.size(), size_t(1));
            test::assertEqual(decoded.typeInterface.exports[0].name, std::string("greet"));
            test::assertEqual(
                decoded.typeInterface.exports[0].beamFunction, std::string("greet_impl"));
            test::assertEqual(decoded.typeInterface.exports[0].beamArity, 1);
            test::assertEqual(
                decoded.typeInterface.exports[0].paramTypes[0]->name, std::string("String"));
        });

        test::it("round-trips export param names (KexI v3)", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "Kex.Stream";
            KexiExport exp;
            exp.name = "Sequence";
            exp.beamFunction = "Sequence";
            exp.beamArity = 2;
            exp.paramNames = {"from", "step"};
            exp.paramTypes = {kexiPrimitive("Integer"), kexiFunc({}, kexiPrimitive("Integer"))};
            exp.returnType = kexiNamed("Stream", {kexiPrimitive("Integer")});
            chunk.typeInterface.exports.push_back(std::move(exp));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.typeInterface.exports.size(), size_t(1));
            auto& e = decoded.typeInterface.exports[0];
            test::assertEqual(e.paramNames.size(), size_t(2));
            test::assertEqual(e.paramNames[0], std::string("from"));
            test::assertEqual(e.paramNames[1], std::string("step"));
        });

        test::it("round-trips receiver param names (KexI v5)", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "Kex.Prelude";
            KexiReceiverFunction function;
            function.name = "await";
            function.beamFunction = "await";
            function.beamArity = 2;
            function.receiverType = kexiNamed("Task");
            function.paramTypes = {kexiPrimitive("Integer")};
            function.paramNames = {"timeout"};
            function.returnType = kexiUnknown();
            chunk.typeInterface.receiverFunctions.push_back(std::move(function));

            auto decoded = deserializeKexi(serializeKexi(chunk));

            test::assertEqual(decoded.typeInterface.receiverFunctions.size(), size_t(1));
            const auto& m = decoded.typeInterface.receiverFunctions[0];
            test::assertEqual(m.paramNames.size(), size_t(1));
            test::assertEqual(m.paramNames[0], std::string("timeout"));
        });

        test::it("round-trips ADTs with constructors", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "Kex.BinaryTree";
            KexiADT adt;
            adt.name = "Tree";
            adt.typeParams = {"a"};
            adt.constructors.push_back({"Empty", "Empty", {}, 0});
            adt.constructors.push_back({"Node", "Node", {"value", "left", "right"}, 3});
            chunk.metadata.adts.push_back(std::move(adt));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.metadata.adts.size(), size_t(1));
            auto& tree = decoded.metadata.adts[0];
            test::assertEqual(tree.name, std::string("Tree"));
            test::assertEqual(tree.typeParams.size(), size_t(1));
            test::assertEqual(tree.constructors.size(), size_t(2));
            test::assertEqual(tree.constructors[0].name, std::string("Empty"));
            test::assertEqual(tree.constructors[0].arity, 0);
            test::assertEqual(tree.constructors[1].name, std::string("Node"));
            test::assertEqual(tree.constructors[1].arity, 3);
            test::assertEqual(tree.constructors[1].fieldNames.size(), size_t(3));
        });

        test::it("round-trips trait definitions (KexI v4)", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "Kex.Contracts";
            KexiTraitDef trait;
            trait.name = "Readable";
            trait.requirements.push_back({"read", true});
            trait.requirements.push_back({"name", false});
            chunk.metadata.traitDefs.push_back(std::move(trait));

            auto decoded = deserializeKexi(serializeKexi(chunk));

            test::assertEqual(decoded.metadata.traitDefs.size(), size_t(1));
            test::assertEqual(decoded.metadata.traitDefs[0].name, std::string("Readable"));
            test::assertEqual(decoded.metadata.traitDefs[0].requirements.size(), size_t(2));
            test::assertTrue(decoded.metadata.traitDefs[0].requirements[0].isFoul);
            test::assertTrue(!decoded.metadata.traitDefs[0].requirements[1].isFoul);
        });

        test::it("round-trips companion with back-pointer", []() {
            KexiChunk chunk;
            chunk.metadata.unitId = "example/binary-tree";
            chunk.metadata.sourceModule = "BinaryTree";
            chunk.metadata.moduleAtom = "Kex.BinaryTree";
            chunk.metadata.role = KexiModuleRole::Companion;
            chunk.metadata.entryBackPointer = "kex_binary_tree";
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertTrue(decoded.metadata.role == KexiModuleRole::Companion);
            test::assertEqual(decoded.metadata.unitId, std::string("example/binary-tree"));
            test::assertEqual(decoded.metadata.sourceModule, std::string("BinaryTree"));
            test::assertEqual(decoded.metadata.entryBackPointer, std::string("kex_binary_tree"));
        });

        test::it("round-trips entry with companion manifest", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_test";
            chunk.metadata.role = KexiModuleRole::Entry;
            Hash128 hash = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
            chunk.metadata.companions.push_back({"Kex.Foo", "Kex.Foo.beam", hash});
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.metadata.companions.size(), size_t(1));
            test::assertEqual(decoded.metadata.companions[0].beamAtom, std::string("Kex.Foo"));
            test::assertEqual(
                decoded.metadata.companions[0].relativePath, std::string("Kex.Foo.beam"));
            test::assertTrue(
                decoded.metadata.companions[0].expectedHash == hash, "expected hash should match");
        });

        test::it("round-trips entry package policy", []() {
            KexiChunk chunk;
            chunk.metadata.unitId = "stdlib-artifact";
            chunk.metadata.sourceModule = "Core";
            chunk.metadata.moduleAtom = "kex_stdlib";
            chunk.metadata.package.id = "kex/stdlib";
            chunk.metadata.package.unitIds = {"stdlib-artifact"};
            chunk.metadata.package.automaticImports = {"Core"};
            chunk.metadata.package.receiverProviders = {"Core", "Collections"};

            auto decoded = deserializeKexi(serializeKexi(chunk));
            test::assertEqual(decoded.metadata.package.id, std::string("kex/stdlib"));
            test::assertEqual(decoded.metadata.package.unitIds.size(), size_t(1));
            test::assertEqual(decoded.metadata.package.automaticImports[0], std::string("Core"));
            test::assertEqual(decoded.metadata.package.receiverProviders.size(), size_t(2));
        });

        test::it("hash is stable across identical payloads", []() {
            KexiChunk c1, c2;
            c1.metadata.moduleAtom = "kex_test";
            c2.metadata.moduleAtom = "kex_test";
            auto h1 = computeInterfaceHash(c1);
            auto h2 = computeInterfaceHash(c2);
            test::assertTrue(h1 == h2, "identical chunks should have same hash");
        });

        test::it("hash changes when content changes", []() {
            KexiChunk c1, c2;
            c1.metadata.moduleAtom = "kex_test";
            c2.metadata.moduleAtom = "kex_other";
            auto h1 = computeInterfaceHash(c1);
            auto h2 = computeInterfaceHash(c2);
            test::assertTrue(h1 != h2, "hashes should differ for different content");
        });

        test::it("keeps implementation digest separate from interface hash", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_test";
            auto interfaceHash = computeInterfaceHash(chunk);
            chunk.artifactHash = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
            chunk.sourceHash = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
            chunk.intrinsicAbiVersion = kex::kIntrinsicAbiVersion;
            chunk.backendRepresentationVersion = kex::kBeamRepresentationVersion;

            auto decoded = deserializeKexi(serializeKexi(chunk));
            test::assertTrue(
                decoded.artifactHash == chunk.artifactHash, "artifact digest should round-trip");
            test::assertTrue(
                decoded.sourceHash == chunk.sourceHash, "source digest should round-trip");
            test::assertEqual(decoded.intrinsicAbiVersion, kex::kIntrinsicAbiVersion);
            test::assertEqual(
                decoded.backendRepresentationVersion, kex::kBeamRepresentationVersion);
            test::assertTrue(
                computeInterfaceHash(chunk) == interfaceHash,
                "build digests must not affect interface hash");
        });

        test::it("rejects unsupported schema version", []() {
            KexiChunk chunk;
            chunk.version = 999;
            chunk.metadata.moduleAtom = "kex_test";
            auto bytes = serializeKexi(chunk);
            try {
                deserializeKexi(bytes);
                test::assertTrue(false, "should have thrown");
            } catch (const EtfError& e) {
                std::string msg = e.what();
                test::assertTrue(msg.find("unsupported KexI schema version") != std::string::npos);
            }
        });

        test::it("round-trips functions with receiver types", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "Kex.BinaryTree";
            KexiReceiverFunction m;
            m.name = "insert";
            m.receiverType = kexiNamed("Tree", {kexiNamed("a")});
            m.beamArity = 2;
            m.isFoul = false;
            m.paramTypes = {kexiNamed("a")};
            m.returnType = kexiNamed("Tree", {kexiNamed("a")});
            m.beamFunction = "BinaryTree.insert";
            chunk.typeInterface.receiverFunctions.push_back(std::move(m));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.typeInterface.receiverFunctions.size(), size_t(1));
            auto& dm = decoded.typeInterface.receiverFunctions[0];
            test::assertEqual(dm.name, std::string("insert"));
            test::assertEqual(dm.beamArity, 2);
            test::assertEqual(dm.beamFunction, std::string("BinaryTree.insert"));
            test::assertEqual(dm.receiverType->name, std::string("Tree"));
            test::assertEqual(dm.receiverType->typeArgs.size(), size_t(1));
        });

        test::it("round-trips records with field types", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_test";
            KexiRecord rec;
            rec.name = "Point";
            rec.identity = "Geo.Point";
            rec.fields.push_back({"x", kexiPrimitive("Integer")});
            rec.fields.push_back({"y", kexiPrimitive("Integer")});
            chunk.metadata.records.push_back(std::move(rec));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            test::assertEqual(decoded.metadata.records.size(), size_t(1));
            auto& r = decoded.metadata.records[0];
            test::assertEqual(r.name, std::string("Point"));
            test::assertEqual(r.identity, std::string("Geo.Point"));
            test::assertEqual(r.fields.size(), size_t(2));
            test::assertEqual(r.fields[0].name, std::string("x"));
            test::assertEqual(r.fields[0].type->name, std::string("Integer"));
        });

        test::it("round-trips distinct types with their backing type", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "Kex.Accounts";
            KexiTypeExport type;
            type.name = "AccountId";
            type.isDistinct = true;
            type.backingType = kexiPrimitive("Integer");
            chunk.typeInterface.types.push_back(std::move(type));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto decoded = deserializeKexi(serializeKexi(chunk));
            test::assertEqual(decoded.typeInterface.types.size(), size_t(1));
            const auto& distinct = decoded.typeInterface.types.front();
            test::assertEqual(distinct.name, std::string("AccountId"));
            test::assertTrue(distinct.isDistinct);
            test::assertTrue(distinct.backingType != nullptr);
            test::assertEqual(distinct.backingType->name, std::string("Integer"));
        });

        test::it("round-trips complex type terms", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_test";
            KexiExport exp;
            exp.name = "complex";
            exp.beamArity = 1;
            exp.paramTypes = {
                kexiFunc({kexiPrimitive("Integer")}, kexiPrimitive("Bool")),
            };
            exp.returnType = kexiOptional(kexiList(kexiMap(
                kexiPrimitive("String"), kexiUnion({
                                             kexiPrimitive("Integer"),
                                             kexiNamed("Tree", {kexiNamed("a")}),
                                         }))));
            chunk.typeInterface.exports.push_back(std::move(exp));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto bytes = serializeKexi(chunk);
            auto decoded = deserializeKexi(bytes);

            auto& rt = decoded.typeInterface.exports[0].returnType;
            test::assertTrue(rt->kind == KexiType::Optional);
            test::assertTrue(rt->typeArgs[0]->kind == KexiType::List);
            test::assertTrue(rt->typeArgs[0]->typeArgs[0]->kind == KexiType::Map);
        });

        // Where each function is declared, for tooling to read its
        // documentation: a stdlib file by its path under the library root.
        test::it("round-trips where functions are declared", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_declared";
            KexiExport exp;
            exp.name = "parse";
            exp.beamArity = 1;
            exp.paramTypes = {kexiPrimitive("String")};
            exp.returnType = kexiPrimitive("Integer");
            exp.declaration = {
                .file = "parse.kex", .inStandardLibrary = true, .line = 12, .column = 5};
            chunk.typeInterface.exports.push_back(std::move(exp));
            KexiExport undeclared;
            undeclared.name = "loose";
            undeclared.returnType = kexiPrimitive("Integer");
            chunk.typeInterface.exports.push_back(std::move(undeclared));
            KexiReceiverFunction function;
            function.name = "count";
            function.beamFunction = "count";
            function.beamArity = 1;
            function.receiverType = kexiList(kexiNamed("a"));
            function.returnType = kexiPrimitive("Integer");
            function.declaration = {.file = "/work/app.kex", .line = 40, .column = 3};
            chunk.typeInterface.receiverFunctions.push_back(std::move(function));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            const auto decoded = deserializeKexi(serializeKexi(chunk));

            const auto& declared = decoded.typeInterface.exports[0].declaration;
            test::assertEqual(declared.file, std::string("parse.kex"));
            test::assertTrue(declared.inStandardLibrary);
            test::assertEqual(declared.line, 12);
            test::assertEqual(declared.column, 5);
            const auto& loose = decoded.typeInterface.exports[1].declaration;
            test::assertEqual(loose.line, 0);
            test::assertTrue(loose.file.empty());
            const auto& receiver = decoded.typeInterface.receiverFunctions[0].declaration;
            test::assertEqual(receiver.file, std::string("/work/app.kex"));
            test::assertFalse(receiver.inStandardLibrary);
            test::assertEqual(receiver.line, 40);
            test::assertEqual(receiver.column, 3);
        });

        test::it("collects where each function and clause is declared", []() {
            const std::string source = "let double(n: Integer) -> Integer = n * 2\n"
                                       "make String do\n"
                                       "  let shout -> String = this\n"
                                       "end\n"
                                       "# Implemented elsewhere: a signature line alone.\n"
                                       "elsewhere : Integer -> Integer\n"
                                       "trait Sized do\n"
                                       "  size : This -> Integer\n"
                                       "  let tiny?() -> Bool = this.size < 2\n"
                                       "end\n"
                                       "record Box do\n"
                                       "  n: Integer\n"
                                       "end\n"
                                       "make Box, implement: Sized do\n"
                                       "  let size -> Integer = this.n\n"
                                       "end\n";
            const auto collected = [&](const std::string& path) {
                kex::Lexer lexer(source, path);
                kex::Parser parser(lexer.tokenizeAll(), path);
                auto program = parser.parseProgram();
                CollectOptions options;
                options.moduleAtom = "kex_declared";
                return collectMetadata(program, options);
            };
            // A program's own file is kept as it is.
            const auto own = collected("/work/app.kex");
            const auto exported = [&](const std::string& name) {
                for (const auto& exp : own.typeInterface.exports) {
                    if (exp.name == name) {
                        return exp.declaration;
                    }
                }
                test::assertTrue(false, "no export " + name);
                return KexiDeclaration{};
            };
            // Every receiver function of this name and receiver type.
            const auto onReceiver = [&](const std::string& name, const std::string& receiver) {
                std::vector<KexiDeclaration> found;
                for (const auto& fn : own.typeInterface.receiverFunctions) {
                    if (fn.name == name && fn.receiverType && fn.receiverType->name == receiver) {
                        found.push_back(fn.declaration);
                    }
                }
                return found;
            };
            const auto doubled = exported("double");
            test::assertEqual(doubled.file, std::string("/work/app.kex"));
            test::assertFalse(doubled.inStandardLibrary);
            test::assertEqual(doubled.line, 1);
            const auto shout = onReceiver("shout", "String");
            test::assertEqual(shout.size(), size_t(1));
            test::assertEqual(shout[0].line, 3);
            // A signature line alone is declared where it is written.
            test::assertEqual(exported("elsewhere").line, 6);
            // A trait's default and its requirement are declared in the
            // trait; the copies its implementors receive at load carry it.
            const auto tiny = onReceiver("tiny?", "_");
            test::assertEqual(tiny.size(), size_t(1));
            test::assertEqual(tiny[0].line, 9);
            const auto required = onReceiver("size", "_");
            test::assertEqual(required.size(), size_t(1));
            test::assertEqual(required[0].line, 8);
            // A standard-library file is stored under the library root, so an
            // installed toolchain finds it in its own copy.
            const auto root = kex::standardLibraryRoot();
            test::assertTrue(root.has_value(), "no standard library root");
            const auto stdlib = collected((*root / "declared.kex").string());
            const auto& inLibrary = stdlib.typeInterface.exports.front().declaration;
            test::assertEqual(inLibrary.file, std::string("declared.kex"));
            test::assertTrue(inLibrary.inStandardLibrary);
            test::assertEqual(inLibrary.line, 1);
        });

        test::it("round-trips intersections and open records", []() {
            KexiChunk chunk;
            chunk.metadata.moduleAtom = "kex_intersections";
            KexiExport exp;
            exp.name = "named";
            exp.beamArity = 1;
            exp.paramTypes = {kexiIntersection({
                kexiNamed("Inspectable"),
                kexiRecord({"name"}, {kexiPrimitive("String")}),
            })};
            exp.returnType = kexiPrimitive("String");
            chunk.typeInterface.exports.push_back(std::move(exp));
            chunk.interfaceHash = computeInterfaceHash(chunk);

            auto decoded = deserializeKexi(serializeKexi(chunk));
            const auto& param = decoded.typeInterface.exports.front().paramTypes.front();
            test::assertTrue(param->kind == KexiType::Intersection);
            test::assertTrue(param->typeArgs.size() == 2);
            const auto& record = param->typeArgs[1];
            test::assertTrue(record->kind == KexiType::Record);
            test::assertEqual(record->fieldNames.front(), std::string("name"));
            test::assertEqual(record->typeArgs.front()->name, std::string("String"));
        });
    });

    test::describe("KexI analyzed interfaces", []() {
        test::it("collects flattened nested-module metadata", []() {
            kex::Lexer lexer(
                "module Web do\n"
                "  module Types do\n"
                "    let build(path: String) = path\n"
                "    record Request do\n"
                "      path: String\n"
                "    end\n"
                "  end\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            CollectOptions options;
            options.moduleAtom = "kex_flattened";
            options.flattenModules = true;
            auto chunk = collectMetadata(program, options);
            test::assertEqual(chunk.metadata.records.size(), size_t(1));
            test::assertEqual(chunk.metadata.records[0].name, std::string("Request"));
            test::assertEqual(chunk.metadata.records[0].fields[0].name, std::string("path"));
            test::assertEqual(chunk.typeInterface.exports.size(), size_t(1));
            test::assertEqual(chunk.typeInterface.exports[0].name, std::string("Web.Types.build"));
            test::assertEqual(
                chunk.typeInterface.exports[0].beamFunction, std::string("Web__Types__build"));
        });

        test::it("collects nested receiver functions for unit routing", []() {
            kex::Lexer lexer(
                "module Web do\n"
                "  record Server do\n"
                "    port: Integer\n"
                "  end\n"
                "  make Server do\n"
                "    let start = this\n"
                "  end\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            CollectOptions options;
            options.moduleAtom = "kex_flattened";
            options.flattenModules = true;

            auto chunk = collectMetadata(program, options);

            test::assertEqual(chunk.typeInterface.receiverFunctions.size(), size_t(1));
            test::assertEqual(chunk.typeInterface.receiverFunctions[0].name, std::string("start"));
            test::assertEqual(
                chunk.typeInterface.receiverFunctions[0].beamFunction, std::string("start"));
        });

        test::it("collects a nested module companion by qualified name", []() {
            kex::Lexer lexer(
                "module Web do\n"
                "  module Response do\n"
                "    let text(body: String) = body\n"
                "  end\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            CollectOptions options;
            options.moduleAtom = "Kex.Web.Response";
            options.moduleName = "Web.Response";
            options.role = KexiModuleRole::Companion;
            options.entryBackPointer = "kex_prelude";
            auto chunk = collectMetadata(program, options);
            test::assertEqual(chunk.typeInterface.exports.size(), size_t(1));
            test::assertEqual(chunk.typeInterface.exports[0].name, std::string("text"));
            test::assertEqual(chunk.typeInterface.receiverFunctions.size(), size_t(1));
            test::assertEqual(chunk.typeInterface.receiverFunctions[0].name, std::string("text"));
            test::assertEqual(
                chunk.typeInterface.receiverFunctions[0].receiverType->name, std::string("String"));
            test::assertEqual(chunk.metadata.sourceModule, std::string("Web.Response"));
        });

        test::it("labels an entry while collecting top-level declarations", []() {
            kex::Lexer lexer("let visible(x: Int): Int = x\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            CollectOptions options;
            options.moduleAtom = "entry";
            options.moduleName = "Public.Entry";
            options.collectTopLevel = true;

            auto chunk = collectMetadata(program, options);

            test::assertEqual(chunk.metadata.sourceModule, std::string("Public.Entry"));
            test::assertEqual(chunk.typeInterface.exports.size(), size_t(1));
            test::assertEqual(chunk.typeInterface.exports[0].name, std::string("visible"));
        });

        test::it("uses inferred function results instead of syntax-only unknowns", []() {
            kex::Lexer lexer(
                "let double(n: Integer) = n * 2\n"
                "let answer() = 42\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            kex::semantic::Analyzer analyzer;
            test::assertTrue(analyzer.analyze(program), "fixture should pass semantic analysis");

            CollectOptions options;
            options.moduleAtom = "kex_inferred";
            options.analysis = &analyzer;
            auto chunk = collectMetadata(program, options);
            test::assertEqual(chunk.typeInterface.exports.size(), size_t(2));

            const auto& doubleExport = chunk.typeInterface.exports[0];
            test::assertEqual(doubleExport.name, std::string("double"));
            test::assertEqual(doubleExport.paramTypes.size(), size_t(1));
            test::assertTrue(doubleExport.paramTypes[0]->kind == KexiType::Primitive);
            test::assertEqual(doubleExport.paramTypes[0]->name, std::string("Integer"));
            test::assertTrue(doubleExport.returnType->kind == KexiType::Primitive);
            test::assertEqual(doubleExport.returnType->name, std::string("Integer"));

            auto decoded = deserializeKexi(serializeKexi(chunk));
            test::assertEqual(
                decoded.typeInterface.exports[0].returnType->name, std::string("Integer"));
            test::assertEqual(
                decoded.typeInterface.exports[1].returnType->name, std::string("Integer"));
        });

        test::it("falls back to annotations when analysis is unavailable", []() {
            kex::Lexer lexer("let identity(value: String) -> String = value\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            CollectOptions options;
            options.moduleAtom = "kex_syntax_fallback";
            auto chunk = collectMetadata(program, options);
            test::assertEqual(chunk.typeInterface.exports.size(), size_t(1));
            test::assertEqual(
                chunk.typeInterface.exports[0].paramTypes[0]->name, std::string("String"));
            test::assertEqual(
                chunk.typeInterface.exports[0].returnType->name, std::string("String"));
        });

        test::it("keeps same-named module exports attached to their declarations", []() {
            kex::Lexer lexer(
                "module Numbers do\n"
                "  let value() = 42\n"
                "end\n"
                "module Flags do\n"
                "  let value() = true\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            kex::semantic::Analyzer analyzer;
            test::assertTrue(analyzer.analyze(program), "fixture should pass semantic analysis");

            CollectOptions numberOptions;
            numberOptions.unitId = "fixture/modules";
            numberOptions.moduleAtom = "kex_numbers";
            numberOptions.moduleName = "Numbers";
            numberOptions.analysis = &analyzer;
            auto numbers = collectMetadata(program, numberOptions);
            test::assertEqual(numbers.metadata.unitId, std::string("fixture/modules"));
            test::assertEqual(numbers.metadata.sourceModule, std::string("Numbers"));
            test::assertEqual(numbers.typeInterface.exports[0].beamFunction, std::string("value"));
            test::assertEqual(
                numbers.typeInterface.exports[0].returnType->name, std::string("Integer"));

            CollectOptions flagOptions;
            flagOptions.moduleAtom = "kex_flags";
            flagOptions.moduleName = "Flags";
            flagOptions.analysis = &analyzer;
            auto flags = collectMetadata(program, flagOptions);
            test::assertEqual(flags.typeInterface.exports[0].returnType->name, std::string("Bool"));
        });

        test::it("uses analyzed receiver-function results", []() {
            kex::Lexer lexer(
                "make Integer do\n"
                "  let doubled = this * 2\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            kex::semantic::Analyzer analyzer;
            test::assertTrue(analyzer.analyze(program), "fixture should pass semantic analysis");

            CollectOptions options;
            options.moduleAtom = "kex_integer_extension";
            options.analysis = &analyzer;
            auto chunk = collectMetadata(program, options);
            test::assertEqual(chunk.typeInterface.receiverFunctions.size(), size_t(1));
            test::assertEqual(
                chunk.typeInterface.receiverFunctions[0].name, std::string("doubled"));
            test::assertEqual(
                chunk.typeInterface.receiverFunctions[0].beamFunction, std::string("doubled"));
            test::assertEqual(
                chunk.typeInterface.receiverFunctions[0].returnType->name, std::string("Integer"));
            test::assertEqual(
                chunk.metadata.functionOwnership[0].beamFunction, std::string("doubled"));
        });

        test::it("collects trait default receiver functions", []() {
            kex::Lexer lexer(
                "trait Enumerable do\n"
                "  foul reduce : Integer -> Integer\n"
                "  let map(f) = ()\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();

            CollectOptions options;
            options.moduleAtom = "kex_trait_defaults";
            options.flattenModules = true;
            auto chunk = collectMetadata(program, options);

            test::assertEqual(chunk.typeInterface.receiverFunctions.size(), size_t(2));
            const auto& function = chunk.typeInterface.receiverFunctions[0];
            test::assertEqual(function.name, std::string("map"));
            test::assertEqual(function.beamFunction, std::string("map"));
            test::assertEqual(function.beamArity, 2);
            test::assertTrue(function.receiverType->kind == KexiType::Constrained);
            test::assertEqual(function.receiverType->name, std::string("_"));
            test::assertEqual(function.receiverType->traitName, std::string("Enumerable"));
            test::assertEqual(chunk.metadata.functionOwnership.size(), size_t(1));
            test::assertEqual(chunk.metadata.functionOwnership[0].functionName, std::string("map"));
            test::assertEqual(chunk.metadata.traitDefs.size(), size_t(1));
            test::assertEqual(chunk.metadata.traitDefs[0].name, std::string("Enumerable"));
            test::assertEqual(chunk.metadata.traitDefs[0].requirements.size(), size_t(1));
            test::assertEqual(
                chunk.metadata.traitDefs[0].requirements[0].name, std::string("reduce"));
            test::assertTrue(chunk.metadata.traitDefs[0].requirements[0].isFoul);
        });
    });

    test::describe("package interface policy", []() {
        test::it("validates package-owned automatic modules", []() {
            kex::module::PackageMetadata package;
            package.id = "example/stdlib";
            package.unitIds = {"stdlib-artifact"};
            package.automaticImports = {"Core"};
            package.receiverProviders = {"Collections"};
            std::vector<kex::module::PackageModuleIdentity> available = {
                {"stdlib-artifact", "Core"},
                {"stdlib-artifact", "Collections"},
                {"application-artifact", "Application"},
            };
            test::assertTrue(kex::module::validatePackageMetadata(package, available).empty());

            package.receiverProviders.push_back("Application");
            auto errors = kex::module::validatePackageMetadata(package, available);
            test::assertEqual(errors.size(), size_t(1));
            test::assertTrue(errors[0].message.find("unit it does not own") != std::string::npos);
        });

        test::it("restores nullary constructor refinements from KexI", []() {
            namespace fs = std::filesystem;
            auto root = fs::temp_directory_path() / "kex-constructor-interface-test";
            fs::create_directories(root);
            auto beamPath = (root / "units.beam").string();
            KexiChunk chunk;
            chunk.metadata.unitId = "units-fixture";
            chunk.metadata.sourceModule = "Units";
            chunk.metadata.moduleAtom = "kex_units_fixture";
            chunk.intrinsicAbiVersion = kex::kIntrinsicAbiVersion;
            chunk.backendRepresentationVersion = kex::kBeamRepresentationVersion;
            KexiADT adt;
            adt.name = "TimeUnit";
            adt.constructors.push_back({"Hour", "Hour", {}, 0});
            chunk.metadata.adts.push_back(std::move(adt));
            KexiExport hour;
            hour.name = "Hour";
            hour.beamFunction = "Hour";
            hour.returnType = kexiNamed("TimeUnit");
            chunk.typeInterface.exports.push_back(std::move(hour));
            auto declarations = chunk;
            declarations.metadata.unitId = "units-declarations";
            declarations.metadata.sourceModule = "Prelude";
            declarations.metadata.moduleAtom = "kex_units_declarations";
            declarations.typeInterface.exports.clear();
            chunk.metadata.adts.clear();
            BeamFile beam;
            beam.setChunk("Code", {1, 2, 3, 4});
            chunk.artifactHash = computeArtifactHash(beam);
            beam.setChunk(KEXI_CHUNK_ID, serializeKexi(chunk));
            writeBeamFile(beam, beamPath);
            declarations.artifactHash = computeArtifactHash(beam);
            beam.setChunk(KEXI_CHUNK_ID, serializeKexi(declarations));
            const auto declarationsPath = (root / "declarations.beam").string();
            writeBeamFile(beam, declarationsPath);
            KexiRegistry registry;
            test::assertTrue(registry.loadUnit(beamPath).empty());
            test::assertTrue(registry.loadUnit(declarationsPath).empty());
            const auto interfaces = registry.buildSemanticInterfaces();
            const auto& constructor = interfaces.modules.at("Units").exports.at("Hour").front();
            test::assertTrue(constructor.isConstructor);
            test::assertEqual(constructor.constructorOwner, std::string("TimeUnit"));
            test::assertEqual(
                kex::semantic::typeToString(constructor.signature.result), std::string("Hour"));
            fs::remove_all(root);
        });

        test::it("only searches declared receiver-function providers", []() {
            namespace fs = std::filesystem;
            auto root = fs::temp_directory_path() / "kex-package-policy-test";
            fs::remove_all(root);
            fs::create_directories(root);
            auto beamPath = (root / "fixture.kx.beam").string();

            KexiChunk chunk;
            chunk.metadata.unitId = "fixture-artifact";
            chunk.metadata.sourceModule = "Numbers";
            chunk.metadata.moduleAtom = "kex_fixture";
            chunk.intrinsicAbiVersion = kex::kIntrinsicAbiVersion;
            chunk.backendRepresentationVersion = kex::kBeamRepresentationVersion;
            KexiReceiverFunction doubled;
            doubled.name = "doubled";
            doubled.beamFunction = "doubled";
            doubled.receiverType = kexiPrimitive("Integer");
            doubled.returnType = kexiPrimitive("Integer");
            chunk.typeInterface.receiverFunctions.push_back(std::move(doubled));
            KexiReceiverFunction scaled;
            scaled.name = "scaled";
            scaled.beamFunction = "scaled";
            scaled.beamArity = 2;
            scaled.receiverType = kexiPrimitive("Integer");
            scaled.paramTypes = {kexiPrimitive("Integer")};
            scaled.paramNames = {"factor"};
            scaled.returnType = kexiPrimitive("Integer");
            chunk.typeInterface.receiverFunctions.push_back(std::move(scaled));
            KexiExport answer;
            answer.name = "answer";
            answer.beamFunction = "answer";
            answer.returnType = kexiPrimitive("Integer");
            chunk.typeInterface.exports.push_back(std::move(answer));
            KexiExport narrow;
            narrow.name = "narrow";
            narrow.beamFunction = "narrow";
            narrow.paramTypes = {kexiPrimitive("Int32")};
            narrow.returnType = kexiPrimitive("Float");
            narrow.beamArity = 1;
            chunk.typeInterface.exports.push_back(std::move(narrow));

            BeamFile beam;
            beam.setChunk("Code", {1, 2, 3, 4});
            chunk.artifactHash = computeArtifactHash(beam);
            beam.setChunk(KEXI_CHUNK_ID, serializeKexi(chunk));
            writeBeamFile(beam, beamPath);

            KexiRegistry registry;
            test::assertTrue(registry.loadUnit(beamPath).empty());
            test::assertTrue(
                registry.findReceiverFunctions("doubled", "Integer").empty(),
                "loaded modules are not implicit receiver providers");
            test::assertTrue(
                registry.buildExternalModules().receiverFunctions.empty(),
                "IR receiver routing is not populated implicitly");
            test::assertTrue(
                registry.buildSemanticInterfaces().receiverFunctions.empty(),
                "semantic receiver lookup is not populated implicitly");

            kex::module::PackageMetadata package;
            package.id = "example/numbers";
            package.unitIds = {"fixture-artifact"};
            package.automaticImports = {"Numbers"};
            package.receiverProviders = {"Numbers"};
            test::assertTrue(registry.declarePackage(package).empty());
            test::assertEqual(registry.automaticImportModules().size(), size_t(1));
            auto matches = registry.findReceiverFunctions("doubled", "Integer");
            test::assertEqual(matches.size(), size_t(1));
            test::assertEqual(matches[0].first, std::string("kex_fixture"));
            auto external = registry.buildExternalModules();
            test::assertEqual(external.receiverFunctions["doubled"].size(), size_t(1));
            test::assertEqual(
                external.receiverFunctions["doubled"][0].moduleAtom, std::string("kex_fixture"));
            test::assertEqual(
                external.receiverFunctions["scaled"][0].paramNames[0], std::string("factor"));
            auto semantic = registry.buildSemanticInterfaces();
            test::assertTrue(semantic.modules.count("Numbers") > 0);
            test::assertTrue(semantic.modules["Numbers"].automaticImport);
            test::assertEqual(
                semantic.modules["Numbers"].backendModule, std::string("kex_fixture"));
            test::assertEqual(semantic.modules["Numbers"].exports["answer"].size(), size_t(1));
            const auto& narrowSignature =
                semantic.modules["Numbers"].exports["narrow"][0].signature;
            test::assertEqual(
                kex::semantic::typeToString(narrowSignature.params[0]), std::string("Int32"));
            // `Float` is the float type, as `Integer` is the integer one
            // (docs/typechecker-hm-plan.md §14 item 7), not a bound.
            test::assertTrue(
                std::holds_alternative<kex::semantic::SizedFloatType>(
                    narrowSignature.result->kind));
            test::assertEqual(semantic.receiverFunctions["doubled"].size(), size_t(1));
            const auto& receiver = semantic.receiverFunctions["doubled"][0];
            test::assertEqual(receiver.backendModule, std::string("kex_fixture"));
            test::assertEqual(receiver.signature.params.size(), size_t(1));
            test::assertTrue(
                std::holds_alternative<kex::semantic::PrimitiveType>(
                    receiver.signature.params[0]->kind));
            test::assertEqual(
                kex::semantic::typeToString(receiver.signature.result), std::string("Integer"));
            test::assertEqual(
                semantic.receiverFunctions["scaled"][0].paramNames[0], std::string("factor"));

            auto competing = package;
            competing.id = "example/competing";
            auto conflict = registry.declarePackage(competing);
            test::assertEqual(conflict.size(), size_t(1));
            test::assertTrue(conflict[0].message.find("already owned") != std::string::npos);

            fs::remove_all(root);
        });

        test::it("loads package policy from an entry module", []() {
            namespace fs = std::filesystem;
            auto root = fs::temp_directory_path() / "kex-embedded-package-test";
            fs::remove_all(root);
            fs::create_directories(root);
            auto beamPath = (root / "stdlib.kx.beam").string();

            KexiChunk chunk;
            chunk.metadata.unitId = "stdlib-artifact";
            chunk.metadata.sourceModule = "Core";
            chunk.metadata.moduleAtom = "kex_stdlib";
            chunk.intrinsicAbiVersion = kex::kIntrinsicAbiVersion;
            chunk.backendRepresentationVersion = kex::kBeamRepresentationVersion;
            chunk.metadata.package.id = "kex/stdlib";
            chunk.metadata.package.unitIds = {"stdlib-artifact"};
            chunk.metadata.package.automaticImports = {"Core"};
            chunk.metadata.package.receiverProviders = {"Core"};
            KexiReceiverFunction identity;
            identity.name = "identity";
            identity.beamFunction = "identity";
            identity.receiverType = kexiPrimitive("Integer");
            identity.returnType = kexiPrimitive("Integer");
            chunk.typeInterface.receiverFunctions.push_back(std::move(identity));

            BeamFile beam;
            beam.setChunk("Code", {1, 2, 3, 4});
            chunk.artifactHash = computeArtifactHash(beam);
            beam.setChunk(KEXI_CHUNK_ID, serializeKexi(chunk));
            writeBeamFile(beam, beamPath);

            KexiRegistry registry;
            test::assertTrue(registry.loadUnit(beamPath).empty());
            test::assertEqual(registry.automaticImportModules().size(), size_t(1));
            test::assertEqual(
                registry.findReceiverFunctions("identity", "Integer").size(), size_t(1));

            fs::remove_all(root);
        });

        test::it("rejects an implementation change with an unchanged interface", []() {
            namespace fs = std::filesystem;
            auto root = fs::temp_directory_path() / "kex-artifact-hash-test";
            fs::remove_all(root);
            fs::create_directories(root);
            auto beamPath = (root / "fixture.kx.beam").string();

            KexiChunk chunk;
            chunk.metadata.unitId = "fixture-artifact";
            chunk.metadata.sourceModule = "Fixture";
            chunk.metadata.moduleAtom = "kex_fixture";
            BeamFile beam;
            beam.setChunk("Code", {1, 2, 3, 4});
            chunk.artifactHash = computeArtifactHash(beam);
            const auto interfaceHash = computeInterfaceHash(chunk);
            beam.setChunk(KEXI_CHUNK_ID, serializeKexi(chunk));
            writeBeamFile(beam, beamPath);

            auto changed = readBeamFile(beamPath);
            changed.findChunk("Code")->data[0] = 9;
            writeBeamFile(changed, beamPath);

            KexiRegistry registry;
            auto errors = registry.loadUnit(beamPath);
            test::assertEqual(errors.size(), size_t(1));
            test::assertTrue(
                errors[0].message.find("implementation digest mismatch") != std::string::npos,
                errors[0].message);
            auto embedded = deserializeKexi(changed.findChunk(KEXI_CHUNK_ID)->data);
            test::assertTrue(
                embedded.interfaceHash == interfaceHash,
                "implementation change must preserve interface hash");

            fs::remove_all(root);
        });

        test::it("rejects an incompatible private intrinsic ABI", []() {
            namespace fs = std::filesystem;
            auto root = fs::temp_directory_path() / "kex-intrinsic-abi-test";
            fs::remove_all(root);
            fs::create_directories(root);
            auto beamPath = (root / "fixture.kx.beam").string();

            KexiChunk chunk;
            chunk.metadata.unitId = "fixture-artifact";
            chunk.metadata.sourceModule = "Fixture";
            chunk.metadata.moduleAtom = "kex_fixture";
            chunk.intrinsicAbiVersion = kex::kIntrinsicAbiVersion + 1;
            chunk.backendRepresentationVersion = kex::kBeamRepresentationVersion;
            BeamFile beam;
            beam.setChunk("Code", {1, 2, 3, 4});
            chunk.artifactHash = computeArtifactHash(beam);
            beam.setChunk(KEXI_CHUNK_ID, serializeKexi(chunk));
            writeBeamFile(beam, beamPath);

            KexiRegistry registry;
            auto errors = registry.loadUnit(beamPath);
            test::assertEqual(errors.size(), size_t(1));
            test::assertTrue(
                errors[0].message.find("private intrinsic ABI") != std::string::npos,
                errors[0].message);

            fs::remove_all(root);
        });
    });

    // ── Integration: real BEAM file ───────────────────────────────────

    test::describe("KexI in real BEAM files", []() {
        test::it("can attach and read back KexI from a BEAM file", []() {
            // Create a minimal BEAM file
            BeamFile bf;
            bf.chunks.push_back({"AtU8", {0, 0, 0, 1, 4, 't', 'e', 's', 't'}});
            bf.chunks.push_back(
                {"Code", {0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 1, 1, 3, 153, 0}});

            KexiChunk chunk;
            chunk.metadata.moduleAtom = "test_mod";
            chunk.metadata.role = KexiModuleRole::Entry;
            KexiExport hello;
            hello.name = "hello";
            hello.beamFunction = "hello";
            hello.returnType = kexiPrimitive("String");
            chunk.typeInterface.exports.push_back(std::move(hello));
            chunk.interfaceHash = computeInterfaceHash(chunk);
            auto payload = serializeKexi(chunk);

            bf.setChunk(KEXI_CHUNK_ID, std::move(payload));
            auto bytes = writeBeamFile(bf);
            auto decoded = readBeamFile(bytes);

            auto* kexiChunk = decoded.findChunk(KEXI_CHUNK_ID);
            test::assertTrue(kexiChunk != nullptr, "KexI chunk should exist");

            auto kc = deserializeKexi(kexiChunk->data);
            test::assertEqual(kc.metadata.moduleAtom, std::string("test_mod"));
            test::assertEqual(kc.typeInterface.exports.size(), size_t(1));
            test::assertEqual(kc.typeInterface.exports[0].name, std::string("hello"));
        });
    });

    // Artifact digests must come out identical on every platform: a native
    // build writes them into the compiled stdlib unit, and other builds —
    // macOS, which hashes with CommonCrypto, and wasm among
    // them — verify against them. A divergence would surface far from its cause, as an
    // "implementation digest mismatch" on a perfectly good artifact. These
    // are the FIPS 180-4 vectors, truncated to the 128 bits KexI stores.
    test::describe("content hashing", []() {
        const auto hashOf = [](const std::string& input) {
            std::vector<uint8_t> bytes(input.begin(), input.end());
            auto hash = kex::beam::computeContentHash(bytes);
            std::string out;
            for (unsigned char byte : hash) {
                const char* digits = "0123456789abcdef";
                out += digits[byte >> 4];
                out += digits[byte & 0xf];
            }
            return out;
        };

        test::it("hashes every length around a block, as the platform does", []() {
            std::vector<uint8_t> bytes;
            std::string digests;
            for (size_t size = 0; size <= 260; ++size) {
                const auto digest = kex::hexEncode(kex::portableSha256(bytes));
                test::assertEqual(digest, kex::sha256Hex(std::span<const uint8_t>(bytes)));
                digests += digest;
                bytes.push_back(static_cast<uint8_t>(size * 131 + 7));
            }
            // The digest of all of them, computed with OpenSSL.
            test::assertEqual(
                kex::sha256Hex(digests),
                std::string("a7c6720ec5d79b6c8501cedb5ff9c4c376f9000a6c4f8817152fa927efb9e7b6"));
        });

        test::it("hashes the empty input", [&]() {
            test::assertEqual(hashOf(""), std::string("e3b0c44298fc1c149afbf4c8996fb924"));
        });

        test::it("hashes a single block", [&]() {
            test::assertEqual(hashOf("abc"), std::string("ba7816bf8f01cfea414140de5dae2223"));
        });

        test::it("hashes across the two-block padding boundary", [&]() {
            // 56 bytes: the length field no longer fits in the first block.
            test::assertEqual(
                hashOf("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
                std::string("248d6a61d20638b8e5c026930c3e6039"));
        });

        test::it("hashes a multi-block input", [&]() {
            test::assertEqual(
                hashOf(std::string(1000, 'a')), std::string("41edece42d63e8d9bf515a9ba6932e1c"));
        });
    });

    return test::runAll();
}
