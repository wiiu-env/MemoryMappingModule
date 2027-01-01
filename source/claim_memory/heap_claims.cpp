#include "heap_claims.h"
#include "foreign_exp_heap.h"
#include "foreign_sead_heap.h"
#include "foreign_tiny_heap.h"
#include "logger.h"
#include "memory_mapping.h"

#include <algorithm>
#include <array>
#include <cstdint>

// We map physical memory that belongs to other processes, but is free in their heaps. Before it is mapped, every
// region has to be claimed: we edit the bookkeeping of the heap it comes from, so that the owner never uses this memory
// itself. The foreign_*_heap.cpp files explain how that works for each type of heap. For all of them:
//
// - Claiming returns true if the region is ours, also if it was already claimed with the same bounds before.
// - The heaps are not locked: the owner must not use its heap at the same time.
// - A claim is never undone. After changing the bounds of a region, reboot the console.
//
// The regions are physical addresses (PA), the heaps only know the effective addresses (EA) of their process.
// ClaimRegion converts between them.

namespace {
    using MappedRegions = std::array<MappedRegion, MAPPED_REGION_COUNT>;

    // Where the memory of the owners is:         EA range                  PA start
    constexpr ForeignMemory ROOT_DATA({0x10000000, 0x12000000}, 0x30000000);
    constexpr ForeignMemory HOME_MENU_DATA({0x10000000, 0x18000000}, 0x28000000);
    constexpr ForeignMemory HOME_MENU_CODE({0x08000000, 0x10000000}, 0x28000000); // same PA as the data: code is at the top
    constexpr ForeignMemory LOADER_SHARED_READ({0xF8000000, 0xFB000000}, 0x18000000);
    constexpr ForeignMemory ERROR_DATA({0x10000000, 0x10E60000}, 0x33000000);

    // Where we search for the headers of the heaps. Only the header has to be in this range, not the whole heap.
    constexpr EARange ROOT_HEAP_SCAN       = {0x10000000, 0x12000000};
    constexpr EARange HOME_MENU_HEAP_SCAN  = {0x10000000, 0x12000000}; // 32 MB, a generous guess
    constexpr EARange HOME_MENU_CODE_SCAN  = {0x0FFF0000, 0x10000000}; // the last 64 KB of the code area
    constexpr EARange ERROR_HEAP_SCAN      = {0x10000000, 0x10E60000};
    constexpr uint32_t SEAD_HEAP_SCAN_SIZE = 0x100000; // the 1 MB below the region

    // This one is always at the same address, in the loader's globals.
    constexpr uint32_t LOADER_SHARED_READ_HEADER = 0xFA000000 + 0x18 + 0x830;
    constexpr EARange LOADER_SHARED_READ_DATA    = {0xF8000000, 0xFB000000}; // what this heap manages

    constexpr EARange ToEARange(const ForeignMemory &mem, const PhysicalRegion &region) {
        return {mem.ToEA(region.start), mem.ToEA(region.end)};
    }

    // Returns the part we have to cut off from the end of the owner's MEMExpHeap: from the start of its first region to the
    // end of its last one.
    //
    // Several regions can come from the same heap, e.g. the BAT region and heap 2 from the root.rpx heap. But a heap has
    // only one end, so we can't cut them off one by one: after the first cut, the heap doesn't contain the others anymore.
    constexpr PhysicalRegion GetHeapTailToClaim(const MemoryOwner owner, const PhysicalRegion &bat_region, const MappedRegions &mapped_regions) {
        uint32_t start = UINT32_MAX;
        uint32_t end   = 0;

        const auto include_if_owned = [&](const PhysicalRegion &region) {
            if (region.owner == owner) {
                start = std::min(start, region.start);
                end   = std::max(end, region.end);
            }
        };

        include_if_owned(bat_region);
        for (const auto &region : mapped_regions) {
            include_if_owned(region.physical);
        }
        return {{start, end}, owner};
    }

    // Claims `region` from its owner. For a MEMExpHeap, the first call claims all regions of the owner at once (see
    // GetHeapTailToClaim), the calls for its other regions find them already claimed.
    bool ClaimRegion(const PhysicalRegion &region, const PhysicalRegion &bat_region, const MappedRegions &mapped_regions) {
        switch (region.owner) {
            case MemoryOwner::RootHeap: {
                const auto &mem    = ROOT_DATA;
                const auto heap_ea = FindBiggestExpHeapInRange(mem, ROOT_HEAP_SCAN);
                if (!heap_ea) {
                    DEBUG_FUNCTION_LINE_ERR("root.rpx heap: not found");
                    return false;
                }
                const auto heap_tail = GetHeapTailToClaim(region.owner, bat_region, mapped_regions);
                return ClaimExpHeapTail("root.rpx heap", mem, heap_ea.value(), ToEARange(mem, heap_tail));
            }
            case MemoryOwner::HomeMenuHeap: {
                const auto &mem    = HOME_MENU_DATA;
                const auto heap_ea = FindBiggestExpHeapInRange(mem, HOME_MENU_HEAP_SCAN);
                if (!heap_ea) {
                    DEBUG_FUNCTION_LINE_ERR("HOME Menu heap: not found");
                    return false;
                }
                const auto heap_tail = GetHeapTailToClaim(region.owner, bat_region, mapped_regions);
                return ClaimExpHeapTail("HOME Menu heap", mem, heap_ea.value(), ToEARange(mem, heap_tail));
            }
            case MemoryOwner::HomeMenuSeadRemain: {
                const auto &mem       = HOME_MENU_DATA;
                const auto region_ea  = ToEARange(mem, region);
                const EARange scan_ea = {region_ea.start - SEAD_HEAP_SCAN_SIZE, region_ea.start};
                const auto heap       = SeadHeap::FindByName(mem, "Remain", scan_ea, region_ea);
                if (!heap) {
                    DEBUG_FUNCTION_LINE_ERR("HOME Menu sead heap: \"Remain\" not found");
                    return false;
                }
                return heap->Claim("HOME Menu sead heap", region_ea);
            }
            case MemoryOwner::HomeMenuCodeHeap: {
                const auto &mem = HOME_MENU_CODE;
                const auto heap = TinyHeap::FindHeapInRange(mem, HOME_MENU_CODE_SCAN);
                if (!heap) {
                    DEBUG_FUNCTION_LINE_ERR("HOME Menu code heap: not found");
                    return false;
                }
                return heap->Claim("HOME Menu code heap", ToEARange(mem, region));
            }
            case MemoryOwner::LoaderSharedReadHeap: {
                const auto &mem = LOADER_SHARED_READ;
                const auto heap = TinyHeap::OpenAt(mem, LOADER_SHARED_READ_HEADER, LOADER_SHARED_READ_DATA);
                if (!heap) {
                    DEBUG_FUNCTION_LINE_ERR("shared read heap: not found at %08X", LOADER_SHARED_READ_HEADER);
                    return false;
                }
                return heap->Claim("shared read heap", ToEARange(mem, region));
            }
            case MemoryOwner::ErrorHeap: {
                const auto &mem    = ERROR_DATA;
                const auto heap_ea = FindBiggestExpHeapInRange(mem, ERROR_HEAP_SCAN);
                if (!heap_ea) {
                    DEBUG_FUNCTION_LINE_ERR("error heap: not found");
                    return false;
                }
                const auto heap_tail = GetHeapTailToClaim(region.owner, bat_region, mapped_regions);
                return ClaimExpHeapTail("error heap", mem, heap_ea.value(), ToEARange(mem, heap_tail));
            }
        }
        return false;
    }
} // namespace

// The caller activates the claimed regions (MemoryMapping_SetActiveRegions).
ClaimedRegions MemoryMapping_ClaimHeaps() {
    ClaimedRegions result{};
    result.bat = ClaimRegion(BAT_REGION_PHYSICAL, BAT_REGION_PHYSICAL, MAPPED_REGIONS_CANDIDATES);
    for (size_t i = 0; i < MAPPED_REGION_COUNT; i++) {
        result.regions.set(i, ClaimRegion(MAPPED_REGIONS_CANDIDATES[i].physical, BAT_REGION_PHYSICAL, MAPPED_REGIONS_CANDIDATES));
    }
    return result;
}
