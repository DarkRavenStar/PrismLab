// engine/jobs/Fiber.cpp
// Backends of Fiber.h: Windows fibers, a hand-written x86-64 / AArch64 switch, or glibc ucontext (JOBS_FIBER_BACKEND).
// Paradigm: DOD. Free functions over one heap record per fiber.
#include "Fiber.h"

#if JOBS_HAS_FIBERS

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_POSIX_CONTEXT
#include <ucontext.h>
#endif

#if JOBS_FIBER_HAS_STACK_GUARD
#include <sys/mman.h>
#include <unistd.h>
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY
// The hand-written switch. Both functions are defined in the asm blocks at the end of this file; they keep C names
// because the assembler refers to them by symbol.
// JobsFiberSwitch: pushes the callee-saved state of the running fiber on its own stack, stores the stack pointer in
// *fromStackPointer, loads toStackPointer, pops the state saved there and returns into the fiber it belongs to.
// JobsFiberTrampoline: where a new fiber's first switch "returns" to; it calls JobsFiberStart with the context that
// CreateFiberContext left in a callee-saved register (rbx on x86-64, x19 on AArch64).
extern "C" void JobsFiberSwitch(void** fromStackPointer, void* toStackPointer);
extern "C" void JobsFiberTrampoline();
extern "C" void JobsFiberStart(void* context);
#endif

namespace
{
#if JOBS_FIBER_HAS_STACK_GUARD
// Inaccessible pages below each stack. One is enough for frames up to a page; a single frame larger than a page could
// step over it.
constexpr std::size_t STACK_GUARD_PAGE_COUNT = 1;

// One mapping per fiber: the guard pages, then the usable stack. The usable part is `stackSize` rounded up to whole
// pages, so the fiber never has less than it asked for.
struct StackMapping
{
    void* m_Mapping = nullptr;  // start of the guard pages; what munmap takes
    std::size_t m_MappingSize = 0;
    std::size_t m_GuardSize = 0;
    void* m_Stack = nullptr;  // lowest usable byte
    std::size_t m_StackSize = 0;
};

// Returns false when the address space or the protection change cannot be had. Pages are committed on first touch.
// MAP_NORESERVE keeps an unused stack at address space only: without it, a system in strict overcommit mode
// (vm.overcommit_memory = 2) charges the whole writable mapping against its commit limit up front.
bool MapStackWithGuard(u32 stackSize, StackMapping& mapping)
{
    const std::size_t pageSize = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));  // 4 KB, or 16 KB on some arm64
    const std::size_t usableSize = (static_cast<std::size_t>(stackSize) + pageSize - 1) & ~(pageSize - 1);
    const std::size_t guardSize = STACK_GUARD_PAGE_COUNT * pageSize;
#if defined(MAP_NORESERVE)
    constexpr int STACK_MAP_FLAGS = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#else
    constexpr int STACK_MAP_FLAGS = MAP_PRIVATE | MAP_ANONYMOUS;
#endif
    void* base = mmap(nullptr, guardSize + usableSize, PROT_READ | PROT_WRITE, STACK_MAP_FLAGS, -1, 0);
    if (base == MAP_FAILED)
    {
        return false;
    }
    if (mprotect(base, guardSize, PROT_NONE) != 0)
    {
        munmap(base, guardSize + usableSize);
        return false;
    }
    mapping.m_Mapping = base;
    mapping.m_MappingSize = guardSize + usableSize;
    mapping.m_GuardSize = guardSize;
    mapping.m_Stack = static_cast<unsigned char*>(base) + guardSize;
    mapping.m_StackSize = usableSize;
    return true;
}
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
// The OS calls the entry with the WINAPI convention and one argument: this trampoline adapts it to FiberEntry.
VOID WINAPI RunFiberEntry(LPVOID parameter);
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_POSIX_CONTEXT
// makecontext passes int arguments only, so the record pointer travels as two 32-bit halves.
void RunFiberEntry(int lowBits, int highBits);
#endif

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY
// Both ABIs want the stack pointer 16-byte aligned at a call.
constexpr std::uintptr_t STACK_ALIGNMENT = 16;
#if defined(__x86_64__)
// The frame JobsFiberSwitch pops, lowest address first: MXCSR (4 bytes) and x87 control word (2, padded to 4), then
// r15, r14, r13, r12, rbx, rbp, and the return address. 8 slots of 8 bytes.
constexpr u32 SWITCH_FRAME_SLOT_COUNT = 8;
constexpr u32 FRAME_SLOT_RBX = 5;
constexpr u32 FRAME_SLOT_RETURN_ADDRESS = 7;
constexpr u32 DEFAULT_MXCSR = 0x1F80;  // all SSE exceptions masked, round to nearest: the power-on value
constexpr u32 DEFAULT_X87_CONTROL_WORD = 0x037F;  // all x87 exceptions masked, 64-bit precision, round to nearest
#else
// AArch64: x19-x28, x29 (frame pointer), x30 (link register), d8-d15; 20 slots of 8 bytes, plus 16 bytes so the frame
// stays a multiple of 16 (176 bytes, the immediate in the asm below).
constexpr u32 SWITCH_FRAME_SLOT_COUNT = 22;
constexpr u32 FRAME_SLOT_X19 = 0;
constexpr u32 FRAME_SLOT_X30 = 11;
#endif
#endif
}  // namespace

namespace jobs::fiber
{
    struct PausableJobContext
    {
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
        void* m_Handle = nullptr;  // fiber handle from ConvertThreadToFiber / CreateFiberEx / GetCurrentFiber
        bool m_IsConvertedThread = false;  // AcquireThreadFiber converted the thread: release converts it back
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY
        void* m_StackPointer = nullptr;  // where the switch frame of this fiber sits while it is suspended
        StackMapping m_StackMapping;  // empty for a thread fiber, which runs on the thread's own stack
#else
        ucontext_t m_Context{};
        StackMapping m_StackMapping;  // empty for a thread fiber, which runs on the thread's own stack
#endif
        FiberEntry m_Entry = nullptr;
        void* m_Argument = nullptr;
    };

    PausableJobContext* AcquireThreadFiber()
    {
        PausableJobContext* context = new PausableJobContext;
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
        if (IsThreadAFiber())
        {
            context->m_Handle = GetCurrentFiber();  // the caller made it a fiber: use it, leave it as it is
        }
        else
        {
            // FIBER_FLAG_FLOAT_SWITCH: the floating-point state (rounding mode, MXCSR) travels with each fiber.
            context->m_Handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
            context->m_IsConvertedThread = true;
        }
        if (context->m_Handle == nullptr)
        {
            delete context;
            return nullptr;
        }
#endif
        // Assembly and ucontext: nothing to do; the first switch away from this thread fills the record.
        return context;
    }

    void ReleaseThreadFiber(PausableJobContext* context)
    {
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
        if (context->m_IsConvertedThread)
        {
            ConvertFiberToThread();
        }
#endif
        delete context;
    }

    PausableJobContext* CreateFiberContext(u32 stackSize, FiberEntry entry, void* argument)
    {
        PausableJobContext* context = new PausableJobContext;
        context->m_Entry = entry;
        context->m_Argument = argument;
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
        // Commit 0 = the executable's default first commit; the rest of `stackSize` is only reserved address space.
        context->m_Handle = CreateFiberEx(0, stackSize, FIBER_FLAG_FLOAT_SWITCH, RunFiberEntry, context);
        if (context->m_Handle == nullptr)
        {
            delete context;
            return nullptr;
        }
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY
        if (!MapStackWithGuard(stackSize, context->m_StackMapping))
        {
            delete context;
            return nullptr;
        }
        // Build the frame JobsFiberSwitch pops, so that the first switch to this fiber "returns" into the trampoline
        // with the context in a callee-saved register. The top keeps 16 spare bytes and stays 16-byte aligned, so the
        // trampoline starts with an aligned stack (it calls JobsFiberStart without pushing anything first).
        const std::uintptr_t top =
            (reinterpret_cast<std::uintptr_t>(context->m_StackMapping.m_Stack) + context->m_StackMapping.m_StackSize -
             STACK_ALIGNMENT) &
            ~(STACK_ALIGNMENT - 1);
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
        if (!MapStackWithGuard(stackSize, context->m_StackMapping))
        {
            delete context;
            return nullptr;
        }
        if (getcontext(&context->m_Context) != 0)
        {
            munmap(context->m_StackMapping.m_Mapping, context->m_StackMapping.m_MappingSize);
            delete context;
            return nullptr;
        }
        context->m_Context.uc_stack.ss_sp = context->m_StackMapping.m_Stack;
        context->m_Context.uc_stack.ss_size = context->m_StackMapping.m_StackSize;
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
        return context;
    }

    void DestroyFiberContext(PausableJobContext* context)
    {
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
        DeleteFiber(context->m_Handle);
#else
        munmap(context->m_StackMapping.m_Mapping, context->m_StackMapping.m_MappingSize);
#endif
        delete context;
    }

    void SwitchFiber(PausableJobContext* from, PausableJobContext* to)
    {
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
        MARK_UNUSED(from);  // Windows remembers the running fiber itself
        SwitchToFiber(to->m_Handle);
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY
        JobsFiberSwitch(&from->m_StackPointer, to->m_StackPointer);
#else
        swapcontext(&from->m_Context, &to->m_Context);
#endif
    }

#if JOBS_FIBER_HAS_STACK_GUARD
    StackOverflowGuard GetFiberStackGuard(const PausableJobContext* context)
    {
        unsigned char* const begin = static_cast<unsigned char*>(context->m_StackMapping.m_Mapping);
        return StackOverflowGuard{
            .m_Begin = begin,
            .m_End = begin + context->m_StackMapping.m_GuardSize,
        };
    }
#endif
}  // namespace jobs::fiber

namespace
{
#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_WINDOWS
VOID WINAPI RunFiberEntry(LPVOID parameter)
{
    const jobs::fiber::PausableJobContext* context = static_cast<const jobs::fiber::PausableJobContext*>(parameter);
    context->m_Entry(context->m_Argument);
}
#elif JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_POSIX_CONTEXT
void RunFiberEntry(int lowBits, int highBits)
{
    const std::uintptr_t address =
        static_cast<std::uintptr_t>((static_cast<u64>(static_cast<u32>(highBits)) << 32) | static_cast<u32>(lowBits));
    const jobs::fiber::PausableJobContext* context = reinterpret_cast<const jobs::fiber::PausableJobContext*>(address);
    context->m_Entry(context->m_Argument);
}
#endif
}  // namespace

#if JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY
// Called once per fiber, on its own stack, by JobsFiberTrampoline. The entry never returns (FiberEntry); if it did,
// there would be no frame to return to, so stop the process instead of running off the stack.
extern "C" void JobsFiberStart(void* context)
{
    const jobs::fiber::PausableJobContext* fiberContext = static_cast<const jobs::fiber::PausableJobContext*>(context);
    fiberContext->m_Entry(fiberContext->m_Argument);
    std::abort();
}

#if defined(__x86_64__)
// System V x86-64. Callee-saved: rbx, rbp, r12-r15, and the control bits of MXCSR and the x87 control word.
// rdi = fromStackPointer, rsi = toStackPointer.
__asm__
(
    ".text\n"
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
    ".size JobsFiberTrampoline, .-JobsFiberTrampoline\n"
);
#else
// AArch64 (AAPCS64). Callee-saved: x19-x28, x29, x30 (the return address of this call), d8-d15.
// x0 = fromStackPointer, x1 = toStackPointer. The frame is 176 bytes (22 slots, a multiple of 16).
__asm__
(
    ".text\n"
    ".p2align 4\n"
    ".globl JobsFiberSwitch\n"
    ".hidden JobsFiberSwitch\n"
    ".type JobsFiberSwitch, %function\n"
    "JobsFiberSwitch:\n"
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
    "    mov x0, x19\n"
    "    bl JobsFiberStart\n"
    "    brk #0\n"
    ".size JobsFiberTrampoline, .-JobsFiberTrampoline\n"
);
#endif
#endif  // JOBS_FIBER_BACKEND == JOBS_FIBER_BACKEND_HAND_WRITTEN_ASSEMBLY

#endif  // JOBS_HAS_FIBERS
