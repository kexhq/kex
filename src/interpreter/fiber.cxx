#include "fiber.hxx"
#include "../common/stack_guard.hxx"

#include <algorithm>

#ifdef __EMSCRIPTEN__
#include <emscripten/fiber.h>
#include <vector>
#else
// Not ucontext.h: on Apple Silicon macOS, ucontext's swapcontext does not
// reliably save/restore FP/NEON register state across a context switch —
// confirmed empirically (heap corruption from garbage freed as a pointer
// whose bytes were exactly the bit pattern of 1.0f) before switching to
// this. Boost.Context's fcontext backend is the well-tested primitive
// purpose-built for this (the comment above covers why plain ucontext
// was rejected).
#include <boost/context/fiber.hpp>
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#endif
#endif

namespace kex::interpreter {

namespace {
// Not actually per-OS-thread state (there's exactly one OS thread in this
// design) — named thread_local defensively, in case this ever runs on a
// worker-thread-per-tab wasm setup later.
thread_local Fiber* g_currentFiber = nullptr;
} // namespace

// Stack kept back for whatever runs between two checks: a native function, a
// deep `inspect`, the error's own unwinding.
constexpr std::size_t kStackMargin = 512 * 1024;

// The body runs near the top of its stack, which grows down on every target
// Kex runs on (native and wasm alike).
auto Fiber::markStackTop() -> void {
    const auto here = kex::stack::here();
    const auto margin = std::min(kStackMargin, m_stackSize / 4);
    m_stackLimit = here > m_stackSize ? here - m_stackSize + margin : 0;
}

// One guard for every stack: a fiber's floor is set while it runs (below).
auto Fiber::stackExhausted() -> bool {
    return kex::stack::nearEnd();
}

#ifndef __EMSCRIPTEN__

namespace ctx = boost::context;

struct Fiber::Impl {
    // The continuation used to enter/re-enter this fiber. Holds the
    // not-yet-started entry before the first resume(); after that, holds
    // whatever continuation the fiber's own yieldToScheduler() call left
    // behind for "the next time the scheduler wants to resume me".
    ctx::fiber intoFiber;
    // Address of this fiber's own `callerSlot` local (see the constructor
    // below) — nullptr until the fiber has started running at least once.
    // g_yieldSlot() is a single thread_local shared by every fiber, so by
    // the time the scheduler gets back around to resuming a fiber that
    // *isn't* the one that ran most recently, some other fiber's own
    // resume/yield cycle will have overwritten it — resume() must restore
    // it to point at THIS fiber's slot every time, not just rely on the
    // one-time assignment the entry lambda makes on its first line below.
    // (Found the hard way: without this, a fiber resumed a second time —
    // e.g. a supervisor's poll loop calling sleepFor() repeatedly — reads
    // yieldToScheduler()'s slot as whichever *other* fiber ran last,
    // dereferencing into a currently-suspended, unrelated fiber's own
    // stack. Boost.Context caught it as an assertion failure rather than
    // silently corrupting memory, which is how this got found instead of
    // shipped.)
    ctx::fiber* selfSlot = nullptr;
    // For AddressSanitizer, told of every switch (see Asan below): this
    // fiber's own stack, the stack it was last entered from, and the fake
    // stack it keeps while switched away.
    void* stackBottom = nullptr;
    std::size_t stackSize = 0;
    const void* callerBottom = nullptr;
    std::size_t callerSize = 0;
    void* fakeStack = nullptr;
};

namespace {
// AddressSanitizer keeps one notion of "the current stack" per thread. A fiber
// switch it is not told of leaves it reading stale poison on the new stack
// as a stack-buffer-underflow. Each switch is announced: start before it,
// finish once on the other side. Nothing outside an ASan build.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define KEX_FIBER_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define KEX_FIBER_ASAN 1
#endif
struct Asan {
    static auto startSwitch(void** fakeStack, const void* bottom, std::size_t size) -> void {
#ifdef KEX_FIBER_ASAN
        __sanitizer_start_switch_fiber(fakeStack, bottom, size);
#else
        (void)fakeStack, (void)bottom, (void)size;
#endif
    }
    static auto finishSwitch(void* fakeStack, const void** oldBottom, std::size_t* oldSize)
        -> void {
#ifdef KEX_FIBER_ASAN
        __sanitizer_finish_switch_fiber(fakeStack, oldBottom, oldSize);
#else
        (void)fakeStack, (void)oldBottom, (void)oldSize;
#endif
    }
    static auto unpoison(void* bottom, std::size_t size) -> void {
#ifdef KEX_FIBER_ASAN
        __asan_unpoison_memory_region(bottom, size);
#else
        (void)bottom, (void)size;
#endif
    }
};

// Boost.Context's fixed-size stack, its bounds written down for Asan.
struct RecordingStack {
    ctx::fixedsize_stack inner;
    void** bottom;
    std::size_t* size;
    // Clean in both directions: a stack a finished fiber left keeps its frames'
    // redzones poisoned, and the next fiber given the same memory read them as
    // a stack-buffer-underflow.
    auto allocate() -> ctx::stack_context {
        auto context = inner.allocate();
        *bottom = static_cast<char*>(context.sp) - context.size;
        *size = context.size;
        Asan::unpoison(*bottom, *size);
        return context;
    }
    auto deallocate(ctx::stack_context& context) noexcept -> void {
        Asan::unpoison(static_cast<char*>(context.sp) - context.size, context.size);
        inner.deallocate(context);
    }
};
} // namespace

namespace {
// A pointer to the currently-running fiber's own `callerSlot` local (see
// the constructor below) — set for the duration that fiber's code is
// executing, read by yieldToScheduler() to know which continuation to
// resume next.
auto g_yieldSlot() -> ctx::fiber*& {
    thread_local ctx::fiber* slot = nullptr;
    return slot;
}
} // namespace

Fiber::Fiber(EntryFn entry, std::size_t stackSize)
    : m_entry(std::move(entry)), m_impl(std::make_unique<Impl>()) {
#ifdef KEX_FIBER_ASAN
    // ASan's frames are several times larger: the same program needs a
    // larger stack to reach the same depth.
    stackSize *= 4;
#endif
    m_stackSize = stackSize;
    Impl* implPtr = m_impl.get();
    m_impl->intoFiber = ctx::fiber(
        std::allocator_arg,
        RecordingStack{ctx::fixedsize_stack(stackSize), &implPtr->stackBottom, &implPtr->stackSize},
        [this, implPtr](ctx::fiber&& caller) -> ctx::fiber {
            // Landed on this fiber's stack for the first time.
            Asan::finishSwitch(nullptr, &implPtr->callerBottom, &implPtr->callerSize);
            // Leaving for good, however it leaves (a return, or the forced unwind
            // of a fiber destroyed unfinished): announced on the way out, and
            // its fake stack goes with it.
            struct Leaving {
                Impl* impl;
                ~Leaving() {
                    Asan::startSwitch(nullptr, impl->callerBottom, impl->callerSize);
                }
            } leaving{implPtr};
            // `caller` is the continuation representing "the scheduler,
            // ready to be resumed" — it needs to live for this fiber's
            // entire lifetime (every yieldToScheduler() call, however deep
            // in the call stack, needs to reach it and update it with the
            // fresh continuation each resume/yield cycle produces), so it's
            // a local of this outer frame, addressed via a thread_local
            // slot rather than passed explicitly through every call.
            ctx::fiber callerSlot = std::move(caller);
            implPtr->selfSlot = &callerSlot;
            g_yieldSlot() = &callerSlot;
            trampolineBody();
            implPtr->selfSlot = nullptr;
            return callerSlot;
        });
}

Fiber::~Fiber() {
    // An unfinished fiber is unwound as its continuation is destroyed: Boost
    // resumes it once more to do it, a switch ASan must be told of.
    if (m_started && !m_finished && m_impl && m_impl->intoFiber) {
        void* callerFake = nullptr;
        Asan::startSwitch(&callerFake, m_impl->stackBottom, m_impl->stackSize);
        m_impl->intoFiber = ctx::fiber{};
        Asan::finishSwitch(callerFake, nullptr, nullptr);
    }
}

auto Fiber::resume() -> void {
    if (m_finished) {
        return;
    }

    Fiber* prevFiber = g_currentFiber;
    // Restored with the current fiber below: a fiber can be resumed from
    // inside another — an evaluator made while one is running, as a
    // compile-time sandbox expanding a module that is being loaded — and the
    // outer fiber, carrying on afterwards, has to yield to its own caller,
    // not to the slot of the inner one, which is gone by then.
    ctx::fiber* prevSlot = g_yieldSlot();
    g_currentFiber = this;
    m_started = true;

    // Restore the shared yield-target slot to THIS fiber's own caller
    // continuation before jumping in — see Impl::selfSlot's comment for
    // why this can't just be left to the entry lambda's one-time setup.
    // nullptr on the very first resume (the lambda hasn't run yet and sets
    // it itself as its first line), harmless to skip in that case.
    if (m_impl->selfSlot) {
        g_yieldSlot() = m_impl->selfSlot;
    }

    const auto callerFloor = kex::stack::floor();
    void* callerFake = nullptr;
    Asan::startSwitch(&callerFake, m_impl->stackBottom, m_impl->stackSize);
    m_impl->intoFiber = std::move(m_impl->intoFiber).resume();
    Asan::finishSwitch(callerFake, nullptr, nullptr);
    kex::stack::setFloor(callerFloor);

    g_currentFiber = prevFiber;
    g_yieldSlot() = prevSlot;
}

auto Fiber::yieldToScheduler() -> void {
    Fiber* self = g_currentFiber;
    if (!self) {
        return; // called outside any fiber — harmless no-op
    }
    ctx::fiber* slot = g_yieldSlot();
    if (!slot) {
        return;
    }
    auto& impl = *self->m_impl;
    Asan::startSwitch(&impl.fakeStack, impl.callerBottom, impl.callerSize);
    try {
        *slot = std::move(*slot).resume();
    } catch (...) {
        // Back on this stack to be unwound (the fiber destroyed unfinished).
        Asan::finishSwitch(impl.fakeStack, &impl.callerBottom, &impl.callerSize);
        throw;
    }
    // Resumed, perhaps from another caller: back on this fiber's own stack.
    Asan::finishSwitch(impl.fakeStack, &impl.callerBottom, &impl.callerSize);
    kex::stack::setFloor(self->m_stackLimit);
}

auto Fiber::trampolineBody() -> void {
    markStackTop();
    kex::stack::setFloor(m_stackLimit);
    m_entry();
    m_finished = true;
}

#else // __EMSCRIPTEN__

namespace {

// The "native" context — wherever execution is when it's not inside any
// Fiber (i.e. the scheduler's own flat driving loop). Every Fiber::resume()
// call in this design originates from that same place (never fiber-to-
// fiber — the scheduler never nests), so unlike the native/Boost.Context
// backend (which needs a per-fiber caller slot, since boost's fiber
// objects are consumed/replaced on every swap), a single shared context
// suffices here and is reused across every fiber's resume/yield cycle.
//
// Must be initialized via emscripten_fiber_init_from_current_context, NOT
// left zero-initialized — confirmed against Emscripten's own
// test/test_fibers.cpp after a zero-initialized "caller" context produced
// an opaque "unreachable" trap on the very first swap, reproduced even in
// a minimal standalone repro with no Kex code involved at all. Lazily
// initialized on first use (captures "resume here" at that call site,
// which is safe precisely because every resume() call shares that one
// flat call site).
emscripten_fiber_t g_nativeContext{};
std::vector<char> g_nativeAsyncifyStack(65536);
bool g_nativeContextInitialized = false;

auto ensureNativeContext() -> void {
    if (g_nativeContextInitialized) {
        return;
    }
    emscripten_fiber_init_from_current_context(
        &g_nativeContext, g_nativeAsyncifyStack.data(), g_nativeAsyncifyStack.size());
    g_nativeContextInitialized = true;
}
} // namespace

struct Fiber::Impl {
    emscripten_fiber_t ctx{};
    // A fiber may be resumed by a parent fiber when module loading starts a
    // nested evaluator. Keep the actual caller context for its next yield.
    emscripten_fiber_t* callerContext = nullptr;
    std::vector<char> stack;
    std::vector<char> asyncifyStack;
};

namespace {
auto fiberTrampoline(void* arg) -> void {
    static_cast<Fiber*>(arg)->trampolineBody();
}

// The wasm C ABI keeps the stack pointer 16-byte aligned, and compiled code
// relies on it: a slot in an aligned frame may be addressed as `sp | offset`
// rather than `sp + offset`, which is the same address only when `sp` is
// aligned.
constexpr std::size_t kStackAlignment = 16;
} // namespace

Fiber::Fiber(EntryFn entry, std::size_t stackSize)
    : m_entry(std::move(entry)), m_impl(std::make_unique<Impl>()) {
    m_stackSize = stackSize;
    // emscripten_fiber_init starts the stack pointer at exactly
    // `c_stack + c_stack_size`, and malloc only promises 8-byte alignment,
    // so the stack is placed at the first 16-byte boundary of a buffer with
    // room to spare, its size rounded down to keep the top aligned too. A
    // stack 8 bytes off broke whatever compiled code counted on alignment
    // whenever the allocator happened to return such an address: musl's
    // inet_pton wrote `ip[4]` over `ip[0]` (`0x…d58 | 8 == 0x…d58`), and
    // IPv6 text came back scrambled.
    m_impl->stack.resize(stackSize + kStackAlignment);
    const auto raw = reinterpret_cast<std::uintptr_t>(m_impl->stack.data());
    const auto aligned = (raw + kStackAlignment - 1) & ~std::uintptr_t{kStackAlignment - 1};
    auto* const stack = m_impl->stack.data() + (aligned - raw);
    const auto usable = stackSize & ~std::size_t{kStackAlignment - 1};
    // Emscripten's own asyncify scratch buffer, separate from the C stack —
    // see emscripten_fiber_init's signature.
    m_impl->asyncifyStack.resize(stackSize);
    emscripten_fiber_init(
        &m_impl->ctx, &fiberTrampoline, this, stack, usable, m_impl->asyncifyStack.data(),
        m_impl->asyncifyStack.size());
}

Fiber::~Fiber() = default;

auto Fiber::resume() -> void {
    if (m_finished) {
        return;
    }
    Fiber* prevFiber = g_currentFiber;
    emscripten_fiber_t nestedCaller{};
    std::vector<char> nestedAsyncifyStack;
    emscripten_fiber_t* caller = &g_nativeContext;
    if (prevFiber) {
        // Capture the parent fiber context. These locals remain alive while
        // the parent is suspended in this resume() call.
        nestedAsyncifyStack.resize(65536);
        emscripten_fiber_init_from_current_context(
            &nestedCaller, nestedAsyncifyStack.data(), nestedAsyncifyStack.size());
        caller = &nestedCaller;
    } else {
        ensureNativeContext();
    }
    m_impl->callerContext = caller;
    g_currentFiber = this;
    m_started = true;

    const auto callerFloor = kex::stack::floor();
    emscripten_fiber_swap(caller, &m_impl->ctx);
    kex::stack::setFloor(callerFloor);
    m_impl->callerContext = nullptr;
    g_currentFiber = prevFiber;
}

auto Fiber::yieldToScheduler() -> void {
    Fiber* self = g_currentFiber;
    if (!self) {
        return;
    }
    auto* caller = self->m_impl->callerContext;
    if (!caller) {
        return;
    }
    emscripten_fiber_swap(&self->m_impl->ctx, caller);
    kex::stack::setFloor(self->m_stackLimit);
}

auto Fiber::trampolineBody() -> void {
    markStackTop();
    kex::stack::setFloor(m_stackLimit);
    m_entry();
    m_finished = true;
    if (m_impl->callerContext) {
        emscripten_fiber_swap(&m_impl->ctx, m_impl->callerContext);
    }
}

#endif

} // namespace kex::interpreter
