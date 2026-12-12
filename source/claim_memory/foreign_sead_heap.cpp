#include "foreign_sead_heap.h"
#include "../logger.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>

// before: [header][free                                        ]
// after:  [header][free][header][allocated, ours][header][free ]
//
// Every block has its header directly in front of its data.
// All free blocks are in one doubly linked list, all used blocks in another.

namespace {
    // Offsets in sead::ExpHeap
    constexpr uint32_t HEAP_NAME_OFFSET      = 0x10;
    constexpr uint32_t HEAP_START_OFFSET     = 0x18;
    constexpr uint32_t HEAP_SIZE_OFFSET      = 0x1C;
    constexpr uint32_t HEAP_FREE_LIST_OFFSET = 0x94;
    constexpr uint32_t HEAP_USED_LIST_OFFSET = 0xA4;

    constexpr uint32_t HEAP_SCAN_STEP  = 4;
    constexpr uint32_t MAX_NAME_LENGTH = 32;
} // namespace

struct SeadHeap::Block {
    uint32_t prev;
    uint32_t next;
    uint32_t size; // without this header
    uint32_t offset;
};

// The list is a ring: the last block points to the list again, and an empty list points to itself.
// It starts with prev/next like a block, so it can be linked like one.
struct SeadHeap::List {
    uint32_t last;
    uint32_t first;
    int32_t count;
    int32_t offset;
};

uint32_t SeadHeap::GetFreeListAddressEA() const {
    return _heap_ea + HEAP_FREE_LIST_OFFSET;
}

uint32_t SeadHeap::GetUsedListAddressEA() const {
    return _heap_ea + HEAP_USED_LIST_OFFSET;
}

// There is no tag to look for. But the heap object lies at the start of its own memory, so the start address stored in it
// is the address of the object itself.
bool SeadHeap::LooksLikeHeap() const {
    return _foreign_memory.Read<uint32_t>(_heap_ea + HEAP_START_OFFSET) == _heap_ea;
}

bool SeadHeap::Contains(const EARange &region_ea) const {
    const auto heap_size = _foreign_memory.Read<uint32_t>(_heap_ea + HEAP_SIZE_OFFSET);
    return region_ea.start >= _heap_ea && region_ea.end - _heap_ea <= heap_size;
}

bool SeadHeap::HasName(const char *expected) const {
    const auto name_ea = _foreign_memory.Read<uint32_t>(_heap_ea + HEAP_NAME_OFFSET);
    // This may be random data, so make sure we don't read outside of the process.
    if (name_ea < _foreign_memory.ea_range.start || name_ea > _foreign_memory.ea_range.end - MAX_NAME_LENGTH) {
        return false;
    }
    auto name   = _foreign_memory.Read<std::array<char, MAX_NAME_LENGTH>>(name_ea);
    name.back() = '\0';
    return std::strcmp(name.data(), expected) == 0;
}

std::optional<uint32_t> SeadHeap::FindBlock(const uint32_t list_ea, const uint32_t start, const uint32_t end) const {
    const auto list   = _foreign_memory.Read<List>(list_ea);
    uint32_t block_ea = list.first;
    for (int32_t i = 0; i < list.count && block_ea != list_ea; i++) {
        const auto block          = _foreign_memory.Read<Block>(block_ea);
        const uint32_t data_start = block_ea + sizeof(Block);
        const uint32_t data_end   = data_start + block.size;
        if (start >= data_start && end <= data_end) {
            return block_ea;
        }
        block_ea = block.next;
    }
    return std::nullopt;
}

void SeadHeap::InsertBlock(const uint32_t list_address_ea, const uint32_t prev_block_address_ea, const uint32_t block_address_ea, const uint32_t block_size) const {
    // Both ends of the ring can be the list itself, so it has to look like a block.
    static_assert(sizeof(Block) == 0x10 && sizeof(List) == 0x10);
    static_assert(offsetof(List, last) == offsetof(Block, prev) && offsetof(List, first) == offsetof(Block, next));

    const auto next_block_address_ea = _foreign_memory.Read<uint32_t>(prev_block_address_ea + offsetof(Block, next));
    const auto block_count           = _foreign_memory.Read<int32_t>(list_address_ea + offsetof(List, count));

    const Block new_block = {
            .prev   = prev_block_address_ea,
            .next   = next_block_address_ea,
            .size   = block_size,
            .offset = 0,
    };
    // Write new block to memory
    _foreign_memory.Write<Block>(block_address_ea, new_block);
    // Update previous and next block to recognize our block
    _foreign_memory.Write<uint32_t>(prev_block_address_ea + offsetof(Block, next), block_address_ea);
    _foreign_memory.Write<uint32_t>(next_block_address_ea + offsetof(Block, prev), block_address_ea);
    // Update block count.
    _foreign_memory.Write<int32_t>(list_address_ea + offsetof(List, count), block_count + 1);
}

std::optional<SeadHeap> SeadHeap::FindByName(const ForeignMemory &mem, const char *heap_name, const EARange &scan_ea, const EARange &region_ea) {
    // Try every address in the range, from the end to the start: the heap object lies in front of the memory it manages, so
    // the closest one is the most likely. Begin where the object (up to the used list) still fits in the range.
    const uint32_t last_candidate_ea = scan_ea.end - (HEAP_USED_LIST_OFFSET + sizeof(List));

    for (uint32_t candidate_ea = last_candidate_ea; candidate_ea >= scan_ea.start; candidate_ea -= HEAP_SCAN_STEP) {
        const SeadHeap candidate(mem, candidate_ea);
        if (candidate.LooksLikeHeap() && candidate.Contains(region_ea) && candidate.HasName(heap_name)) {
            return candidate;
        }
    }
    return std::nullopt;
}

bool SeadHeap::Claim(const char *name, const EARange &region_ea) const {
    // The region is the data of our block, its header lies in front of the region.
    const uint32_t region_block_ea = region_ea.start - sizeof(Block);
    const uint32_t region_size     = region_ea.end - region_ea.start;

    {
        // A used block covers exactly our region: we already claimed it on an earlier run.
        const auto maybe_used_block_ea = FindBlock(GetUsedListAddressEA(), region_ea.start, region_ea.end);
        if (maybe_used_block_ea && *maybe_used_block_ea == region_block_ea && _foreign_memory.Read<Block>(region_block_ea).size == region_size) {
            DEBUG_FUNCTION_LINE("%s: %08X-%08X already claimed", name, region_ea.start, region_ea.end);
            return true;
        }
    }

    // The free block behind our region starts with its header.
    const uint32_t behind_block_ea   = region_ea.end;
    const uint32_t behind_data_start = behind_block_ea + sizeof(Block);

    // The free block has to contain our whole region and both new headers.
    const auto maybe_free_block_ea = FindBlock(GetFreeListAddressEA(), region_block_ea, behind_data_start);
    if (!maybe_free_block_ea) {
        DEBUG_FUNCTION_LINE_ERR("%s: %08X-%08X is not free", name, region_ea.start, region_ea.end);
        return false;
    }

    const uint32_t free_block_ea = maybe_free_block_ea.value();

    const auto free_block = _foreign_memory.Read<Block>(free_block_ea);
    // We only know free blocks without an offset => we don't understand this heap, don't touch it
    if (free_block.offset != 0) {
        DEBUG_FUNCTION_LINE_ERR("%s: free block %08X has unexpected offset %08X", name, free_block_ea, free_block.offset);
        return false;
    }
    const uint32_t free_data_start = free_block_ea + sizeof(Block);
    const uint32_t free_data_end   = free_data_start + free_block.size;

    // Let the free block end where the header of our block starts.
    _foreign_memory.Write<uint32_t>(free_block_ea + offsetof(Block, size), region_block_ea - free_data_start);

    // The memory behind our region becomes a new free block. The free list stays sorted by address.
    InsertBlock(GetFreeListAddressEA(), free_block_ea, behind_block_ea, free_data_end - behind_data_start);

    // Our region becomes a new used block at the end of the used list.
    const uint32_t last_used_ea = _foreign_memory.Read<List>(GetUsedListAddressEA()).last;
    InsertBlock(GetUsedListAddressEA(), last_used_ea, region_block_ea, region_size);

    DEBUG_FUNCTION_LINE("%s: claimed %08X-%08X", name, region_ea.start, region_ea.end);
    return true;
}
