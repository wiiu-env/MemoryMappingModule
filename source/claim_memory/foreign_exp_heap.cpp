#include "foreign_exp_heap.h"
#include "../logger.h"

#include <coreinit/memexpheap.h>
#include <coreinit/memheap.h>

#include <cstddef>
#include <optional>

// before: [heap header][blocks ...][last block, free           ] dataEnd
// after:  [heap header][blocks ...][last block, free] dataEnd [ ours ]

namespace {
    constexpr uint16_t FREE_BLOCK_TAG = 0x4652; // 'FR'
    constexpr uint32_t MIN_BLOCK_SIZE = 0x20;
    // The default heaps of root.rpx and the HOME Menu start at a page boundary (observed on 5.5.x).
    // A heap that doesn't is not found, and the claim fails.
    constexpr uint32_t HEAP_SCAN_STEP = 0x1000;
} // namespace

std::optional<uint32_t> FindBiggestExpHeapInRange(const ForeignMemory &mem, const EARange &scan_ea) {
    std::optional<uint32_t> largest_heap = std::nullopt;
    uint32_t largest_size                = 0;

    for (uint32_t ea = scan_ea.start; ea < scan_ea.end; ea += HEAP_SCAN_STEP) {
        // Every MEMExpHeap starts with this tag. Read only the tag first, most addresses are already ruled out by it.
        const auto tag = mem.Read<uint32_t>(ea + offsetof(MEMHeapHeader, tag));
        if (tag != MEM_EXPANDED_HEAP_TAG) {
            continue;
        }
        const auto header     = mem.Read<MEMHeapHeader>(ea);
        const auto data_start = reinterpret_cast<uint32_t>(header.dataStart);
        const auto data_end   = reinterpret_cast<uint32_t>(header.dataEnd);

        // The tag alone could be random data. In a real heap the data follows the header.
        const bool is_heap = data_start == ea + sizeof(MEMExpHeap) && data_end > data_start;
        if (is_heap && data_end - data_start > largest_size) {
            largest_heap = ea;
            largest_size = data_end - data_start;
        }
    }
    return largest_heap;
}

bool ClaimExpHeapTail(const char *name, const ForeignMemory &mem, const uint32_t heap_ea, const EARange &region_ea) {
    const auto heap                 = mem.Read<MEMExpHeap>(heap_ea);
    const uint32_t heap_current_end = reinterpret_cast<uint32_t>(heap.header.dataEnd);

    // The heap ends exactly where our region starts: we already claimed it on an earlier run.
    if (heap_current_end == region_ea.start) {
        DEBUG_FUNCTION_LINE("%s: already claimed, heap ends at %08X", name, heap_current_end);
        return true;
    }
    // The heap doesn't contain our whole region. We don't know who owns the rest => memory is NOT safe to use
    if (heap_current_end < region_ea.end) {
        DEBUG_FUNCTION_LINE_ERR("%s: heap ends at %08X, it does not contain %08X-%08X", name, heap_current_end, region_ea.start, region_ea.end);
        return false;
    }

    // The free list is sorted by address: only its last block can reach the end of the heap.
    const uint32_t tail_block_ea = reinterpret_cast<uint32_t>(heap.freeList.tail);
    if (tail_block_ea == 0) {
        DEBUG_FUNCTION_LINE_ERR("%s: heap is full", name);
        return false;
    }
    const auto tail_block               = mem.Read<MEMExpHeapBlock>(tail_block_ea);
    const uint32_t tail_block_data_addr = tail_block_ea + sizeof(MEMExpHeapBlock);

    if (tail_block.tag != FREE_BLOCK_TAG || tail_block_data_addr + tail_block.blockSize != heap_current_end) {
        DEBUG_FUNCTION_LINE_ERR("%s: the end of the heap (%08X) is not free", name, heap_current_end);
        return false;
    }
    // The free block has to begin before our region, with enough space left to stay a valid block.
    if (tail_block_data_addr + MIN_BLOCK_SIZE > region_ea.start) {
        DEBUG_FUNCTION_LINE_ERR("%s: only %08X-%08X is free, but we need it from %08X", name, tail_block_data_addr, heap_current_end, region_ea.start);
        return false;
    }

    // Let the tail block and the heap end where our region starts.
    const uint32_t new_heap_end        = region_ea.start;
    const uint32_t new_tail_block_size = new_heap_end - tail_block_data_addr;
    mem.Write<uint32_t>(tail_block_ea + offsetof(MEMExpHeapBlock, blockSize), new_tail_block_size);
    mem.Write<uint32_t>(heap_ea + offsetof(MEMHeapHeader, dataEnd), new_heap_end);

    DEBUG_FUNCTION_LINE("%s: moved heap end %08X -> %08X", name, heap_current_end, new_heap_end);
    return true;
}
