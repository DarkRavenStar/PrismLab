// Source/Jobs/Fiber.h
// The smallest fiber layer JobWaitType::SUSPEND_FIBER needs. Private to Source/Jobs.
//
// What it does:
//   - Turns the running thread into a fiber.
//   - Creates a fiber with its own stack.
//   - Switches between two fibers of the same thread.
//   - Destroys one.
//   - One opaque record per fiber and free functions. No ownership logic beyond create / destroy.
//
// Backends, picked at compile time (JOBS_FIBER_BACKEND; JOBS_HAS_FIBERS says whether there is one):
//   - WINDOWS: the OS fibers (ConvertThreadToFiber, CreateFiberEx, SwitchToFiber).
//   - ASSEMBLY: a hand-written switch in Fiber.cpp.
//     It is for x86-64 (System V ABI) and AArch64 on Linux, Android and OpenHarmony/HarmonyOS.
//   - UCONTEXT: glibc's getcontext / makecontext / swapcontext, for other glibc architectures. Correct, not tuned.
//   - NONE: anything else (macOS, 32-bit targets). The functions below are not defined.
//     JobSystem runs JobWaitType::SUSPEND_FIBER as JobWaitType::HELP.
//
// Why ASSEMBLY:
//   - The C libraries of Android and OpenHarmony/HarmonyOS have no makecontext: it is their only backend.
//   - On Linux it also replaces ucontext, whose swapcontext makes a system call (the signal mask) on every switch.
//   - It saves only what the ABI says a call preserves, which is all a switch inside a function call has to keep.
//     That is callee-saved registers, the x87/SSE control words on x86-64 and the low halves of v8-v15 on AArch64.
//
// Threads:
//   - A fiber here never moves to another thread: JobSystem resumes a parked fiber only on the thread that parked it.
//   - So thread-local storage read on a fiber always belongs to the thread it runs on.

#pragma once

#include <climits> // any C library header: defines __GLIBC__ on glibc, which the choice below reads

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

#define JOBS_FIBER_BACKEND_NONE 0
#define JOBS_FIBER_BACKEND_WINDOWS 1
#define JOBS_FIBER_BACKEND_ASSEMBLY 2
#define JOBS_FIBER_BACKEND_UCONTEXT 3

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD) && defined(_WIN32)
// Windows owns the fiber stacks and does not expose their bounds before the first switch.
#define JOBS_FIBER_BACKEND JOBS_FIBER_BACKEND_NONE
#elif defined(_WIN32)
#define JOBS_FIBER_BACKEND JOBS_FIBER_BACKEND_WINDOWS
#elif (defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)) && (defined(__x86_64__) || defined(__aarch64__))
#define JOBS_FIBER_BACKEND JOBS_FIBER_BACKEND_ASSEMBLY
#elif defined(__linux__) && defined(__GLIBC__)
#define JOBS_FIBER_BACKEND JOBS_FIBER_BACKEND_UCONTEXT
#else
#define JOBS_FIBER_BACKEND JOBS_FIBER_BACKEND_NONE
#endif
#define JOBS_HAS_FIBERS (JOBS_FIBER_BACKEND != JOBS_FIBER_BACKEND_NONE)
// The backends that allocate fiber stacks themselves map inaccessible pages below each one. Windows does the same
// inside CreateFiberEx, so an overflow faults on every backend instead of overwriting the memory below the stack.
#define JOBS_FIBER_HAS_STACK_GUARD \
	(JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY || JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_UCONTEXT)

namespace jobs::fiber
{
	// Opaque: a Windows fiber handle, or a ucontext_t and its stack. Defined in Fiber.cpp.
	struct FiberContext;

	// What a created fiber runs. It must never return: it ends by switching to another fiber for good, and the fiber is
	// then destroyed from elsewhere (returning would end the thread on Windows and the process on Linux).
	using FiberEntry = void (*)(void* argument);

#if JOBS_HAS_FIBERS
	// Makes the calling thread a fiber (if it is not one already) and returns its context, a record from `allocator`.
	// Pair with ReleaseThreadFiber on the same thread. Null when the thread cannot become a fiber or the record cannot
	// be allocated.
	[[nodiscard]] FiberContext* AcquireThreadFiber(core::Allocator allocator);

	// Turns the thread back into a plain thread if AcquireThreadFiber converted it, and gives the record back to its
	// allocator.
	void ReleaseThreadFiber(FiberContext* context);

	// For the context of a thread that is not the caller: gives the record back to its allocator and leaves that thread
	// as it is (on Windows it stays a fiber, which needs nothing from the record).
	void FreeThreadFiberRecord(FiberContext* context);

	// A new fiber with `stackSize` bytes of stack (address space; pages are committed as the stack grows). It first
	// runs when something switches to it. The record comes from `allocator`, the stack from the operating system.
	// Returns null when either cannot be allocated.
	[[nodiscard]] FiberContext* CreateFiberContext(core::Allocator allocator, u32 stackSize, FiberEntry entry, void* argument);

	// Frees a fiber that is not running.
	void DestroyFiberContext(FiberContext* context);

	// Suspends `from` (the fiber running on this thread) and runs `to` on this thread; returns when something switches
	// back to `from`.
	void SwitchFiber(FiberContext* from, FiberContext* to);

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	// Switches from `from` (the fiber running on this thread) to `to` for good, telling AddressSanitizer to free
	// `from`'s fake stack. Never returns; `from` must not be resumed afterwards and is freed with DestroyFiberContext.
	[[noreturn]] void ExitFiber(FiberContext* from, FiberContext* to);
#endif
#endif

#if JOBS_FIBER_HAS_STACK_GUARD
	// Where the inaccessible pages of a created fiber sit: [m_Begin, m_End), and m_End is the lowest usable stack byte.
	struct StackOverflowGuard
	{
		void* m_Begin = nullptr;
		void* m_End = nullptr;
	};

	// For the tests that check a stack overflow really lands in this range.
	StackOverflowGuard GetFiberStackGuard(const FiberContext* context);
#endif
} // namespace jobs::fiber
