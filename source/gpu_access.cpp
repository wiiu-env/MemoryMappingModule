#include "gpu_access.h"
#include "logger.h"
#include "supervisor.h"

#include <cstdint>

// Goal: the GPU can access all regions of this module, not only the video region.
//
// The memory controller only lets the GPU access two physical address windows in MEM2:
// - Window 0 is fixed: 0x14000000-0x1D000000, contains our video region. IOS-KERNEL sets it once at boot
//   (KernelMemMapInit 0x08122500, table entry 0x081408B8).
// - Window 1 is set by IOSU on each foreground switch, usually to the memory of the foreground process. Our heaps are in
//   the memory of other processes (HOME Menu, root.rpx, error process), so the GPU can't access them.
//
// How window 1 is set on a foreground switch:
//
// PPC kernel  OpenGPUWindowForRAMPID(rampid)            0xFFF18654
//               sends ioctl 0x5C with the RAMPID to /dev/mcp     <- we patch this RAMPID
// IOS-MCP     ioctl dispatcher                          0x05024BF0
//             -> handler of ioctl 0x5C                  0x0501D6E4  pid = RAMPID + 0xE
//             -> MCP_MemBlockSwitchToForeground(pid)    0x05020230  looks up the region, sets window 1
// IOS-KERNEL  IOS_MapPPCApplication (syscall 0x78)      0x08121E34  only gets start and size, no pid
//
// The table RAMPID -> region is in IOS-MCP at 0x05086DF0: 8 entries of 0x14 bytes, the index is the RAMPID.
//   struct MCPMemBlock {
//       uint32_t switches_with_region;    // +0x00 counter
//       uint32_t switches_without_region; // +0x04 counter
//       uint32_t start;                   // +0x08 physical start of the partition
//       uint32_t partition_end;           // +0x0C physical end of the partition, not used for the window
//       uint32_t end;                     // +0x10 physical end for the window, without the code area at the top
//   };
// Who writes start, partition_end and end:
// - ioctl 0x51 (process launch): MCP_PrepareProcess 0x0501CE18 -> 0x05020110 sets all three, values from the PPC kernel
// - ioctl 0x50 (process exit):   0x0501D324 -> 0x05020154 sets all three to 0
// - ioctl 0x210 (overlay arena): MCP_MemBlockSetPidStartAddr 0x050201C0 only changes start
//
// MCP_MemBlockSwitchToForeground in short:
//   entry = table[pid - 0xE]
//   if (entry.start == entry.end)  window 1 = 0x28000000-0xD0000000   // no region: everything
//   else                           window 1 = entry.start-entry.end
//   last_pid = pid                                                    // 0x05070454, never read
//
// RAMPID 1 is the PPC kernel itself and has no region. So if the kernel always sends RAMPID 1, window 1 is always
// completely open. The kernel already does this in two places (0xFFF153AC, 0xFFF1557C).
//
// Side effect: window 1 no longer protects the memory of background processes. A wrong or late GPU access can now
// overwrite it (e.g. the memory of the game while the HOME Menu is open), before it had no effect.

namespace {
    struct CheckedKernelPatch {
        KernelPatch patch;
        uint32_t original;
    };

    // The PPC kernel itself. Has no region in the table of MCP, so MCP opens window 1 completely.
    constexpr uint32_t RAMPID_WITHOUT_REGION = 1;

    // Sends ioctl 0x5C (MCP_MemBlockSwitchToForeground) to /dev/mcp and waits for the reply.
    constexpr uint32_t KERNEL_OPEN_GPU_WINDOW_FOR_RAMPID = 0xfff18654;

    constexpr CheckedKernelPatch GPU_ACCESS_PATCHES[] = {
            // 0xfff18664: "mr r29, r3" => "li r29, RAMPID_WITHOUT_REGION"
            // Patch call to /dev/mcp IOCTL 0x5c to always use RAMPID 1
            {{0xfff18664, 0x3ba00000 | RAMPID_WITHOUT_REGION}, 0x7c7d1b78},
            // 0xFFF18698: "mflr r0" => "blr" (return immediately)
            // Called when a game enables or disables the overlay arena, sends ioctl 0x210 to /dev/mcp. There
            // MCP_MemBlockSetPidStartAddr (0x050201C0) would set window 1 back to the region of the game.
            // The only caller (0xFFEE1BA0) ignores the result.
            {{0xfff18698, 0x4e800020}, 0x7c0802a6},
    };
} // namespace

bool EnableGPUAccessToAllRegions() {
    // Check everything first, so we never apply only a part of the patches.
    for (const auto &[patch, original] : GPU_ACCESS_PATCHES) {
        const uint32_t current = ReadKernelInstruction(patch.address);
        if (current != original && current != patch.instruction) {
            DEBUG_FUNCTION_LINE_WARN("Unexpected kernel instruction %08X at %08X", current, patch.address);
            return false;
        }
    }

    for (const auto &entry : GPU_ACCESS_PATCHES) {
        WriteKernelInstructions({&entry.patch, 1});
    }

    // The patches only take effect on the next foreground switch. Send ioctl 0x5C once now, so window 1 is open when this
    // function returns.
    if (const int32_t res = CallKernelFunction(KERNEL_OPEN_GPU_WINDOW_FOR_RAMPID, RAMPID_WITHOUT_REGION); res < 0) {
        DEBUG_FUNCTION_LINE_WARN("Failed to open the GPU window: %d", res);
        return false;
    }
    return true;
}
