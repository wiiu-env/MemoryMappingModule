#include "supervisor.h"
#include "thread_utils.h"
#include "utils.h"

#include <kernel/kernel.h>

#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/memorymap.h>

#include <cstring>

// Unused by Cafe OS. Point it to a function, then call it.
constexpr uint32_t SYSCALL_SLOT = 0x51;

// supervisor_asm.s
extern "C" int32_t CallSyscall0x51(uint32_t arg0, const void *arg1);
extern "C" const uint8_t SetBATsSyscall[], SetBATsSyscallEnd[];

namespace {
    constexpr uint32_t MSR_EE = 0x8000; // External Interrupt Enable
    constexpr uint32_t MSR_DR = 0x10;   // Data Relocate

    // Runs in supervisor mode. The address of a patch is used as physical address (stw, dcbst) and as effective
    // address (icbi), so both must be the same. icbi is broadcast to all cores.
    // Single asm block: the compiler must not access memory while data translation is off.
    void SC_WriteKernelInstructions(uint32_t count, const KernelPatch *patches) {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t msr      = 0;
            uint32_t real_msr = 0;
            asm volatile("mfmsr %[msr]\n"
                         "andc %[real_msr], %[msr], %[mask]\n"
                         "mtmsr %[real_msr]\n" // disable external interrupts (EE) and data translation (DR)
                         "isync\n"
                         "stw %[instruction], 0(%[address])\n"
                         "dcbst 0, %[address]\n" // write D-cache line back to memory
                         "sync\n"
                         "mtmsr %[msr]\n" // restore old MSR
                         "isync\n"
                         "icbi 0, %[address]\n" // invalidate I-cache line
                         "sync\n"
                         "isync"
                         : [msr] "=&r"(msr), [real_msr] "=&r"(real_msr)
                         : [mask] "r"(MSR_EE | MSR_DR), [instruction] "r"(patches[i].instruction), [address] "b"(patches[i].address)
                         : "memory");
        }
    }

    // Writes to memory that is read-only for us (e.g. code). address and data must work with ToPhysical and be
    // physically contiguous.
    void KernelWrite(uint32_t address, const void *data, uint32_t length) {
        DCFlushRange((void *) data, length);
        KernelCopyData(ToPhysical((void *) address), ToPhysical(data), length);
        DCFlushRange((void *) address, length);
        ICInvalidateRange((void *) address, length);
    }
} // namespace

void SetIBAT4DBAT5OnAllCores(uint32_t upper, uint32_t lower) {
    // This module's code is only mapped on core 1 so far. Run a copy from an area that is executable on every core
    // (IBAT0, 0x01000000-0x017FFFFF) and restore the area afterwards.
    constexpr uint32_t SCRATCH_ADDRESS = 0x017FF000;
    constexpr uint32_t SCRATCH_SIZE    = 0x40;

    // CallSyscall0x51 (the thread entry) followed by SetBATsSyscall.
    const auto *source  = reinterpret_cast<const uint8_t *>(CallSyscall0x51);
    const uint32_t size = SetBATsSyscallEnd - source;
    if (size > SCRATCH_SIZE) {
        OSFatal("homebrew_memorymapping: BAT setup code does not fit into the scratch area");
    }

    WUT_ALIGNAS(0x20)
    uint8_t backup[SCRATCH_SIZE];
    WUT_ALIGNAS(0x20)
    uint8_t code[SCRATCH_SIZE];
    memcpy(backup, (const void *) SCRATCH_ADDRESS, sizeof(backup));
    memcpy(code, source, size);

    KernelWrite(SCRATCH_ADDRESS, code, size);
    KernelPatchSyscall(SYSCALL_SLOT, SCRATCH_ADDRESS + (SetBATsSyscall - source));
    RunThreadOnAllCores((OSThreadEntryPointFn) SCRATCH_ADDRESS, (int) upper, (void *) lower, 0x200);

    KernelWrite(SCRATCH_ADDRESS, backup, sizeof(backup));
}

void WriteKernelInstructions(std::span<const KernelPatch> patches) {
    KernelPatchSyscall(SYSCALL_SLOT, (uint32_t) SC_WriteKernelInstructions);
    CallSyscall0x51(patches.size(), patches.data());
}

uint32_t ReadKernelInstruction(uint32_t physical_address) {
    WUT_ALIGNAS(0x20)
    uint32_t buf[8] = {};
    DCFlushRange(buf, sizeof(buf));
    KernelCopyData(ToPhysical(buf), physical_address, sizeof(uint32_t));
    return buf[0];
}

int32_t CallKernelFunction(uint32_t address, uint32_t arg) {
    KernelPatchSyscall(SYSCALL_SLOT, address);
    return CallSyscall0x51(arg, nullptr);
}