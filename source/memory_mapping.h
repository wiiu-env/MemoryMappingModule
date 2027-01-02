#pragma once

#include <coreinit/memheap.h>

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>

// Each physical region names the heap it is taken from; MemoryMapping_ClaimHeaps (heap_claims.cpp) marks
// it as allocated there before it is mapped, using exactly these values. The effective addresses of the
// heaps follow from the sizes. Owners measured on 5.5.x, the processes are loaded once at boot and stay resident.

constexpr uint32_t SEGMENT_UNIQUE_ID       = 0x00AABBCC; // VSID of SR8. Chosen arbitrary.
constexpr uint32_t PAGE_INDEX_SHIFT        = 32 - 15;    // 128 KB pages (Cafe OS runs the MMU in large page mode)
constexpr uint32_t PAGE_INDEX_MASK         = (1 << (28 - PAGE_INDEX_SHIFT)) - 1;
constexpr uint32_t PAGE_SIZE               = 1 << PAGE_INDEX_SHIFT;
constexpr uint32_t MEMORY_MAPPING_PTE_SLOT = 7; // Almost never used by the kernel, see PrimaryPageTableEntryAddress.

enum class MemoryOwner {
    HomeMenuCodeHeap,     // loader code heap (TinyHeap) of the HOME Menu process, top of its partition
    HomeMenuHeap,         // free tail of the default MEMExpHeap of the HOME Menu
    HomeMenuSeadRemain,   // sead::ExpHeap "Remain" of the HOME Menu (child of its sead RootHeap, a used block of the HOME Menu heap)
    RootHeap,             // free tail of the default MEMExpHeap of root.rpx
    LoaderSharedReadHeap, // free block of the loader's shared read heap (TinyHeap); reachable by the GPU
    ErrorHeap,            // free tail of the default MEMExpHeap of the error process
};

template<typename>
struct AddressRange {
    uint32_t start;
    uint32_t end;

    [[nodiscard]] constexpr uint32_t size() const { return end - start; }
    [[nodiscard]] constexpr bool contains(const uint32_t address) const { return address >= start && address < end; }
    [[nodiscard]] constexpr bool contains(const uint32_t range_start, const uint32_t range_end) const { return range_start >= start && range_end <= end; }
};

template<typename T>
struct AddressRangeWithOwner : AddressRange<T> {
    MemoryOwner owner;
};

using EffectiveRegion = AddressRange<struct EffectiveTag>;
using PhysicalRegion  = AddressRangeWithOwner<struct PhysicalTag>;

// IBAT4/DBAT5 map BAT_REGION_EFFECTIVE to BAT_REGION_PHYSICAL on all cores.
constexpr uint32_t BAT_REGION_EFFECTIVE_START  = 0x00800000;
constexpr PhysicalRegion BAT_REGION_PHYSICAL   = {0x30800000, 0x31000000, MemoryOwner::RootHeap}; // 8 MB
constexpr EffectiveRegion BAT_REGION_EFFECTIVE = {BAT_REGION_EFFECTIVE_START, BAT_REGION_EFFECTIVE_START + BAT_REGION_PHYSICAL.size()};
// BATU: BEPI | BL | Vs | Vp. BATL: BRPN | WIMG 0010 | PP 2 (read/write).
constexpr uint32_t BAT_UPPER = BAT_REGION_EFFECTIVE.start | (((BAT_REGION_PHYSICAL.size() >> 17) - 1) << 2) | 0x3;
constexpr uint32_t BAT_LOWER = BAT_REGION_PHYSICAL.start | (0x2 << 3) | 0x2;

// Heaps mapped one after another from MEMORY_START_BASE. Every heap is one physical region, so a
// buffer allocated from it is physically contiguous (needed for IPC/DMA).
constexpr PhysicalRegion HEAP_REGIONS[] = {
        {0x2E8C0000, 0x2FF80000, MemoryOwner::HomeMenuCodeHeap},   // heap 1, 23296 kB
        {0x31000000, 0x31E20000, MemoryOwner::RootHeap},           // heap 2, 14464 kB
        {0x2D8E0000, 0x2DFA0000, MemoryOwner::HomeMenuHeap},       // heap 3, 6912 kB
        {0x2D3C0000, 0x2D880000, MemoryOwner::HomeMenuSeadRemain}, // heap 4, 4864 kB
        {0x33A60000, 0x33E60000, MemoryOwner::ErrorHeap},          // heap 5, 4096 kB
};
constexpr size_t HEAP_COUNT = std::size(HEAP_REGIONS);

// By default the GPU can't reach the memory of the heaps above, so video memory comes from the loader's shared read heap
// (tracking at 0xFA000000 + 0x18 + 0x830). If we succeed to patch this limit, then the heaps are the fallback.
constexpr PhysicalRegion VIDEO_REGION = {0x1A020000, 0x1AE80000, MemoryOwner::LoaderSharedReadHeap}; // 14720 kB

constexpr uint32_t MEMORY_START_BASE       = 0x80000000; // SR8, unused by Cafe OS
constexpr uint32_t MEMORY_START_VIDEO_BASE = MEMORY_START_BASE + 0x08000000;

// One region mapped through the page table: [effective.start, effective.end) -> physical, one MEMExpHeap at effective.start.
struct MappedRegion {
    EffectiveRegion effective;
    PhysicalRegion physical;
    bool is_video;
};

constexpr size_t MAPPED_REGION_COUNT = HEAP_COUNT + 1; // the heaps, then the video region

using MappedRegionMask = std::bitset<MAPPED_REGION_COUNT>;

struct ClaimedRegions {
    bool bat = false;
    MappedRegionMask regions{};
};

constexpr std::array<MappedRegion, MAPPED_REGION_COUNT> MakeMappedRegionsCandidates() {
    std::array<MappedRegion, MAPPED_REGION_COUNT> regions = {};
    uint32_t ea                                           = MEMORY_START_BASE;
    for (size_t i = 0; i < HEAP_COUNT; i++) {
        regions[i] = {{ea, ea + HEAP_REGIONS[i].size()}, HEAP_REGIONS[i], false};
        ea += HEAP_REGIONS[i].size();
    }
    regions[HEAP_COUNT] = {{MEMORY_START_VIDEO_BASE, MEMORY_START_VIDEO_BASE + VIDEO_REGION.size()}, VIDEO_REGION, true};
    return regions;
}

// Sorted by effective address.
constexpr std::array<MappedRegion, MAPPED_REGION_COUNT> MAPPED_REGIONS_CANDIDATES = MakeMappedRegionsCandidates();

namespace MemoryMappingChecks {
    template<typename Tag>
    constexpr bool IsValid(const AddressRange<Tag> &r) {
        return r.start < r.end && (r.start % PAGE_SIZE) == 0 && (r.end % PAGE_SIZE) == 0;
    }

    template<typename Tag>
    constexpr bool Overlap(const AddressRange<Tag> &a, const AddressRange<Tag> &b) {
        return a.start < b.end && b.start < a.end;
    }

    // All mapped regions plus the BAT region, either the physical or the effective side.
    template<typename Range, typename Tag>
    constexpr std::array<AddressRange<Tag>, MAPPED_REGION_COUNT + 1> AllRegions(Range MappedRegion::*side, const AddressRange<Tag> &bat) {
        std::array<AddressRange<Tag>, MAPPED_REGION_COUNT + 1> all = {};
        for (size_t i = 0; i < MAPPED_REGION_COUNT; i++) {
            all[i] = MAPPED_REGIONS_CANDIDATES[i].*side;
        }
        all[MAPPED_REGION_COUNT] = bat;
        return all;
    }

    template<typename Tag, size_t N>
    constexpr bool AllValidAndDisjoint(const std::array<AddressRange<Tag>, N> &regions) {
        for (size_t i = 0; i < N; i++) {
            if (!IsValid(regions[i])) {
                return false;
            }
            for (size_t j = i + 1; j < N; j++) {
                if (Overlap(regions[i], regions[j])) {
                    return false;
                }
            }
        }
        return true;
    }
} // namespace MemoryMappingChecks

static_assert(MemoryMappingChecks::AllValidAndDisjoint(MemoryMappingChecks::AllRegions(&MappedRegion::physical, BAT_REGION_PHYSICAL)),
              "physical regions must be 128 KB aligned and must not overlap");
static_assert(MemoryMappingChecks::AllValidAndDisjoint(MemoryMappingChecks::AllRegions(&MappedRegion::effective, BAT_REGION_EFFECTIVE)),
              "effective regions must be 128 KB aligned and must not overlap");

static_assert((BAT_REGION_PHYSICAL.size() & (BAT_REGION_PHYSICAL.size() - 1)) == 0 && BAT_REGION_PHYSICAL.size() >= 0x20000, "BAT size must be a power of two >= 128 KB");
static_assert((BAT_REGION_PHYSICAL.start % BAT_REGION_PHYSICAL.size()) == 0 && (BAT_REGION_EFFECTIVE_START % BAT_REGION_PHYSICAL.size()) == 0, "BAT must be aligned to its size");
static_assert(MAPPED_REGIONS_CANDIDATES[HEAP_COUNT].effective.end <= MEMORY_START_BASE + 0x10000000, "video area leaves segment 8");

size_t MemoryMapping_SetActiveRegions(MappedRegionMask claimed);

// Sets up the BAT, segment register 8 and the page table entries of the active regions. A region that can't
// be mapped is logged and dropped from the active regions. Returns the number of mapped regions.
size_t MemoryMapping_SetupMemoryMapping();

void MemoryMapping_CreateHeaps();

void MemoryMapping_CheckHeaps();

void *MemoryMapping_Alloc(uint32_t size, int32_t align);

void MemoryMapping_SetGPUCanAccessAllRegions(bool can_access);

void *MemoryMapping_AllocVideoMemory(uint32_t size, int32_t align);

void MemoryMapping_Free(void *ptr);

MEMHeapHandle MemoryMapping_FindContainHeap(void *block);

// Return 0 if the address is not mapped by this module.
uint32_t MemoryMapping_EffectiveToPhysical(uint32_t address);

uint32_t MemoryMapping_PhysicalToEffective(uint32_t address);

// True if [address, address + size) is mapped by this module: inside the BAT region, or inside the active regions
// without a gap (adjacent regions are contiguous in EA, not in PA).
bool MemoryMapping_IsMappedEffectiveRange(uint32_t address, uint32_t size);

// True if [address, address + size) lies within ONE physical region of this module.
bool MemoryMapping_IsMappedPhysicalRange(uint32_t address, uint32_t size);

// Debug

uint32_t MemoryMapping_GetAllocatableSize();

uint32_t MemoryMapping_GetAllocatableSizeEx(uint32_t align);

uint32_t MemoryMapping_GetFreeSpace();