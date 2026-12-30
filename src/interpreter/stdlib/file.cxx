#include <algorithm>
#include <cerrno>
#include "../evaluator.hxx"
#include "../../common/string_utils.hxx"
#include "../../common/utf8.hxx"
#include "../../common/well_known.hxx"
#include "lazy.hxx"
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <iostream>

namespace kex::interpreter {

static auto fileModeName(const ValuePtr& modeVal) -> std::optional<std::string> {
    if (auto* atom = std::get_if<AtomValue>(&modeVal->data)) {
        return atom->name;
    }
    if (auto* var = std::get_if<VariantValue>(&modeVal->data)) {
        return var->tag;
    }
    return std::nullopt;
}

// Translate the stdlib's declared file-mode variants at the runtime boundary.
static auto modeFlags(const std::string& name) -> std::optional<std::ios::openmode> {
    if (name == "Write") {
        return std::ios::out | std::ios::trunc;
    }
    if (name == "Append") {
        return std::ios::out | std::ios::app;
    }
    if (name == "ReadWrite") {
        return std::ios::in | std::ios::out;
    }
    if (name == "Read") {
        return std::ios::in;
    }
    return std::nullopt;
}

// A file's lines as Kex Strings (kex::splitLines).
static auto lineValues(const std::string& content) -> std::vector<ValuePtr> {
    std::vector<ValuePtr> result;
    for (auto& line : kex::splitLines(content)) {
        result.push_back(Value::string(std::move(line)));
    }
    return result;
}

static auto readError(const char* tag, std::optional<size_t> offset = std::nullopt) -> ValuePtr {
    std::vector<ValuePtr> args;
    if (offset) {
        args.push_back(Value::integer(static_cast<int64_t>(*offset)));
    }
    return Value::error(Value::variant(tag, "ReadError", std::move(args)));
}

static auto textReadResult(std::string text) -> ValuePtr {
    if (auto offset = utf8::invalidOffset(text)) {
        return readError("InvalidUtf8", offset);
    }
    return Value::ok(Value::string(std::move(text)));
}

static auto optionalTextReadResult(std::optional<std::string> text) -> ValuePtr {
    if (!text) {
        return Value::ok(Value::none());
    }
    if (auto offset = utf8::invalidOffset(*text)) {
        return readError("InvalidUtf8", offset);
    }
    return Value::ok(Value::just(Value::string(std::move(*text))));
}

// The POSIX name of an errno value, lowercase, as BEAM's file module reports
// it (`enotdir`), so FS.Other carries the same text on both backends.
static auto errnoName(int code) -> std::string {
    static const std::pair<int, const char*> names[] = {
        {ENOENT, "enoent"},
        {EACCES, "eacces"},
        {EPERM, "eperm"},
        {EISDIR, "eisdir"},
        {EEXIST, "eexist"},
        {ENOTEMPTY, "enotempty"},
        {ENOTDIR, "enotdir"},
        {ELOOP, "eloop"},
        {ENAMETOOLONG, "enametoolong"},
        {EXDEV, "exdev"},
        {EBUSY, "ebusy"},
        {EROFS, "erofs"},
        {ENOSPC, "enospc"},
#ifdef EDQUOT
        {EDQUOT, "edquot"},
#endif
        {EFBIG, "efbig"},
        {EMFILE, "emfile"},
        {ENFILE, "enfile"},
        {EMLINK, "emlink"},
        {EINVAL, "einval"},
        {EBADF, "ebadf"},
        {EPIPE, "epipe"},
        {EIO, "eio"},
        {ETXTBSY, "etxtbsy"},
        {ENXIO, "enxio"},
        {ENODEV, "enodev"},
        {EAGAIN, "eagain"},
        {EINTR, "eintr"},
        {ENOMEM, "enomem"},
        {EFAULT, "efault"},
        {ESPIPE, "espipe"},
        {EOVERFLOW, "eoverflow"},
    };
    for (const auto& [value, name] : names) {
        if (value == code) {
            return name;
        }
    }
    return "eio";
}

// Why a filesystem operation failed, as an FS.FileErrorReason. The same
// mapping as `reason/1` in runtime/src/kex_file.erl.
static auto fileErrorReason(int code) -> ValuePtr {
    switch (code) {
        case ENOENT: return Value::variant("NotFound", "FS.FileErrorReason");
        case EACCES:
        case EPERM: return Value::variant("PermissionDenied", "FS.FileErrorReason");
        case EISDIR: return Value::variant("IsDirectory", "FS.FileErrorReason");
        case EEXIST: return Value::variant("Exists", "FS.FileErrorReason");
        case ENOTEMPTY: return Value::variant("NotEmpty", "FS.FileErrorReason");
        default:
            return Value::variant("Other", "FS.FileErrorReason", {Value::string(errnoName(code))});
    }
}

static auto fileErrorReason(const std::error_code& ec) -> ValuePtr {
    return fileErrorReason(ec.value() ? ec.value() : EIO);
}

// The errno a failed fstream open left behind. A stream does not keep it,
// so the caller clears errno first; when the library left it clear, a stat
// of the path tells the commonest cases apart.
static auto openErrno(const std::string& path) -> int {
    if (errno) {
        return errno;
    }
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) {
        return errno ? errno : ENOENT;
    }
    return S_ISDIR(info.st_mode) ? EISDIR : EACCES;
}

// A FileError variant for `path` with its reason.
static auto fileError(const char* tag, const std::string& path, ValuePtr reason) -> ValuePtr {
    return Value::error(
        Value::variant(tag, "FS.FileError", {Value::string(path), std::move(reason)}));
}

// Ok(()) or Error(reason) from a std::filesystem error code.
static auto unitResult(const std::error_code& ec) -> ValuePtr {
    return ec ? Value::error(fileErrorReason(ec)) : Value::ok(Value::tuple({}));
}

// A failed FS.File.write / writeBytes, naming the path it failed on.
static auto writeFailed(const std::string& path, int code) -> ValuePtr {
    return fileError("WriteFailed", path, fileErrorReason(code));
}

// A failed handle write: WriteError's reason text, as BEAM's handle_put
// gives it.
static auto handleWriteFailed(const std::string& reason) -> ValuePtr {
    return Value::error(Value::variant("WriteFailed", "WriteError", {Value::string(reason)}));
}

// A directory opens as an fstream on Linux and only fails at the first read,
// so a read of one has to be refused up front, as BEAM's file module does.
static auto isDirectoryPath(const std::string& path) -> bool {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
}

// A line read off getline loses its "\n" but keeps the "\r" of a CRLF ending.
// Every line reader drops it too, as String.lines and BEAM's file:read_line do.
static auto chompCarriageReturn(std::string line) -> std::string {
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    return line;
}

static auto optionalValueReadResult(const ValuePtr& value) -> ValuePtr {
    if (!value || value->isNone()) {
        return Value::ok(Value::none());
    }
    if (auto* variant = std::get_if<VariantValue>(&value->data);
        variant && variant->tag == "Just" && !variant->args.empty()) {
        if (auto* text = std::get_if<StringValue>(&variant->args[0]->data)) {
            return optionalTextReadResult(text->value);
        }
    }
    return readError("ReadFailed");
}

auto Evaluator::registerFileBuiltins() -> void {
    auto reg = [this](const std::string& name, NativeFunc fn) {
        defineIntrinsic(name, std::move(fn));
    };
    // `IO.out` / `IO.error` / `IO.in` are FileHandle values carrying a
    // sentinel path and no fstream (kexhq/kex#139). Every handle intrinsic
    // below asks this first: when the receiver is one of them the call is
    // forwarded to the matching IO intrinsic, so a handle write is literally
    // the same operation as `IO.print` — same terminal, same Mock.IO capture,
    // no second code path to keep in step.
    auto viaStandardStream = [this](
                                 const ValuePtr& receiver, const char* stdoutName,
                                 const char* stderrName, const char* stdinName,
                                 std::vector<ValuePtr> args) -> std::optional<ValuePtr> {
        auto* handle = std::get_if<FileHandleValue>(&receiver->data);
        if (!handle || !isStandardHandle(handle->path)) {
            return std::nullopt;
        }
        const char* target = handle->path == kStdoutPath   ? stdoutName
                             : handle->path == kStderrPath ? stderrName
                                                           : stdinName;
        // No target means the operation is meaningless on that stream —
        // reading stdout, writing stdin. The typestate on `IO.out` and
        // `IO.in` already rejects those at compile time; this is the
        // runtime floor under it.
        if (!target) {
            return Value::none();
        }
        auto intrinsic = m_intrinsicEnv->get(target);
        auto* function = intrinsic ? std::get_if<FunctionValue>(&intrinsic->data) : nullptr;
        if (!function || !function->native) {
            return Value::none();
        }
        return function->native(std::move(args));
    };
    // Drops the receiver: the IO intrinsics take only what is written.
    auto standardWrite = [viaStandardStream](
                             const std::vector<ValuePtr>& args, const char* stdoutName,
                             const char* stderrName) -> std::optional<ValuePtr> {
        return viaStandardStream(
            args[0], stdoutName, stderrName, nullptr, {args.begin() + 1, args.end()});
    };
    auto standardRead = [viaStandardStream](
                            const std::vector<ValuePtr>& args,
                            const char* stdinName) -> std::optional<ValuePtr> {
        return viaStandardStream(args[0], nullptr, nullptr, stdinName, {});
    };

    // FS.File.open(path, mode) -> Result<FileHandle<R, W>, FileError>
    reg("File.open", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() != 2) {
            return Value::none();
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::none();
        }
        const auto& path = pathStr->value;
        const auto mode = fileModeName(args[1]);
        if (!mode) {
            return Value::none();
        }
        const auto flags = modeFlags(*mode);
        if (!flags) {
            return Value::none();
        }

        // Check mock first: if mocked, create an in-memory-backed handle
        auto mocked = mockFileContent(path);
        bool isMocked = mocked.has_value();
        if (isMocked) {
            // Seed the in-memory map so the handle's cursor operations below
            // work against a concrete buffer, whether the content came from
            // the fixture map or from an `onRead` rule.
            if (*mode == "Write") {
                *mocked = std::string{};
            }
            m_mockFiles[path] = *mocked;
            m_mockFiles["__mock_pos__" + path] =
                *mode == "Append" ? std::to_string(mocked->size()) : "0";
        }

        std::shared_ptr<std::fstream> fs;
        if (!isMocked) {
            if (isDirectoryPath(path)) {
                return fileError("OpenFailed", path, fileErrorReason(EISDIR));
            }
            errno = 0;
            fs = std::make_shared<std::fstream>(path, *flags | std::ios::binary);
            if (!fs->is_open()) {
                return fileError("OpenFailed", path, fileErrorReason(openErrno(path)));
            }
        } else {
            fs = std::make_shared<std::fstream>();
        }

        auto handle = std::make_shared<Value>();
        handle->data = FileHandleValue{fs, path};

        return Value::ok(handle);
    });

    // --- Text I/O (mirrors IO.readLine / IO.readChar / IO.printLine / IO.print) ---

    auto mockCursor = [this](const std::string& path) -> size_t {
        std::string cursorKey = "__mock_pos__" + path;
        auto posIt = m_mockFiles.find(cursorKey);
        if (posIt == m_mockFiles.end()) {
            return 0;
        }
        try {
            return static_cast<size_t>(std::stoul(posIt->second));
        } catch (...) {
            return 0;
        }
    };
    auto setMockCursor = [this](const std::string& path, size_t pos) {
        m_mockFiles["__mock_pos__" + path] = std::to_string(pos);
    };

    // handle.readLine -> Result<String?, ReadError>
    reg("FileHandle.getLine",
        [this, mockCursor, setMockCursor, standardRead](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.empty()) {
                return Value::none();
            }
            if (auto forwarded = standardRead(args, "IO.getLine")) {
                return optionalValueReadResult(*forwarded);
            }
            auto* h = std::get_if<FileHandleValue>(&args[0]->data);
            if (!h) {
                return Value::none();
            }

            auto mockIt = m_mockFiles.find(h->path);
            if (mockIt != m_mockFiles.end()) {
                size_t pos = mockCursor(h->path);
                const auto& content = mockIt->second;
                if (pos >= content.size()) {
                    return Value::ok(Value::none());
                }
                auto end = content.find('\n', pos);
                std::string line;
                if (end == std::string::npos) {
                    line = content.substr(pos);
                    pos = content.size();
                } else {
                    line = content.substr(pos, end - pos);
                    pos = end + 1;
                }
                setMockCursor(h->path, pos);
                return optionalTextReadResult(chompCarriageReturn(std::move(line)));
            }

            if (!h->stream || !h->stream->is_open()) {
                return readError("ReadFailed");
            }
            std::string line;
            if (!std::getline(*h->stream, line)) {
                return h->stream->eof() ? Value::ok(Value::none()) : readError("ReadFailed");
            }
            return optionalTextReadResult(chompCarriageReturn(std::move(line)));
        });

    // handle.readChar -> Result<String?, ReadError> (single character)
    reg("FileHandle.get",
        [this, mockCursor, setMockCursor, standardRead](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.empty()) {
                return Value::none();
            }
            if (auto forwarded = standardRead(args, "IO.get")) {
                return optionalValueReadResult(*forwarded);
            }
            auto* h = std::get_if<FileHandleValue>(&args[0]->data);
            if (!h) {
                return Value::none();
            }

            auto mockIt = m_mockFiles.find(h->path);
            if (mockIt != m_mockFiles.end()) {
                size_t pos = mockCursor(h->path);
                const auto& content = mockIt->second;
                if (pos >= content.size()) {
                    return Value::ok(Value::none());
                }
                const auto rest = std::string_view(content).substr(pos);
                const auto width = utf8::sequenceLength(rest, 0);
                const auto consumed = std::min(width, rest.size());
                auto scalar = content.substr(pos, consumed);
                setMockCursor(h->path, pos + consumed);
                return optionalTextReadResult(std::move(scalar));
            }

            if (!h->stream || !h->stream->is_open()) {
                return readError("ReadFailed");
            }
            char lead;
            if (!h->stream->get(lead)) {
                return h->stream->eof() ? Value::ok(Value::none()) : readError("ReadFailed");
            }
            std::string scalar(1, lead);
            const auto width = utf8::sequenceLength(std::string_view(&lead, 1), 0);
            size_t wanted = static_cast<unsigned char>(lead) < 0x80             ? 1
                            : (static_cast<unsigned char>(lead) & 0xe0) == 0xc0 ? 2
                            : (static_cast<unsigned char>(lead) & 0xf0) == 0xe0 ? 3
                            : (static_cast<unsigned char>(lead) & 0xf8) == 0xf0 ? 4
                                                                                : 1;
            (void)width;
            for (size_t i = 1; i < wanted; ++i) {
                char byte;
                if (!h->stream->get(byte)) {
                    break;
                }
                scalar += byte;
            }
            return optionalTextReadResult(std::move(scalar));
        });

    // handle.printLine(msg) -> Void. The Bool these three used to answer was
    // never an error channel — nothing checked it — so kexhq/kex#139 dropped
    // it: the call says `ok`, and failure belongs to the device.
    reg("FileHandle.printLine", [this, standardWrite](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        if (auto forwarded = standardWrite(args, "IO.printLine", "IO.printError")) {
            return *forwarded;
        }
        auto* h = std::get_if<FileHandleValue>(&args[0]->data);
        if (!h) {
            return Value::unit();
        }
        std::string content = args[1]->toString();

        auto mockIt = m_mockFiles.find(h->path);
        if (mockIt != m_mockFiles.end()) {
            mockIt->second += content + "\n";
            return Value::unit();
        }

        if (!h->stream || !h->stream->is_open()) {
            return Value::unit();
        }
        *h->stream << content << "\n";
        return Value::unit();
    });

    // handle.print(msg) -> Void
    reg("FileHandle.print", [this, standardWrite](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        if (auto forwarded = standardWrite(args, "IO.print", "IO.printErrorRaw")) {
            return *forwarded;
        }
        auto* h = std::get_if<FileHandleValue>(&args[0]->data);
        if (!h) {
            return Value::unit();
        }
        std::string content = args[1]->toString();

        auto mockIt = m_mockFiles.find(h->path);
        if (mockIt != m_mockFiles.end()) {
            mockIt->second += content;
            return Value::unit();
        }

        if (!h->stream || !h->stream->is_open()) {
            return Value::unit();
        }
        *h->stream << content;
        return Value::unit();
    });

    // --- Binary/raw I/O ---

    // handle.read -> String? (remaining content)
    reg("FileHandle.read",
        [this, mockCursor, setMockCursor](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.empty()) {
                return Value::none();
            }
            // `read` is "the rest of it", so on stdin it drains to EOF rather
            // than forwarding to a line-at-a-time IO intrinsic.
            if (auto* std_ = std::get_if<FileHandleValue>(&args[0]->data);
                std_ && isStandardHandle(std_->path)) {
                if (std_->path != kStdinPath) {
                    return Value::none();
                }
                if (m_mockIO) {
                    std::string drained;
                    while (!m_mockIOInputLines.empty()) {
                        drained += m_mockIOInputLines.front() + "\n";
                        m_mockIOInputLines.pop_front();
                    }
                    return textReadResult(std::move(drained));
                }
                std::ostringstream buf;
                buf << std::cin.rdbuf();
                return textReadResult(buf.str());
            }
            auto* h = std::get_if<FileHandleValue>(&args[0]->data);
            if (!h) {
                return Value::none();
            }

            auto mockIt = m_mockFiles.find(h->path);
            if (mockIt != m_mockFiles.end()) {
                size_t pos = mockCursor(h->path);
                const auto& content = mockIt->second;
                if (pos >= content.size()) {
                    return Value::ok(Value::string(""));
                }
                auto remaining = content.substr(pos);
                setMockCursor(h->path, content.size());
                return textReadResult(std::move(remaining));
            }

            if (!h->stream || !h->stream->is_open()) {
                return readError("ReadFailed");
            }
            std::ostringstream buf;
            buf << h->stream->rdbuf();
            if (h->stream->bad()) {
                return readError("ReadFailed");
            }
            return textReadResult(buf.str());
        });

    reg("FileHandle.readBytes",
        [this, mockCursor, setMockCursor](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.empty()) {
                return readError("ReadFailed");
            }
            auto* h = std::get_if<FileHandleValue>(&args[0]->data);
            if (!h) {
                return readError("ReadFailed");
            }
            if (isStandardHandle(h->path)) {
                if (h->path != kStdinPath) {
                    return readError("ReadFailed");
                }
                std::ostringstream out;
                out << std::cin.rdbuf();
                const auto text = out.str();
                return Value::ok(Value::binary({text.begin(), text.end()}));
            }
            if (auto it = m_mockFiles.find(h->path); it != m_mockFiles.end()) {
                const auto pos = std::min(mockCursor(h->path), it->second.size());
                std::vector<uint8_t> bytes(it->second.begin() + pos, it->second.end());
                setMockCursor(h->path, it->second.size());
                return Value::ok(Value::binary(std::move(bytes)));
            }
            if (!h->stream || !h->stream->is_open()) {
                return readError("ReadFailed");
            }
            std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(*h->stream), {});
            return h->stream->bad() ? readError("ReadFailed")
                                    : Value::ok(Value::binary(std::move(bytes)));
        });

    // handle.put(bytes) -> Result<Void, WriteError>. The bytes verbatim; a
    // String is its UTF-8 bytes. The write that reports failure: a closed
    // handle, a device error, or standard input.
    reg("FileHandle.put", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return handleWriteFailed("einval");
        }
        auto* h = std::get_if<FileHandleValue>(&args[0]->data);
        if (!h) {
            return handleWriteFailed("einval");
        }
        std::string bytes;
        if (auto* value = std::get_if<BinaryValue>(&args[1]->data)) {
            bytes.assign(value->bytes.begin(), value->bytes.end());
        } else if (auto* text = std::get_if<StringValue>(&args[1]->data)) {
            bytes = text->value;
        } else {
            return handleWriteFailed("einval");
        }
        if (h->path == kStdoutPath || h->path == kStderrPath) {
            if (m_mockIO) {
                m_mockIOOutput += bytes;
            } else if (h->path == kStdoutPath) {
                std::cout.write(bytes.data(), bytes.size());
            } else {
                std::cerr.write(bytes.data(), bytes.size());
            }
            return Value::ok(Value::tuple({}));
        }
        if (h->path == kStdinPath) {
            return handleWriteFailed("ebadf");
        }
        if (auto it = m_mockFiles.find(h->path); it != m_mockFiles.end()) {
            it->second.append(bytes);
            return Value::ok(Value::tuple({}));
        }
        if (!h->stream || !h->stream->is_open()) {
            return handleWriteFailed("closed");
        }
        errno = 0;
        h->stream->write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (h->stream->bad()) {
            return handleWriteFailed(errnoName(errno ? errno : EIO));
        }
        return Value::ok(Value::tuple({}));
    });

    // handle.getChunk(limit) -> Result<Binary?, ReadError>: up to +limit+
    // bytes, None at the end. Standard input answers a line at a time,
    // newline included, so an interactive read never waits for a full buffer.
    reg("FileHandle.getChunk",
        [this, mockCursor, setMockCursor, standardRead](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.size() < 2) {
                return readError("ReadFailed");
            }
            auto* h = std::get_if<FileHandleValue>(&args[0]->data);
            auto* limitValue = std::get_if<IntValue>(&args[1]->data);
            if (!h || !limitValue || limitValue->value <= 0) {
                return readError("ReadFailed");
            }
            const auto limit = static_cast<size_t>(limitValue->value);
            auto chunk = [](std::string_view bytes) {
                return Value::ok(Value::just(Value::binary({bytes.begin(), bytes.end()})));
            };
            if (h->path == kStdinPath) {
                auto line = standardRead(args, "IO.getLine");
                if (!line || (*line)->isNone()) {
                    return Value::ok(Value::none());
                }
                auto* variant = std::get_if<VariantValue>(&(*line)->data);
                if (!variant || variant->args.empty()) {
                    return readError("ReadFailed");
                }
                auto* text = std::get_if<StringValue>(&variant->args[0]->data);
                if (!text) {
                    return readError("ReadFailed");
                }
                return chunk(text->value + "\n");
            }
            if (isStandardHandle(h->path)) {
                return readError("ReadFailed");
            }
            if (auto it = m_mockFiles.find(h->path); it != m_mockFiles.end()) {
                const auto pos = std::min(mockCursor(h->path), it->second.size());
                if (pos >= it->second.size()) {
                    return Value::ok(Value::none());
                }
                const auto take = std::min(limit, it->second.size() - pos);
                setMockCursor(h->path, pos + take);
                return chunk(std::string_view(it->second).substr(pos, take));
            }
            if (!h->stream || !h->stream->is_open()) {
                return readError("ReadFailed");
            }
            std::string buffer(limit, '\0');
            h->stream->read(buffer.data(), static_cast<std::streamsize>(limit));
            const auto got = static_cast<size_t>(h->stream->gcount());
            if (h->stream->bad()) {
                return readError("ReadFailed");
            }
            if (got == 0) {
                h->stream->clear(h->stream->rdstate() & ~std::ios::failbit);
                return Value::ok(Value::none());
            }
            if (h->stream->eof()) {
                h->stream->clear(std::ios::eofbit);
            }
            buffer.resize(got);
            return chunk(buffer);
        });

    // --- Lifecycle ---

    // handle.atEnd? -> Bool
    reg("FileHandle.atEnd?", [this, mockCursor](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(true);
        }
        // stdin has no cheap end-of-input test that does not consume a
        // character; report "not at end" and let the read answer None.
        if (auto* h = std::get_if<FileHandleValue>(&args[0]->data)) {
            if (isStandardHandle(h->path)) {
                return Value::boolean(false);
            }
        }
        auto* h = std::get_if<FileHandleValue>(&args[0]->data);
        if (!h) {
            return Value::boolean(true);
        }

        auto mockIt = m_mockFiles.find(h->path);
        if (mockIt != m_mockFiles.end()) {
            return Value::boolean(mockCursor(h->path) >= mockIt->second.size());
        }

        if (!h->stream || !h->stream->is_open()) {
            return Value::boolean(true);
        }
        // Peek rather than read eofbit: a whole-file `read` (through rdbuf)
        // drains the stream without ever setting it, and BEAM answers true
        // there. Clear afterwards so a later seek or write is unaffected.
        const bool atEnd = h->stream->peek() == std::char_traits<char>::eof();
        h->stream->clear();
        return Value::boolean(atEnd);
    });

    // handle.close -> Void
    reg("FileHandle.close", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (!args.empty()) {
            if (auto* h = std::get_if<FileHandleValue>(&args[0]->data)) {
                if (h->stream && h->stream->is_open()) {
                    h->stream->close();
                }
            }
        }
        return Value::unit();
    });

    // handle.seek(offset) -> Result<Void, ReadError>
    reg("FileHandle.seek", [this, setMockCursor](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return readError("ReadFailed");
        }
        auto* h = std::get_if<FileHandleValue>(&args[0]->data);
        auto* offset = std::get_if<IntValue>(&args[1]->data);
        if (!h || !offset || offset->value < 0) {
            return readError("ReadFailed");
        }
        if (isStandardHandle(h->path)) {
            return readError("ReadFailed");
        }
        const auto pos = static_cast<size_t>(offset->value);
        if (m_mockFiles.count(h->path)) {
            setMockCursor(h->path, pos);
            return Value::ok(Value::tuple({}));
        }
        if (!h->stream || !h->stream->is_open()) {
            return readError("ReadFailed");
        }
        // Read and write share one cursor on a real file, so both pointers
        // move together; `clear()` first drops any eof/fail bit a prior
        // read left behind, which would otherwise make the seek a no-op.
        h->stream->clear();
        h->stream->seekg(static_cast<std::streamoff>(pos));
        h->stream->seekp(static_cast<std::streamoff>(pos));
        return Value::ok(Value::tuple({}));
    });

    // handle.reset -> Result<Void, ReadError>
    reg("FileHandle.reset", [this, setMockCursor](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return readError("ReadFailed");
        }
        auto* h = std::get_if<FileHandleValue>(&args[0]->data);
        if (!h) {
            return readError("ReadFailed");
        }
        if (isStandardHandle(h->path)) {
            return readError("ReadFailed");
        }
        if (m_mockFiles.count(h->path)) {
            setMockCursor(h->path, 0);
            return Value::ok(Value::tuple({}));
        }
        if (!h->stream || !h->stream->is_open()) {
            return readError("ReadFailed");
        }
        h->stream->clear();
        h->stream->seekg(0);
        h->stream->seekp(0);
        return Value::ok(Value::tuple({}));
    });

    // Public FileHandle spellings are Kex functions; these aliases keep their
    // primitive ABI independent from the older internal IO-style names.
    for (const auto& [publicName, primitiveName] :
         std::initializer_list<std::pair<const char*, const char*>>{
             {"readLine", "getLine"}, {"readChar", "get"}, {"eof?", "atEnd?"}}) {
        if (auto value = m_intrinsicEnv->get("FileHandle." + std::string(primitiveName))) {
            defineIntrinsic("FileHandle." + std::string(publicName), value);
        }
    }
    // FileHandle.feed -> Feed<String>? — the handle's REMAINING lines.
    //
    // Read off the handle's own stream, so the feed continues from wherever
    // the handle has got to and shares its position: interleaving `readLine`
    // with the feed advances one cursor, which is what having opened one file
    // once means. Delegating to `File::feed` by path, as this used to, opened
    // a second handle at the top of the file and answered the whole thing.
    defineIntrinsic("FileHandle.feed", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto* handle = std::get_if<FileHandleValue>(&args[0]->data);
        if (!handle) {
            return Value::none();
        }
        if (!handle->stream) {
            // A standard stream sentinel carries no fstream (kexhq/kex#139);
            // there is nothing to read from stdout or stderr.
            auto feed = m_intrinsicEnv->get("File.feed");
            auto* function = feed ? std::get_if<FunctionValue>(&feed->data) : nullptr;
            auto fed = function && function->native
                           ? function->native({Value::string(handle->path)})
                           : nullptr;
            auto* answer = fed ? std::get_if<VariantValue>(&fed->data) : nullptr;
            return answer && answer->tag == kex::names::kOkConstructor && !answer->args.empty()
                       ? Value::just(answer->args[0])
                       : Value::none();
        }
        auto stream = handle->stream;
        return Value::just(lazy::feedValue([stream]() -> ValuePtr {
            std::string line;
            if (!std::getline(*stream, line)) {
                return nullptr;
            }
            return Value::string(chompCarriageReturn(line));
        }));
    });

    // File.read(path) -> Result<String, FileError>
    reg("File.read", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        auto finish = [&](std::string content) -> ValuePtr {
            if (auto offset = utf8::invalidOffset(content)) {
                return Value::error(
                    Value::variant(
                        "InvalidUtf8", "FS.FileError",
                        {Value::string(path), Value::integer(static_cast<int64_t>(*offset))}));
            }
            return Value::ok(Value::string(std::move(content)));
        };
        if (auto mocked = mockFileContent(path)) {
            return finish(*mocked);
        }
        if (isDirectoryPath(path)) {
            return fileError("ReadFailed", path, fileErrorReason(EISDIR));
        }
        errno = 0;
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) {
            return fileError("ReadFailed", path, fileErrorReason(openErrno(path)));
        }
        std::ostringstream buf;
        buf << file.rdbuf();
        if (file.bad()) {
            return fileError("ReadFailed", path, fileErrorReason(errno ? errno : EIO));
        }
        return finish(buf.str());
    });

    reg("File.readBytes", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto name = args.empty() ? std::string{} : args[0]->toString();
        if (auto mocked = mockFileContent(name)) {
            return Value::ok(Value::binary({mocked->begin(), mocked->end()}));
        }
        if (isDirectoryPath(name)) {
            return fileError("ReadFailed", name, fileErrorReason(EISDIR));
        }
        errno = 0;
        std::ifstream file(name, std::ios::binary);
        if (!file) {
            return fileError("ReadFailed", name, fileErrorReason(openErrno(name)));
        }
        std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
        return file.bad() ? fileError("ReadFailed", name, fileErrorReason(errno ? errno : EIO))
                          : Value::ok(Value::binary(std::move(bytes)));
    });

    // Writes `bytes` to `path`, replacing it or adding to its end, and
    // answers the errno it failed with, or 0.
    auto writeFile = [](const std::string& path, const std::string& bytes, bool append) -> int {
        if (isDirectoryPath(path)) {
            return EISDIR;
        }
        errno = 0;
        std::ofstream file(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
        if (!file.is_open()) {
            return openErrno(path);
        }
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.flush();
        return file ? 0 : (errno ? errno : EIO);
    };

    // File.writeBytes(path, bytes) -> Result<Void, FileError>
    reg("File.writeBytes", [this, writeFile](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        auto* value = args.size() < 2 ? nullptr : std::get_if<BinaryValue>(&args[1]->data);
        if (!value) {
            return writeFailed(path, EINVAL);
        }
        const std::string bytes(value->bytes.begin(), value->bytes.end());
        if (m_mockFiles.count(path)) {
            m_mockFiles[path] = bytes;
            return Value::ok(Value::tuple({}));
        }
        const int failure = writeFile(path, bytes, false);
        return failure ? writeFailed(path, failure) : Value::ok(Value::tuple({}));
    });

    // File.write(path, content) -> Result<Void, FileError>
    reg("File.write", [this, writeFile](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (args.size() < 2) {
            return writeFailed(path, EINVAL);
        }
        std::string content = args[1]->toString();
        if (m_mockFiles.count(path)) {
            m_mockFiles[path] = content;
            return Value::ok(Value::tuple({}));
        }
        const int failure = writeFile(path, content, false);
        return failure ? writeFailed(path, failure) : Value::ok(Value::tuple({}));
    });

    // File.append(path, content) -> Result<Void, FileErrorReason>
    reg("File.append", [this, writeFile](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::error(fileErrorReason(EINVAL));
        }
        const auto path = args[0]->toString();
        std::string content = args[1]->toString();
        if (m_mockFiles.count(path)) {
            m_mockFiles[path] += content;
            return Value::ok(Value::tuple({}));
        }
        const int failure = writeFile(path, content, true);
        return failure ? Value::error(fileErrorReason(failure)) : Value::ok(Value::tuple({}));
    });

    // File.exists?(path) -> Bool  /  File.file?(path) -> Bool
    auto fileExistsFn = [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(false);
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::boolean(false);
        }
        if (mockFileContent(pathStr->value)) {
            return Value::boolean(true);
        }
        std::error_code ec;
        return Value::boolean(
            std::filesystem::exists(pathStr->value, ec) &&
            std::filesystem::is_regular_file(pathStr->value, ec));
    };
    reg("File.exists?", fileExistsFn);
    reg("File.file?", fileExistsFn);

    // File.dir?(path) -> Bool
    reg("File.directory?", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(false);
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::boolean(false);
        }
        if (m_mockDirs.count(pathStr->value)) {
            return Value::boolean(true);
        }
        std::error_code ec;
        return Value::boolean(std::filesystem::is_directory(pathStr->value, ec));
    });

    // File.delete(path) -> Result<Void, FileErrorReason>. Only a file: a
    // directory is refused as IsDirectory, as BEAM refuses it, where
    // std::filesystem::remove would delete an empty one.
    reg("File.delete", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (m_mockFiles.count(path)) {
            m_mockFiles.erase(path);
            m_mockFiles.erase("__mock_pos__" + path);
            return Value::ok(Value::tuple({}));
        }
        std::error_code ec;
        if (std::filesystem::is_directory(std::filesystem::symlink_status(path, ec))) {
            return Value::error(fileErrorReason(EISDIR));
        }
        return ::unlink(path.c_str()) == 0 ? Value::ok(Value::tuple({}))
                                           : Value::error(fileErrorReason(errno));
    });

    // File.copy(src, dst) -> Result<Void, FileErrorReason>
    reg("File.copy", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::error(fileErrorReason(EINVAL));
        }
        const auto src = args[0]->toString();
        const auto dst = args[1]->toString();
        auto srcMock = m_mockFiles.find(src);
        if (srcMock != m_mockFiles.end()) {
            m_mockFiles[dst] = srcMock->second;
            return Value::ok(Value::tuple({}));
        }
        // Only regular files copy; std::filesystem reports a directory at
        // either end as "not supported", where BEAM says EISDIR.
        struct stat info{};
        if (::stat(src.c_str(), &info) != 0) {
            return Value::error(fileErrorReason(errno));
        }
        if (S_ISDIR(info.st_mode) || isDirectoryPath(dst)) {
            return Value::error(fileErrorReason(EISDIR));
        }
        std::error_code ec;
        std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
        return unitResult(ec);
    });

    // File.rename(src, dst) -> Result<Void, FileErrorReason>
    reg("File.rename", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::error(fileErrorReason(EINVAL));
        }
        const auto src = args[0]->toString();
        const auto dst = args[1]->toString();
        auto srcMock = m_mockFiles.find(src);
        if (srcMock != m_mockFiles.end()) {
            m_mockFiles[dst] = std::move(srcMock->second);
            m_mockFiles.erase(srcMock);
            return Value::ok(Value::tuple({}));
        }
        std::error_code ec;
        std::filesystem::rename(src, dst, ec);
        return unitResult(ec);
    });

    // File.changeMode(path, mode) -> Result<Void, FileErrorReason>  (chmod
    // with a numeric mode; one outside 0..0o7777 is EINVAL)
    reg("File.changeMode", [this](std::vector<ValuePtr> args) -> ValuePtr {
        auto* mode = args.size() < 2 ? nullptr : std::get_if<IntValue>(&args[1]->data);
        if (!mode || mode->value < 0 || mode->value > 07777) {
            return Value::error(fileErrorReason(EINVAL));
        }
        const auto path = args[0]->toString();
        if (m_mockFiles.count(path)) {
            return Value::ok(Value::tuple({}));
        }
        std::error_code ec;
        std::filesystem::permissions(
            path, static_cast<std::filesystem::perms>(mode->value),
            std::filesystem::perm_options::replace, ec);
        return unitResult(ec);
    });

    // File.lines(path) -> [String]?
    reg("File.lines", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::none();
        }
        auto mocked = mockFileContent(pathStr->value);
        if (mocked) {
            return Value::just(Value::list(lineValues((*mocked))));
        }
        std::ifstream file(pathStr->value, std::ios::binary);
        if (!file.is_open()) {
            return Value::none();
        }
        std::vector<ValuePtr> result;
        std::string line;
        while (std::getline(file, line)) {
            result.push_back(Value::string(line));
        }
        if (file.bad()) {
            return Value::none();
        }
        return Value::just(Value::list(std::move(result)));
    });

    // File.feed(path) -> Result<Feed<String>, FileErrorReason>
    //
    // A `Feed`, not a `Stream`, and read a line at a time off a handle held
    // open for the feed's lifetime — which is the whole point of the
    // operation. It used to answer a stream built over a vector of every line,
    // so "process a file without holding it in memory" held the entire file in
    // memory before returning. A one-shot feed is what a file honestly is:
    // reading consumes, and rewinding is not on offer.
    reg("File.feed", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();

        // A mocked file is a string that is already resident, so there is
        // nothing to stream off disk — walk it as a feed anyway, so a test
        // sees the same consuming semantics the real thing has.
        if (auto mocked = mockFileContent(path)) {
            auto text = std::make_shared<std::istringstream>(*mocked);
            return Value::ok(lazy::feedValue([text]() -> ValuePtr {
                std::string line;
                if (!std::getline(*text, line)) {
                    return nullptr;
                }
                return Value::string(chompCarriageReturn(line));
            }));
        }

        if (isDirectoryPath(path)) {
            return Value::error(fileErrorReason(EISDIR));
        }
        errno = 0;
        auto file = std::make_shared<std::ifstream>(path, std::ios::binary);
        if (!file->is_open()) {
            return Value::error(fileErrorReason(openErrno(path)));
        }
        return Value::ok(lazy::feedValue([file]() -> ValuePtr {
            // A file has an end: past the last line the feed is spent, not
            // producing None forever (issue #215). pullFeed latches on the
            // first null, so the handle closes with the last reference.
            std::string line;
            if (!std::getline(*file, line)) {
                return nullptr;
            }
            return Value::string(chompCarriageReturn(line));
        }));
    });

    // File.size(path) -> Result<Integer, FileErrorReason>
    reg("File.size", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (auto mocked = mockFileContent(path)) {
            return Value::ok(Value::integer(static_cast<int64_t>(mocked->size())));
        }
        struct stat info{};
        if (::stat(path.c_str(), &info) != 0) {
            return Value::error(fileErrorReason(errno));
        }
        if (S_ISDIR(info.st_mode)) {
            return Value::error(fileErrorReason(EISDIR));
        }
        return Value::ok(Value::integer(static_cast<int64_t>(info.st_size)));
    });

    // File.basename(path) -> String
    reg("File.basename", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::string("");
        }
        return Value::string(std::filesystem::path(pathStr->value).filename().string());
    });

    // File.dirname(path) -> String
    reg("File.dirname", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string(".");
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::string(".");
        }
        auto parent = std::filesystem::path(pathStr->value).parent_path();
        return Value::string(parent.empty() ? "." : parent.string());
    });

    // File.extension(path) -> String
    reg("File.extension", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::string("");
        }
        return Value::string(std::filesystem::path(pathStr->value).extension().string());
    });

    // File.join(base, part) -> String
    reg("File.join", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return args.empty() ? Value::string("") : Value::string(args[0]->toString());
        }
        auto* base = std::get_if<StringValue>(&args[0]->data);
        auto* part = std::get_if<StringValue>(&args[1]->data);
        if (!base || !part) {
            return Value::string("");
        }
        return Value::string((std::filesystem::path(base->value) / part->value).string());
    });

    // File.absolute(path) -> Result<String, FileErrorReason>
    reg("File.absolute", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        std::error_code ec;
        auto abs = std::filesystem::absolute(path, ec);
        if (ec) {
            return Value::error(fileErrorReason(ec));
        }
        auto canon = std::filesystem::weakly_canonical(abs, ec);
        return Value::ok(Value::string(ec ? abs.string() : canon.string()));
    });

    // File.canonical(path) -> Result<String, FileError>: realpath(3), so every
    // symlink, `.` and `..` is resolved and a missing component is an error.
    reg("File.canonical", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        std::error_code ec;
        auto canon = std::filesystem::canonical(path, ec);
        if (!ec) {
            return Value::ok(Value::string(canon.string()));
        }
        return fileError("ReadFailed", path, fileErrorReason(ec));
    });

    // File.info(path) -> Result<(Atom, Integer, Integer), FileErrorReason>:
    // kind, size and modification time in epoch seconds, from one lstat
    // (kexhq/kex#401). Whole seconds, because that is all OTP's file_info
    // reports on BEAM.
    reg("File.info", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (auto mocked = mockFileContent(path)) {
            return Value::ok(
                Value::tuple(
                    {Value::atom("file"), Value::integer(static_cast<int64_t>(mocked->size())),
                     Value::integer(0)}));
        }
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0) {
            return Value::error(fileErrorReason(errno));
        }
        const char* kind = S_ISREG(info.st_mode)   ? "file"
                           : S_ISDIR(info.st_mode) ? "directory"
                           : S_ISLNK(info.st_mode) ? "symlink"
                                                   : "other";
        return Value::ok(
            Value::tuple(
                {Value::atom(kind), Value::integer(static_cast<int64_t>(info.st_size)),
                 Value::integer(static_cast<int64_t>(info.st_mtime))}));
    });

    // File.symlink?(path) -> Bool, without following the link (lstat).
    reg("File.symlink?", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(false);
        }
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(args[0]->toString(), ec);
        return Value::boolean(!ec && std::filesystem::is_symlink(status));
    });
}

auto Evaluator::registerDirectoryBuiltins() -> void {
    auto reg = [this](const std::string& name, NativeFunc fn) {
        defineIntrinsic(name, std::move(fn));
    };

    // Directory.exists?(path) -> Bool  /  Directory.dir?(path) -> Bool
    auto dirExistsFn = [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(false);
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::boolean(false);
        }
        if (m_mockDirs.count(pathStr->value)) {
            return Value::boolean(true);
        }
        std::error_code ec;
        return Value::boolean(std::filesystem::is_directory(pathStr->value, ec));
    };
    reg("Directory.exists?", dirExistsFn);
    reg("Directory.directory?", dirExistsFn);

    // Directory.file?(path) -> Bool
    reg("Directory.file?", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(false);
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::boolean(false);
        }
        if (mockFileContent(pathStr->value)) {
            return Value::boolean(true);
        }
        std::error_code ec;
        return Value::boolean(
            std::filesystem::exists(pathStr->value, ec) &&
            std::filesystem::is_regular_file(pathStr->value, ec));
    });

    // Directory.create(path) -> Result<Void, FileErrorReason>  (creates
    // including parents; a directory already there is fine, anything else
    // there is Exists, as BEAM's filelib:ensure_path says)
    reg("Directory.create", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (m_mockDirs.count(path)) {
            return Value::ok(Value::tuple({}));
        }
        struct stat info{};
        if (::stat(path.c_str(), &info) == 0) {
            return S_ISDIR(info.st_mode) ? Value::ok(Value::tuple({}))
                                         : Value::error(fileErrorReason(EEXIST));
        }
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        return unitResult(ec);
    });

    // Directory.delete(path) -> Result<Void, FileErrorReason>  (empty
    // directory only). rmdir(2) itself, which never removes a file; some
    // systems report a directory with entries as EEXIST, as OTP always does.
    // Directory.createPrivate(path) -> Result<Void, FileErrorReason>: one
    // directory, only its owner may use (0700), and Exists when anything is at
    // `path` already, a symbolic link included: mkdir(2) itself, as
    // mkdtemp(3) makes one. What FS.Directory.createTemporary makes in a
    // directory other users share (kexhq/kex#1245).
    reg("Directory.createPrivate", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (::mkdir(path.c_str(), S_IRWXU) == 0) {
            return Value::ok(Value::tuple({}));
        }
        return Value::error(fileErrorReason(errno));
    });

    reg("Directory.delete", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (m_mockDirs.count(path)) {
            m_mockDirs.erase(path);
            return Value::ok(Value::tuple({}));
        }
        if (::rmdir(path.c_str()) == 0) {
            return Value::ok(Value::tuple({}));
        }
        return Value::error(fileErrorReason(errno == EEXIST ? ENOTEMPTY : errno));
    });

    // Directory.deleteAll(path) -> Result<Void, FileErrorReason>  (recursive)
    reg("Directory.deleteAll", [this](std::vector<ValuePtr> args) -> ValuePtr {
        const auto path = args.empty() ? std::string{} : args[0]->toString();
        if (m_mockDirs.count(path)) {
            m_mockDirs.erase(path);
            // Remove all mocked files under this directory
            std::string prefix = path;
            if (!prefix.empty() && prefix.back() != '/') {
                prefix += '/';
            }
            for (auto it = m_mockFiles.begin(); it != m_mockFiles.end();) {
                if (it->first.rfind(prefix, 0) == 0) {
                    it = m_mockFiles.erase(it);
                } else {
                    ++it;
                }
            }
            return Value::ok(Value::tuple({}));
        }
        // Only a directory tree: a file or a symlink is ENOTDIR, untouched.
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0) {
            return Value::error(fileErrorReason(errno));
        }
        if (!S_ISDIR(info.st_mode)) {
            return Value::error(fileErrorReason(ENOTDIR));
        }
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        return unitResult(ec);
    });

    // The sorted names of a mocked directory's direct children among
    // `paths`, as BEAM's mock_children lists them.
    auto mockChildren = [](const std::string& dirPath, const auto& paths) {
        std::string prefix = dirPath;
        if (!prefix.empty() && prefix.back() != '/') {
            prefix += '/';
        }
        std::vector<std::string> names;
        for (const auto& entry : paths) {
            const std::string& p = [&]() -> const std::string& {
                if constexpr (requires { entry.first; }) {
                    return entry.first;
                } else {
                    return entry;
                }
            }();
            if (p != dirPath && p.rfind(prefix, 0) == 0 &&
                p.find('/', prefix.size()) == std::string::npos) {
                names.push_back(std::filesystem::path(p).filename().string());
            }
        }
        std::sort(names.begin(), names.end());
        return names;
    };
    auto nameList = [](std::vector<std::string> names) -> ValuePtr {
        std::vector<ValuePtr> entries;
        for (auto& name : names) {
            entries.push_back(Value::string(std::move(name)));
        }
        return Value::list(std::move(entries));
    };
    // Ok(the sorted names in `dirPath` that `keep` takes) or Error(reason).
    // The iterator's own error answers, so an unreadable directory is
    // PermissionDenied rather than an empty listing.
    auto listDirectory =
        [nameList](
            const std::string& dirPath,
            const std::function<bool(const std::filesystem::directory_entry&)>& keep) -> ValuePtr {
        std::error_code ec;
        std::filesystem::directory_iterator it(dirPath, ec);
        if (ec) {
            return Value::error(fileErrorReason(ec));
        }
        std::vector<std::string> names;
        for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (ec) {
                return Value::error(fileErrorReason(ec));
            }
            if (keep(*it)) {
                names.push_back(it->path().filename().string());
            }
        }
        if (ec) {
            return Value::error(fileErrorReason(ec));
        }
        std::sort(names.begin(), names.end());
        return Value::ok(nameList(std::move(names)));
    };

    // Directory.list(path) -> Result<[String], FileErrorReason>  (entry
    // names, not full paths)
    reg("Directory.list",
        [this, mockChildren, nameList, listDirectory](std::vector<ValuePtr> args) -> ValuePtr {
            const auto path = args.empty() ? std::string{} : args[0]->toString();
            if (m_mockDirs.count(path)) {
                auto names = mockChildren(path, m_mockFiles);
                auto dirs = mockChildren(path, m_mockDirs);
                names.insert(names.end(), dirs.begin(), dirs.end());
                return Value::ok(nameList(std::move(names)));
            }
            return listDirectory(path, [](const auto&) { return true; });
        });

    // Directory.files(path) -> Result<[String], FileErrorReason>
    reg("Directory.files",
        [this, mockChildren, nameList, listDirectory](std::vector<ValuePtr> args) -> ValuePtr {
            const auto path = args.empty() ? std::string{} : args[0]->toString();
            if (m_mockDirs.count(path)) {
                return Value::ok(nameList(mockChildren(path, m_mockFiles)));
            }
            return listDirectory(path, [](const auto& entry) {
                std::error_code ec;
                return std::filesystem::is_regular_file(entry.path(), ec);
            });
        });

    // Directory.directories(path) -> Result<[String], FileErrorReason>
    reg("Directory.directories",
        [this, mockChildren, nameList, listDirectory](std::vector<ValuePtr> args) -> ValuePtr {
            const auto path = args.empty() ? std::string{} : args[0]->toString();
            if (m_mockDirs.count(path)) {
                return Value::ok(nameList(mockChildren(path, m_mockDirs)));
            }
            return listDirectory(path, [](const auto& entry) {
                std::error_code ec;
                return std::filesystem::is_directory(entry.path(), ec);
            });
        });

    // Directory.current() -> String
    reg("Directory.current", [](std::vector<ValuePtr>) -> ValuePtr {
        std::error_code ec;
        auto cwd = std::filesystem::current_path(ec);
        return Value::string(ec ? "" : cwd.string());
    });

    // Directory.home() -> String?
    reg("Directory.home", [](std::vector<ValuePtr>) -> ValuePtr {
        const char* home = std::getenv("HOME");
        if (home) {
            return Value::just(Value::string(home));
        }
        return Value::none();
    });

    // Directory.temporary() -> String
    //
    // Total, so it never needs an Option: the environment's temporary
    // directory when it names one, and /tmp when it does not. The BEAM side
    // (kex_file:dir_temporary/0) reads the same variables in the same order,
    // because the two backends have to agree on the answer.
    reg("Directory.temporary", [](std::vector<ValuePtr>) -> ValuePtr {
        std::string dir;
        for (const char* var : {"TMPDIR", "TEMP", "TMP"}) {
            if (const char* value = std::getenv(var); value && *value) {
                dir = value;
                break;
            }
        }
        if (dir.empty()) {
            dir = "/tmp";
        }
        // Trailing separators are common in TMPDIR (macOS sets one) and would
        // double up under FS.Path.join. "/" itself keeps its slash.
        while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) {
            dir.pop_back();
        }
        return Value::string(dir);
    });
}

// A mocked file's content: the `onRead` callback when one is installed,
// otherwise the in-memory map. The callback wins so a rule can override a
// fixture, and its `None` means the file does not exist (kexhq/kex#143).
auto Evaluator::mockFileContent(const std::string& path) -> std::optional<std::string> {
    if (m_mockFileReader) {
        if (auto* fn = std::get_if<FunctionValue>(&m_mockFileReader->data); fn && fn->native) {
            auto answer = fn->native({Value::string(path)});
            if (!answer) {
                return std::nullopt;
            }
            // `Just(content)` is a hit, `None` a miss — the same Optional the
            // real `FS.File.read` answers with.
            if (auto* variant = std::get_if<VariantValue>(&answer->data)) {
                if (variant->tag == "None" || variant->args.empty()) {
                    return std::nullopt;
                }
                return variant->args[0] ? variant->args[0]->toString() : std::string{};
            }
            return answer->toString();
        }
    }
    auto found = m_mockFiles.find(path);
    if (found == m_mockFiles.end()) {
        return std::nullopt;
    }
    return found->second;
}

auto Evaluator::registerMockBuiltins() -> void {
    // Mock.FS.File(path, content) -> Void  — register an in-memory file
    auto mockFile = [this](std::vector<ValuePtr> args) -> ValuePtr {
        requireMocksAllowed("Mock.FS.File");
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::unit();
        }
        m_mockFiles[pathStr->value] = args[1]->toString();
        return Value::unit();
    };

    // Mock.FS.Directory(path) -> Void  — register an in-memory directory
    auto mockDirectory = [this](std::vector<ValuePtr> args) -> ValuePtr {
        requireMocksAllowed("Mock.FS.Directory");
        if (args.empty()) {
            return Value::unit();
        }
        auto* pathStr = std::get_if<StringValue>(&args[0]->data);
        if (!pathStr) {
            return Value::unit();
        }
        m_mockDirs.insert(pathStr->value);
        return Value::unit();
    };

    // Mock.FS.clear() -> Void  — reset all FS mocks
    auto mockClear = [this](std::vector<ValuePtr>) -> ValuePtr {
        requireMocksAllowed("Mock.FS.clear");
        m_mockFiles.clear();
        m_mockDirs.clear();
        m_mockFileReader = nullptr;
        return Value::unit();
    };

    // Mock.FS.files({path: content, ...}) -> Void — the whole fixture in one
    // call, matching how `Mock.Files { files: ... }` is written.
    auto mockFiles = [this](std::vector<ValuePtr> args) -> ValuePtr {
        requireMocksAllowed("Mock.FS.files");
        if (args.empty()) {
            return Value::unit();
        }
        if (auto* map = std::get_if<MapValue>(&args[0]->data)) {
            for (const auto& [key, value] : map->entries) {
                if (key && value) {
                    m_mockFiles[key->toString()] = value->toString();
                }
            }
        }
        return Value::unit();
    };

    // Mock.FS.onRead(fn) -> Void — answer reads by rule instead of fixture.
    auto mockOnRead = [this](std::vector<ValuePtr> args) -> ValuePtr {
        requireMocksAllowed("Mock.FS.onRead");
        m_mockFileReader = args.empty() ? nullptr : args[0];
        return Value::unit();
    };

    defineIntrinsic("FS.files", std::move(mockFiles));
    defineIntrinsic("FS.onRead", std::move(mockOnRead));
    defineIntrinsic("FS.file", std::move(mockFile));
    defineIntrinsic("FS.directory", std::move(mockDirectory));
    defineIntrinsic("FS.clear", std::move(mockClear));
}

} // namespace kex::interpreter
