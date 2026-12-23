// SPDX-License-Identifier: GPL-3.0-or-later
// A DS program that shows what it hears and where it is touched. The ARM7
// samples the TSC, the ARM9 draws one bar per frame on the lower screen:
// the difference between the highest and the lowest microphone sample.
typedef volatile unsigned short u16;
typedef volatile unsigned u32;
#define R16(a) (*(u16 *)(a))
#define R32(a) (*(u32 *)(a))
#define SHARED ((u16 *)0x02300000) // level, x, y, pen
#define VCOUNT (R16(0x04000006) & 0x1ff)

#ifdef ARM7
static unsigned tsc(unsigned command) {
    unsigned hi, lo;
    R16(0x040001c0) = 0x8a01;
    R16(0x040001c2) = command;
    while (R16(0x040001c0) & 0x80) {}
    R16(0x040001c2) = 0;
    while (R16(0x040001c0) & 0x80) {}
    hi = R16(0x040001c2) & 0x7f;
    R16(0x040001c0) = 0x8201;
    R16(0x040001c2) = 0;
    while (R16(0x040001c0) & 0x80) {}
    lo = R16(0x040001c2) & 0xff;
    return hi << 5 | lo >> 3;
}
__attribute__((section(".start"), noreturn)) void _start(void) {
    unsigned low = 4095, high = 0, last = 0;
    for (;;) {
        const unsigned v = tsc(0xe4), line = VCOUNT;
        if (v < low) low = v;
        if (v > high) high = v;
        if (line < last) {
            SHARED[0] = high - low;
            SHARED[3] = !(R16(0x04000136) & 0x40);
            SHARED[1] = tsc(0xd4);
            SHARED[2] = tsc(0x94);
            low = 4095;
            high = 0;
        }
        last = line;
    }
}
#else
__attribute__((section(".start"), noreturn)) void _start(void) {
    u16 *screen = (u16 *)0x06800000;
    int column = 0, x, y, penX = -1, penY = 0;
    R16(0x04000304) = 0x0203;      // main engine on the lower screen
    R16(0x04000240) = 0x0080;      // bank A to the LCDC (byte registers A, B)
    R32(0x04000000) = 0x00020000;  // display VRAM bank A
    R32(0x04001000) = 0x00010000;
    R16(0x05000400) = 0;
    for (x = 0; x < 256 * 192; ++x) screen[x] = 0;
    for (;;) {
        while (VCOUNT != 192) {}
        const int height = SHARED[0] * 160 / 4096;
        for (y = 0; y < 160; ++y) screen[(191 - y) * 256 + column] = y < height ? 0x7fff : 0;
        column = (column + 1) & 255;
        if (SHARED[3]) {
            penX = SHARED[1] >> 4;
            penY = SHARED[2] >> 4;
            for (y = -2; y <= 2; ++y)
                for (x = -2; x <= 2; ++x)
                    if ((unsigned)(penX + x) < 256 && (unsigned)(penY + y) < 192)
                        screen[(penY + y) * 256 + penX + x] = 0x03ff;
        }
        while (VCOUNT == 192) {}
    }
}
#endif
