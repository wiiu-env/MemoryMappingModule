#pragma once

#include "foreign_memory.h"

#include <cstdint>
#include <optional>

// Coreinit MEMExpHeap. See heap_claims.cpp for the rules of all Claim functions.

// Searches `scan_ea` for the default heap of a process, that is its largest MEMExpHeap. Only the header of the heap has to
// be in this range. Returns the EA of the heap, or std::nullopt if there is none.
std::optional<uint32_t> FindBiggestExpHeapInRange(const ForeignMemory &mem, const EARange &scan_ea);

// Moves the end of the heap down to the start of the region.
// Memory behind the heap is not touched. The region should reach up to the end of the heap: if it ends earlier, the
// rest of the heap behind it is lost, because the heap can't continue after a gap.
bool ClaimExpHeapTail(const char *name, const ForeignMemory &mem, uint32_t heap_ea, const EARange &region_ea);
