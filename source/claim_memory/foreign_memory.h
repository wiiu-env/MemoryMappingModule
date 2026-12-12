#pragma once

#include "utils.h"

#include <kernel/kernel.h>

#include <coreinit/cache.h>

#include <cstdint>
#include <type_traits>

// A range of effective addresses (EA): [start, end)
struct EARange {
    uint32_t start;
    uint32_t end;
};

// Memory of another process. Its EAs are not mapped for us, so every access is a kernel copy
// using the physical address (PA). Pointers stored in that memory are always EAs of the other process.
struct ForeignMemory {
    EARange ea_range;
    uint32_t pa_start;

    // `ea_range` is where the process sees this memory, `pa_start` is where it really starts.
    constexpr ForeignMemory(const EARange &ea_range, const uint32_t pa_start) : ea_range(ea_range), pa_start(pa_start) {}

    constexpr uint32_t ToPA(const uint32_t ea) const { return ea - ea_range.start + pa_start; }
    constexpr uint32_t ToEA(const uint32_t pa) const { return pa - pa_start + ea_range.start; }

    // The aligned buffers never cross a page, so they are physically contiguous.
    template<typename T>
    T Read(const uint32_t ea) const {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= 128);
        WUT_ALIGNAS(128)
        T value{};
        DCFlushRange(&value, sizeof(T));
        KernelCopyData(ToPhysical(&value), ToPA(ea), sizeof(T));
        return value;
    }

    template<typename T>
    void Write(const uint32_t ea, const T &value) const {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= 128);
        WUT_ALIGNAS(128)
        T copy = value;
        DCFlushRange(&copy, sizeof(T));
        KernelCopyData(ToPA(ea), ToPhysical(&copy), sizeof(T));
    }
};
