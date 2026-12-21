#include "thread_utils.h"
#include "globals.h"

#include <coreinit/debug.h>
#include <coreinit/thread.h>

#include <cstring>
#include <initializer_list>

// Thread and stack come from the default heap through the function pointers in globals.h, our own heaps don't exist yet.
void RunThreadOnAllCores(OSThreadEntryPointFn entry, int argc, void *argv, uint32_t stack_size) {
    auto *thread = static_cast<OSThread *>(gMEMAllocFromDefaultHeapExForThreads(sizeof(OSThread), 0x10));
    auto *stack  = static_cast<uint8_t *>(gMEMAllocFromDefaultHeapExForThreads(stack_size, 0x20));
    if (thread == nullptr || stack == nullptr) {
        OSFatal("homebrew_memorymapping: Failed to allocate a thread");
    }

    for (auto affinity : {OS_THREAD_ATTRIB_AFFINITY_CPU2, OS_THREAD_ATTRIB_AFFINITY_CPU1, OS_THREAD_ATTRIB_AFFINITY_CPU0}) {
        *thread = {};
        memset(stack, 0, stack_size);
        if (!OSCreateThread(thread, entry, argc, argv, stack + stack_size, stack_size, 16, affinity)) {
            OSFatal("homebrew_memorymapping: Failed to create a thread");
        }
        OSResumeThread(thread);
        OSJoinThread(thread, nullptr);
    }

    // Some games (e.g. Minecraft) expect the default heap to be empty, leave nothing behind.
    memset(stack, 0, stack_size);
    gMEMFreeToDefaultHeapForThreads(stack);
    memset(thread, 0, sizeof(OSThread));
    gMEMFreeToDefaultHeapForThreads(thread);
}
