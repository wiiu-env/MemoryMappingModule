.equ SYSCALL_0x51, 0x5100
.equ SPR_IBAT4U,   560
.equ SPR_IBAT4L,   561
.equ SPR_DBAT5U,   570
.equ SPR_DBAT5L,   571

# SetIBAT4DBAT5OnAllCores copies everything from CallSyscall0x51 to SetBATsSyscallEnd and runs the copy, so keep the
# order and the code position independent.
    .section .text
    .balign 4
    .global CallSyscall0x51, SetBATsSyscall, SetBATsSyscallEnd

# Calls syscall 0x51 with r3 and r4, also used as thread entry.
CallSyscall0x51:
    li      0, SYSCALL_0x51
    sc
    blr

# Syscall 0x51 (r3 = upper, r4 = lower)
SetBATsSyscall:
    sync
    eieio
    isync
    mtspr   SPR_IBAT4U, 3
    mtspr   SPR_IBAT4L, 4
    mtspr   SPR_DBAT5U, 3
    mtspr   SPR_DBAT5L, 4
    eieio
    isync
    blr
SetBATsSyscallEnd:
