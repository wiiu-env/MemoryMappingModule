#include "memory_mapping.h"
#include "globals.h"
#include "logger.h"
#include "supervisor.h"
#include "thread_utils.h"

#include <kernel/kernel.h>

#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/memexpheap.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>

#include <array>
#include <cstring>
#include <span>

namespace {
    // Active regions we can use for memory mapping
    std::array<MappedRegion, MAPPED_REGION_COUNT> active_regions_storage{};
    size_t active_region_count = 0;

    std::span<const MappedRegion> ActiveRegions() {
        return {active_regions_storage.data(), active_region_count};
    }

    // ---- Kernel patches ----

    constexpr KernelPatch Nop(uint32_t address) {
        return {address, 0x60000000};
    }

    // "b target" at address, relative branch without link.
    constexpr KernelPatch BranchTo(uint32_t address, uint32_t target) {
        return {address, 0x48000000 | ((target - address) & 0x03FFFFFC)};
    }

    constexpr KernelPatch SkipInstructions(uint32_t address, uint32_t count) {
        return BranchTo(address, address + count * 4);
    }

    constexpr uint32_t SR_INDEX = MEMORY_START_BASE >> 28;
    // The three writes below follow this pattern for SR0 to SR14; SR15 is not supported yet
    static_assert(SR_INDEX < 15, "the segment register patches only cover SR0 to SR14");

    constexpr KernelPatch KERNEL_PATCHES[] = {
            // The only three writes of the kernel to our segment register.
            Nop(0xfff1d734 + 0x4 * SR_INDEX),
            Nop(SR_INDEX < 7 ? 0xfff1d604 + 0x4 * SR_INDEX : 0xfff1d648 + 0x4 * (SR_INDEX - 7)),
            Nop(0xffe00618 + 0x4 * SR_INDEX),

            // These functions take an OSContext and panic the app if its 0x320 bytes are neither in the data area of
            // the process nor in the overlay area. A context in our mapped memory is in neither.
            // Each check starts with "blt <panic>; bgt cr1, <panic>"; skipping these two skips all of it.
            SkipInstructions(0xfff01a00, 2), // KiUpdateCoretime 0xFFF019E0 (syscall 0x06 UpdateCoreTime), app panic 0x12
            SkipInstructions(0xfff01bc4, 2), // fast call 0xA 0xFFF01BA0, sets the current context 0xFFFFFFEC, app panic 0x0F
            SkipInstructions(0xfff01c44, 2), // fast call 0xB 0xFFF01C20, compares and sets the current context, app panic 0x0F
            SkipInstructions(0xfff01cfc, 2), // fast call 6 FC06_LoadContext 0xFFF01CE0, app panic 0x14
            SkipInstructions(0xfff01db0, 2), // fast call 8 0xFFF01D80, switches to a context, app panic 0x17
            SkipInstructions(0xfff0db24, 2), // KeDeferLoadContext 0xFFF0DB00 (syscall 0x44), app panic 0x16
            SkipInstructions(0xfff0dc0c, 2), // KeDeferYieldCore 0xFFF0DBE0 (syscall 0x2C ProcYield), app panic 0x15
    };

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
    SetIBAT4DBAT5OnAllCores(BAT_UPPER, BAT_LOWER);

    // Patch out the writes to our segment register and the context range checks inside the kernel.
    WriteKernelInstructions(KERNEL_PATCHES);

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
