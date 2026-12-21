#include "memory_mapping.h"
#include "globals.h"
#include "logger.h"

#include <kernel/kernel.h>

#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/memexpheap.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>

#include <cstring>
#include <span>
#include <vector>

namespace {
    // Active regions we can use for memory mapping
    std::array<MappedRegion, MAPPED_REGION_COUNT> active_regions_storage{};
    size_t active_region_count = 0;

    std::span<const MappedRegion> ActiveRegions() {
        return {active_regions_storage.data(), active_region_count};
    }

    // ---- Running code on all three cores ----

    // Runs entry(argc, argv) once on every core, one after another (core 2, 1, 0). Thread and stack come from the default
    // heap through the function pointers in globals.h, our own heaps don't exist yet.
    void RunThreadOnAllCores(OSThreadEntryPointFn entry, int argc, void *argv, uint32_t stack_size) {
        auto *thread = static_cast<OSThread *>(gMEMAllocFromDefaultHeapExForThreads(sizeof(OSThread), 0x10));
        auto *stack  = static_cast<uint8_t *>(gMEMAllocFromDefaultHeapExForThreads(stack_size, 0x20));
        if (thread == nullptr || stack == nullptr) {
            OSFatal("homebrew_memorymapping: Failed to allocate a thread");
        }

        for (auto affinity : {OS_THREAD_ATTRIB_AFFINITY_CPU2, OS_THREAD_ATTRIB_AFFINITY_CPU1, OS_THREAD_ATTRIB_AFFINITY_CPU0}) {
            *thread = {};
            memset(stack, 0, stack_size);
            if (!OSCreateThread(thread, entry, argc, argv, stack + stack_size, stack_size, 16, affinity)) {
                OSFatal("homebrew_memorymapping: Failed to create a thread");
            }
            OSResumeThread(thread);
            OSJoinThread(thread, nullptr);
        }

        // Some games (e.g. Minecraft) expect the default heap to be empty, leave nothing behind.
        memset(stack, 0, stack_size);
        gMEMFreeToDefaultHeapForThreads(stack);
        memset(thread, 0, sizeof(OSThread));
        gMEMFreeToDefaultHeapForThreads(thread);
    }

    // ---- BAT setup ----

    void KernelWriteU32(uint32_t address, uint32_t value) {
        ICInvalidateRange(&value, 4);
        DCFlushRange(&value, 4);

        auto dst = (uint32_t) OSEffectiveToPhysical(address);
        auto src = (uint32_t) OSEffectiveToPhysical((uint32_t) &value);

        KernelCopyData(dst, src, 4);

        DCFlushRange((void *) address, 4);
        ICInvalidateRange((void *) address, 4);
    }

    void KernelWrite(uint32_t address, const void *data, uint32_t length) {
        // This is a hacky workaround, but currently it only works this way. ("data" is always on the stack, so maybe a problem with mapping values from the JIT area?)
        // further testing required.
        for (uint32_t i = 0; i < length; i += 4) {
            KernelWriteU32(address + i, *(uint32_t *) (((uint32_t) data) + i));
        }
    }

    // Sets IBAT4 and DBAT5: BAT_EFFECTIVE_START => BAT_REGION (read/write, user/supervisor), for us and the kernel.
    //   sync; eieio; isync
    //   mtspr IBAT4U/IBAT4L (560/561), mtspr DBAT5U/DBAT5L (570/571)
    //   eieio; isync; blr
    constexpr uint32_t SETUP_BATS_CODE[] = {
            0x7c0004ac,
            0x7c0006ac,
            0x4c00012c,
            0x3d400000 | (BAT_UPPER >> 16),    // lis r10, BAT_UPPER@h
            0x614a0000 | (BAT_UPPER & 0xFFFF), // ori r10, r10, BAT_UPPER@l
            0x7d508ba6,
            0x3d200000 | (BAT_LOWER >> 16),    // lis r9, BAT_LOWER@h
            0x61290000 | (BAT_LOWER & 0xFFFF), // ori r9, r9, BAT_LOWER@l
            0x7d318ba6,
            0x7d5a8ba6,
            0x7d3b8ba6,
            0x7c0006ac,
            0x4c00012c,
            0x4e800020,
    };

    // The code must be executable on all 3 cores; it is copied there and the original content restored afterwards.
    constexpr uint32_t EXECUTABLE_SCRATCH_ADDRESS = 0x017FF000;
    constexpr uint32_t SETUP_BATS_ADDRESS         = EXECUTABLE_SCRATCH_ADDRESS;

    // Implementation of syscall 0x51: sets the valid bits of IBAT0/DBAT0, then jumps to SETUP_BATS_CODE.
    constexpr uint32_t SYSCALL_0x51_CODE[] = {
            0x7c7082a6,                                 // mfspr r3, 528
            0x60630003,                                 // ori r3, r3, 0x03
            0x7c7083a6,                                 // mtspr 528, r3
            0x7c7282a6,                                 // mfspr r3, 530
            0x60630003,                                 // ori r3, r3, 0x03
            0x7c7283a6,                                 // mtspr 530, r3
            0x7c0006ac,                                 // eieio
            0x4c00012c,                                 // isync
            0x3c600000 | (SETUP_BATS_ADDRESS >> 16),    // lis r3, SETUP_BATS_ADDRESS@h
            0x60630000 | (SETUP_BATS_ADDRESS & 0xFFFF), // ori r3, r3, SETUP_BATS_ADDRESS@l
            0x7c6903a6,                                 // mtctr r3
            0x4e800420,                                 // bctr
    };
    constexpr uint32_t SYSCALL_0x51_ADDRESS = SETUP_BATS_ADDRESS + sizeof(SETUP_BATS_CODE);

    // Thread entry that calls syscall 0x51.
    constexpr uint32_t CALL_SYSCALL_0x51_CODE[] = {
            0x38005100, // li r0, 0x5100
            0x44000002, // sc
            0x4e800020, // blr
    };
    constexpr uint32_t CALL_SYSCALL_0x51_ADDRESS = SYSCALL_0x51_ADDRESS + sizeof(SYSCALL_0x51_CODE);

    constexpr uint32_t EXECUTABLE_SCRATCH_SIZE = 0x74;
    static_assert(sizeof(SETUP_BATS_CODE) + sizeof(SYSCALL_0x51_CODE) + sizeof(CALL_SYSCALL_0x51_CODE) <= EXECUTABLE_SCRATCH_SIZE, "Not enough memory in backup buffer");

    void SetupIBAT4DBAT5OnAllCores() {
        uint8_t backup[EXECUTABLE_SCRATCH_SIZE];
        KernelWrite((uint32_t) backup, (void *) EXECUTABLE_SCRATCH_ADDRESS, sizeof(backup));

        KernelWrite(SETUP_BATS_ADDRESS, SETUP_BATS_CODE, sizeof(SETUP_BATS_CODE));
        KernelWrite(SYSCALL_0x51_ADDRESS, SYSCALL_0x51_CODE, sizeof(SYSCALL_0x51_CODE));
        KernelWrite(CALL_SYSCALL_0x51_ADDRESS, CALL_SYSCALL_0x51_CODE, sizeof(CALL_SYSCALL_0x51_CODE));

        // Use an unused syscall slot.
        KernelPatchSyscall(0x51, SYSCALL_0x51_ADDRESS);

        RunThreadOnAllCores(reinterpret_cast<OSThreadEntryPointFn>(CALL_SYSCALL_0x51_ADDRESS), 0, nullptr, 0x200);

        KernelWrite(EXECUTABLE_SCRATCH_ADDRESS, backup, sizeof(backup));
        DCFlushRange((void *) EXECUTABLE_SCRATCH_ADDRESS, sizeof(backup));
    }

    // ---- Kernel patches and segment registers ----

    int WriteKernelNOPs(int /* argc */, void * /* arg */) {
        DEBUG_FUNCTION_LINE_VERBOSE("Writing kernel NOPs on core %d", OSGetThreadAffinity(OSGetCurrentThread()) / 2);

        // Patch out any writes to SR
        constexpr uint32_t sr = MEMORY_START_BASE >> 28;
        KernelNOPAtPhysicalAddress(0xfff1d734 + 0x4 * sr);
        if (sr < 7) {
            KernelNOPAtPhysicalAddress(0xfff1d604 + 0x4 * sr);
        } else {
            KernelNOPAtPhysicalAddress(0xfff1d648 + 0x4 * (sr - 7));
        }
        KernelNOPAtPhysicalAddress(0xffe00618 + 0x4 * sr);

        // nop out branches to app panic 0x17
        KernelNOPAtPhysicalAddress(0xfff01db0);
        KernelNOPAtPhysicalAddress(0xfff01e90);
        KernelNOPAtPhysicalAddress(0xfff01ea0);
        KernelNOPAtPhysicalAddress(0xfff01ea4);

        // nop out branches to app panic 0x12
        KernelNOPAtPhysicalAddress(0xfff01a00);
        KernelNOPAtPhysicalAddress(0xfff01b68);
        KernelNOPAtPhysicalAddress(0xfff01b70);
        KernelNOPAtPhysicalAddress(0xfff01b7c);
        KernelNOPAtPhysicalAddress(0xfff01b80);

        // nop out branches to app panic 0x16
        KernelNOPAtPhysicalAddress(0xfff0db24);
        KernelNOPAtPhysicalAddress(0xfff0dbb4);
        KernelNOPAtPhysicalAddress(0xfff0dbbc);
        KernelNOPAtPhysicalAddress(0xfff0dbc8);
        KernelNOPAtPhysicalAddress(0xfff0dbcc);

        // nop out branches to app panic 0x14
        KernelNOPAtPhysicalAddress(0xfff01cfc);
        KernelNOPAtPhysicalAddress(0xfff01d4c);
        KernelNOPAtPhysicalAddress(0xfff01d54);
        KernelNOPAtPhysicalAddress(0xfff01d60);
        KernelNOPAtPhysicalAddress(0xfff01d64);

        return 0;
    }

    int WriteSegmentRegisters(int /* argc */, void *arg) {
        auto *table = (sr_table_t *) arg;
        DEBUG_FUNCTION_LINE_VERBOSE("Writing segment register to core %d", OSGetThreadAffinity(OSGetCurrentThread()) / 2);

        DCFlushRange(table, sizeof(sr_table_t));
        KernelWriteSRs(table);
        return 0;
    }

    // ---- Page table ----

    // Based on code from dimok. Thanks! PTE format: https://www.nxp.com/docs/en/application-note/AN2794.pdf page 5.
    // Writes the PTEs of the region into page_table, a copy of the page table.
    bool MapRegion(const MappedRegion &region, const sr_table_t &sr_table, uint32_t *page_table) {
        uint32_t htab_mask = sr_table.sdr1 & 0x1FF;

        for (uint32_t offset = 0; offset < region.physical.size(); offset += PAGE_SIZE) {
            uint32_t ea   = region.effective.start + offset;
            uint32_t vsid = sr_table.value[ea >> 28] & 0x00FFFFFF;

            constexpr uint32_t V    = 1;
            constexpr uint32_t RC   = 3;
            constexpr uint32_t WIMG = 0x02;
            constexpr uint32_t PP   = 0x02;
            uint32_t rpn            = (region.physical.start + offset) >> 12;
            uint32_t page_index     = (ea >> PAGE_INDEX_SHIFT) & PAGE_INDEX_MASK;
            uint32_t api            = (ea >> 22) & 0x3F;

            uint32_t ptel = (rpn << 12) | (RC << 7) | (WIMG << 3) | PP;

            // Use a free slot (7 down to 1) of the primary PTE group, else of the secondary one (H = 1, hash complemented).
            uint32_t primary_hash = (vsid & 0x7FFFF) ^ page_index;
            bool mapped           = false;
            for (uint32_t h = 0; h < 2 && !mapped; h++) {
                uint32_t hash        = h == 0 ? primary_hash : ~primary_hash;
                uint32_t pteg_offset = (((hash >> 10) & htab_mask) << 16) | ((hash & 0x3FF) << 6);
                for (uint32_t slot = 7; slot > 0; slot--) {
                    uint32_t index = (pteg_offset + slot * 8) / 4;
                    if (page_table[index] == 0) {
                        page_table[index]     = (V << 31) | (vsid << 7) | (h << 6) | api;
                        page_table[index + 1] = ptel;
                        mapped                = true;
                        break;
                    }
                }
            }
            if (!mapped) {
                DEBUG_FUNCTION_LINE_ERR("No free PTE for %08X", ea);
                return false;
            }
        }
        return true;
    }

    // ---- Heap checks ----

    constexpr uint16_t EXP_HEAP_USED_TAG = 0x5544; // 'UD'
    constexpr uint16_t EXP_HEAP_FREE_TAG = 0x4652; // 'FR'

    bool CheckMemExpHeapBlock(MEMExpHeap *heap, MEMExpHeapBlockList *list, uint16_t tag, const char *list_name, uint32_t &total_size) {
        MEMExpHeapBlock *prev_block = nullptr;
        for (auto *cur = list->head; cur != nullptr; cur = cur->next) {
            if (cur->prev != prev_block) {
                DEBUG_FUNCTION_LINE_ERR("[Exp Heap Check] \"%s\" prev is invalid. expected %08X actual %08X", list_name, (uint32_t) prev_block, (uint32_t) cur->prev);
                return false;
            }
            if (cur < heap->header.dataStart || cur > heap->header.dataEnd || ((uint32_t) cur + sizeof(MEMExpHeapBlock) + cur->blockSize) > (uint32_t) heap->header.dataEnd) {
                DEBUG_FUNCTION_LINE_ERR("[Exp Heap Check] Block is not inside heap. block: %08X size %d; heap start %08X heap end %08X", (uint32_t) cur,
                                        sizeof(MEMExpHeapBlock) + cur->blockSize, (uint32_t) heap->header.dataStart, (uint32_t) heap->header.dataEnd);
                return false;
            }
            if (cur->tag != tag) {
                DEBUG_FUNCTION_LINE_ERR("[Exp Heap Check] Invalid block tag expected %04X, actual %04X", tag, cur->tag);
                return false;
            }

            total_size += cur->blockSize + (cur->attribs >> 8 & 0x7fffff) + sizeof(MEMExpHeapBlock);
            prev_block = cur;
        }
        if (prev_block != list->tail) {
            DEBUG_FUNCTION_LINE_ERR("[Exp Heap Check] \"%s\" tail is unexpected! expected %08X, actual %08X", list_name, (uint32_t) list->tail, (uint32_t) prev_block);
            return false;
        }
        return true;
    }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
    bool CheckMemExpHeapLocked(MEMExpHeap *heap) {
        uint32_t total_size = 0;
        if (!CheckMemExpHeapBlock(heap, &heap->usedList, EXP_HEAP_USED_TAG, "used", total_size) ||
            !CheckMemExpHeapBlock(heap, &heap->freeList, EXP_HEAP_FREE_TAG, "free", total_size)) {
            return false;
        }

        if (total_size != (uint32_t) heap->header.dataEnd - (uint32_t) heap->header.dataStart) {
            DEBUG_FUNCTION_LINE_ERR("[Exp Heap Check] heap size is unexpected! expected %08X, actual %08X", (uint32_t) heap->header.dataEnd - (uint32_t) heap->header.dataStart, total_size);
            return false;
        }
        return true;
    }

    bool CheckMemExpHeap(MEMExpHeap *heap) {
        OSMemoryBarrier();
        if (heap->header.tag != MEM_EXPANDED_HEAP_TAG) {
            DEBUG_FUNCTION_LINE_ERR("[Exp Heap Check] Invalid heap handle. - %08X", heap->header.tag);
            return false;
        }

        bool use_lock = (heap->header.flags & MEM_HEAP_FLAG_USE_LOCK) != 0;
        if (use_lock) {
            OSUninterruptibleSpinLock_Acquire(&heap->header.lock);
        }
        bool result = CheckMemExpHeapLocked(heap);
        if (use_lock) {
            OSUninterruptibleSpinLock_Release(&heap->header.lock);
        }
        return result;
    }
#pragma GCC diagnostic pop

    void *AllocFromRegions(uint32_t size, int32_t align, bool video_only) {
        uint32_t align_abs  = align < 0 ? -align : align;
        uint32_t alloc_size = align_abs > 0 ? (size + align_abs - 1) & ~(align_abs - 1) : size;

        void *result = nullptr;
        for (const auto &region : ActiveRegions()) {
            if (video_only && !region.is_video) {
                continue;
            }
            result = MEMAllocFromExpHeapEx((MEMHeapHandle) region.effective.start, alloc_size, align);
            if (result != nullptr) {
                break;
            }
        }
        OSMemoryBarrier();
        return result;
    }

    MEMHeapHandle FindHeapContainingBlock(MEMMemoryList *list, void *block) {
        using FindHeapContainingBlockFn = MEMHeapHandle (*)(MEMMemoryList *, void *);
        return reinterpret_cast<FindHeapContainingBlockFn>(0x101C400 + 0x2f2d8)(list, block);
    }
} // namespace

size_t MemoryMapping_SetActiveRegions(const MappedRegionMask claimed) {
    active_regions_storage = {};
    active_region_count    = 0;

    for (size_t i = 0; i < MAPPED_REGION_COUNT; i++) {
        const auto &candidate = MAPPED_REGIONS_CANDIDATES[i];
        if (claimed.test(i)) {
            active_regions_storage[active_region_count++] = candidate;
        } else {
            DEBUG_FUNCTION_LINE_WARN("Not using memory region %zu: %08X-%08X (phys %08X-%08X)",
                                     i,
                                     candidate.effective.start, candidate.effective.end,
                                     candidate.physical.start, candidate.physical.end);
        }
    }
    return active_region_count;
}

void MemoryMapping_SetupMemoryMapping() {
    // We need to make sure that with have full access to the BAT_REGION_EFFECTIVE.start-BAT_REGION_EFFECTIVE.end region on all 3 cores.
    SetupIBAT4DBAT5OnAllCores();

    // Override all writes to SR8 with nops and some memory region checks inside the kernel.
    RunThreadOnAllCores(WriteKernelNOPs, 0, nullptr, 0x8000);

    // The page table is too big for the stack, work on a copy in the default heap.
    constexpr uint32_t PAGE_TABLE_SIZE = sizeof(uint32_t) * 0x8000;
    auto *page_table                   = (uint32_t *) gMEMAllocFromDefaultHeapExForThreads(PAGE_TABLE_SIZE, 0x10);
    if (page_table == nullptr) {
        OSFatal("homebrew_memorymapping: Failed to allocate memory for the page table");
    }

    sr_table_t sr_table = {};
    KernelReadSRs(&sr_table);
    KernelReadPTE((uint32_t) page_table, PAGE_TABLE_SIZE);
    DCFlushRange(&sr_table, sizeof(sr_table));
    DCFlushRange(page_table, PAGE_TABLE_SIZE);

    // According to http://wiiubrew.org/wiki/Cafe_OS#Virtual_Memory_Map 0x80000000 is unmapped, so SR8 is unused
    // (it was set to 0x30FFFFFF). Its content (the VSID) was chosen arbitrarily.
    sr_table.value[MEMORY_START_BASE >> 28] = SEGMENT_UNIQUE_ID;
    DEBUG_FUNCTION_LINE_VERBOSE("Setting SR[%d] to %08X", MEMORY_START_BASE >> 28, SEGMENT_UNIQUE_ID);
    RunThreadOnAllCores(WriteSegmentRegisters, 1, &sr_table, 0x8000);

    for (const auto &region : ActiveRegions()) {
        DEBUG_FUNCTION_LINE_VERBOSE("Mapping %08X-%08X => %08X-%08X", region.effective.start, region.effective.end, region.physical.start, region.physical.end);
        if (!MapRegion(region, sr_table, page_table)) {
            DEBUG_FUNCTION_LINE_ERR("Failed to map %08X-%08X", region.effective.start, region.effective.end);
            break;
        }
    }

    DCFlushRange(page_table, PAGE_TABLE_SIZE);
    KernelWritePTE((uint32_t) page_table, PAGE_TABLE_SIZE);

    // Some games (e.g. Minecraft) expect the default heap to be empty, leave nothing behind.
    memset(page_table, 0, PAGE_TABLE_SIZE);
    gMEMFreeToDefaultHeapForThreads(page_table);
}

void MemoryMapping_CreateHeaps() {
    for (const auto &region : ActiveRegions()) {
        auto *address = (void *) region.effective.start;
        uint32_t size = region.effective.end - region.effective.start;

        memset(address, 0, size);
        // Everything else relies on the heap handle being the start address of the region.
        if (MEMCreateExpHeapEx(address, size, MEM_HEAP_FLAG_USE_LOCK) != (MEMHeapHandle) address) {
            OSFatal("homebrew_memorymapping: Failed to create a heap");
        }
        DEBUG_FUNCTION_LINE("Created heap @%08X, size %d KiB", region.effective.start, size / 1024);
    }
}

void MemoryMapping_CheckHeaps() {
    for (const auto &region : ActiveRegions()) {
        if (!CheckMemExpHeap((MEMExpHeap *) region.effective.start)) {
            DEBUG_FUNCTION_LINE_ERR("MemoryMapping heap %08X is corrupted.", region.effective.start);
#ifdef DEBUG
            OSFatal("homebrew_memorymapping: Heap is corrupted");
#endif
        }
    }
}

void *MemoryMapping_Alloc(uint32_t size, int32_t align) {
    return AllocFromRegions(size, align, false);
}

void *MemoryMapping_AllocVideoMemory(uint32_t size, int32_t align) {
    return AllocFromRegions(size, align, true);
}

void MemoryMapping_Free(void *ptr) {
    if (ptr == nullptr) {
        return;
    }
    for (const auto &region : ActiveRegions()) {
        if (region.containsEffective((uint32_t) ptr)) {
            MEMFreeToExpHeap((MEMHeapHandle) region.effective.start, ptr);
            break;
        }
    }
    OSMemoryBarrier();
}

MEMHeapHandle MemoryMapping_FindContainHeap(void *block) {
    for (const auto &region : ActiveRegions()) {
        auto *heap = (MEMExpHeap *) region.effective.start;
        if (block >= heap->header.dataStart && block < heap->header.dataEnd) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
            auto child = FindHeapContainingBlock(&heap->header.list, block);
#pragma GCC diagnostic pop
            return child ? child : (MEMHeapHandle) heap;
        }
    }
    return nullptr;
}

uint32_t MemoryMapping_EffectiveToPhysical(uint32_t address) {
    if (address >= BAT_REGION_EFFECTIVE.start && address < BAT_REGION_EFFECTIVE.end) {
        return address - BAT_REGION_EFFECTIVE.start + BAT_REGION_PHYSICAL.start;
    }
    for (const auto &region : ActiveRegions()) {
        if (region.containsEffective(address)) {
            return address - region.effective.start + region.physical.start;
        }
    }
    return 0;
}

uint32_t MemoryMapping_PhysicalToEffective(const uint32_t address) {
    if (address >= BAT_REGION_PHYSICAL.start && address < BAT_REGION_PHYSICAL.end) {
        return address - BAT_REGION_PHYSICAL.start + BAT_REGION_EFFECTIVE.start;
    }
    for (const auto &region : ActiveRegions()) {
        if (address >= region.physical.start && address < region.physical.end) {
            return address - region.physical.start + region.effective.start;
        }
    }
    return 0;
}

bool MemoryMapping_IsMappedEffectiveRange(uint32_t address, uint32_t size) {
    if (size == 0) {
        size = 1;
    }
    const uint32_t end = address + size; // exclusive
    if (end <= address) {
        return false; // wraps around
    }
    if (BAT_REGION_EFFECTIVE.contains(address, end)) {
        return true;
    }

    // The active regions are sorted by effective address. A range may continue into the next region only if that
    // one starts exactly where the current one ends (a region that is not mapped leaves a hole).
    uint32_t cur = address;
    for (const auto &region : ActiveRegions()) {
        if (!region.effective.contains(cur)) {
            continue;
        }
        if (end <= region.effective.end) {
            return true;
        }
        cur = region.effective.end;
    }
    return false;
}

bool MemoryMapping_IsMappedPhysicalRange(uint32_t address, uint32_t size) {
    if (size == 0) {
        size = 1;
    }
    const uint32_t end = address + size; // exclusive
    if (end <= address) {
        return false; // wraps around
    }
    if (BAT_REGION_PHYSICAL.contains(address, end)) {
        return true;
    }
    for (const auto &region : ActiveRegions()) {
        if (region.physical.contains(address, end)) {
            return true;
        }
    }
    return false;
}

uint32_t MemoryMapping_GetAllocatableSize() {
    return MemoryMapping_GetAllocatableSizeEx(4);
}

uint32_t MemoryMapping_GetAllocatableSizeEx(uint32_t align) {
    uint32_t res = 0;
    for (const auto &region : ActiveRegions()) {
        uint32_t curRes = MEMGetAllocatableSizeForExpHeapEx((MEMHeapHandle) region.effective.start, align);
        DEBUG_FUNCTION_LINE_VERBOSE("heap at %08X MEMGetAllocatableSizeForExpHeapEx: %d KiB", region.effective.start, curRes / 1024);
        if (curRes > res) {
            res = curRes;
        }
    }
    return res;
}

uint32_t MemoryMapping_GetFreeSpace() {
    uint32_t res = 0;
    for (const auto &region : ActiveRegions()) {
        uint32_t curRes = MEMGetTotalFreeSizeForExpHeap((MEMHeapHandle) region.effective.start);
        DEBUG_FUNCTION_LINE_VERBOSE("heap at %08X MEMGetTotalFreeSizeForExpHeap: %d KiB", region.effective.start, curRes / 1024);
        res += curRes;
    }
    return res;
}
