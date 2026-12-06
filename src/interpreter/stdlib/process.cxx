#include "../evaluator.hxx"
#include "../../common/well_known.hxx"

#ifndef __EMSCRIPTEN__
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#if !defined(__EMSCRIPTEN__)
#include <sys/random.h> // getentropy: glibc, macOS, musl
#endif
#endif

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <limits>
#include <chrono>
#include <random>
#include <unordered_map>
#include <thread>

namespace {

#ifndef __EMSCRIPTEN__
// The child `Process.stream` is currently waiting on, for the signal handler
// to forward to. A handler may only touch a `volatile sig_atomic_t`.
volatile sig_atomic_t g_streamedChild = -1;

extern "C" void forwardSignalToStreamedChild(int sig) {
    if (g_streamedChild > 0) {
        kill(static_cast<pid_t>(g_streamedChild), sig);
    }
}

// Forward SIGINT/SIGTERM/SIGHUP/SIGQUIT to `child` for as long as this object
// lives, restoring the previous dispositions afterwards. Without it a signal
// that takes the interpreter down leaves the grandchild running: `tey run`
// exited on Ctrl+C while the server it started kept serving and kept its port.
//
// With `group`, the target is the child's whole process group (`-child`):
// timed `Process.run` children lead their own group (see below), and a
// terminal signal reaches only the interpreter's group, so the subtree
// would otherwise miss the Ctrl+C it used to receive directly.
class SignalForwarder {
public:
    explicit SignalForwarder(pid_t child, bool group = false) {
        g_streamedChild = group ? -child : child;
        struct sigaction forward{};
        forward.sa_handler = forwardSignalToStreamedChild;
        sigemptyset(&forward.sa_mask);
        forward.sa_flags = 0; // no SA_RESTART: waitpid must return EINTR
        sigaction(SIGINT, &forward, &m_int);
        sigaction(SIGTERM, &forward, &m_term);
        sigaction(SIGHUP, &forward, &m_hup);
        sigaction(SIGQUIT, &forward, &m_quit);
    }
    ~SignalForwarder() {
        sigaction(SIGINT, &m_int, nullptr);
        sigaction(SIGTERM, &m_term, nullptr);
        sigaction(SIGHUP, &m_hup, nullptr);
        sigaction(SIGQUIT, &m_quit, nullptr);
        g_streamedChild = -1;
    }
    SignalForwarder(const SignalForwarder&) = delete;
    auto operator=(const SignalForwarder&) -> SignalForwarder& = delete;

private:
    struct sigaction m_int{}, m_term{}, m_hup{}, m_quit{};
};

// Reads both pipes to EOF, closing each as it ends. Interleaved rather than
// sequential on purpose: a child that writes a lot to the stream we are not
// reading yet would block forever once its pipe buffer filled.
auto drainPipes(int outFd, std::string& out, int errFd, std::string& err) -> void {
    struct pollfd fds[2] = {{outFd, POLLIN, 0}, {errFd, POLLIN, 0}};
    std::string* targets[2] = {&out, &err};
    char buffer[4096];
    while (fds[0].fd >= 0 || fds[1].fd >= 0) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0 || !fds[i].revents) {
                continue;
            }
            const auto got = read(fds[i].fd, buffer, sizeof(buffer));
            if (got > 0) {
                targets[i]->append(buffer, static_cast<std::size_t>(got));
                continue;
            }
            if (got < 0 && errno == EINTR) {
                continue;
            }
            // EOF, or an error there is no way to report per-stream.
            close(fds[i].fd);
            fds[i].fd = -1;
        }
    }
    for (auto& descriptor : fds) {
        if (descriptor.fd >= 0) {
            close(descriptor.fd);
        }
    }
}
#endif

#ifndef __EMSCRIPTEN__
// Whether the command names a program this process could actually run —
// PATH lookup included, the same question `os:find_executable/1` answers on
// BEAM. Asked BEFORE forking so both backends report a missing program the
// same way: an Error, not an Ok carrying the shell's 127.
auto executableExists(const std::string& command) -> bool {
    auto runnable = [](const std::string& path) {
        return !path.empty() && access(path.c_str(), X_OK) == 0;
    };
    if (command.find('/') != std::string::npos) {
        return runnable(command);
    }
    const char* search = std::getenv("PATH");
    if (!search) {
        return false;
    }
    const std::string paths = search;
    for (std::size_t start = 0; start <= paths.size();) {
        const auto end = paths.find(':', start);
        const auto directory =
            paths.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (runnable((directory.empty() ? std::string(".") : directory) + "/" + command)) {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return false;
}
#endif

} // namespace

namespace kex::interpreter {

// spawn/receive themselves are handled directly in Evaluator::eval (they
// need direct access to the Scheduler, not just argument values — see the
// SpawnExpr/ReceiveExpr branches). This file only covers the ordinary
// builtins: Process.self and pid.send(msg).
auto Evaluator::registerProcessBuiltins() -> void {

    defineIntrinsic("Retry.randomUnit", [](std::vector<ValuePtr>) -> ValuePtr {
        std::random_device source;
        std::uniform_real_distribution<double> distribution(0.0, 1.0);
        return Value::floating(distribution(source));
    });

    // Process.Shared<X> (kexhq/kex#402). The tree-walker has one address
    // space, so a process-wide map is what persistent_term is on the BEAM.
    // A handle is the slot's name.
    static std::unordered_map<std::string, ValuePtr> sharedValues;
    defineIntrinsic("Shared.named", [](std::vector<ValuePtr> args) -> ValuePtr {
        return Value::string(args.empty() ? std::string{} : args[0]->toString());
    });
    defineIntrinsic("Shared.put", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() == 2) {
            sharedValues[args[0]->toString()] = args[1];
        }
        return Value::unit();
    });
    defineIntrinsic("Shared.get", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto found = sharedValues.find(args[0]->toString());
        return found == sharedValues.end() ? Value::none() : Value::just(found->second);
    });
    defineIntrinsic("Shared.delete", [](std::vector<ValuePtr> args) -> ValuePtr {
        return Value::boolean(!args.empty() && sharedValues.erase(args[0]->toString()) > 0);
    });

    // Random.secureBytes: the OS CSPRNG through getentropy(3), which serves
    // at most 256 bytes per call (kexhq/kex#404).
    defineIntrinsic("Random.secureBytes", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto* count = args.empty() ? nullptr : std::get_if<IntValue>(&args[0]->data);
        std::vector<uint8_t> bytes(
            count && count->value > 0 ? static_cast<size_t>(count->value) : 0);
#if defined(__EMSCRIPTEN__)
        // Emscripten's random_device reads crypto.getRandomValues (or Node's
        // crypto.randomFillSync): the host's CSPRNG.
        std::random_device source;
        for (auto& byte : bytes)
            byte = static_cast<uint8_t>(source() & 0xff);
#else
        for (size_t offset = 0; offset < bytes.size(); offset += 256) {
            const auto chunk = std::min<size_t>(256, bytes.size() - offset);
            if (::getentropy(bytes.data() + offset, chunk) != 0)
                throw ProgramError("Random.secureBytes: no entropy available");
        }
#endif
        return Value::binary(std::move(bytes));
    });

    defineIntrinsic("Task.sleep", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        // A Duration is a time Measure (duration.kex): its canonical value is
        // the span in Integer nanoseconds. A plain Integer is milliseconds.
        int64_t nanoseconds = 0;
        if (const auto* milliseconds = std::get_if<IntValue>(&args[0]->data)) {
            nanoseconds = milliseconds->value > std::numeric_limits<int64_t>::max() / 1000000
                              ? std::numeric_limits<int64_t>::max()
                              : milliseconds->value * 1000000;
        } else if (const auto span = durationNanoseconds(args[0])) {
            nanoseconds = span->fits_slong_p() ? span->get_si()
                          : sgn(*span) > 0     ? std::numeric_limits<int64_t>::max()
                                               : 0;
        }
        if (nanoseconds <= 0) {
            return Value::unit();
        }
        // Inside a process the sleep yields to the scheduler, as a BEAM
        // process's does: blocking the thread stopped every other process,
        // so a task sleeping 2s held up the one awaiting it with a 10ms
        // timeout until the task had finished (spec/task_await_timeout).
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                  std::chrono::nanoseconds(nanoseconds));
        if (m_scheduler && m_scheduler->inProcess()) {
            // A message arriving wakes the sleeper early: sleep on.
            for (auto now = std::chrono::steady_clock::now(); now < deadline;
                 now = std::chrono::steady_clock::now()) {
                m_scheduler->sleepFor(
                    std::max<int64_t>(
                        1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                               .count()));
            }
            return Value::unit();
        }
        std::this_thread::sleep_until(deadline);
        return Value::unit();
    });

    // Pre-register the namespace placeholder so `Process.self` resolves via
    // the ModuleValue namespace-dispatch branch in eval() (ast::MethodCall),
    // the same convention used by the remaining public-native namespaces.
    defineModule("Process");
#ifdef __EMSCRIPTEN__
    // The browser has no programs to run: `Process.module.supports?(:run)`
    // is false there (#856).
    markUnavailable("Process.run", "process execution is unavailable in wasm");
    markUnavailable("Process.stream", "process execution is unavailable in wasm");
#endif

    defineIntrinsic("Process.run", []([[maybe_unused]] std::vector<ValuePtr> args) -> ValuePtr {
#ifdef __EMSCRIPTEN__
        return Value::error(Value::string("process execution is unavailable in wasm"));
#else
        if (args.size() != 2 && args.size() != 3)
            return Value::error(Value::string("Process.run expects a command and argument list"));
        const auto* command = std::get_if<StringValue>(&args[0]->data);
        const auto* list = std::get_if<ListValue>(&args[1]->data);
        if (!command || !list)
            return Value::error(Value::string("Process.run expects (String, [String])"));

        std::vector<std::string> strings;
        strings.reserve(list->elements.size() + 1);
        strings.push_back(command->value);
        for (const auto& value : list->elements) {
            const auto* string = std::get_if<StringValue>(&value->data);
            if (!string)
                return Value::error(Value::string("Process.run arguments must be strings"));
            strings.push_back(string->value);
        }

        // Optional third argument: how long before the child is killed, a
        // Duration or Integer milliseconds.
        std::optional<int64_t> timeoutMs;
        if (args.size() == 3) {
            timeoutMs = timeoutMilliseconds(args[2]);
            if (!timeoutMs)
                return Value::error(Value::string(
                    "Process.run timeout must be a Duration or Integer milliseconds"));
        }

        if (!executableExists(strings.front()))
            return Value::error(Value::string("executable not found: " + strings.front()));

        // Both streams come back over PIPES rather than through temporary
        // files: nothing the child prints touches the disk, and there is no
        // path to collide over or clean up. The parent must drain both ends
        // as they fill — reading one to EOF first would deadlock as soon as
        // the child filled the other pipe's buffer (64K on Linux) — so poll
        // sits on the pair until each side reports EOF.
        int outPipe[2];
        int errPipe[2];
        if (pipe(outPipe) < 0)
            return Value::error(Value::string("could not create process pipes"));
        if (pipe(errPipe) < 0) {
            close(outPipe[0]);
            close(outPipe[1]);
            return Value::error(Value::string("could not create process pipes"));
        }

        const pid_t child = fork();
        if (child == 0) {
            dup2(outPipe[1], STDOUT_FILENO);
            dup2(errPipe[1], STDERR_FILENO);
            close(outPipe[0]);
            close(outPipe[1]);
            close(errPipe[0]);
            close(errPipe[1]);
            if (timeoutMs) {
                // Lead a fresh process group, so the timeout kill below can
                // take the whole subtree: a child that already forked (a
                // shell running `sleep`) would otherwise leave the
                // grandchild holding the pipes open, and the EOF the drain
                // waits for would never arrive. Untimed runs keep the
                // historical behaviour of sharing the interpreter's group.
                setpgid(0, 0);
            }
            std::vector<char*> argv;
            argv.reserve(strings.size() + 1);
            for (auto& string : strings) argv.push_back(string.data());
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        close(outPipe[1]);
        close(errPipe[1]);
        if (child < 0) {
            close(outPipe[0]);
            close(errPipe[0]);
            return Value::error(Value::string("could not start process"));
        }
        if (timeoutMs) {
            // The parent-side half of the setpgid above: whichever runs
            // first wins, and a group kill later can only name this child's
            // own group — never the interpreter's. Ignored on failure; the
            // child's own pre-exec call is the one that counts.
            setpgid(child, child);
        }

        std::string stdoutText;
        std::string stderrText;
        int status = 0;
        {
            // Installed BEFORE the drain: a Ctrl+C while the child is still
            // writing has to reach it too, not only one that arrives during
            // the wait.
            SignalForwarder forwarding(child, timeoutMs.has_value());
            if (!timeoutMs) {
                drainPipes(outPipe[0], stdoutText, errPipe[0], stderrText);
                while (waitpid(child, &status, 0) < 0) {
                    if (errno == EINTR) continue;
                    kill(child, SIGTERM);
                    break;
                }
            } else {
                // Bounded wait: the pipes are polled until the deadline while
                // the child is watched with WNOHANG alongside. The deadline
                // bounds the WHOLE call — a child that already exited but
                // left its pipes held open (a grandchild inheriting them)
                // still reports a timeout rather than hanging the caller.
                using Clock = std::chrono::steady_clock;
                const auto deadline = Clock::now() +
                    std::chrono::milliseconds(*timeoutMs);
                struct pollfd fds[2] = {
                    {outPipe[0], POLLIN, 0}, {errPipe[0], POLLIN, 0}};
                std::string* targets[2] = {&stdoutText, &stderrText};
                char buffer[4096];
                bool exited = false;
                bool expired = false;
                while (fds[0].fd >= 0 || fds[1].fd >= 0 || !exited) {
                    if (Clock::now() >= deadline) {
                        expired = true;
                        break;
                    }
                    const auto remain = std::chrono::duration_cast<
                        std::chrono::milliseconds>(
                        deadline - Clock::now()).count();
                    int waitMs =
                        remain > 5000 ? 5000 : static_cast<int>(remain);
                    if (fds[0].fd < 0 && fds[1].fd < 0) {
                        // Both pipes are EOF but the child is not reaped yet:
                        // the reap races with the EOF by a hair, and a poll
                        // on two dead descriptors can only sleep, never
                        // report. Wait briefly and re-check the child.
                        waitMs = waitMs > 10 ? 10 : waitMs;
                    }
                    const int ready = poll(fds, 2, waitMs);
                    if (ready < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (ready > 0) {
                        for (int i = 0; i < 2; ++i) {
                            if (fds[i].fd < 0 || !fds[i].revents) continue;
                            const auto got =
                                read(fds[i].fd, buffer, sizeof(buffer));
                            if (got > 0) {
                                targets[i]->append(
                                    buffer, static_cast<std::size_t>(got));
                                continue;
                            }
                            if (got < 0 && errno == EINTR) continue;
                            // EOF, or an error there is no way to report
                            // per-stream.
                            close(fds[i].fd);
                            fds[i].fd = -1;
                        }
                    }
                    int statusNow = 0;
                    const pid_t watched = waitpid(child, &statusNow, WNOHANG);
                    if (watched == child) {
                        status = statusNow;
                        exited = true;
                    } else if (watched < 0 && errno != EINTR) {
                        break;
                    }
                }
                if (!exited) {
                    // Expired, or the child could no longer be watched: stop
                    // it either way so no stray process outlives the call.
                    // TERM first, KILL after a short grace for anything that
                    // ignores TERM. The negative pid names the child's own
                    // process group (see the setpgid above), so forked
                    // grandchildren die with it instead of holding the pipes
                    // open. The output gathered so far is discarded: a
                    // timeout answers an Error, never a partial result.
                    kill(-child, SIGTERM);
                    const auto graceEnd = Clock::now() +
                        std::chrono::milliseconds(100);
                    while (!exited && Clock::now() < graceEnd) {
                        const auto graceRemain = std::chrono::duration_cast<
                            std::chrono::milliseconds>(
                            graceEnd - Clock::now()).count();
                        struct pollfd graceFds[2] = {
                            {fds[0].fd, POLLIN, 0}, {fds[1].fd, POLLIN, 0}};
                        if (poll(graceFds, 2,
                                 static_cast<int>(graceRemain)) < 0 &&
                            errno != EINTR)
                            break;
                        int graceStatus = 0;
                        const pid_t reaped =
                            waitpid(child, &graceStatus, WNOHANG);
                        if (reaped == child) {
                            status = graceStatus;
                            exited = true;
                        } else if (reaped < 0 && errno != EINTR) {
                            break;
                        }
                    }
                    if (!exited) {
                        kill(-child, SIGKILL);
                        while (waitpid(child, &status, 0) < 0) {
                            if (errno == EINTR) continue;
                            break;
                        }
                    }
                }
                for (auto& descriptor : fds)
                    if (descriptor.fd >= 0) close(descriptor.fd);
                if (expired)
                    return Value::error(Value::string("timed out after " +
                        std::to_string(*timeoutMs) + "ms"));
            }
        }
        const int exitCode = WIFEXITED(status) ? WEXITSTATUS(status)
                                              : 128 + WTERMSIG(status);
        return Value::ok(Value::record("ProcessResult", {
            {"exitCode", Value::integer(exitCode)},
            {"stdout", Value::string(stdoutText)},
            {"stderr", Value::string(stderrText)},
        }));
#endif
    });

    // Process.stream — run a child on THIS process's stdout and stderr, and
    // answer only its exit code.
    //
    // `Process.run` captures both streams and can only hand them back once
    // the child has exited, so anything long-running shows a blank terminal
    // and then dumps everything at the end: `tey test` and a package's own
    // commands looked stalled for their whole run (kexhq/kex#187). Here the
    // child simply inherits the descriptors, so its output is the parent's
    // output, in real time and with its own buffering and colour decisions
    // intact — a child that checks for a terminal still sees one.
    //
    // Nothing is captured, by definition. Callers that need the text keep
    // using `run`; callers that need a person to watch progress use this.
    defineIntrinsic("Process.stream", []([[maybe_unused]] std::vector<ValuePtr> args) -> ValuePtr {
#ifdef __EMSCRIPTEN__
        return Value::error(Value::string("process execution is unavailable in wasm"));
#else
        if (args.size() != 2)
            return Value::error(Value::string("Process.stream expects a command and argument list"));
        const auto* command = std::get_if<StringValue>(&args[0]->data);
        const auto* list = std::get_if<ListValue>(&args[1]->data);
        if (!command || !list)
            return Value::error(Value::string("Process.stream expects (String, [String])"));

        std::vector<std::string> strings;
        strings.reserve(list->elements.size() + 1);
        strings.push_back(command->value);
        for (const auto& value : list->elements) {
            const auto* string = std::get_if<StringValue>(&value->data);
            if (!string)
                return Value::error(Value::string("Process.stream arguments must be strings"));
            strings.push_back(string->value);
        }

        if (!executableExists(strings.front()))
            return Value::error(Value::string("executable not found: " + strings.front()));

        // The parent's own buffers are flushed first: anything printed
        // before this call is still sitting in them, and the child writes
        // straight to the descriptor — without this the child's first line
        // can appear above a banner that was printed before it.
        std::fflush(stdout);
        std::fflush(stderr);

        const pid_t child = fork();
        if (child == 0) {
            std::vector<char*> argv;
            argv.reserve(strings.size() + 1);
            for (auto& string : strings) argv.push_back(string.data());
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        if (child < 0)
            return Value::error(Value::string("could not start process"));

        int status = 0;
        {
            SignalForwarder forwarding(child);
            while (waitpid(child, &status, 0) < 0) {
                if (errno == EINTR) continue;
                // Waiting failed for a reason retrying cannot fix; never
                // leave the child behind holding its port.
                kill(child, SIGTERM);
                break;
            }
        }
        const int exitCode = WIFEXITED(status) ? WEXITSTATUS(status)
                                              : 128 + WTERMSIG(status);
        return Value::ok(Value::integer(exitCode));
#endif
    });
    // Walker-native scheduler fallback. This can be called from concurrently
    // scheduled processes, where entering a Kex wrapper would mutate the
    // evaluator's shared environment frame.
    defineDual("Process.self", [this](std::vector<ValuePtr>) -> ValuePtr {
        return Value::process(m_scheduler->currentProcessId(), m_scheduler.get());
    });

    defineIntrinsic("Process.register", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* process = std::get_if<ProcessValue>(&args[0]->data);
        auto* name = std::get_if<AtomValue>(&args[1]->data);
        if (process && name) {
            m_scheduler->registerName(name->name, process->pid);
        }
        return Value::unit();
    });

    defineIntrinsic("Process.whereIs", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto* name = std::get_if<AtomValue>(&args[0]->data);
        if (!name) {
            return Value::none();
        }
        auto id = m_scheduler->whereIs(name->name);
        return id ? Value::just(Value::process(*id, m_scheduler.get())) : Value::none();
    });

    defineDual("Process.spawn", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        return Value::server(m_scheduler->startServer(args[0]), m_scheduler.get());
    });

    // Registered servers (Supervisor.register, Server.of): by the type's name
    // and the variant, `:default`, `(:as, name)` or `(:key, k)`, in the
    // scheduler's name table under a prefix Process.register's atoms never
    // have. The BEAM keeps them in kex_registry.
    const auto servedName = [](const ValuePtr& name, const ValuePtr& variant) {
        const auto* text = std::get_if<StringValue>(&name->data);
        return "kex_server " + (text ? text->value : name->toString()) + " " + variant->toRepr();
    };

    // Kex.Intrinsic.Process.serverOf(name, variant): Server.of's handle, on
    // whichever server holds the registration when it is used.
    defineIntrinsic("Process.serverOf", [this, servedName](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        ServerValue handle{Scheduler::kNoProcess, m_scheduler.get()};
        handle.name = servedName(args[0], args[1]);
        return Value::server(std::move(handle));
    });

    // Kex.Intrinsic.Process.serverProcess(server): the process behind a
    // handle, for link, monitor and watch.
    defineIntrinsic("Process.serverProcess", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto* server = args.empty() ? nullptr : std::get_if<ServerValue>(&args[0]->data);
        if (!server) {
            return args.empty() ? Value::unit() : args[0];
        }
        return Value::process(server->scheduler->serverPid(*server), server->scheduler);
    });

    // Kex.Intrinsic.Supervisor.serve(name, variant): Supervisor.register's
    // child. Each start, the first and every restart, builds the type's state
    // from its field defaults, starts its server and registers it.
    defineIntrinsic("Supervisor.serve", [this, servedName](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        const auto construct = m_intrinsicEnv->get("Type.construct");
        const auto* build = construct ? std::get_if<FunctionValue>(&construct->data) : nullptr;
        if (!build || !build->native) {
            throw RuntimeError("Supervisor.register: Type.construct is missing", {});
        }
        auto empty = std::make_shared<Value>();
        empty->data = MapValue{};
        const auto built = build->native({args[0], empty});
        const auto* result = std::get_if<VariantValue>(&built->data);
        if (!result || result->tag != kex::names::kOkConstructor || result->args.empty()) {
            const auto why =
                result && !result->args.empty() ? result->args.front()->toString() : "";
            throw RuntimeError(
                "Supervisor.register cannot start " + args[0]->toString() + ": " + why, {});
        }
        const auto pid = m_scheduler->startServer(result->args.front());
        m_scheduler->registerName(servedName(args[0], args[1]), pid);
        return Value::process(pid, m_scheduler.get());
    });

    // `sender.answer(value)`: answers a sender a slot kept after returning
    // `Deferred`.
    defineIntrinsic("Process.answer", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* from = std::get_if<RecordValue>(&args[0]->data);
        if (!from || from->typeName != kex::names::kSenderType) {
            return Value::unit();
        }
        auto pidIt = from->fields.find("pid");
        auto refIt = from->fields.find("ref");
        if (pidIt == from->fields.end() || refIt == from->fields.end()) {
            return Value::unit();
        }
        auto* pid = std::get_if<ProcessValue>(&pidIt->second->data);
        auto* ref = std::get_if<IntValue>(&refIt->second->data);
        if (!pid || !ref) {
            return Value::unit();
        }
        pid->scheduler->send(
            pid->pid,
            Value::tuple(
                {Value::atom("server_reply"), Value::integer(ref->value), Value::ok(args[1])}));
        return Value::unit();
    });

    // Timers and watches. A Delivery is a server and the message it will
    // receive; a Timer and a Watch are the scheduler's ids for them.
    defineIntrinsic("Process.delivery", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* server = std::get_if<ServerValue>(&args[0]->data);
        if (!server) {
            return Value::unit();
        }
        return Value::record(
            "Delivery",
            {{"server", Value::process(server->scheduler->serverPid(*server), server->scheduler)},
             {"message", args[1]}});
    });
    const auto deliveryParts =
        [](const ValuePtr& delivery) -> std::pair<const ProcessValue*, ValuePtr> {
        const auto* record = std::get_if<RecordValue>(&delivery->data);
        if (!record) {
            return {nullptr, nullptr};
        }
        const auto server = record->fields.find("server");
        const auto message = record->fields.find("message");
        if (server == record->fields.end() || message == record->fields.end()) {
            return {nullptr, nullptr};
        }
        return {std::get_if<ProcessValue>(&server->second->data), message->second};
    };
    defineIntrinsic(
        "Process.deliver", [this, deliveryParts](std::vector<ValuePtr> args) -> ValuePtr {
            if (!args.empty()) {
                if (const auto [server, message] = deliveryParts(args[0]); server) {
                    m_scheduler->castMessage(server->pid, message);
                }
            }
            return Value::unit();
        });
    defineIntrinsic(
        "Process.sendAfter", [this, deliveryParts](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.size() < 2) {
                return Value::unit();
            }
            const auto* ms = std::get_if<IntValue>(&args[0]->data);
            const auto [server, message] = deliveryParts(args[1]);
            if (!ms || !server) {
                return Value::unit();
            }
            const auto id = m_scheduler->sendAfter(server->pid, ms->value, message);
            return Value::record("Timer", {{"id", Value::integer(static_cast<int64_t>(id))}});
        });
    const auto idOf = [](const ValuePtr& handle) -> std::optional<uint64_t> {
        const auto* record = std::get_if<RecordValue>(&handle->data);
        if (!record) {
            return std::nullopt;
        }
        const auto id = record->fields.find("id");
        const auto* number =
            id == record->fields.end() ? nullptr : std::get_if<IntValue>(&id->second->data);
        return number ? std::optional<uint64_t>(static_cast<uint64_t>(number->value))
                      : std::nullopt;
    };
    defineIntrinsic("Process.mockTimer", [](std::vector<ValuePtr> args) -> ValuePtr {
        return Value::record("Timer", {{"id", args.empty() ? Value::integer(0) : args[0]}});
    });
    defineIntrinsic("Process.timerId", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto* record = args.empty() ? nullptr : std::get_if<RecordValue>(&args[0]->data);
        const auto id = record ? record->fields.find("id") : decltype(record->fields.end()){};
        return record && id != record->fields.end() ? id->second : Value::integer(0);
    });
    defineIntrinsic("Process.cancelTimer", [this, idOf](std::vector<ValuePtr> args) -> ValuePtr {
        if (!args.empty()) {
            if (const auto id = idOf(args[0])) {
                m_scheduler->cancelTimer(*id);
            }
        }
        return Value::unit();
    });
    const auto watch = [this](
                           const ValuePtr& server, std::optional<uint64_t> target,
                           const ValuePtr& message) -> ValuePtr {
        const auto* watcher = std::get_if<ServerValue>(&server->data);
        if (!watcher || !target) {
            return Value::unit();
        }
        const auto id = m_scheduler->watch(watcher->pid, *target, message);
        return Value::record("Watch", {{"id", Value::integer(static_cast<int64_t>(id))}});
    };
    defineIntrinsic("Process.watch", [watch](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 3) {
            return Value::unit();
        }
        const auto* target = std::get_if<ProcessValue>(&args[1]->data);
        return watch(
            args[0], target ? std::optional<uint64_t>(target->pid) : std::nullopt, args[2]);
    });
    defineIntrinsic("Process.watchSender", [watch](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 3) {
            return Value::unit();
        }
        std::optional<uint64_t> target;
        if (const auto* sender = std::get_if<RecordValue>(&args[1]->data)) {
            if (const auto pid = sender->fields.find("pid"); pid != sender->fields.end()) {
                if (const auto* process = std::get_if<ProcessValue>(&pid->second->data)) {
                    target = process->pid;
                }
            }
        }
        return watch(args[0], target, args[2]);
    });
    defineIntrinsic("Process.unwatch", [this, idOf](std::vector<ValuePtr> args) -> ValuePtr {
        if (!args.empty()) {
            if (const auto id = idOf(args[0])) {
                m_scheduler->unwatch(*id);
            }
        }
        return Value::unit();
    });

    // Private receiver primitives. The public methods are defined by
    // process.kex and call these category-qualified identities.
    defineIntrinsic("Process.send", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* p = std::get_if<ProcessValue>(&args[0]->data);
        if (!p) {
            return Value::unit();
        }
        p->scheduler->send(p->pid, args[1]);
        return Value::unit();
    });

    defineIntrinsic("Process.sendFrom", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* p = std::get_if<ProcessValue>(&args[0]->data);
        if (!p) {
            return Value::unit();
        }
        auto sender = Value::process(m_scheduler->currentProcessId(), m_scheduler.get());
        p->scheduler->send(p->pid, Value::tuple({std::move(sender), args[1]}));
        return Value::unit();
    });

    // pid.link()/pid.unlink() — links the CALLING process (whichever
    // process is currently running when this is invoked, not necessarily
    // the receiver's spawner) to the receiver pid. Passive bookkeeping
    // only — see Scheduler::link's doc comment for why this deliberately
    // doesn't carry BEAM's signal-propagation semantics.
    defineIntrinsic("Process.link", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        auto* p = std::get_if<ProcessValue>(&args[0]->data);
        if (!p) {
            return Value::unit();
        }
        p->scheduler->link(p->pid);
        return Value::unit();
    });
    defineIntrinsic("Process.unlink", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        auto* p = std::get_if<ProcessValue>(&args[0]->data);
        if (!p) {
            return Value::unit();
        }
        p->scheduler->unlink(p->pid);
        return Value::unit();
    });

    // Process.exit(pid, reason) — an exit signal, as erlang:exit/2 sends it
    // to a process that does not trap exits: `:normal` leaves another
    // process alone, and any other reason stops it. Sent to the caller
    // itself, any reason ends it, through the same error any uncaught
    // failure takes. Linked processes are not taken along (see
    // Scheduler::link).
    defineIntrinsic("Process.exit", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        auto* p = std::get_if<ProcessValue>(&args[0]->data);
        if (!p) {
            if (auto* server = std::get_if<ServerValue>(&args[0]->data)) {
                server->scheduler->terminate(server->scheduler->serverPid(*server));
            }
            return Value::unit();
        }
        auto* reason = std::get_if<AtomValue>(&args[1]->data);
        if (p->pid == p->scheduler->currentProcessId()) {
            throw ProcessExit("process exited: " + args[1]->toString());
        }
        if (!reason || reason->name != "normal") {
            p->scheduler->terminate(p->pid);
        }
        return Value::unit();
    });

    // pid.monitor / ref.demonitor — the walker delivers no DOWN messages (see
    // Scheduler::link), so a monitor is a Reference that stands for nothing
    // and stopping it has nothing to stop. Both answer as on BEAM, where a
    // program that only sets one up and takes it down sees no difference.
    defineIntrinsic("Process.monitor", [this](std::vector<ValuePtr>) -> ValuePtr {
        return Value::record("Reference", {{"id", Value::integer(m_nextMonitor++)}});
    });
    defineIntrinsic(
        "Process.demonitor", [](std::vector<ValuePtr>) -> ValuePtr { return Value::unit(); });

    // pid.alive?() — true until that process's fiber has finished (whether
    // by a normal return or an uncaught exception caught by its own
    // fiber's outer handler — see Scheduler::spawn/runToCompletion).
    defineIntrinsic("Process.alive?", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::boolean(false);
        }
        auto* p = std::get_if<ProcessValue>(&args[0]->data);
        if (!p) {
            return Value::boolean(false);
        }
        return Value::boolean(p->scheduler->isAlive(p->pid));
    });

    // The process behind a standard-library handle (`Linkable`). The walker
    // opens no socket, listener or HTTP server, so no handle reaches here
    // but one that already is a process.
    defineIntrinsic("Process.handleProcess", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (!args.empty() && std::holds_alternative<ProcessValue>(args[0]->data)) {
            return args[0];
        }
        return Value::unit();
    });

    defineModule("Task");

    // Task.start { block } — `block` arrives here as an already-evaluated
    // zero-arg FunctionValue (the `{ ... }` block, per MethodCall's "block
    // as last positional arg" handling in eval()).
    // Walker-native scheduler fallback. Starting a child while a Kex wrapper's
    // shared evaluator frame is active can corrupt later process execution.
    defineDual("Task.start", [this](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        auto pid = m_scheduler->startTask(args[0]);
        return Value::task(pid, m_scheduler.get());
    });

    // Walker-only public fallback: awaiting yields the scheduler while the
    // evaluator's environment stack is active, so a Kex wrapper cannot safely
    // own this call until evaluator environments are process-local. Returns
    // Ok(result)/Error(reason) — Error(:timeout) specifically on timeout,
    // matching docs/concurrency.md's documented `Result<T, TaskError>`
    // shape (TaskError isn't a distinct type here, just whatever reason
    // atom/value ends up in Error(...) — no separate error ADT to keep
    // this from growing beyond what the interpreter needs).
    NativeFunc await = [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::error(Value::string("not a task"));
        }
        auto* t = std::get_if<TaskValue>(&args[0]->data);
        if (!t) {
            return Value::error(Value::string("not a task"));
        }

        std::optional<int64_t> timeoutMs;
        if (args.size() > 1) {
            // A Duration or Integer milliseconds; `:infinity` waits forever.
            timeoutMs = timeoutMilliseconds(args[1]);
        }

        auto msg = t->scheduler->awaitTaskMessage(t->pid, timeoutMs);
        if (!msg) {
            return Value::error(Value::atom("timeout"));
        }

        auto* tup = std::get_if<TupleValue>(&(*msg)->data);
        if (!tup || tup->elements.size() != 2) {
            return Value::error(Value::string("malformed task result"));
        }
        auto* tag = std::get_if<AtomValue>(&tup->elements[0]->data);
        if (tag && tag->name == "task_done") {
            return Value::ok(tup->elements[1]);
        }
        return Value::error(tup->elements[1]);
    };
    definePublic("await", await);

    // The source declaration still calls the qualified identity (used by
    // direct intrinsic calls and kept ABI-aligned with BEAM), while ordinary
    // walker receiver dispatch intentionally selects the bare fallback above.
    defineIntrinsic("Process.await", std::move(await));

    // Task.awaitAll([tasks]) — awaits each task in order, no timeout
    // (matches Task::start's counterpart having no bulk-timeout variant in
    // docs/concurrency.md; call .await(timeout: N) per-task first via
    // Task.awaitAll([...]) is not a thing — this is the simple sequential
    // form). Returns a list of Ok/Error results, same shape as `await`.
    // Matches the Kex-facing name in the BEAM backend —
    // both dispatch to the same surface syntax, camelCase like every other
    // multi-word Kex builtin (was briefly registered as "await_all" here,
    // the one snake_case outlier — fixed to match).
    defineDual("Task.awaitAll", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto* lst = std::get_if<ListValue>(&args[0]->data);
        if (!lst) {
            return Value::list({});
        }

        std::vector<ValuePtr> results;
        for (const auto& taskVal : lst->elements) {
            auto* t = std::get_if<TaskValue>(&taskVal->data);
            if (!t) {
                results.push_back(Value::error(Value::string("not a task")));
                continue;
            }
            auto msg = t->scheduler->awaitTaskMessage(t->pid, std::nullopt);
            if (!msg) {
                results.push_back(Value::error(Value::atom("timeout")));
                continue;
            }
            auto* tup = std::get_if<TupleValue>(&(*msg)->data);
            if (!tup || tup->elements.size() != 2) {
                results.push_back(Value::error(Value::string("malformed task result")));
                continue;
            }
            auto* tag = std::get_if<AtomValue>(&tup->elements[0]->data);
            if (tag && tag->name == "task_done") {
                results.push_back(Value::ok(tup->elements[1]));
            } else {
                results.push_back(Value::error(tup->elements[1]));
            }
        }
        return Value::list(std::move(results));
    });

    defineModule("Supervisor");

    // Kex.Intrinsic.Supervisor.worker(start) — the prelude's
    // `Supervisor.worker { startFn() }`. Wraps a zero-arg block (expected to call
    // `spawn` and return the child's pid) into a spec Supervisor.start can
    // both call now (to start it) and recall later (to restart it, from the
    // exact same start function).
    defineIntrinsic("Supervisor.worker", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::unit();
        }
        return Value::tuple({Value::atom("worker"), args[0]});
    });

    // Kex.Intrinsic.Supervisor.nested(restart, children) — the prelude's
    // `Supervisor.supervisor(restart:) do ... end`, a nested supervisor spec. The
    // interpreter's polling supervisor can't nest; Supervisor.start rejects
    // a spec carrying this tag with an Error(...).
    defineIntrinsic("Supervisor.nested", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::unit();
        }
        return Value::tuple({Value::atom("supervisor"), args[1]});
    });

    // Supervisor.start(restart: :only_crashed) do Supervisor.worker { ... } end,
    // or with the children as a list argument — see
    // Scheduler::startSupervisor for the actual poll/restart loop. The
    // arguments are the `restart:` atom and the children (a zero-arg
    // FunctionValue collecting the specs into a list, or the list itself),
    // taken by kind rather than position: the public fallback sees them in
    // call order (named args land positionally-appended — see `await`'s
    // comment on why), the intrinsic in the prelude wrapper's. Walker-native
    // for the same reason as Task.start. Only :only_crashed is supported —
    // anything else is a clear Error(...) pointing at the BEAM backend
    // instead of a silent wrong behavior.
    defineDual("Supervisor.start", [this](std::vector<ValuePtr> args) -> ValuePtr {
        ValuePtr specsVal;
        std::string strategy = "only_crashed";
        for (const auto& arg : args) {
            if (auto* fn = std::get_if<FunctionValue>(&arg->data); fn && fn->native) {
                specsVal = fn->native({});
            } else if (std::holds_alternative<ListValue>(arg->data)) {
                specsVal = arg;
            } else if (auto* av = std::get_if<AtomValue>(&arg->data)) {
                strategy = av->name;
            }
        }
        if (strategy != "only_crashed") {
            return Value::error(
                Value::string(
                    "Supervisor restart strategy :" + strategy +
                    " isn't supported by the interpreter — "
                    "only :only_crashed is; use the BEAM backend (plain "
                    "`kex`) for :all/:crashed_and_newer."));
        }
        auto* specsList = specsVal ? std::get_if<ListValue>(&specsVal->data) : nullptr;
        if (!specsList) {
            return Value::error(
                Value::string("Supervisor.start needs its children as a do...end block or a list"));
        }

        std::vector<ValuePtr> childBlocks;
        for (const auto& spec : specsList->elements) {
            auto* tup = std::get_if<TupleValue>(&spec->data);
            if (tup && tup->elements.size() == 2) {
                auto* tag = std::get_if<AtomValue>(&tup->elements[0]->data);
                if (tag && tag->name == "supervisor") {
                    return Value::error(
                        Value::string(
                            "Nested supervisors aren't supported by the interpreter — "
                            "run on the BEAM backend (plain `kex`) instead of --run-walker."));
                }
                childBlocks.push_back(tup->elements[1]);
            }
        }

        auto supPid = m_scheduler->startSupervisor(std::move(childBlocks));
        return Value::ok(Value::process(supPid, m_scheduler.get()));
    });
}

} // namespace kex::interpreter
