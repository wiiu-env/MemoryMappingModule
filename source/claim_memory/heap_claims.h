#pragma once

#include "../memory_mapping.h"

/**
 * Marks the physical memory this module maps as allocated in the heaps that own it, so the
 * owning process or the loader can never hand it out again. Must run before the memory is used.
 * The regions and their owners are defined once in memory_mapping.h (BAT_REGION_PHYSICAL,
 * HEAP_REGIONS, VIDEO_REGION). Every claim first checks the structure of its heap (another system version or a
 * modified HOME Menu makes it fail instead of patching the wrong thing).
 *
 * @return which regions are claimed; only those may be used. The BAT region is already mapped before this
 *         module runs, so the caller has to stop if it could not be claimed.
 */
ClaimedRegions MemoryMapping_ClaimHeaps();
