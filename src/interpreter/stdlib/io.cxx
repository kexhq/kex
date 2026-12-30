#include "../evaluator.hxx"
#include "../../common/color.hxx"
#include "../../common/utf8.hxx"
#include <iostream>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <optional>
#endif

namespace kex::interpreter {

#ifdef __EMSCRIPTEN__
namespace {

// Console input in a browser, one line per ask.
//
// stdin is not usable here. Emscripten's TTY read() loops its get_char over
// the WHOLE requested length, and get_char re-prompts whenever its buffer
// runs dry — so a single `std::getline`, which asks libc++ for a buffer's
// worth, reopens the `prompt()` dialog line after line and only stops when
// the user cancels it (EOF). Every line after the first then sits in libc++'s
// buffer and comes back out of a LATER IO.readLine, so the input also arrives
// stale. Reading a line straight from JS keeps one ask to one line.
//
// A page can answer the ask itself by defining `Module.kexReadLine` (or a
// global `kexReadLine`): a function returning the line, or null at EOF. That
// is the hook a REPL with its own terminal should use rather than leaving
// the reader on the browser's modal. Without one, this falls back to a single
// `window.prompt` per line, which is what the plain page gets.
//
// Outside a browser — the wasm CLI under Node — there is no dialog to reopen
// and no hook, and Emscripten reads fd 0 like any other program. That case
// answers `NoReader` and the caller stays on plain stdin.
enum class ReadKind { Line, Eof, NoReader };
struct ReadResult {
    ReadKind kind = ReadKind::Eof;
    std::string text;
};

// The reply is prefixed by one character because the JS boundary is a C
// string: "0" is EOF, "2" is "no browser reader here", and "1<line>" is a
// line — so an empty line stays distinct from end of input.
auto browserReadLine() -> ReadResult {
    char* raw = emscripten_run_script_string(
        "(function () {"
        "  var read = (typeof Module !== 'undefined' && Module.kexReadLine)"
        "    || (typeof globalThis !== 'undefined' && globalThis.kexReadLine);"
        "  if (!read) {"
        "    if (typeof window === 'undefined' || !window.prompt) return '2';"
        "    read = function () { return window.prompt('Input: '); };"
        "  }"
        "  var line = read();"
        "  return (line === null || line === undefined) ? '0' : '1' + line;"
        "})()");
    if (!raw || raw[0] == '0') {
        return {ReadKind::Eof, {}};
    }
    if (raw[0] == '2') {
        return {ReadKind::NoReader, {}};
    }
    return {ReadKind::Line, std::string(raw + 1)};
}

// What `browserReadLine` handed over and `IO.get` has not consumed yet. A
// line arrives whole, so a per-character read has to keep the rest of it —
// asking JS again would drop everything after the first character.
std::string& browserInputBuffer() {
    static std::string buffer;
    return buffer;
}

// Fills the buffer if it is empty, and says what happened: a buffered line,
// end of input, or no browser reader at all (leaving the caller on stdin).
auto browserBufferLine() -> ReadKind {
    if (!browserInputBuffer().empty()) {
        return ReadKind::Line;
    }
    auto result = browserReadLine();
    if (result.kind != ReadKind::Line) {
        return result.kind;
    }
    browserInputBuffer() = result.text + "\n";
    return ReadKind::Line;
}

} // namespace
#endif

auto Evaluator::registerIOBuiltins() -> void {
    // Renders a value through a presentation protocol. Which implementation
    // that is — a concrete one, the owning ADT's, or the trait's generic make
    // block — is ordinary trait dispatch, so this asks the resolver rather
    // than naming any trait itself.
    auto protocolText = [this](
                            const ValuePtr& value, const std::string& function,
                            std::vector<ValuePtr> extra = {}) {
        std::vector<ValuePtr> args{value};
        args.insert(args.end(), extra.begin(), extra.end());
        auto target = resolveFunctionName(value, function, nullptr);
        if (m_functionValues.count(target)) {
            auto rendered = callFunction(target, std::move(args), {}, {});
            if (auto* text = std::get_if<StringValue>(&rendered->data)) {
                return text->value;
            }
        }
        return function == "inspectValue" ? value->inspect() : value->toString();
    };
    auto aliasDual = [this](const std::string& alias, const std::string& target) {
        auto value = m_globalEnv->get(target);
        m_globalEnv->define(alias, value);
        defineIntrinsic(alias, value);
    };

    defineModule("IO");

    // IO.printLine(msg...) — stringify args, write to stdout, trailing newline.
    defineDual("IO.printLine", [this, protocolText](std::vector<ValuePtr> args) -> ValuePtr {
        std::string out;
        for (const auto& arg : args) {
            out += protocolText(arg, "showValue");
        }
        out += "\n";
        m_output += out;
        if (m_mockIO) {
            m_mockIOOutput += out;
        } else {
            std::cout << out;
        }
        return Value::unit();
    });

    // IO.print(msg...) — like printLine but without the trailing newline.
    defineDual("IO.print", [this, protocolText](std::vector<ValuePtr> args) -> ValuePtr {
        std::string out;
        for (const auto& arg : args) {
            out += protocolText(arg, "showValue");
        }
        m_output += out;
        if (m_mockIO) {
            m_mockIOOutput += out;
        } else {
            std::cout << out;
        }
        return Value::unit();
    });

    // Registered under BOTH `IO.inspect` and the bare `inspect` UFCS name, so
    // the two spellings are one operation — printing the value and returning
    // it unchanged. They used to be different functions, and which one a call
    // reached depended on how it was written (kexhq/kex#143). Mock.IO capture
    // lives here, so it covers both.
    auto inspectValue = [this, protocolText](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        const auto& val = args[0];
        const auto rendered =
            protocolText(val, "inspectValue", {Value::boolean(kex::color::enabled)});
        if (m_mockIO) {
            m_mockIOOutput += rendered + " : " + val->typeName() + "\n";
        } else {
            std::cerr << rendered << " " << kex::color::apply(kex::color::gray) << ":"
                      << kex::color::apply(kex::color::reset) << " "
                      << kex::color::apply(kex::color::cyan) << val->typeName()
                      << kex::color::apply(kex::color::reset) << "\n";
        }
        return val;
    };
    defineDual("IO.inspect", inspectValue);
    definePublic("inspect", inspectValue);

    // The rendering half, for the Kex-level `inspect` in showable.kex: the caller
    // has already produced the text through the Inspectable protocol, so this
    // only writes it. BEAM has had `kex_intrinsic_io:inspectRendered/2` all
    // along; the walker never did, because its `IO.inspect` is native and the
    // Kex body was dead code there (kexhq/kex#143). Mock.IO capture is applied
    // here too, so a mocked run sees `.inspect` output like any other.
    defineIntrinsic("IO.inspectRendered", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        const auto& val = args[0];
        const std::string rendered =
            args.size() > 1 && args[1] ? args[1]->toString() : val->inspect();
        if (m_mockIO) {
            m_mockIOOutput += rendered + " : " + val->typeName() + "\n";
        } else {
            std::cerr << rendered << " " << kex::color::apply(kex::color::gray) << ":"
                      << kex::color::apply(kex::color::reset) << " "
                      << kex::color::apply(kex::color::cyan) << val->typeName()
                      << kex::color::apply(kex::color::reset) << "\n";
        }
        return val;
    });

    // IO.put/IO.putLine — aliases of IO.print/IO.printLine.
    aliasDual("IO.put", "IO.print");
    aliasDual("IO.putLine", "IO.printLine");

    // IO.printError(msg) — write a line to stderr (no exit).
    defineDual("IO.printError", [this, protocolText](std::vector<ValuePtr> args) -> ValuePtr {
        std::string out;
        for (const auto& a : args) {
            out += protocolText(a, "showValue");
        }
        out += "\n";
        m_output += out;
        if (m_mockIO) {
            m_mockIOOutput += out;
        } else {
            std::cerr << out;
        }
        return Value::unit();
    });

    // IO.printErrorRaw(msg) — stderr without the trailing newline. Not part
    // of the IO capability's surface; it is what `IO.error.print(x)` needs,
    // since `printError` is the newline-terminated one.
    defineIntrinsic(
        "IO.printErrorRaw", [this, protocolText](std::vector<ValuePtr> args) -> ValuePtr {
            std::string out;
            for (const auto& a : args) {
                out += protocolText(a, "showValue");
            }
            m_output += out;
            if (m_mockIO) {
                m_mockIOOutput += out;
            } else {
                std::cerr << out;
            }
            return Value::unit();
        });

    // IO.out / IO.error / IO.in — the standard streams as ordinary
    // `FileHandle` values (kexhq/kex#139). What made `Mock.IO` a switch
    // rather than a value was that there was nothing to pass; these are the
    // values. They carry no fstream — the FileHandle intrinsics recognise
    // their sentinel paths and route back through the IO intrinsics above, so
    // Mock.IO capture covers a handle write exactly as it covers `IO.print`.
    auto standardHandle = [](const char* path) {
        return [path](std::vector<ValuePtr>) -> ValuePtr {
            auto handle = std::make_shared<Value>();
            handle->data = FileHandleValue{nullptr, path};
            return handle;
        };
    };
    defineDual("IO.stdout", standardHandle(kStdoutPath));
    defineDual("IO.stderr", standardHandle(kStderrPath));
    defineDual("IO.stdin", standardHandle(kStdinPath));

    // IO.warn / IO.warning — aliases for printError.
    aliasDual("IO.warn", "IO.printError");
    aliasDual("IO.warning", "IO.printError");

    // System.exit(code) — terminate with the given numeric exit code. And
    // System.stop(code), the orderly shutdown: the walker has no supervision
    // tree to take down, so it ends as `exit` does, its output flushed.
    const auto exitWith = [](std::vector<ValuePtr> args) -> ValuePtr {
        int code = 0;
        if (!args.empty()) {
            if (auto* i = std::get_if<IntValue>(&args[0]->data)) {
                code = static_cast<int>(i->value);
            }
        }
        std::exit(code);
    };
    defineIntrinsic("System.exit", exitWith);
    defineIntrinsic("System.stop", exitWith);

    // System.os() — the operating system family, as one of the atoms in the
    // OS union (system.kex). Both backends answer with the same atom for the
    // same machine, and anything unmodelled is `:unknown` rather than a name
    // the union does not cover.
    defineIntrinsic("System.os", [](std::vector<ValuePtr>) -> ValuePtr {
#if defined(_WIN32)
        return Value::atom("windows");
#elif defined(__EMSCRIPTEN__)
        return Value::atom("wasm");
#elif defined(__APPLE__)
        return Value::atom("macos");
#elif defined(__linux__)
        return Value::atom("linux");
#elif defined(__FreeBSD__)
        return Value::atom("freebsd");
#elif defined(__OpenBSD__)
        return Value::atom("openbsd");
#elif defined(__NetBSD__)
        return Value::atom("netbsd");
#else
        return Value::atom("unknown");
#endif
    });

    // System.bitWidth() — the machine's pointer width in bits. The BEAM
    // answers from its word size; here it IS the pointer size.
    defineIntrinsic("System.bitWidth", [](std::vector<ValuePtr>) -> ValuePtr {
        return Value::integer(static_cast<int64_t>(sizeof(void*) * 8));
    });

    // Mock.System — makes the machine claim to be something else, so a test
    // for Windows behaviour can run on this one. Same shape as Mock.FS: a
    // setter per fact, and one `clear` that hands everything back. Test-only
    // like every Mock.* intrinsic (issue #144).

    // die(msg) — print msg to stderr and terminate the process. Code run by
    // `Evaluator.run` ends only its evaluation, which answers the message
    // (kexhq/kex#1600): it is not the program, and exiting took the program
    // that ran it down too.
    {
        auto fn = [this](std::vector<ValuePtr> args) -> ValuePtr {
            std::string msg = args.empty() ? "program terminated" : args[0]->toString();
            if (m_sandbox) {
                throw SandboxViolation(SandboxViolation::Kind::Died, msg);
            }
            std::cerr << "fatal: " << msg << "\n";
            std::exit(1);
        };
        definePublic("die", fn);
        defineIntrinsic("System.die", std::move(fn));
    }

    // The stdin read behind IO.readLine (through FileHandle.readLine on IO.in,
    // which wraps it in a Result) — reads one line from stdin or mock input.
    // An intrinsic only, not also a global: a global `IO.getLine` would sit
    // in the `IO` namespace beside io.kex's own functions.
    //
    // `String?` here: `Just(line)` or `None` at EOF. The line
    // used to come back UNWRAPPED, so the type was really `String | None` and
    // `match ... Just(x)` matched nothing on either backend — only `.or(...)`
    // worked, because `Optional.or`'s catch-all returns whatever it is given
    // (kexhq/kex#197).
    defineIntrinsic("IO.getLine", [this](std::vector<ValuePtr>) -> ValuePtr {
        if (m_mockIO) {
            if (m_mockIOInputLines.empty()) {
                return Value::none();
            }
            auto line = m_mockIOInputLines.front();
            m_mockIOInputLines.pop_front();
            return Value::just(Value::string(line));
        }
#ifdef __EMSCRIPTEN__
        // A previous IO.get may have left part of a line behind; that is this
        // line's beginning, not a reason to ask for a new one.
        if (!browserInputBuffer().empty()) {
            auto rest = browserInputBuffer();
            browserInputBuffer().clear();
            if (!rest.empty() && rest.back() == '\n')
                rest.pop_back();
            return Value::just(Value::string(rest));
        }
        auto result = browserReadLine();
        if (result.kind == ReadKind::Eof)
            return Value::none();
        if (result.kind == ReadKind::Line)
            return Value::just(Value::string(result.text));
        // ReadKind::NoReader — Node, where stdin works as it always has.
#endif
        std::string line;
        if (!std::getline(std::cin, line)) {
            return Value::none();
        }
        return Value::just(Value::string(line));
    });

    // IO.get() — reads a single character from stdin (or mock input).
    // `String?` on the same terms as `getLine` above (kexhq/kex#197).
    defineIntrinsic("IO.get", [this](std::vector<ValuePtr>) -> ValuePtr {
        if (m_mockIO) {
            if (m_mockIOInputLines.empty()) {
                return Value::none();
            }
            auto& front = m_mockIOInputLines.front();
            if (front.empty()) {
                m_mockIOInputLines.pop_front();
                return Value::just(Value::string("\n"));
            }
            // A character, not a byte: the whole UTF-8 sequence, as BEAM's
            // io:get_chars answers it.
            const auto width = utf8::sequenceLength(front, 0);
            auto character = front.substr(0, width);
            front.erase(0, width);
            return Value::just(Value::string(std::move(character)));
        }
#ifdef __EMSCRIPTEN__
        switch (browserBufferLine()) {
            case ReadKind::Eof: return Value::none();
            case ReadKind::Line: {
                auto& buffer = browserInputBuffer();
                const auto width = buffer.empty() ? 1 : utf8::sequenceLength(buffer, 0);
                auto character = buffer.substr(0, width);
                buffer.erase(0, width);
                return Value::just(Value::string(character));
            }
            case ReadKind::NoReader: break; // Node, where stdin works as it always has.
        }
#endif
        int c = std::cin.get();
        if (c == EOF)
            return Value::none();
        std::string character(1, static_cast<char>(c));
        const auto lead = static_cast<unsigned char>(c);
        const std::size_t width = lead < 0x80             ? 1
                                  : (lead & 0xE0) == 0xC0 ? 2
                                  : (lead & 0xF0) == 0xE0 ? 3
                                  : (lead & 0xF8) == 0xF0 ? 4
                                                          : 1;
        // The rest of the sequence, stopping at a byte that does not continue
        // it, which stays unread.
        while (character.size() < width && std::cin.peek() != EOF &&
               (std::cin.peek() & 0xC0) == 0x80) {
            character += static_cast<char>(std::cin.get());
        }
        return Value::just(Value::string(std::move(character)));
    });

    // ── Mock.IO ──────────────────────────────────────────────────────
    // When active, IO.print*/printError/warn write to an in-memory
    // buffer instead of stdout/stderr, and IO.readLine/readChar consume
    // pre-staged lines instead of reading stdin.
    //
    //   Mock.IO.start()              — activate mock mode
    //   Mock.IO.input("line", ...)   — stage input lines for readLine/readChar
    //   Mock.IO.output()             — return captured output as a String
    //   Mock.IO.clear()              — reset output buffer + input queue
    //   Mock.IO.stop()               — deactivate mock mode and clear
    //
    // Capturing the console is as much a lie as faking a file, so the whole
    // family is test-only (issue #144).

    auto mockStart = [this](std::vector<ValuePtr>) -> ValuePtr {
        requireMocksAllowed("Mock.IO.start");
        m_mockIO = true;
        m_mockIOOutput.clear();
        m_mockIOInputLines.clear();
        return Value::unit();
    };

    auto mockInput = [this](std::vector<ValuePtr> args) -> ValuePtr {
        requireMocksAllowed("Mock.IO.input");
        if (args.size() == 1 && std::holds_alternative<ListValue>(args[0]->data)) {
            for (const auto& elem : std::get<ListValue>(args[0]->data).elements) {
                m_mockIOInputLines.push_back(elem->toString());
            }
        } else {
            for (const auto& a : args) {
                m_mockIOInputLines.push_back(a->toString());
            }
        }
        return Value::unit();
    };

    auto mockOutput = [this](std::vector<ValuePtr>) -> ValuePtr {
        requireMocksAllowed("Mock.IO.output");
        return Value::string(m_mockIOOutput);
    };

    auto mockClear = [this](std::vector<ValuePtr>) -> ValuePtr {
        requireMocksAllowed("Mock.IO.clear");
        m_mockIOOutput.clear();
        m_mockIOInputLines.clear();
        return Value::unit();
    };

    auto mockStop = [this](std::vector<ValuePtr>) -> ValuePtr {
        requireMocksAllowed("Mock.IO.stop");
        m_mockIO = false;
        m_mockIOOutput.clear();
        m_mockIOInputLines.clear();
        return Value::unit();
    };

    // The fixed-arity Mock.IO controls are source-owned. `input` alone stays
    // public-native because its existing API is variadic while Kex function
    // declarations currently have fixed arity.
    defineDual("Mock.IO.input", mockInput);
    defineIntrinsic("IO.ioMockStart", std::move(mockStart));
    defineIntrinsic("IO.ioMockInput", std::move(mockInput));
    defineIntrinsic("IO.ioMockOutput", std::move(mockOutput));
    defineIntrinsic("IO.ioMockClear", std::move(mockClear));
    defineIntrinsic("IO.ioMockStop", std::move(mockStop));
}

} // namespace kex::interpreter
