#include "common.h"
#include "Emulator/IoRegisters.h"
#include "MemoryEmulator/MemoryLoadStore.h"
#include "GbaIoRegOffsets.h"
#include "ExtendedView.h"

// ITCM and the main code region are almost full, so this file is written to be small:
// - the io registers that need an offset share one handler (ext_store16Io), which is not in ITCM
// - the 32 bit io stores are done as two 16 bit stores (ExtendedViewAsm.s)
// - the hot oam stores are in ExtendedViewAsm.s, in ITCM

#define EXT_MAX_OFFSET_X    16
#define EXT_MAX_OFFSET_Y    32

#define EXT_GBA_LCD_WIDTH   240
#define EXT_GBA_LCD_HEIGHT  160

#define EXT_REG_VCOUNT      (*(vu16*)0x04000006)
#define EXT_REG_BG_MATRIX   0x04000020 // BG2PA; BG3PA is 0x10 further
#define EXT_REG_BG_REF      0x04000028 // BG2X; BG3X is 0x10 further

#define EXT_SIZE_OPT        [[gnu::optimize("Os")]]
#define EXT_NOINLINE        [[gnu::noinline]]

typedef struct
{
    s32 offsetX;
    s32 offsetY;

    // what the gba software wrote to REG_BGxPA to REG_BGxPD, for BG2 and BG3
    s16 matrix[2][4];

    // what the gba software wrote to REG_BGxX and REG_BGxY, for BG2 and BG3
    u32 ref[2][2];
} ext_state_t;

static ext_state_t sExt;

u32 gExtendedViewOamActive;

/// The oam offsets that are used by the oam store handlers in assembly: x first, then y.
u32 gExtOamOffsets[2];

// These are the asm entry points from ExtendedViewAsm.s. They are what ends up in the memory handler tables.
extern void ext_store16IoHandler(void);
extern void ext_store32IoHandler(void);
extern void ext_load8OamHandler(void);
extern void ext_load16OamHandler(void);
extern void ext_load32OamHandler(void);
extern void ext_store16OamHandler(void);
extern void ext_store32OamHandler(void);

extern u16 memu_store16IoTable[];
extern u16 memu_store32IoTable[];

// ------------------------------------------------------------------------------------------------
// Affine backgrounds
// ------------------------------------------------------------------------------------------------

/// The reference point is where in the background the top left screen pixel is taken from. Moving the scene to
/// the right and down by an offset means taking the top left pixel from the background position that is
/// (offsetX, offsetY) screen pixels before where the software wants it.
EXT_NOINLINE EXT_SIZE_OPT static void ext_writeRef(u32 bg, u32 axis)
{
    // sign extend the 28 bit value (20.8 fixed point)
    s32 value = (s32)(sExt.ref[bg][axis] << 4) >> 4;
    value -= sExt.offsetX * sExt.matrix[bg][axis * 2] + sExt.offsetY * sExt.matrix[bg][axis * 2 + 1];
    *(vu32*)(EXT_REG_BG_REF + bg * 0x10 + axis * 4) = (u32)value & 0x0FFFFFFF;
}

// ------------------------------------------------------------------------------------------------
// Io registers
// ------------------------------------------------------------------------------------------------

/// Clamps a window edge pair. The edges are in the high and low byte of the register: left or top in the high
/// byte, and right or bottom (exclusive) in the low byte.
EXT_NOINLINE EXT_SIZE_OPT static u32 ext_adjustWindow(u32 value, u32 limit, s32 offset)
{
    u32 start = (value >> 8) + offset;
    u32 end = value & 0xFF;
    if (end > limit)
        end = limit;
    end += offset;
    if (start > 255)
        start = 255;
    if (end > 255)
        end = 255;
    return (start << 8) | end;
}

/// Handles all 16 bit stores to REG_BGxHOFS up to REG_WIN1V. Called with the address in the hardware io
/// register range and the value that the gba software wrote.
EXT_SIZE_OPT void ext_store16Io(u32 address, u32 value)
{
    u32 reg = address & 0xFF;
    value &= 0xFFFF;
    *(u16*)&emu_ioRegisters[reg] = value;

    if (reg < 0x20)
    {
        // background scroll; the registers are 9 bit and the backgrounds wrap, so subtracting is enough.
        // REG_BGxHOFS is at 0x10, 0x14, ... and REG_BGxVOFS at 0x12, 0x16, ...
        s32 offset = (reg & 2) ? sExt.offsetY : sExt.offsetX;
        *(vu16*)address = (value - offset) & 0x1FF;
    }
    else if (reg < 0x40)
    {
        u32 bg = (reg >> 4) & 1; // 0x20 to 0x2F: BG2, 0x30 to 0x3F: BG3
        if (reg & 8)
        {
            // reference point
            u32 axis = (reg >> 2) & 1; // X or Y
            u32 raw = sExt.ref[bg][axis];
            if (reg & 2)
                raw = (raw & 0x0000FFFF) | (value << 16);
            else
                raw = (raw & 0xFFFF0000) | value;
            sExt.ref[bg][axis] = raw;
            ext_writeRef(bg, axis);
        }
        else
        {
            // matrix
            sExt.matrix[bg][(reg >> 1) & 3] = (s16)value;
            *(vu16*)address = value;

            // Writing the reference point makes the hardware restart its line by line stepping from the new
            // value. So when the matrix changes while the picture is being drawn the reference point must be
            // left alone. Outside of that it is updated, such that a matrix that is written after the reference
            // point (or a reference point that is never written at all, like bitmap modes usually do) still gets
            // the offset applied.
            if ((emu_ioRegisters[GBA_REG_OFFS_DISPCNT] & 0x80) || EXT_REG_VCOUNT >= EXT_GBA_LCD_HEIGHT)
            {
                ext_writeRef(bg, 0);
                ext_writeRef(bg, 1);
            }
        }
    }
    else
    {
        // windows: 0x40 and 0x42 are REG_WIN0H and REG_WIN1H, 0x44 and 0x46 are REG_WIN0V and REG_WIN1V
        if (reg & 4)
            *(vu16*)address = ext_adjustWindow(value, EXT_GBA_LCD_HEIGHT, sExt.offsetY);
        else
            *(vu16*)address = ext_adjustWindow(value, EXT_GBA_LCD_WIDTH, sExt.offsetX);
    }
}

// ------------------------------------------------------------------------------------------------
// Sprites
// ------------------------------------------------------------------------------------------------

/// Removes the offset from a halfword of an oam entry.
/// reg is the offset within the entry: 0 is attribute 0 (y in the low 8 bits), 2 is attribute 1 (x in the low 9 bits).
EXT_SIZE_OPT static u32 ext_oamRemoveOffset(u32 reg, u32 value)
{
    if (reg == 0)
        return (value & 0xFF00) | ((value - sExt.offsetY) & 0x00FF);
    if (reg == 2)
        return (value & 0xFE00) | ((value - sExt.offsetX) & 0x01FF);
    return value;
}

EXT_SIZE_OPT u32 ext_load8Oam(u32 address)
{
    u32 aligned = address & 0x3FE;
    u32 value = ext_oamRemoveOffset(aligned & 6, *(vu16*)(0x07000000 | aligned));
    return (address & 1) ? (value >> 8) : (value & 0xFF);
}

EXT_SIZE_OPT u32 ext_load16Oam(u32 address)
{
    u32 aligned = address & 0x3FE;
    u32 value = ext_oamRemoveOffset(aligned & 6, *(vu16*)(0x07000000 | aligned));
    // unaligned loads rotate
    if (address & 1)
        value = (value >> 8) | (value << 24);
    return value;
}

EXT_SIZE_OPT u32 ext_load32Oam(u32 address)
{
    u32 aligned = address & 0x3FC;
    u32 value = *(vu32*)(0x07000000 | aligned);
    if (!(aligned & 4))
    {
        value = ext_oamRemoveOffset(0, value & 0xFFFF) | (ext_oamRemoveOffset(2, value >> 16) << 16);
    }
    // unaligned loads rotate
    u32 rotate = (address & 3) * 8;
    if (rotate)
        value = (value >> rotate) | (value << (32 - rotate));
    return value;
}

// ------------------------------------------------------------------------------------------------
// Setup
// ------------------------------------------------------------------------------------------------

EXT_SIZE_OPT void ext_enable(u32 offsetX, u32 offsetY)
{
    sExt.offsetX = offsetX > EXT_MAX_OFFSET_X ? EXT_MAX_OFFSET_X : offsetX;
    sExt.offsetY = offsetY > EXT_MAX_OFFSET_Y ? EXT_MAX_OFFSET_Y : offsetY;
    gExtOamOffsets[0] = sExt.offsetX;
    gExtOamOffsets[1] = sExt.offsetY;

    // The affine registers are write only, so start from the identity matrix, which is what the gba bios
    // sets up too, and a reference point of zero. If the software never writes them, they must still be shifted.
    for (u32 bg = 0; bg < 2; bg++)
    {
        sExt.matrix[bg][0] = 0x100;
        sExt.matrix[bg][1] = 0;
        sExt.matrix[bg][2] = 0;
        sExt.matrix[bg][3] = 0x100;
        sExt.ref[bg][0] = 0;
        sExt.ref[bg][1] = 0;
        for (u32 i = 0; i < 4; i++)
            *(vu16*)(EXT_REG_BG_MATRIX + bg * 0x10 + i * 2) = sExt.matrix[bg][i];
        ext_writeRef(bg, 0);
        ext_writeRef(bg, 1);
    }

    // Everything the software does not write must be shifted as well; the registers start at 0.
    for (u32 reg = 0x10; reg <= 0x46; reg += 2)
    {
        // all registers from REG_BG0HOFS to REG_WIN1V that are not affine: scroll and windows
        if (reg < 0x20)
            *(vu16*)(0x04000000 + reg) = (0 - ((reg & 2) ? sExt.offsetY : sExt.offsetX)) & 0x1FF;
        else if (reg >= 0x40)
            *(vu16*)(0x04000000 + reg) = (reg & 4)
                ? ext_adjustWindow(0, EXT_GBA_LCD_HEIGHT, sExt.offsetY)
                : ext_adjustWindow(0, EXT_GBA_LCD_WIDTH, sExt.offsetX);
    }

    // Io registers REG_BG0HOFS to REG_WIN1V are contiguous. They are all handled by ext_store16Io, and the
    // 32 bit stores are split in two 16 bit stores.
    for (u32 reg = 0x10; reg <= 0x46; reg += 2)
        memu_store16IoTable[reg >> 1] = (u16)(u32)ext_store16IoHandler;
    for (u32 reg = 0x10; reg <= 0x44; reg += 4)
        memu_store32IoTable[reg >> 2] = (u16)(u32)ext_store32IoHandler;

    // oam
    gExtendedViewOamActive = 1;
    memu_setLoad8Handler(7, ext_load8OamHandler);
    memu_setLoad16Handler(7, ext_load16OamHandler);
    memu_setLoad32Handler(7, ext_load32OamHandler);
    memu_setStore16Handler(7, ext_store16OamHandler);
    memu_setStore32Handler(7, ext_store32OamHandler);
}
