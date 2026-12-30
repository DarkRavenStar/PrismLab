// Source/Jobs/Fiber.cpp
// Backends of Fiber.h: Windows fibers, a hand-written x86-64 / AArch64 switch, or glibc ucontext (JOBS_FIBER_BACKEND).
// Free functions over one record per fiber, taken from the caller's allocator.

#include "Fiber.h"

#if JOBS_HAS_FIBERS

#include <cstddef> // IWYU pragma: keep, used outside Windows
#include <cstdint> // IWYU pragma: keep, used outside Windows
#include <cstdlib> // IWYU pragma: keep, used outside Windows

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
#include "sanitizer/common_interface_defs.h"
#endif
#if defined(PRISMLAB_THREAD_SANITIZER_BUILD)
#include "sanitizer/tsan_interface.h"
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_UCONTEXT
#include <ucontext.h>
#endif

#if JOBS_FIBER_HAS_STACK_GUARD
#include "Core/VirtualMemory.h"
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
// The hand-written switch.
//   - Both functions are defined in the asm blocks at the end of this file.
//   - They keep C names because the assembler refers to them by symbol.
//
// JobsFiberSwitch:
//   - Pushes the callee-saved state of the running fiber on its own stack.
//   - Stores the stack pointer in *fromStackPointer and loads toStackPointer.
//   - Pops the state saved there and returns into the fiber it belongs to.
//
// JobsFiberTrampoline:
//   - Where a new fiber's first switch "returns" to.
//   - It calls JobsFiberStart with the context that CreateFiberContext left in a callee-saved register.
//     The register is rbx on x86-64, x19 on AArch64.
extern "C" void JobsFiberSwitch(void** fromStackPointer, void* toStackPointer);
extern "C" void JobsFiberTrampoline();
extern "C" void JobsFiberStart(void* context);
#endif

namespace
{
#if JOBS_FIBER_HAS_STACK_GUARD
	// Inaccessible pages below each stack (16 KB on 4 KB pages; guard pages are address space only, never committed).
	// Sized above the largest known fiber frame: the ParallelFor batch submit in JobSystem.cpp puts a 64-Job array
	// (4096 bytes) on the stack, so a single guard page could be stepped over into an adjacent mapping.
	constexpr u32 STACK_GUARD_PAGE_COUNT = 4;
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
	// The OS calls the entry with the WINAPI convention and one argument: this trampoline adapts it to FiberEntry.
	VOID WINAPI RunFiberEntry(LPVOID parameter);
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_UCONTEXT
// makecontext passes int arguments only, so the record pointer travels as two 32-bit halves.
	void RunFiberEntry(int lowBits, int highBits);
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
	// Both ABIs want the stack pointer 16-byte aligned at a call.
	constexpr std::uintptr_t STACK_ALIGNMENT = 16;
#if defined(__x86_64__)
	// The frame JobsFiberSwitch pops, lowest address first: MXCSR (4 bytes) and x87 control word (2, padded to 4), then
	// r15, r14, r13, r12, rbx, rbp, and the return address. 8 slots of 8 bytes.
	constexpr u32 SWITCH_FRAME_SLOT_COUNT = 8;
	constexpr u32 FRAME_SLOT_RBX = 5;
	constexpr u32 FRAME_SLOT_RETURN_ADDRESS = 7;
	// all SSE exceptions masked, round to nearest: the power-on value
	constexpr u32 DEFAULT_MXCSR = 0x1F80;
	// all x87 exceptions masked, 64-bit precision, round to nearest
	constexpr u32 DEFAULT_X87_CONTROL_WORD = 0x037F;
#else
	// AArch64: x19-x28, x29 (frame pointer), x30 (link register), d8-d15; 20 slots of 8 bytes, plus 16 bytes so the frame
	// stays a multiple of 16 (176 bytes, the immediate in the asm below).
	constexpr u32 SWITCH_FRAME_SLOT_COUNT = 22;
	constexpr u32 FRAME_SLOT_X19 = 0;
	constexpr u32 FRAME_SLOT_X30 = 11;
#endif
#endif
} // namespace

namespace jobs::fiber
{
	struct FiberContext
	{
		core::Allocator m_Allocator{}; // the record came from it and goes back to it
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
		// fiber handle from ConvertThreadToFiber / CreateFiberEx / GetCurrentFiber
		void* m_Handle = nullptr;
		// AcquireThreadFiber converted the thread: release converts it back
		bool m_IsConvertedThread = false;
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
		// where the switch frame of this fiber sits while it is suspended
		void* m_StackPointer = nullptr;
		// empty for a thread fiber, which runs on the thread's own stack
		core::GuardedMapping m_StackMapping;
#else
		ucontext_t m_Context{};
		// empty for a thread fiber, which runs on the thread's own stack
		core::GuardedMapping m_StackMapping;
#endif
		FiberEntry m_Entry = nullptr;
		void* m_Argument = nullptr;
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		const void* m_StackBottom = nullptr;
		std::size_t m_StackSize = 0;
		// ASan's fake stack of this fiber while it is suspended (null while it runs, and before its first run). With
		// detect_stack_use_after_return (the Linux default since LLVM 15) every local whose address escapes lives there,
		// not on the real stack, so it must survive the switch away: see SwitchFiber.
		void* m_FakeStack = nullptr;
#endif
#if defined(PRISMLAB_THREAD_SANITIZER_BUILD)
		void* m_ThreadSanitizerFiber = nullptr;
#endif
	};

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	thread_local FiberContext* g_PreviousFiber = nullptr;

	// The first thing a fiber does once it runs again (or for the first time): `fakeStack` is what the start call saved
	// when this fiber switched away (null on a fiber's first run). Also records the bounds of the fiber we came from,
	// which is how a thread fiber learns its stack.
	void FinishSanitizerSwitch(void* fakeStack)
	{
		FiberContext* previous = g_PreviousFiber;
		__sanitizer_finish_switch_fiber(fakeStack, &previous->m_StackBottom, &previous->m_StackSize);
	}
#endif

	FiberContext* AcquireThreadFiber(core::Allocator allocator)
	{
		FiberContext* context = core::Create<FiberContext>(allocator);

		if (context == nullptr)
		{
			return nullptr;
		}

		context->m_Allocator = allocator;
#if defined(PRISMLAB_THREAD_SANITIZER_BUILD)
		context->m_ThreadSanitizerFiber = __tsan_get_current_fiber();
#endif
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
		if (IsThreadAFiber())
		{
			// the caller made it a fiber: use it, leave it as it is
			context->m_Handle = GetCurrentFiber();
		}
		else
		{
			// FIBER_FLAG_FLOAT_SWITCH: the floating-point state (rounding mode, MXCSR) travels with each fiber.
			context->m_Handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
			context->m_IsConvertedThread = true;
		}

		if (context->m_Handle == nullptr)
		{
			core::Destroy(context->m_Allocator, context);

			return nullptr;
		}
#endif
		// Assembly and ucontext: nothing to do; the first switch away from this thread fills the record.
		return context;
	}

	void ReleaseThreadFiber(FiberContext* context)
	{
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
		if (context->m_IsConvertedThread)
		{
			ConvertFiberToThread();
		}
#endif
		core::Destroy(context->m_Allocator, context);
	}

	void FreeThreadFiberRecord(FiberContext* context)
	{
		core::Destroy(context->m_Allocator, context);
	}

	FiberContext* CreateFiberContext(core::Allocator allocator, u32 stackSize, FiberEntry entry, void* argument)
	{
		FiberContext* context = core::Create<FiberContext>(allocator);

		if (context == nullptr)
		{
			return nullptr;
		}

		context->m_Allocator = allocator;
		context->m_Entry = entry;
		context->m_Argument = argument;
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
		// Commit 0 = the executable's default first commit; the rest of `stackSize` is only reserved address space.
		context->m_Handle = CreateFiberEx(0, stackSize, FIBER_FLAG_FLOAT_SWITCH, RunFiberEntry, context);

		if (context->m_Handle == nullptr)
		{
			core::Destroy(context->m_Allocator, context);

			return nullptr;
		}
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
		if (!core::MapGuardedMemory(stackSize, STACK_GUARD_PAGE_COUNT, context->m_StackMapping))
		{
			core::Destroy(context->m_Allocator, context);

			return nullptr;
		}

		// Build the frame JobsFiberSwitch pops, so that the first switch to this fiber "returns" into the trampoline
		// with the context in a callee-saved register. The top keeps 16 spare bytes and stays 16-byte aligned, so the
		// trampoline starts with an aligned stack (it calls JobsFiberStart without pushing anything first).
		const std::uintptr_t usableEnd = reinterpret_cast<std::uintptr_t>(context->m_StackMapping.m_Usable) +
			static_cast<std::uintptr_t>(context->m_StackMapping.m_UsableSize);

		const std::uintptr_t top = (usableEnd - STACK_ALIGNMENT) & ~(STACK_ALIGNMENT - 1);
		u64* frame = reinterpret_cast<u64*>(top) - SWITCH_FRAME_SLOT_COUNT;

		for (u32 i = 0; i < SWITCH_FRAME_SLOT_COUNT; ++i)
		{
			frame[i] = 0;
		}
#if defined(__x86_64__)
		frame[0] = static_cast<u64>(DEFAULT_MXCSR) | (static_cast<u64>(DEFAULT_X87_CONTROL_WORD) << 32);

		frame[FRAME_SLOT_RBX] = reinterpret_cast<std::uintptr_t>(context);
		frame[FRAME_SLOT_RETURN_ADDRESS] = reinterpret_cast<std::uintptr_t>(&JobsFiberTrampoline);
#else
		frame[FRAME_SLOT_X19] = reinterpret_cast<std::uintptr_t>(context);
		frame[FRAME_SLOT_X30] = reinterpret_cast<std::uintptr_t>(&JobsFiberTrampoline);
#endif
		context->m_StackPointer = frame;
#else
		if (!core::MapGuardedMemory(stackSize, STACK_GUARD_PAGE_COUNT, context->m_StackMapping))
		{
			core::Destroy(context->m_Allocator, context);

			return nullptr;
		}

		if (getcontext(&context->m_Context) != 0)
		{
			core::UnmapGuardedMemory(context->m_StackMapping);
			core::Destroy(context->m_Allocator, context);

			return nullptr;
		}

		context->m_Context.uc_stack.ss_sp = context->m_StackMapping.m_Usable;
		context->m_Context.uc_stack.ss_size = static_cast<std::size_t>(context->m_StackMapping.m_UsableSize);

		context->m_Context.uc_link = nullptr;  // the entry never returns (see FiberEntry)
		const auto address = reinterpret_cast<std::uintptr_t>(context);
		makecontext
		(
			&context->m_Context,
			reinterpret_cast<void (*)()>(RunFiberEntry),
			2,
			static_cast<int>(static_cast<u32>(address)),
			static_cast<int>(static_cast<u32>(static_cast<u64>(address) >> 32))
		);
#endif
		// The stack mapping excludes the guard page.
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		context->m_StackBottom = context->m_StackMapping.m_Usable;
		context->m_StackSize = static_cast<std::size_t>(context->m_StackMapping.m_UsableSize);
#endif
#if defined(PRISMLAB_THREAD_SANITIZER_BUILD)
		context->m_ThreadSanitizerFiber = __tsan_create_fiber(0);
#endif
		return context;
	}

	void DestroyFiberContext(FiberContext* context)
	{
#if defined(PRISMLAB_THREAD_SANITIZER_BUILD)
		__tsan_destroy_fiber(context->m_ThreadSanitizerFiber);
#endif
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
		DeleteFiber(context->m_Handle);
#else
		core::UnmapGuardedMemory(context->m_StackMapping); // empty for a thread fiber
#endif
		core::Destroy(context->m_Allocator, context);
	}

	void SwitchFiber(FiberContext* from, FiberContext* to)
	{
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		// Save the fake stack of `from`.
		//
		// Why not a null save pointer:
		//   - A null save pointer tells ASan the fiber is leaving for good and unmaps its fake stack.
		//   - Yet every fiber switched away from here is resumed later (a parked job, a thread fiber, a pooled loop).
		//   - With null, the locals of the suspended frames would be freed:
		//     a Counter on the waiter's stack, a ParallelFor task.
		//   - The next fiber's fake stack, often mapped at the same address, would overwrite them.
		//
		// Destroyed fibers:
		//   - A fiber destroyed while still suspended (DestroyFiberContext) would keep its fake stack mapped.
		//   - That is because ASan has no call to free a saved one.
		//   - ExitFiber avoids that.
		//     A pooled fiber that retires during DestroyJobSystem switches away with a null save pointer.
		g_PreviousFiber = from;
		__sanitizer_start_switch_fiber(&from->m_FakeStack, to->m_StackBottom, to->m_StackSize);
#endif
#if defined(PRISMLAB_THREAD_SANITIZER_BUILD)
		// Both fibers run on the same thread, so the switch orders their accesses just like an ordinary call.
		__tsan_switch_to_fiber(to->m_ThreadSanitizerFiber, 0);
#endif
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
		MARK_UNUSED(from); // Windows remembers the running fiber itself
		SwitchToFiber(to->m_Handle);
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
		JobsFiberSwitch(&from->m_StackPointer, to->m_StackPointer);
#else
		swapcontext(&from->m_Context, &to->m_Context);
#endif
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		// Running as `from` again: hand its fake stack back to ASan.
		void* const fakeStack = from->m_FakeStack;
		from->m_FakeStack = nullptr;
		FinishSanitizerSwitch(fakeStack);
#endif
	}

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	void ExitFiber(FiberContext* from, FiberContext* to)
	{
		// Null save pointer: tell ASan `from` is leaving for good so it frees `from`'s fake stack now.
		// `from` stays alive until `to` runs FinishSanitizerSwitch (which reads g_PreviousFiber).
		g_PreviousFiber = from;
		__sanitizer_start_switch_fiber(nullptr, to->m_StackBottom, to->m_StackSize);
		// no Windows branch: an ASan build on Windows has no fiber backend
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
		JobsFiberSwitch(&from->m_StackPointer, to->m_StackPointer);
#else
		swapcontext(&from->m_Context, &to->m_Context);
#endif
		std::abort();
	}
#endif

#if JOBS_FIBER_HAS_STACK_GUARD
	StackOverflowGuard GetFiberStackGuard(const FiberContext* context)
	{
		u8* const begin = context->m_StackMapping.m_Base;

		return StackOverflowGuard
		{
			.m_Begin = begin,
			.m_End = begin + context->m_StackMapping.m_GuardSize,
		};
	}
#endif
} // namespace jobs::fiber

namespace
{
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
	VOID WINAPI RunFiberEntry(LPVOID parameter)
	{
		const jobs::fiber::FiberContext* context = static_cast<const jobs::fiber::FiberContext*>(parameter);

		context->m_Entry(context->m_Argument);
	}
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_UCONTEXT
	void RunFiberEntry(int lowBits, int highBits)
	{
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		jobs::fiber::FinishSanitizerSwitch(nullptr); // a first run: no fake stack yet
#endif
		const std::uintptr_t address =
			static_cast<std::uintptr_t>((static_cast<u64>(static_cast<u32>(highBits)) << 32) | static_cast<u32>(lowBits));

		const jobs::fiber::FiberContext* context = reinterpret_cast<const jobs::fiber::FiberContext*>(address);

		context->m_Entry(context->m_Argument);
	}
#endif
} // namespace

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY
// Called once per fiber, on its own stack, by JobsFiberTrampoline. The entry never returns (FiberEntry); if it did,
// there would be no frame to return to, so stop the process instead of running off the stack.
extern "C" void JobsFiberStart(void* context)
{
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	jobs::fiber::FinishSanitizerSwitch(nullptr); // a first run: no fake stack yet
#endif
	const jobs::fiber::FiberContext* fiberContext = static_cast<const jobs::fiber::FiberContext*>(context);

	fiberContext->m_Entry(fiberContext->m_Argument);
	std::abort();
}

#if defined(__x86_64__)
// System V x86-64. Callee-saved: rbx, rbp, r12-r15, and the control bits of MXCSR and the x87 control word.
// rdi = fromStackPointer, rsi = toStackPointer.
__asm__(".text\n"
		".p2align 4\n"
		".globl JobsFiberSwitch\n"
		".hidden JobsFiberSwitch\n"
		".type JobsFiberSwitch, @function\n"
		"JobsFiberSwitch:\n"
		"    pushq %rbp\n"
		"    pushq %rbx\n"
		"    pushq %r12\n"
		"    pushq %r13\n"
		"    pushq %r14\n"
		"    pushq %r15\n"
		"    subq $8, %rsp\n"
		"    stmxcsr (%rsp)\n"
		"    fnstcw 4(%rsp)\n"
		"    movq %rsp, (%rdi)\n"
		"    movq %rsi, %rsp\n"
		"    ldmxcsr (%rsp)\n"
		"    fldcw 4(%rsp)\n"
		"    addq $8, %rsp\n"
		"    popq %r15\n"
		"    popq %r14\n"
		"    popq %r13\n"
		"    popq %r12\n"
		"    popq %rbx\n"
		"    popq %rbp\n"
		"    ret\n"
		".size JobsFiberSwitch, .-JobsFiberSwitch\n"
		"\n"
		".p2align 4\n"
		".globl JobsFiberTrampoline\n"
		".hidden JobsFiberTrampoline\n"
		".type JobsFiberTrampoline, @function\n"
		"JobsFiberTrampoline:\n"
		"    movq %rbx, %rdi\n"
		"    call JobsFiberStart\n"
		"    ud2\n"
		".size JobsFiberTrampoline, .-JobsFiberTrampoline\n");
#else
#if defined(__has_feature)
#if __has_feature(shadow_call_stack)
// Shadow call stack keeps return addresses on a per-thread LIFO stack in x18; fiber switching interleaves two call
// chains on one thread, so a parked fiber's entries would be popped by another fiber.
#error "AArch64 assembly fibers are incompatible with -fsanitize=shadow-call-stack (per-thread LIFO x18 stack)"
#endif
#endif
// AArch64 (AAPCS64). Callee-saved: x19-x28, x29, x30 (the return address of this call), d8-d15.
// x0 = fromStackPointer, x1 = toStackPointer. The frame is 176 bytes (22 slots, a multiple of 16).
// Both entry points begin with `hint #34` (bti c, a NOP on CPUs without BTI) so indirect range-extension veneers
// placed by the linker land on a valid BTI target.
__asm__(".text\n"
		".p2align 4\n"
		".globl JobsFiberSwitch\n"
		".hidden JobsFiberSwitch\n"
		".type JobsFiberSwitch, %function\n"
		"JobsFiberSwitch:\n"
		"    hint #34\n"
		"    sub sp, sp, #176\n"
		"    stp x19, x20, [sp, #0]\n"
		"    stp x21, x22, [sp, #16]\n"
		"    stp x23, x24, [sp, #32]\n"
		"    stp x25, x26, [sp, #48]\n"
		"    stp x27, x28, [sp, #64]\n"
		"    stp x29, x30, [sp, #80]\n"
		"    stp d8, d9, [sp, #96]\n"
		"    stp d10, d11, [sp, #112]\n"
		"    stp d12, d13, [sp, #128]\n"
		"    stp d14, d15, [sp, #144]\n"
		"    mov x2, sp\n"
		"    str x2, [x0]\n"
		"    mov sp, x1\n"
		"    ldp x19, x20, [sp, #0]\n"
		"    ldp x21, x22, [sp, #16]\n"
		"    ldp x23, x24, [sp, #32]\n"
		"    ldp x25, x26, [sp, #48]\n"
		"    ldp x27, x28, [sp, #64]\n"
		"    ldp x29, x30, [sp, #80]\n"
		"    ldp d8, d9, [sp, #96]\n"
		"    ldp d10, d11, [sp, #112]\n"
		"    ldp d12, d13, [sp, #128]\n"
		"    ldp d14, d15, [sp, #144]\n"
		"    add sp, sp, #176\n"
		"    ret\n"
		".size JobsFiberSwitch, .-JobsFiberSwitch\n"
		"\n"
		".p2align 4\n"
		".globl JobsFiberTrampoline\n"
		".hidden JobsFiberTrampoline\n"
		".type JobsFiberTrampoline, %function\n"
		"JobsFiberTrampoline:\n"
		"    hint #34\n"
		"    mov x0, x19\n"
		"    bl JobsFiberStart\n"
		"    brk #0\n"
		".size JobsFiberTrampoline, .-JobsFiberTrampoline\n");
#endif
#endif // JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_ASSEMBLY

#endif // JOBS_HAS_FIBERS
