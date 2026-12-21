#include "function_patches.h"
#include "memory_mapping.h"
#include <coreinit/memheap.h>

DECL_FUNCTION(uint32_t, KiEffectiveToPhysical, uint32_t address_space, uint32_t virtual_address) {
    const uint32_t result = real_KiEffectiveToPhysical(address_space, virtual_address);
    if (result == 0) {
        return MemoryMapping_EffectiveToPhysical(virtual_address);
    }
    return result;
}

// The kernel checks the whole range [address, address + size) against the core's data area, so do we.
DECL_FUNCTION(int32_t, KiValidateUserDataRange, uint32_t address, uint32_t size) {
    if (MemoryMapping_IsMappedEffectiveRange(address, size)) {
        return 1;
    }

    return real_KiValidateUserDataRange(address, size);
}

DECL_FUNCTION(int32_t, KiValidateUserCodeRange, uint32_t address, uint32_t size) {
    if (MemoryMapping_IsMappedEffectiveRange(address, size)) {
        return 1;
    }

    return real_KiValidateUserCodeRange(address, size);
}

// Loader: max_data_size is the size of the data area, not of the buffer; the original checks only the start address.
DECL_FUNCTION(int32_t, sCheckDataRange, uint32_t address, uint32_t max_data_size) {
    if (MemoryMapping_IsMappedEffectiveRange(address, 1)) {
        return 1;
    }

    return real_sCheckDataRange(address, max_data_size);
}

DECL_FUNCTION(uint32_t, KiPhysicalToEffectiveCached, uint32_t address_space, uint32_t physical_address) {
    const uint32_t result = real_KiPhysicalToEffectiveCached(address_space, physical_address);
    if (result == 0) {
        return MemoryMapping_PhysicalToEffective(physical_address);
    }
    return result;
}

DECL_FUNCTION(uint32_t, KiPhysicalToEffectiveUncached, uint32_t address_space, uint32_t physical_address) {
    const uint32_t result = real_KiPhysicalToEffectiveUncached(address_space, physical_address);
    if (result == 0) {
        return MemoryMapping_PhysicalToEffective(physical_address);
    }
    return result;
}

// The IPC driver translates every buffer (ioctl in/out, each ioctlv vector, the vector array) with
// KiEffectiveToPhysical from its start address and then validates (physical address, size) here.
// The buffer must stay inside one physical region.
DECL_FUNCTION(uint32_t, IPCKDriver_ValidatePhysicalAddress, uint32_t request, uint32_t physical_address, uint32_t size) {
    if (MemoryMapping_IsMappedPhysicalRange(physical_address, size)) {
        return 1;
    }

    return real_IPCKDriver_ValidatePhysicalAddress(request, physical_address, size);
}

DECL_FUNCTION(uint32_t, KiIsEffectiveRangeValid, uint32_t address_space, uint32_t virtual_address, uint32_t size) {
    uint32_t result = real_KiIsEffectiveRangeValid(address_space, virtual_address, size);
    if (result == 0) {
        result = MemoryMapping_IsMappedEffectiveRange(virtual_address, size);
    }
    return result;
}

// clang-format off
#define k_memcpy ((void (*)(void *, void *, uint32_t))(0xfff09e44))
// clang-format on

// user_buffer is the user side for both directions: read copies user_buffer -> kernel_buffer, write copies
// kernel_buffer -> user_buffer. The whole user range must be mapped, the copy runs in kernel mode.
DECL_FUNCTION(uint32_t, KiGetOrPutUserData, void *user_buffer, uint32_t size, void *kernel_buffer, bool is_read) {
    if (real_KiGetOrPutUserData(user_buffer, size, kernel_buffer, is_read)) {
        return 1;
    }

    if (!MemoryMapping_IsMappedEffectiveRange((uint32_t) user_buffer, size)) {
        return 0;
    }

    if (is_read) {
        k_memcpy(kernel_buffer, user_buffer, size);
    } else {
        k_memcpy(user_buffer, kernel_buffer, size);
    }
    return 1;
}

DECL_FUNCTION(MEMHeapHandle, MEMFindContainHeap, void *block) {
    auto result = MemoryMapping_FindContainHeap(block);
    if (result == nullptr) {
        return real_MEMFindContainHeap(block);
    }

    return result;
}

DECL_FUNCTION(int32_t, LiValidateAddress, void *ptr,
              uint32_t size,
              uint32_t align_mask,
              int32_t error_code,
              void *min_addr,
              void *max_addr,
              const char *name) {
    // Returns 0 if valid, else error_code. The original also checks the alignment; a misaligned pointer or a
    // range that leaves our mapping goes to the original, which rejects it.
    if ((align_mask == 0 || ((uint32_t) ptr & align_mask) == 0) && MemoryMapping_IsMappedEffectiveRange((uint32_t) ptr, size)) {
        return 0;
    }

    return real_LiValidateAddress(ptr, size, align_mask, error_code, min_addr, max_addr, name);
}

// clang-format off
function_replacement_data_t function_replacements[] __attribute__((section(".data"))) = {
        REPLACE_FUNCTION_VIA_ADDRESS(LiValidateAddress,                     0x32008904, 0x01008904),
        REPLACE_FUNCTION_VIA_ADDRESS(sCheckDataRange,                       0x3200cf60, 0x0100cf60),
        REPLACE_FUNCTION_VIA_ADDRESS(KiEffectiveToPhysical,                 0xffee0aac, 0xffee0aac),
        REPLACE_FUNCTION_VIA_ADDRESS(KiPhysicalToEffectiveCached,           0xffee0a3c, 0xffee0a3c),
        REPLACE_FUNCTION_VIA_ADDRESS(KiPhysicalToEffectiveUncached,         0xffee0a80, 0xffee0a80),
        REPLACE_FUNCTION_VIA_ADDRESS(KiIsEffectiveRangeValid,               0xffee0d6c, 0xffee0d6c),
        REPLACE_FUNCTION_VIA_ADDRESS(IPCKDriver_ValidatePhysicalAddress,    0xfff0cb5c, 0xfff0cb5c),
        REPLACE_FUNCTION_VIA_ADDRESS(KiValidateUserDataRange,               0xffee10cc, 0xffee10cc),
        REPLACE_FUNCTION_VIA_ADDRESS(KiValidateUserCodeRange,               0xffee1074, 0xffee1074),
        REPLACE_FUNCTION_VIA_ADDRESS(KiGetOrPutUserData,                    0xffee0794, 0xffee0794),
        REPLACE_FUNCTION(MEMFindContainHeap,                                LIBRARY_COREINIT, MEMFindContainHeap),
};
// clang-format on

uint32_t function_replacements_size __attribute__((section(".data"))) = sizeof(function_replacements) / sizeof(function_replacement_data_t);