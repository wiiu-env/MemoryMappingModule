#pragma once

#include "foreign_memory.h"

#include <cstdint>
#include <optional>

// A TinyHeap of the loader, in the memory of another process. The object only knows where the heap is, all data is read
// from and written to the other process directly.
class TinyHeap {
public:
    // Opens the heap whose header is at `heap_ea`. Returns std::nullopt if there is no header that manages exactly
    // `expected_data_ea`.
    static std::optional<TinyHeap> OpenAt(const ForeignMemory &mem, uint32_t heap_ea, const EARange &expected_data_ea);

    // Searches `scan_ea` for a heap whose header lies directly behind the data of the heap, like the code heaps.
    // Returns std::nullopt if there is none.
    static std::optional<TinyHeap> FindHeapInRange(const ForeignMemory &mem, const EARange &scan_ea);

    // Marks the region as allocated, see heap_claims.cpp for the rules of all Claim functions.
    bool Claim(const char *name, const EARange &region_ea) const;

private:
    struct Header;
    struct Block;

    TinyHeap(const ForeignMemory &mem, const uint32_t heap_ea) : _foreign_memory(mem), _heap_ea(heap_ea) {}

    uint32_t GetBlockAddressEA(int32_t block_index) const;
    Header ReadHeader() const;
    Block ReadBlock(int32_t block_index) const;

    // Returns the index of the block that contains `address`, or std::nullopt if there is none.
    std::optional<int32_t> FindBlockIndexContainingAddress(uint32_t address) const;

    // True if the table has at least `count` unused entries.
    bool HasUnusedEntries(int count) const;

    // Splits a free block at `address` into two free blocks. Returns the index of the block that starts at `address`,
    // or std::nullopt if the table has no unused entry for the new block.
    std::optional<int32_t> SplitFreeBlock(int32_t block_index, uint32_t address) const;

    ForeignMemory _foreign_memory;
    uint32_t _heap_ea;
};
