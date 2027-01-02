#include "claim_memory/heap_claims.h"
#include "function_patches.h"
#include "globals.h"
#include "gpu_access.h"
#include "logger.h"
#include "memory_mapping.h"
#include "version.h"

#include <function_patcher/function_patching.h>
#include <wums.h>

#include <coreinit/debug.h>
#include <coreinit/dynload.h>
#include <coreinit/memdefaultheap.h>

#define VERSION "v0.2.7"

WUMS_MODULE_EXPORT_NAME("homebrew_memorymapping");
WUMS_MODULE_SKIP_INIT_FINI();
WUMS_MODULE_INIT_BEFORE_RELOCATION_DONE_HOOK();
WUMS_DEPENDS_ON(homebrew_kernel);
WUMS_DEPENDS_ON(homebrew_functionpatcher);

// We can't use the functions from libfunctionpatcher (FunctionPatcher_InitLibrary needs OSDynLoad_Acquire, which
// isn't patched yet). Defined in functionpatcher.def.
extern "C" FunctionPatcherStatus FPAddFunctionPatch(function_replacement_data_t *function_data, PatchedFunctionHandle *outHandle, bool *outHasBeenPatched);

namespace {
    bool setup_done = false;

    // We need the real MEMAllocFromDefaultHeapEx/MEMFreeToDefaultHeap function pointer to force-allocate memory on the
    // default heap. Our custom heap doesn't work (yet) for threads and causes an app panic.
    void UpdateFunctionPointer() {
        OSDynLoad_Module coreinit_module;
        if (OSDynLoad_Acquire("coreinit", &coreinit_module) != OS_DYNLOAD_OK) {
            OSFatal("homebrew_memorymapping: Failed to acquire coreinit.rpl");
        }
        uint32_t *alloc_ptr = nullptr;
        uint32_t *free_ptr  = nullptr;
        if (OSDynLoad_FindExport(coreinit_module, OS_DYNLOAD_EXPORT_DATA, "MEMAllocFromDefaultHeapEx", reinterpret_cast<void **>(&alloc_ptr)) != OS_DYNLOAD_OK) {
            OSFatal("homebrew_memorymapping: OSDynLoad_FindExport for MEMAllocFromDefaultHeapEx failed");
        }
        if (OSDynLoad_FindExport(coreinit_module, OS_DYNLOAD_EXPORT_DATA, "MEMFreeToDefaultHeap", reinterpret_cast<void **>(&free_ptr)) != OS_DYNLOAD_OK) {
            OSFatal("homebrew_memorymapping: OSDynLoad_FindExport for MEMFreeToDefaultHeap failed");
        }

        gMEMAllocFromDefaultHeapExForThreads = (void *(*) (uint32_t, int) ) * alloc_ptr;
        gMEMFreeToDefaultHeapForThreads      = (void (*)(void *)) * free_ptr;
    }
} // namespace

WUMS_INITIALIZE(args) {
    (void) args;
    if (setup_done) {
        return;
    }
    setup_done = true;

#ifdef DEBUG
    initLogging();
#endif

    UpdateFunctionPointer();

    // Mark the memory we map as allocated in the heaps that own it (HOME Menu, root.rpx, error process, loader) and map
    // only what could be claimed. The BAT region is set up before this module runs and needed for code
    // execution, so we have to stop if it could not be claimed.
    const auto claims = MemoryMapping_ClaimHeaps();
    if (!claims.bat) {
        // Our code already runs in the BAT region, so we can't do without it. But root.rpx may still use this memory.
        OSFatal("homebrew_memorymapping: the BAT region could not be claimed in the root.rpx heap.\n"
                "The system version is not supported.");
    }
    if (MemoryMapping_SetActiveRegions(claims.regions) == 0) {
        OSFatal("homebrew_memorymapping: none of the memory regions could be claimed.\n"
                "The HOME Menu or the system version is not supported.");
    }

    if (MemoryMapping_SetupMemoryMapping() == 0) {
        OSFatal("homebrew_memorymapping: none of the memory regions could be mapped.");
    }
    MemoryMapping_CreateHeaps();

    const bool gpu_access = EnableGPUAccessToAllRegions();
    MemoryMapping_SetGPUCanAccessAllRegions(gpu_access);
    if (!gpu_access) {
        DEBUG_FUNCTION_LINE_WARN("The GPU can only access the video region");
    }

    /* We can not use FunctionPatcher_InitLibrary here because OSDynLoadAcquire is not patched yet.
    if (FunctionPatcher_InitLibrary() != FUNCTION_PATCHER_RESULT_SUCCESS) {
        OSFatal("homebrew_memorymapping: FunctionPatcher_InitLibrary failed");
    }*/

    for (uint32_t i = 0; i < function_replacements_size; i++) {
        bool was_patched = false;
        // We don't need to save the handles because we never restore them anyway.
        if (FPAddFunctionPatch(&function_replacements[i], nullptr, &was_patched) != FUNCTION_PATCHER_RESULT_SUCCESS || !was_patched) {
            OSFatal("homebrew_memorymapping: Failed to patch function");
        }
    }

#ifdef DEBUG
    deinitLogging();
#endif
}

WUMS_APPLICATION_STARTS() {
#ifdef DEBUG
    initLogging();
#endif
    OSReport("Running MemoryMappingModule " VERSION VERSION_EXTRA "\n");

    MemoryMapping_CheckHeaps();

    // Now we can update the pointer with the "real" functions
    gMEMAllocFromDefaultHeapExForThreads = MEMAllocFromDefaultHeapEx;
    gMEMFreeToDefaultHeapForThreads      = MEMFreeToDefaultHeap;
}

WUMS_APPLICATION_ENDS() {
    MemoryMapping_CheckHeaps();
#ifdef DEBUG
    deinitLogging();
#endif
}
