.section ".itcm", "ax"

#include "AsmMacros.inc"

// Memory handler entry points for the extended view. They have the same register interface as the other
// load/store handlers: r8 holds the address, r9 the value to store or the loaded value, r0-r7 must be
// preserved, r10-r12 may be trashed and the return address is in lr.

/// @brief Store to REG_BG0HOFS to REG_WIN1V, 16 bit. Forwards to ext_store16Io(address, value).
arm_func ext_store16IoHandler
    push {r0-r3,lr}
    mov r0, r8
    mov r1, r9
    bl ext_store16Io
    pop {r0-r3,pc}

/// @brief Store to REG_BG0HOFS to REG_WIN1V, 32 bit. Done as two 16 bit stores.
arm_func ext_store32IoHandler
    push {r0-r4,lr}
    mov r4, r9, lsr #16
    mov r0, r8
    mov r1, r9, lsl #16
    mov r1, r1, lsr #16
    bl ext_store16Io
    add r0, r8, #2
    mov r1, r4
    bl ext_store16Io
    pop {r0-r4,pc}

/// @brief Load from oam, forwards to ext_loadXOam(address). These are rare, so they are not in ITCM themselves.
.macro ext_loadHandler name, cfunc
arm_func \name
    push {r0-r3,lr}
    mov r0, r8
    bl \cfunc
    mov r9, r0
    pop {r0-r3,pc}
.endm

ext_loadHandler ext_load8OamHandler, ext_load8Oam
ext_loadHandler ext_load16OamHandler, ext_load16Oam
ext_loadHandler ext_load32OamHandler, ext_load32Oam

// The oam stores add the extended view offset to the sprite positions. Sprites are 8 bytes in oam:
//   +0 attribute 0: y in bits 0-7
//   +2 attribute 1: x in bits 0-8
//   +4 attribute 2, +6 rotation/scaling parameter: not changed
// gExtOamOffsets holds the x offset followed by the y offset.

/// @brief Store 16 bit to oam.
arm_func ext_store16OamHandler
    bic r10, r8, #0x400
    tst r10, #4
        beq 1f
    strh r9, [r10]
    bx lr
1:
    ldr r11,= gExtOamOffsets
    tst r10, #2
        bne 2f
    // attribute 0
    ldr r11, [r11, #4]
    add r11, r11, r9
    and r11, r11, #0xFF
    bic r9, r9, #0xFF
    orr r9, r9, r11
    strh r9, [r10]
    bx lr
2:
    // attribute 1
    ldr r11, [r11]
    add r11, r11, r9
    mov r11, r11, lsl #23
    mov r9, r9, lsr #9
    mov r9, r9, lsl #9
    orr r9, r9, r11, lsr #23
    strh r9, [r10]
    bx lr

/// @brief Store 32 bit to oam.
arm_func ext_store32OamHandler
    bic r10, r8, #0x400
    tst r10, #4
        beq 1f
    str r9, [r10]
    bx lr
1:
    // attribute 0 in the low halfword and attribute 1 in the high halfword
    ldr r12,= gExtOamOffsets
    ldr r11, [r12]
    ldr r12, [r12, #4]
    add r12, r12, r9
    and r12, r12, #0xFF
    bic r9, r9, #0xFF
    orr r9, r9, r12
    add r11, r11, r9, lsr #16
    mov r11, r11, lsl #23
    bic r9, r9, #0x00FF0000
    bic r9, r9, #0x01000000
    orr r9, r9, r11, lsr #7
    str r9, [r10]
    bx lr

.pool
.end
