#include "scheduler.hxx"
#include "environment.hxx"
#include "evaluator.hxx"
#include "../common/well_known.hxx"

// std::this_thread::sleep_until — a plain blocking sleep on the single OS
// thread this scheduler already owns, not thread *management* (no new
// thread is created). See driveUntilFinished.
#include <algorithm>
#include <thread>

#ifndef __EMSCRIPTEN__
#include <boost/context/detail/exception.hpp>
#endif

namespace kex::interpreter {

namespace {
// A process's fiber can be destroyed while still suspended mid-execution —
// e.g. a `loop { receive ... }` server process that's still blocked in
// `receive` when its Evaluator goes out of scope (matches
// examples/proc_ping.kex: nothing ever explicitly kills pingServer). On the
// native (Boost.Context) backend, destroying a not-yet-finished fiber makes
// Boost.Context resume it one last time specifically to throw
// forced_unwind at its suspension point, letting it unwind its C++ stack
// normally (running destructors) before freeing the stack. That exception
// MUST propagate all the way back out of the entry function uncaught —
// swallowing it in a `catch (...)` (as both fiber entry points below
// otherwise would) corrupts Boost.Context's internal state and crashes
// later, unrelated fiber operations.
#ifndef __EMSCRIPTEN__
auto rethrowIfForcedUnwind() -> void {
    try {
        throw;
    } catch (const boost::context::detail::forced_unwind&) {
        throw;
    } catch (...) {
        // fall through — caller's own catch(...) handles everything else
    }
}
#else
auto rethrowIfForcedUnwind() -> void {}
#endif
} // namespace

Scheduler::Scheduler(Evaluator& evaluator) : m_evaluator(evaluator) {}

auto Scheduler::resumeProcess(ProcessId id) -> void {
    auto it = m_processes.find(id);
    if (it == m_processes.end() || it->second->finished) {
        return;
    }
    auto& proc = *it->second;

    ProcessId prevCurrent = m_current;
    m_current = id;
    // Restore this process's own m_env cursor (not necessarily its root
    // scope — see Process::savedEnv) before handing it the C++ stack back.
    m_evaluator.m_env = proc.savedEnv;
    auto callerCapabilities = std::move(m_evaluator.m_capabilityBindings);
    m_evaluator.m_capabilityBindings = std::move(proc.savedCapabilities);
    auto callerServingFrom = std::move(m_evaluator.m_servingFrom);
    m_evaluator.m_servingFrom = std::move(proc.savedServingFrom);

    proc.fiber->resume();

    // Wherever this process's execution left m_env (its root scope if it
    // finished, or some nested scope if it yielded mid-expression) is
    // exactly what the next resume() of THIS process needs to see again.
    proc.savedEnv = m_evaluator.m_env;
    proc.savedCapabilities = std::move(m_evaluator.m_capabilityBindings);
    m_evaluator.m_capabilityBindings = std::move(callerCapabilities);
    proc.savedServingFrom = std::move(m_evaluator.m_servingFrom);
    m_evaluator.m_servingFrom = std::move(callerServingFrom);
    m_current = prevCurrent;
}

auto Scheduler::fireExpiredTimeouts() -> void {
    auto now = std::chrono::steady_clock::now();
    while (!m_timeouts.empty() && m_timeouts.begin()->first <= now) {
        auto entry = m_timeouts.begin()->second;
        m_timeouts.erase(m_timeouts.begin());

        auto pit = m_processes.find(entry.pid);
        if (pit == m_processes.end() || pit->second->finished) {
            continue;
        }
        auto& proc = *pit->second;
        // Stale entry from a receive call this process has since moved past
        // (e.g. woken by a message, then entered a fresh receive before
        // this old deadline got here) — discard silently, matches BEAM
        // never firing a superseded `after`.
        if (!proc.blockedOnReceive || proc.waitGeneration != entry.generation) {
            continue;
        }

        proc.blockedOnReceive = false;
        proc.wokeByTimeout = true;
        m_ready.push_back(entry.pid);
    }
}

// The error of the lowest-numbered process that died with one — process ids
// are handed out in spawn order, so this is the first crash, which is the one
// most likely to have caused the rest.
auto Scheduler::firstProcessError() const -> std::exception_ptr {
    std::exception_ptr found;
    ProcessId bestId = 0;
    for (const auto& [id, proc] : m_processes) {
        if (!proc || !proc->error) {
            continue;
        }
        if (!found || id < bestId) {
            found = proc->error;
            bestId = id;
        }
    }
    return found;
}

auto Scheduler::driveUntilFinished(ProcessId target) -> ValuePtr {
    while (true) {
        auto it = m_processes.find(target);
        if (it == m_processes.end() || it->second->finished) {
            break;
        }

        fireExpiredTimeouts();
        fireTimersAndWatches();

        if (m_ready.empty()) {
            if (m_timeouts.empty() && m_timers.empty()) {
                // Nothing runnable, nothing pending. Usually that is a
                // process that crashed, leaving whoever waits on its reply
                // blocked forever — so report the CRASH, which names the
                // function, the type and the source location, rather than the
                // scheduler's second-order view of it (kexhq/kex#174).
                if (auto cause = firstProcessError()) {
                    std::rethrow_exception(cause);
                }
                // Nothing crashed: a genuine deadlock, where some process in
                // the chain waits on a message no one will ever send.
                throw RuntimeError("deadlock: no process is runnable", SourceLocation{});
            }
            // Nothing runnable *right now*, but some process's `receive
            // timeout:` deadline hasn't arrived yet. This is a plain
            // blocking sleep on the one OS thread we already have — not
            // "managing threads" in the sense this design deliberately
            // avoids (no new thread, no lock) — acceptable for native
            // script/REPL execution; a wasm/browser embed drives via
            // step() instead and would never reach this branch that way.
            auto wake = !m_timeouts.empty() ? m_timeouts.begin()->first : m_timers.begin()->first;
            if (!m_timers.empty() && m_timers.begin()->first < wake) {
                wake = m_timers.begin()->first;
            }
            std::this_thread::sleep_until(wake);
            continue;
        }

        ProcessId next = m_ready.front();
        m_ready.pop_front();
        resumeProcess(next);
    }
    auto it = m_processes.find(target);
    return it != m_processes.end() ? it->second->exitValue : Value::none();
}

auto Scheduler::runToCompletion(std::function<ValuePtr()> body, std::shared_ptr<Environment> env)
    -> ValuePtr {
    ProcessId id = m_nextId++;
    auto proc = std::make_unique<Process>();
    proc->id = id;
    proc->env = env;
    proc->savedEnv = env;
    Process* procPtr = proc.get();

    proc->fiber = std::make_unique<Fiber>([procPtr, body = std::move(body)]() mutable {
        try {
            procPtr->exitValue = body();
        } catch (const ReturnException& ret) {
            procPtr->exitValue = ret.value();
        } catch (...) {
            rethrowIfForcedUnwind();
            // Unlike spawn()'s child processes (see below), the root
            // process's error must reach Evaluator::execute()'s caller —
            // otherwise every runtime error in top-level code (not just
            // process-related code) would be silently swallowed instead of
            // reported. Can't just rethrow here — an exception can't safely
            // cross the fiber stack-switch boundary — so stash it and let
            // runToCompletion rethrow it below, back on the caller's own
            // (non-fiber) stack.
            procPtr->error = std::current_exception();
        }
        procPtr->finished = true;
    });

    m_processes.emplace(id, std::move(proc));
    m_ready.push_back(id);

    auto result = driveUntilFinished(id);
    if (auto it = m_processes.find(id); it != m_processes.end() && it->second->error) {
        std::rethrow_exception(it->second->error);
    }
    return result;
}

auto Scheduler::spawn(
    const std::vector<ast::ExprPtr>& body, std::shared_ptr<Environment> closureEnv) -> ProcessId {
    ProcessId id = m_nextId++;
    auto proc = std::make_unique<Process>();
    proc->id = id;
    // A genuine child scope, not a copy — bindings made inside the new
    // process must never leak into the parent or siblings (same
    // closure-capture convention LambdaValue already uses).
    proc->env = std::make_shared<Environment>(closureEnv);
    // Nothing is shared between processes: the child reads the `var`s around
    // it through copies made now, so the parent's later assignments do not
    // reach it, and its own assignments do not reach the parent. The values
    // themselves are immutable; copying the binding is the whole copy.
    if (closureEnv) {
        for (auto& [name, value] : closureEnv->visibleMutableBindings()) {
            proc->env->define(name, std::move(value), true);
        }
    }
    proc->savedEnv = proc->env;
    proc->savedCapabilities = m_evaluator.m_capabilityBindings;
    Process* procPtr = proc.get();
    Evaluator* evalPtr = &m_evaluator;
    const std::vector<ast::ExprPtr>* bodyPtr = &body;

    proc->fiber = std::make_unique<Fiber>([evalPtr, procPtr, bodyPtr]() {
        try {
            procPtr->exitValue = evalPtr->evalBody(*bodyPtr);
        } catch (const ReturnException& ret) {
            procPtr->exitValue = ret.value();
        } catch (...) {
            rethrowIfForcedUnwind();
            // A child's crash does not abort the parent — that is the
            // process model — but the error is KEPT, because a parent then
            // blocking forever on a reply that can never come is reported as
            // "deadlock", and the crash is the reason. Without this the cause
            // was discarded and only the consequence was ever seen, with no
            // message and no location (kexhq/kex#174).
            procPtr->error = std::current_exception();
            procPtr->exitValue = Value::none();
        }
        procPtr->finished = true;
    });

    m_processes.emplace(id, std::move(proc));
    m_ready.push_back(id);
    return id;
}

auto Scheduler::spawnBlock(ValuePtr blockFn) -> ProcessId {
    ProcessId id = m_nextId++;
    auto proc = std::make_unique<Process>();
    proc->id = id;
    proc->env = std::make_shared<Environment>(m_evaluator.m_env);
    proc->savedEnv = proc->env;
    proc->savedCapabilities = m_evaluator.m_capabilityBindings;
    Process* procPtr = proc.get();

    proc->fiber = std::make_unique<Fiber>([procPtr, blockFn]() {
        try {
            auto* fn = std::get_if<FunctionValue>(&blockFn->data);
            procPtr->exitValue = (fn && fn->native) ? fn->native({}) : Value::none();
        } catch (const ReturnException& ret) {
            procPtr->exitValue = ret.value();
        } catch (...) {
            rethrowIfForcedUnwind();
            // Kept for a deadlock report, as spawn() keeps it.
            procPtr->error = std::current_exception();
            procPtr->exitValue = Value::none();
        }
        procPtr->finished = true;
    });

    m_processes.emplace(id, std::move(proc));
    m_ready.push_back(id);
    return id;
}

auto Scheduler::startTask(ValuePtr blockFn) -> ProcessId {
    ProcessId id = m_nextId++;
    auto proc = std::make_unique<Process>();
    proc->id = id;
    proc->env = std::make_shared<Environment>(m_evaluator.m_env);
    proc->savedEnv = proc->env;
    proc->savedCapabilities = m_evaluator.m_capabilityBindings;
    Process* procPtr = proc.get();
    Scheduler* self = this;
    ProcessId spawner = m_current;

    proc->fiber = std::make_unique<Fiber>([self, procPtr, blockFn, spawner]() {
        ValuePtr resultMsg;
        try {
            auto* fn = std::get_if<FunctionValue>(&blockFn->data);
            ValuePtr result = (fn && fn->native) ? fn->native({}) : Value::none();
            resultMsg = Value::tuple({Value::atom("task_done"), result});
        } catch (const ReturnException& ret) {
            resultMsg = Value::tuple({Value::atom("task_done"), ret.value()});
        } catch (...) {
            rethrowIfForcedUnwind();
            // No OS-level monitor/DOWN signal to lean on here — catching
            // the escaping exception IS the mechanism. The message itself is
            // intentionally generic (no exception-type introspection) —
            // callers match on the (:task_failed, _) shape via Task::await.
            resultMsg = Value::tuple({Value::atom("task_failed"), Value::string("task failed")});
        }
        procPtr->exitValue = resultMsg;
        procPtr->finished = true;
        self->send(
            spawner,
            Value::tuple({Value::atom("task_result"), Value::integer(procPtr->id), resultMsg}));
    });

    m_processes.emplace(id, std::move(proc));
    m_ready.push_back(id);
    return id;
}

auto Scheduler::runServingHook(
    ProcessId id, ValuePtr state, const std::string& hook, std::vector<ValuePtr> extra)
    -> ValuePtr {
    const auto* record = std::get_if<RecordValue>(&state->data);
    if (!record) {
        return state;
    }
    const auto hooks = m_evaluator.m_servingHooks.find(record->typeName);
    if (hooks == m_evaluator.m_servingHooks.end()) {
        return state;
    }
    const auto found = hooks->second.find(hook);
    if (found == hooks->second.end()) {
        return state;
    }
    std::vector<ValuePtr> args{state};
    if (!found->second->clauses.empty() && found->second->clauses.front().params.size() == 1) {
        args.insert(args.end(), extra.begin(), extra.end());
    }
    const auto savedSelf = m_evaluator.m_servingSelf;
    m_evaluator.m_servingSelf = id;
    m_evaluator.m_slotCall = true;
    ValuePtr exit;
    try {
        exit = m_evaluator.callFunction(
            m_evaluator.resolveFunctionName(state, hook, &args), std::move(args), {},
            SourceLocation{});
    } catch (...) {
        m_evaluator.m_slotCall = false;
        m_evaluator.m_servingSelf = savedSelf;
        throw;
    }
    m_evaluator.m_slotCall = false;
    m_evaluator.m_servingSelf = savedSelf;
    if (const auto* triple = std::get_if<TupleValue>(&exit->data);
        triple && triple->elements.size() == 3) {
        return triple->elements[2];
    }
    return state;
}

auto Scheduler::startServer(ValuePtr initialState) -> ProcessId {
    ProcessId id = m_nextId++;
    auto proc = std::make_unique<Process>();
    proc->id = id;
    proc->env = std::make_shared<Environment>(m_evaluator.m_env);
    proc->savedEnv = proc->env;
    proc->savedCapabilities = m_evaluator.m_capabilityBindings;
    Process* procPtr = proc.get();
    Scheduler* self = this;
    // `starting` runs before any message, and `Process.spawn` returns once it
    // has: an error raised in it fails the spawn.
    initialState = runServingHook(id, std::move(initialState), "starting", {});

    proc->fiber = std::make_unique<Fiber>([self, procPtr,
                                           state = std::move(initialState)]() mutable {
        try {
            while (true) {
                if (procPtr->mailbox.empty()) {
                    procPtr->blockedOnReceive = true;
                    Fiber::yieldToScheduler();
                    continue;
                }
                auto envelope = procPtr->mailbox.front();
                procPtr->mailbox.pop_front();
                auto* request = std::get_if<TupleValue>(&envelope->data);
                if (!request || request->elements.empty()) {
                    continue;
                }
                auto* tag = std::get_if<AtomValue>(&request->elements[0]->data);
                const bool isCast =
                    tag && tag->name == "server_cast" && request->elements.size() == 3;
                const bool isCall =
                    tag && tag->name == "server_call" && request->elements.size() == 5;
                if (!isCast && !isCall) {
                    continue;
                }
                auto* function = std::get_if<StringValue>(&request->elements[isCast ? 1 : 2]->data);
                auto* arguments = std::get_if<ListValue>(&request->elements[isCast ? 2 : 3]->data);
                auto* ref = isCall ? std::get_if<IntValue>(&request->elements[1]->data) : nullptr;
                auto* caller =
                    isCall ? std::get_if<ProcessValue>(&request->elements[4]->data) : nullptr;
                if (!function || !arguments || (isCall && (!ref || !caller))) {
                    continue;
                }
                const auto answer = [&](ValuePtr result) {
                    self->send(
                        caller->pid, Value::tuple(
                                         {Value::atom("server_reply"), Value::integer(ref->value),
                                          std::move(result)}));
                };
                // The sender of a waited-on message, as `sender` in the slot.
                self->m_evaluator.m_servingFrom =
                    isCall ? Value::record(
                                 "Sender",
                                 {
                                     {"pid", Value::process(caller->pid, self)},
                                     {"ref", Value::integer(ref->value)},
                                 })
                           : nullptr;
                std::vector<ValuePtr> callArgs{state};
                callArgs.insert(
                    callArgs.end(), arguments->elements.begin(), arguments->elements.end());
                ValuePtr exit;
                try {
                    self->m_evaluator.m_slotCall = true;
                    exit = self->m_evaluator.callFunction(
                        self->m_evaluator.resolveFunctionName(state, function->value, &callArgs),
                        std::move(callArgs), {}, SourceLocation{});
                    self->m_evaluator.m_slotCall = false;
                } catch (...) {
                    rethrowIfForcedUnwind();
                    self->m_evaluator.m_slotCall = false;
                    // A slot that crashes ends the server, and its waiting
                    // sender is told so rather than left to time out.
                    if (isCall) {
                        answer(
                            Value::error(
                                Value::variant("ServerCrashed", "MessageError.MessageError")));
                    }
                    // `stopping` sees the state the crashing message arrived
                    // with, and why: the error, as a Crash.
                    std::string message = "the server crashed";
                    try {
                        throw;
                    } catch (const std::exception& error) {
                        message = error.what();
                    } catch (...) {}
                    try {
                        self->runServingHook(
                            procPtr->id, state, "stopping",
                            {Value::variant(
                                "Crashed", "StopCause",
                                {Value::record("Crash", {{"message", Value::string(message)}})})});
                    } catch (...) {
                        rethrowIfForcedUnwind();
                    }
                    throw;
                }
                // A slot leaves with (Tag, Value, New); one left by a failing
                // `.try` answers its Error and keeps the state it started
                // with, as on the BEAM (kex_intrinsic_process:slot_result).
                std::string kind = isCall ? "kex_slot" : "kex_async";
                ValuePtr value = exit;
                if (auto* triple = std::get_if<TupleValue>(&exit->data);
                    triple && triple->elements.size() == 3) {
                    if (auto* name = std::get_if<AtomValue>(&triple->elements[0]->data);
                        name && name->name.starts_with("kex_")) {
                        kind = name->name;
                        value = triple->elements[1];
                        state = triple->elements[2];
                    }
                }
                const auto constructor = [](const ValuePtr& v) -> const VariantValue* {
                    return std::get_if<VariantValue>(&v->data);
                };
                bool stop = false;
                if (kind == "kex_slot") {
                    answer(Value::ok(value));
                } else if (kind == "kex_reply") {
                    const auto* reply = constructor(value);
                    if (reply && reply->tag == kex::names::kAnswerConstructor &&
                        !reply->args.empty()) {
                        answer(Value::ok(reply->args.front()));
                    } else if (
                        reply && reply->tag == kex::names::kConcludeConstructor &&
                        !reply->args.empty()) {
                        answer(Value::ok(reply->args.front()));
                        stop = true;
                    }
                    // `Deferred`: answered later through `sender.reply`.
                } else if (kind == "kex_async_stop") {
                    const auto* step = constructor(value);
                    stop = step && step->tag == kex::names::kDoneConstructor;
                }
                if (stop) {
                    // The server ended itself: `stopping` sees its final state.
                    state = self->runServingHook(
                        procPtr->id, state, "stopping", {Value::variant("Concluded", "StopCause")});
                    procPtr->exitValue = Value::atom("normal");
                    procPtr->finished = true;
                    return;
                }
            }
        } catch (...) {
            rethrowIfForcedUnwind();
            procPtr->error = std::current_exception();
            procPtr->exitValue = Value::none();
        }
        procPtr->finished = true;
    });
    m_processes.emplace(id, std::move(proc));
    m_ready.push_back(id);
    return id;
}

auto Scheduler::castServer(ProcessId server, std::string function, std::vector<ValuePtr> args)
    -> bool {
    return send(
        server, Value::tuple(
                    {Value::atom("server_cast"), Value::string(std::move(function)),
                     Value::list(std::move(args))}));
}

auto Scheduler::callServer(
    ProcessId server,
    std::string function,
    std::vector<ValuePtr> args,
    std::optional<int64_t> timeoutMs) -> std::optional<ValuePtr> {
    const auto caller = m_current;
    const auto ref = m_nextServerCall++;
    if (!send(
            server, Value::tuple(
                        {Value::atom("server_call"), Value::integer(ref),
                         Value::string(std::move(function)), Value::list(std::move(args)),
                         Value::process(caller, this)}))) {
        return Value::error(Value::variant("NoProcess", "MessageError.MessageError"));
    }
    auto it = m_processes.find(caller);
    if (it == m_processes.end()) {
        return std::nullopt;
    }
    auto& proc = *it->second;
    const auto generation = ++proc.waitGeneration;
    bool registered = false;
    const auto deadline =
        timeoutMs
            ? std::
                  optional{std::chrono::steady_clock::now() + std::chrono::milliseconds(*timeoutMs)}
            : std::nullopt;
    while (true) {
        for (size_t i = 0; i < proc.mailbox.size(); ++i) {
            auto* response = std::get_if<TupleValue>(&proc.mailbox[i]->data);
            if (!response || response->elements.size() != 3) {
                continue;
            }
            auto* tag = std::get_if<AtomValue>(&response->elements[0]->data);
            auto* gotRef = std::get_if<IntValue>(&response->elements[1]->data);
            if (!tag || tag->name != "server_reply" || !gotRef ||
                gotRef->value != static_cast<int64_t>(ref)) {
                continue;
            }
            auto result = response->elements[2];
            proc.mailbox.erase(proc.mailbox.begin() + static_cast<long>(i));
            return result;
        }
        if (deadline && !registered) {
            m_timeouts.emplace(*deadline, TimeoutEntry{caller, generation});
            registered = true;
        }
        proc.blockedOnReceive = true;
        proc.wokeByTimeout = false;
        Fiber::yieldToScheduler();
        if (proc.wokeByTimeout) {
            proc.wokeByTimeout = false;
            return std::nullopt;
        }
    }
}

auto Scheduler::awaitTaskMessage(ProcessId taskId, std::optional<int64_t> timeoutMs)
    -> std::optional<ValuePtr> {
    auto it = m_processes.find(m_current);
    if (it == m_processes.end()) {
        return std::nullopt;
    }
    auto& proc = *it->second;

    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (timeoutMs) {
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(*timeoutMs);
    }
    uint64_t myGeneration = ++proc.waitGeneration;
    bool timeoutRegistered = false;

    // Deliberately its own small loop rather than sharing blockingReceive's
    // (that one is built around Kex AST pattern/guard matching via the
    // evaluator; this one only ever needs a fixed C++-level shape check —
    // forcing them through one abstraction would either weaken this one or
    // complicate that one for no real benefit). Same yield/timeout/
    // generation-token mechanics either way.
    while (true) {
        for (size_t i = 0; i < proc.mailbox.size(); i++) {
            auto* tup = std::get_if<TupleValue>(&proc.mailbox[i]->data);
            if (!tup || tup->elements.size() != 3) {
                continue;
            }
            auto* tag = std::get_if<AtomValue>(&tup->elements[0]->data);
            auto* senderId = std::get_if<IntValue>(&tup->elements[1]->data);
            if (!tag || tag->name != "task_result" || !senderId ||
                senderId->value != static_cast<int64_t>(taskId)) {
                continue;
            }
            auto* payloadTup = std::get_if<TupleValue>(&tup->elements[2]->data);
            if (!payloadTup || payloadTup->elements.size() != 2) {
                continue;
            }
            auto* resultTag = std::get_if<AtomValue>(&payloadTup->elements[0]->data);
            if (!resultTag ||
                (resultTag->name != "task_done" && resultTag->name != "task_failed")) {
                continue;
            }

            auto result = tup->elements[2];
            proc.mailbox.erase(proc.mailbox.begin() + static_cast<long>(i));
            return result;
        }

        if (deadline && !timeoutRegistered) {
            m_timeouts.emplace(*deadline, TimeoutEntry{m_current, myGeneration});
            timeoutRegistered = true;
        }
        proc.blockedOnReceive = true;
        proc.wokeByTimeout = false;
        Fiber::yieldToScheduler();
        if (proc.wokeByTimeout) {
            proc.wokeByTimeout = false;
            return std::nullopt;
        }
    }
}

auto Scheduler::sleepFor(int64_t ms) -> void {
    auto it = m_processes.find(m_current);
    if (it == m_processes.end()) {
        return;
    }
    auto& proc = *it->second;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    uint64_t myGeneration = ++proc.waitGeneration;
    m_timeouts.emplace(deadline, TimeoutEntry{m_current, myGeneration});
    proc.blockedOnReceive = true;
    proc.wokeByTimeout = false;
    Fiber::yieldToScheduler();
    proc.wokeByTimeout =
        false; // wake for any reason — this is a plain sleep, not a wait-for-something
}

auto Scheduler::startSupervisor(std::vector<ValuePtr> childBlocks) -> ProcessId {
    ProcessId id = m_nextId++;
    auto proc = std::make_unique<Process>();
    proc->id = id;
    proc->env = std::make_shared<Environment>(m_evaluator.m_env);
    proc->savedEnv = proc->env;
    proc->savedCapabilities = m_evaluator.m_capabilityBindings;
    Process* procPtr = proc.get();
    Scheduler* self = this;

    auto callBlock = [](const ValuePtr& fn) -> ValuePtr {
        auto* f = std::get_if<FunctionValue>(&fn->data);
        return (f && f->native) ? f->native({}) : Value::none();
    };
    auto pidOf = [](const ValuePtr& v) -> ProcessId {
        auto* p = std::get_if<ProcessValue>(&v->data);
        return p ? p->pid : 0;
    };
    // The children start before Supervisor.start returns, as OTP's start_link
    // has them: a server it registered is there for the next line to find.
    std::vector<ProcessId> childPids;
    childPids.reserve(childBlocks.size());
    for (const auto& block : childBlocks) {
        childPids.push_back(pidOf(callBlock(block)));
    }

    proc->fiber = std::make_unique<Fiber>(
        [self, procPtr, childBlocks, childPids, callBlock, pidOf]() mutable {
            try {
                // Runs forever, same as a real BEAM supervisor — nothing ever
                // explicitly stops it; it's cooperatively abandoned (see
                // link's doc comment on why that's safe here) when the program
                // or REPL session ends.
                while (true) {
                    self->sleepFor(50);
                    for (size_t i = 0; i < childBlocks.size(); i++) {
                        if (childPids[i] != 0 && !self->isAlive(childPids[i])) {
                            childPids[i] = pidOf(callBlock(childBlocks[i]));
                        }
                    }
                }
            } catch (...) {
                rethrowIfForcedUnwind();
            }
            procPtr->finished = true;
        });

    m_processes.emplace(id, std::move(proc));
    m_ready.push_back(id);
    return id;
}

auto Scheduler::send(ProcessId target, ValuePtr payload) -> bool {
    auto it = m_processes.find(target);
    if (it == m_processes.end() || it->second->finished) {
        return false;
    }
    auto& proc = *it->second;

    proc.mailbox.push_back(std::move(payload));

    if (proc.blockedOnReceive) {
        proc.blockedOnReceive = false;
        m_ready.push_back(target);
    }
    return true;
}

auto Scheduler::blockingReceive(const ast::ReceiveExpr& expr) -> ValuePtr {
    auto it = m_processes.find(m_current);
    // Only reachable from inside a running process's fiber, so this should
    // always exist — defensive fallback just in case.
    if (it == m_processes.end()) {
        return Value::none();
    }
    auto& proc = *it->second;

    // Evaluated once, up front — matches BEAM's `after` semantics, where
    // the timeout is measured from entering receive, not restarted each
    // time a non-matching message arrives. A local, not Process state: it
    // only needs to survive across this call's own yields, which plain
    // local variables already do (the whole C++ stack, including locals,
    // is preserved across a fiber yield/resume — that's the entire point
    // of using real fibers instead of a rewritten/CPS'd evaluator).
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (expr.timeout) {
        auto timeoutVal = m_evaluator.eval(**expr.timeout);
        // Integer milliseconds or a Duration.
        if (const auto ms = timeoutMilliseconds(timeoutVal)) {
            deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(*ms);
        }
        // Anything else (e.g. an `:infinity` atom) — no deadline, blocks
        // forever, same as `after` being absent entirely.
    }
    uint64_t myGeneration = ++proc.waitGeneration;
    bool timeoutRegistered = false;

    while (true) {
        for (size_t i = 0; i < proc.mailbox.size(); i++) {
            ValuePtr payload = proc.mailbox[i];
            ValuePtr sender = Value::none();
            if (expr.senderBinding) {
                auto* tup = std::get_if<TupleValue>(&proc.mailbox[i]->data);
                if (!tup || tup->elements.size() != 2 ||
                    !std::holds_alternative<ProcessValue>(tup->elements[0]->data)) {
                    continue;
                }
                sender = tup->elements[0];
                payload = tup->elements[1];
            }

            for (const auto& clause : expr.clauses) {
                m_evaluator.pushEnv();
                try {
                    if (expr.senderBinding) {
                        m_evaluator.m_env->define(*expr.senderBinding, sender);
                    }
                    bool matched = false;
                    for (const auto& pat : clause.patterns) {
                        if (m_evaluator.matchPattern(*pat, payload)) {
                            matched = true;
                            break;
                        }
                    }
                    if (matched && clause.guard && *clause.guard) {
                        auto guardVal = m_evaluator.eval(**clause.guard);
                        if (!guardVal->isTrue()) {
                            matched = false;
                        }
                    }
                    if (matched) {
                        proc.mailbox.erase(proc.mailbox.begin() + static_cast<long>(i));
                        auto result = clause.body ? m_evaluator.eval(*clause.body) : Value::none();
                        m_evaluator.popEnv();
                        return result;
                    }
                } catch (...) {
                    m_evaluator.popEnv();
                    throw;
                }
                m_evaluator.popEnv();
            }
        }

        // Nothing in the mailbox matched any clause — block until send()
        // wakes this process (or, if a deadline is set, until it passes),
        // then re-scan from scratch (a new message may not be the only
        // unmatched one).
        if (deadline && !timeoutRegistered) {
            m_timeouts.emplace(*deadline, TimeoutEntry{m_current, myGeneration});
            timeoutRegistered = true;
        }
        proc.blockedOnReceive = true;
        proc.wokeByTimeout = false;
        Fiber::yieldToScheduler();

        if (proc.wokeByTimeout) {
            proc.wokeByTimeout = false;
            return expr.afterBody ? m_evaluator.evalScoped(**expr.afterBody) : Value::none();
        }
    }
}

auto Scheduler::isAlive(ProcessId id) const -> bool {
    auto it = m_processes.find(id);
    return it != m_processes.end() && !it->second->finished;
}

auto Scheduler::registerName(const std::string& name, ProcessId id) -> void {
    m_names[name] = id;
}

auto Scheduler::whereIs(const std::string& name) const -> std::optional<ProcessId> {
    auto it = m_names.find(name);
    if (it == m_names.end() || !isAlive(it->second)) {
        return std::nullopt;
    }
    return it->second;
}

auto Scheduler::serverPid(const ServerValue& server) const -> ProcessId {
    if (server.name.empty()) {
        return server.pid;
    }
    return whereIs(server.name).value_or(kNoProcess);
}

auto Scheduler::terminate(ProcessId id) -> bool {
    auto it = m_processes.find(id);
    if (it == m_processes.end() || it->second->finished || id == m_current) {
        return false;
    }
    it->second->finished = true;
    it->second->blockedOnReceive = false;
    std::erase(m_ready, id);
    return true;
}

auto Scheduler::link(ProcessId other) -> void {
    auto a = m_processes.find(m_current);
    auto b = m_processes.find(other);
    if (a == m_processes.end() || b == m_processes.end()) {
        return;
    }
    a->second->links.push_back(other);
    b->second->links.push_back(m_current);
}

auto Scheduler::unlink(ProcessId other) -> void {
    auto removeLink = [](std::vector<ProcessId>& links, ProcessId id) {
        links.erase(std::remove(links.begin(), links.end(), id), links.end());
    };
    auto a = m_processes.find(m_current);
    auto b = m_processes.find(other);
    if (a != m_processes.end()) {
        removeLink(a->second->links, other);
    }
    if (b != m_processes.end()) {
        removeLink(b->second->links, m_current);
    }
}

auto Scheduler::tickReduction() -> void {
    auto it = m_processes.find(m_current);
    if (it == m_processes.end()) {
        return;
    }
    auto& proc = *it->second;

    if (++proc.reductions < kReductionBudget) {
        return;
    }
    proc.reductions = 0;

    // Still runnable — just giving up this turn, unlike blockingReceive's
    // yield, so re-enqueue before yielding (nothing else will wake this
    // process the way send() wakes a receive-blocked one).
    m_ready.push_back(m_current);
    Fiber::yieldToScheduler();
}

} // namespace kex::interpreter

namespace kex::interpreter {

auto Scheduler::castMessage(ProcessId server, const ValuePtr& message) -> bool {
    const auto* record = message ? std::get_if<RecordValue>(&message->data) : nullptr;
    if (!record) {
        return false;
    }
    const auto function = record->fields.find("function");
    const auto args = record->fields.find("args");
    if (function == record->fields.end() || args == record->fields.end()) {
        return false;
    }
    const auto* name = std::get_if<StringValue>(&function->second->data);
    const auto* list = std::get_if<ListValue>(&args->second->data);
    if (!name || !list) {
        return false;
    }
    return castServer(
        server, name->value, std::vector<ValuePtr>(list->elements.begin(), list->elements.end()));
}

auto Scheduler::sendAfter(ProcessId server, int64_t ms, ValuePtr message) -> uint64_t {
    const auto id = m_nextTimer++;
    m_timers.emplace(
        std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(ms, 0)),
        TimerEntry{id, server, std::move(message)});
    return id;
}

auto Scheduler::cancelTimer(uint64_t id) -> void {
    std::erase_if(m_timers, [&](const auto& entry) { return entry.second.id == id; });
}

auto Scheduler::watch(ProcessId watcher, ProcessId target, ValuePtr message) -> uint64_t {
    const auto id = m_nextTimer++;
    m_watches.emplace(id, WatchEntry{watcher, target, std::move(message)});
    return id;
}

auto Scheduler::unwatch(uint64_t id) -> void {
    m_watches.erase(id);
}

auto Scheduler::fireTimersAndWatches() -> void {
    const auto now = std::chrono::steady_clock::now();
    while (!m_timers.empty() && m_timers.begin()->first <= now) {
        auto entry = std::move(m_timers.begin()->second);
        m_timers.erase(m_timers.begin());
        castMessage(entry.server, entry.message);
    }
    for (auto it = m_watches.begin(); it != m_watches.end();) {
        const auto target = m_processes.find(it->second.target);
        if (target != m_processes.end() && !target->second->finished) {
            ++it;
            continue;
        }
        auto entry = std::move(it->second);
        it = m_watches.erase(it);
        castMessage(entry.watcher, entry.message);
    }
}

} // namespace kex::interpreter
