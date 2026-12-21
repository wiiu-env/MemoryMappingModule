#pragma once

#include <coreinit/debug.h>
#include <coreinit/memorymap.h>

#include <cstdint>

// OSFatal if there is no physical address. Does not work for this module's own memory, Cafe OS doesn't know that mapping.
inline uint32_t ToPhysical(const void *ptr) {
    const uint32_t physical = OSEffectiveToPhysical(reinterpret_cast<uint32_t>(ptr));
    if (physical == 0) {
        OSFatal("homebrew_memorymapping: Failed to get a physical address");
    }
    return physical;
}
