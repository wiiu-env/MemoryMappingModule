#include "foreign_tiny_heap.h"
#include "../logger.h"

#include <cstddef>
#include <optional>

// before: [free                        ]
// after:  [free][allocated, ours ][free]
//
// The blocks are described by a table: a Header, followed by an array of Block.
// Blocks are linked by their index in that array, a negative index means "none".

namespace {
    // Only a safety limit, so that a broken block list can't keep us in an endless loop.
    constexpr int MAX_BLOCKS = 0x1000;
    // A header that doesn't start at a multiple of 0x40 (from the start of the scan) is not found, and the claim fails.
    constexpr uint32_t HEAP_SCAN_STEP = 0x40;
    // A header with a lower data_start is considered random data.
    constexpr uint32_t MIN_HEAP_START = 0x01000000;
} // namespace

struct TinyHeap::Header {
    uint32_t data_start;
    uint32_t data_end;
    int32_t first_block;
    int32_t last_block;
    int32_t first_unused_entry; // table entries without a block, linked through Block::next
};

struct TinyHeap::Block {
    uint32_t data;
    int32_t size; // negative = free, positive = allocated
    int32_t prev;
    int32_t next;

    bool IsFree() const { return size < 0; }
    uint32_t End() const { return data + static_cast<uint32_t>(IsFree() ? -size : size); }
};

uint32_t TinyHeap::GetBlockAddressEA(const int32_t block_index) const {
    static_assert(sizeof(Header) == 0x14 && sizeof(Block) == 0x10);
    return _heap_ea + sizeof(Header) + static_cast<uint32_t>(block_index) * sizeof(Block);
}

TinyHeap::Header TinyHeap::ReadHeader() const {
    return _foreign_memory.Read<Header>(_heap_ea);
}

TinyHeap::Block TinyHeap::ReadBlock(const int32_t block_index) const {
    return _foreign_memory.Read<Block>(GetBlockAddressEA(block_index));
}

std::optional<int32_t> TinyHeap::FindBlockIndexContainingAddress(const uint32_t address) const {
    int32_t block_index = ReadHeader().first_block;
    for (int i = 0; block_index >= 0 && i < MAX_BLOCKS; i++) {
        const auto block = ReadBlock(block_index);
        if (address >= block.data && address < block.End()) {
            return block_index;
        }
        block_index = block.next;
    }
    return std::nullopt;
}

bool TinyHeap::HasUnusedEntries(const int count) const {
    int32_t entry_index = ReadHeader().first_unused_entry;
    for (int i = 0; i < count; i++) {
        if (entry_index < 0) {
            return false;
        }
        entry_index = ReadBlock(entry_index).next;
    }
    return true;
}

std::optional<int32_t> TinyHeap::SplitFreeBlock(const int32_t block_index, const uint32_t address) const {
    const auto old_block = ReadBlock(block_index);
    // The block already starts at the address, there is nothing to split.
    if (old_block.data == address) {
        return block_index;
    }

    // Take an unused table entry for the new block.
    auto header                   = ReadHeader();
    const int32_t new_block_index = header.first_unused_entry;
    if (new_block_index < 0) {
        return std::nullopt;
    }
    header.first_unused_entry = ReadBlock(new_block_index).next;

    // The old block keeps the part before `address`, the new block gets the rest.
    const Block shrunk_block = {
            .data = old_block.data,
            .size = -static_cast<int32_t>(address - old_block.data),
            .prev = old_block.prev,
            .next = new_block_index,
    };
    const Block new_block = {
            .data = address,
            .size = -static_cast<int32_t>(old_block.End() - address),
            .prev = block_index,
            .next = old_block.next,
    };

    // Whatever pointed back to the old block has to point back to the new block.
    if (new_block.next >= 0) {
        _foreign_memory.Write<int32_t>(GetBlockAddressEA(new_block.next) + offsetof(Block, prev), new_block_index);
    } else {
        header.last_block = new_block_index;
    }
    _foreign_memory.Write(_heap_ea, header);
    _foreign_memory.Write(GetBlockAddressEA(new_block_index), new_block);
    _foreign_memory.Write(GetBlockAddressEA(block_index), shrunk_block);
    return new_block_index;
}

std::optional<TinyHeap> TinyHeap::OpenAt(const ForeignMemory &mem, const uint32_t heap_ea, const EARange &expected_data_ea) {
    const TinyHeap heap(mem, heap_ea);
    const auto header = heap.ReadHeader();

    // There is no tag we could check. But a header with exactly these bounds can't be random data.
    if (header.data_start != expected_data_ea.start || header.data_end != expected_data_ea.end) {
        return std::nullopt;
    }
    return heap;
}

std::optional<TinyHeap> TinyHeap::FindHeapInRange(const ForeignMemory &mem, const EARange &scan_ea) {
    for (uint32_t ea = scan_ea.start; ea < scan_ea.end; ea += HEAP_SCAN_STEP) {
        const TinyHeap heap(mem, ea);
        const auto header = heap.ReadHeader();

        // There is no tag to look for. But the header lies right behind the data of the heap, so data_end points to it.
        const bool is_heap = header.data_end == ea && header.data_start >= MIN_HEAP_START && header.data_start < header.data_end;
        if (is_heap) {
            return heap;
        }
    }
    return std::nullopt;
}

bool TinyHeap::Claim(const char *name, const EARange &region_ea) const {
    const auto maybe_block_index = FindBlockIndexContainingAddress(region_ea.start);
    if (!maybe_block_index) {
        DEBUG_FUNCTION_LINE_ERR("%s: %08X is not in the heap", name, region_ea.start);
        return false;
    }

    const int32_t block_index = maybe_block_index.value();

    const auto block         = ReadBlock(block_index);
    const uint32_t block_end = block.End();

    // An allocated block covers exactly our region: we already claimed it on an earlier run.
    if (!block.IsFree() && block.data == region_ea.start && block_end == region_ea.end) {
        DEBUG_FUNCTION_LINE("%s: %08X-%08X already claimed", name, region_ea.start, region_ea.end);
        return true;
    }
    // Someone else uses this memory => memory is NOT safe to use
    if (!block.IsFree()) {
        DEBUG_FUNCTION_LINE_ERR("%s: %08X-%08X overlaps the used block %08X-%08X", name, region_ea.start, region_ea.end, block.data, block_end);
        return false;
    }
    // The free block has to contain our whole region.
    if (block_end < region_ea.end) {
        DEBUG_FUNCTION_LINE_ERR("%s: only %08X-%08X is free, but we need %08X-%08X", name, block.data, block_end, region_ea.start, region_ea.end);
        return false;
    }

    // Every split needs an unused table entry. Check this before we change anything: the owner only merges free blocks
    // when it frees a block next to them, so a half finished claim would leave the free memory split forever.
    const int needed_entries = (block.data < region_ea.start ? 1 : 0) + (block_end > region_ea.end ? 1 : 0);
    if (!HasUnusedEntries(needed_entries)) {
        DEBUG_FUNCTION_LINE_ERR("%s: the table has less than %d unused entries", name, needed_entries);
        return false;
    }

    // Split off the free memory before our region.
    const auto maybe_region_block_index = SplitFreeBlock(block_index, region_ea.start);
    if (!maybe_region_block_index) {
        DEBUG_FUNCTION_LINE_ERR("%s: no unused table entry to split off the memory before %08X", name, region_ea.start);
        return false;
    }

    const int32_t region_block_index = maybe_region_block_index.value();

    // Split off the free memory behind our region.
    if (block_end > region_ea.end && !SplitFreeBlock(region_block_index, region_ea.end)) {
        DEBUG_FUNCTION_LINE_ERR("%s: no unused table entry to split off the memory behind %08X", name, region_ea.end);
        return false;
    }

    // The block now covers exactly our region. A positive size marks it as allocated.
    const auto allocated_size = static_cast<int32_t>(region_ea.end - region_ea.start);
    _foreign_memory.Write<int32_t>(GetBlockAddressEA(region_block_index) + offsetof(Block, size), allocated_size);

    DEBUG_FUNCTION_LINE("%s: claimed %08X-%08X", name, region_ea.start, region_ea.end);
    return true;
}
