#pragma once

#include <coreinit/memorymap.h>

#include <cstdint>
#include <span>

struct KernelPatch {
    uint32_t address;
    uint32_t instruction;
};

// Sets IBAT4 and DBAT5 to upper/lower on every core. Call it first: until then this module's code is only mapped on core 1.
void SetIBAT4DBAT5OnAllCores(uint32_t upper, uint32_t lower);

// Patches kernel code, visible to all cores. Needs SetIBAT4DBAT5OnAllCores first.
void WriteKernelInstructions(std::span<const KernelPatch> patches);