#include "function_patches.h"
#include "memory_mapping.h"
#include <coreinit/memheap.h>

DECL_FUNCTION(uint32_t, KiEffectiveToPhysical, uint32_t address_space, uint32_t virtual_address) {
    uint32_t result = real_KiEffectiveToPhysical(address_space, virtual_address);
    if (result == 0) {
        return MemoryMapping_EffectiveToPhysical(virtual_address);
    }
    return result;
}


DECL_FUNCTION(int32_t, KiValidateUserDataRange, uint32_t address, uint32_t size) {
    if ((address >= 0x00800000 && address < 0x01000000) || (address & 0xF0000000) == (MEMORY_START_BASE & 0xF0000000)) {
        return 1;
    }

    return real_KiValidateUserDataRange(address, size);
}

DECL_FUNCTION(int32_t, KiValidateUserCodeRange, uint32_t address, uint32_t size) {
    if ((address >= 0x00800000 && address < 0x01000000) || (address & 0xF0000000) == (MEMORY_START_BASE & 0xF0000000)) {
        return 1;
    }

    return real_KiValidateUserCodeRange(address, size);
}

DECL_FUNCTION(int32_t, sCheckDataRange, uint32_t address, uint32_t max_data_size) {
    if ((address >= 0x00800000 && address < 0x01000000) || (address & 0xF0000000) == (MEMORY_START_BASE & 0xF0000000)) {
        return 1;
    }

    return real_sCheckDataRange(address, max_data_size);
}

DECL_FUNCTION(uint32_t, KiPhysicalToEffectiveCached, uint32_t address_space, uint32_t physical_address) {
    uint32_t result = real_KiPhysicalToEffectiveCached(address_space, physical_address);
    if (result == 0) {
        return MemoryMapping_PhysicalToEffective(physical_address);
    }
    return result;
}

DECL_FUNCTION(uint32_t, KiPhysicalToEffectiveUncached, uint32_t address_space, uint32_t physical_address) {
    uint32_t result = real_KiPhysicalToEffectiveUncached(address_space, physical_address);
    if (result == 0) {
        return MemoryMapping_PhysicalToEffective(physical_address);
    }
    return result;
}

DECL_FUNCTION(uint32_t, IPCKDriver_ValidatePhysicalAddress, uint32_t request, uint32_t physical_address, uint32_t size) {
    uint32_t result = MemoryMapping_PhysicalToEffective(physical_address) > 0;
    if (result) {
        return result;
    }

    return real_IPCKDriver_ValidatePhysicalAddress(request, physical_address, size);
}

DECL_FUNCTION(uint32_t, KiIsEffectiveRangeValid, uint32_t address_space, uint32_t virtual_address, uint32_t size) {
    uint32_t result = real_KiIsEffectiveRangeValid(address_space, virtual_address, size);
    if (result == 0) {
        result = MemoryMapping_EffectiveToPhysical(virtual_address) > 0;
    }
    return result;
}

// clang-format off
#define k_memcpy ((void(*)(void *, void *, uint32_t))(0xfff09e44))
// clang-format on

DECL_FUNCTION(uint32_t, KiGetOrPutUserData, void *src, uint32_t size, void *dst, bool is_read) {
    if (real_KiGetOrPutUserData(src, size, dst, is_read)) {
        return 1;
    }

    // check if the src (src is the destication for writes) buffer is valid
    if (MemoryMapping_EffectiveToPhysical((uint32_t) src) == 0) {
        return 0;
    }

    if (is_read) {
        k_memcpy(dst, src, size);
    } else if (!is_read && MemoryMapping_EffectiveToPhysical((uint32_t) src) > 0) {
        // src and dst are swapped here
        k_memcpy(src, dst, size);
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
    if (((uint32_t) ptr >= 0x00800000 && (uint32_t) ptr < 0x01000000) || ((uint32_t) ptr & 0xF0000000) == (MEMORY_START_BASE & 0xF0000000)) {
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