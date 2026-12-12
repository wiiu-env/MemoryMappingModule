#pragma once

#include "foreign_memory.h"

#include <cstdint>
#include <optional>

// A sead::ExpHeap (Nintendo's game library), in the memory of another process. The object only knows where the heap is,
// all data is read from and written to the other process directly.
class SeadHeap {
public:
    // Searches `scan_ea` for the heap called `heap_name` that contains the region. Only the heap object itself has to be in
    // this range. Returns std::nullopt if there is none.
    static std::optional<SeadHeap> FindByName(const ForeignMemory &mem, const char *heap_name, const EARange &scan_ea, const EARange &region_ea);

    // Marks the region as allocated, see heap_claims.cpp for the rules of all Claim functions.
    bool Claim(const char *name, const EARange &region_ea) const;

private:
    struct Block;
    struct List;

    SeadHeap(const ForeignMemory &mem, const uint32_t heap_ea) : _foreign_memory(mem), _heap_ea(heap_ea) {}

    uint32_t GetFreeListAddressEA() const;
    uint32_t GetUsedListAddressEA() const;
    bool LooksLikeHeap() const;
    bool Contains(const EARange &region_ea) const;
    bool HasName(const char *expected) const;

    // Returns the EA of the block in the list whose data contains [start, end), or std::nullopt if there is none.
    std::optional<uint32_t> FindBlock(uint32_t list_ea, uint32_t start, uint32_t end) const;

    // Writes the header of a new block and links it behind `prev_ea` (a block or the list itself).
    void InsertBlock(uint32_t list_ea, uint32_t prev_ea, uint32_t block_ea, uint32_t size) const;

    ForeignMemory _foreign_memory;
    uint32_t _heap_ea;
};
